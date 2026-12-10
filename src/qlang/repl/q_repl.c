// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_repl — see q_repl.h.  Shared by the `q` binary and the qcmd test runner.
 *
 * Two console modes share one line-processing helper (q_ctx_run_line):
 *   - piped / redirected stdin (echo != 0): the original fgets loop, kept
 *     byte-for-byte identical so the qcmd transcript tests stay stable.
 *   - interactive TTY (echo == 0): real-reuses rayforce's line editor
 *     (ray_term_*) for history, inline editing, Ctrl-R search and bracket
 *     handling, plus a q-correct syntax highlighter installed through the
 *     pluggable ray_term_set_highlighter() hook. */
#define _POSIX_C_SOURCE 200809L

#include "qlang/q_count.h"
#include "qlang/repl/q_repl.h"
#include "qlang/q_ctx.h"        /* the statement + console-teardown seams */
#include "qlang/repl/q_highlight.h"
#include "qlang/parse/q_parse.h"
#include "qlang/eval/q_eval.h"   /* q_eval — THE eval pipeline */
#include "qlang/eval/q_dbg.h"    /* debug-loop line readers (basics/debug.md) */
#include "qlang/q_console.h"
#include "qlang/base/q_classic.h"
#include "qlang/ops/q_sys.h"      /* q_sys_prompt / q_sys_listen_port — the front end's two asks */
#include "qlang/q_dotz.h"         /* q_dotz_quiet (`-q`), q_dotz_now_ns (the history clock) */
#include "qlang/q_fmt.h"          /* a history record's time prints as the console prints a timestamp */
#include "store/fileio.h"         /* ray_file_rename — a history rewrite replaces the file whole */
#include "qlang/io/q_io.h"        /* q_io_stage_name — where that rewrite is staged */
#include "app/term.h"       /* ray_term_* line editor + highlighter hook */
#include "core/poll.h"      /* ray_poll_* — concurrent REPL + IPC event loop */
#include <rayforce.h>
#include <ctype.h>          /* isalpha/isalnum — the hint's name-token scan */
#include <stdlib.h>         /* getenv */
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>       /* S_ISREG — only a regular file is read as history */
#include <unistd.h>         /* read, STDIN_FILENO — poll-driven stdin
                             * (mingw-w64 provides both; the CRT read() on fd 0
                             * covers pipes/files, and the tty flavour reads
                             * through ray_term_getc, never this fd) */

/* Locate the q history file: $HOME/.qhist, or a bare ".qhist" in the CWD
 * when $HOME is unset.  Returns a pointer into the caller-supplied buffer. */
static const char* i_hist_path(char* buf, size_t cap) {
    const char* home = getenv("HOME");
    if (home && *home) {
        int len = snprintf(buf, cap, "%s/.qhist", home);
        if (len > 0 && (size_t)len < cap)
            return buf;
    }
    return ".qhist";
}

/* The live non-poll interactive terminal (repl_interactive), so q_sys_exit can
 * restore it from inside an eval (q_ctx_console_close).  The poll flavour's
 * terminal lives in g_q_poll_repl and is closed there. */
static ray_term_t* g_live_term;

#ifndef O_BINARY
  #define O_BINARY 0
#endif

/* ~/.qhist is TSV, one record per submitted tty line, appended as the line finishes: a header, then
 * `time\tstatus\tms\tquery` with the query last and NSL888 ending the record, so a query may carry tabs and,
 * later, newlines.  Best-effort: any failure to read or write it turns history off for the session. */
#define QHIST_HEADER   "time\tstatus\tms\tquery\n"
#define QHIST_END      "NSL888\n"
#define QHIST_READ_MAX ((int64_t)16 << 20)

static char g_qhist_path[4108];
static int  g_qhist_on;

static int qhist_write(const char* path, int flags, const char* b, size_t n) {
    int fd = open(path, O_BINARY | O_WRONLY | O_CREAT | O_CLOEXEC | flags, 0600);
    if (fd < 0) return -1;
    int rc = write(fd, b, n) == (ssize_t)n ? 0 : -1;
    return close(fd) || rc ? -1 : 0;
}

/* A rewrite is staged beside the file and renamed over, so a crash mid-way never costs the history. */
static int qhist_replace(const char* b, size_t n) {
    char* tmp = q_io_stage_name(g_qhist_path);
    if (!tmp) return -1;
    int rc = qhist_write(tmp, O_TRUNC, b, n) || ray_file_rename(tmp, g_qhist_path) != RAY_OK ? -1 : 0;
    if (rc) remove(tmp);
    free(tmp);
    return rc;
}

static void qhist_line(const char* s, size_t n, const char* status, int64_t ms) {
    struct stat st;
    if (!g_qhist_on) return;
    int     fresh = stat(g_qhist_path, &st) != 0;
    int64_t now   = q_dotz_now_ns(1);
    ray_t*  ts    = ray_timestamp(now - now % 1000000);
    char    tbuf[48];
    q_fmt(ts, tbuf, sizeof tbuf);
    ray_release(ts);
    tbuf[23] = '\0';   /* 2026.09.23D16:05:12.345 — milliseconds */
    size_t cap = sizeof QHIST_HEADER + strlen(tbuf) + strlen(status) + n + 40;
    char*  buf = (char*)malloc(cap);
    if (!buf) return;
    int k = snprintf(buf, cap, "%s%s\t", fresh ? QHIST_HEADER : "", tbuf);
    for (const char* c = status; *c; c++)
        buf[k++] = (unsigned char)*c < ' ' ? ' ' : *c;   /* the error's own tabs and newlines would split the record */
    k += snprintf(buf + k, cap - (size_t)k, "\t%lld\t", (long long)ms);
    memcpy(buf + k, s, n);
    memcpy(buf + k + n, QHIST_END, sizeof QHIST_END - 1);
    if (qhist_write(g_qhist_path, O_APPEND, buf, (size_t)k + n + sizeof QHIST_END - 1)) g_qhist_on = 0;
    free(buf);
}

/* The next whole record from *p: a line ending NSL888 (header lines between records skipped), its query after the
 * first three tabs.  0 at the end, where a tail with no end (a write cut short) is not a record. */
static int qhist_next(const char** p, const char* e, const char** rec, const char** q, size_t* qn) {
    const size_t en = sizeof QHIST_END - 2;
    for (*rec = *p; *p < e;) {
        const char* nl = (const char*)memchr(*p, '\n', (size_t)(e - *p));
        if (!nl) return 0;
        *p = nl + 1;
        if ((size_t)(*p - *rec) == sizeof QHIST_HEADER - 1 && memcmp(*rec, QHIST_HEADER, sizeof QHIST_HEADER - 1) == 0) {
            *rec = *p;
            continue;
        }
        if ((size_t)(nl - *rec) < en || memcmp(nl - en, QHIST_END, en) != 0) continue;
        const char* t = *rec;
        for (int i = 0; i < 3 && t; i++)
            if ((t = (const char*)memchr(t, '\t', (size_t)(nl - en - t)))) t++;
        if (!t) { *rec = *p; continue; }
        *q  = t;
        *qn = (size_t)(nl - en - t);
        return 1;
    }
    return 0;
}

/* The format before the TSV was NUL-separated entries: keep it once as <path>.bak, rewrite it in place with the
 * time, status and ms unknown.  Answers the new text (owned) or NULL. */
static char* qhist_migrate(const char* b, size_t n, size_t* on) {
    char bak[sizeof g_qhist_path + 8];
    snprintf(bak, sizeof bak, "%s.bak", g_qhist_path);
    if (qhist_write(bak, O_EXCL, b, n) && errno != EEXIST) return NULL;
    size_t entries = 1;
    for (size_t i = 0; i < n; i++) entries += b[i] == '\0';
    size_t cap = sizeof QHIST_HEADER + n + entries * 16;
    char*  out = (char*)malloc(cap);
    if (!out) return NULL;
    size_t k = (size_t)snprintf(out, cap, QHIST_HEADER);
    for (const char* p = b; p < b + n;) {
        const char* z = (const char*)memchr(p, '\0', (size_t)(b + n - p));
        if (!z) z = b + n;
        if (z > p) k += (size_t)snprintf(out + k, cap - k, "0Np\t?\t0N\t%.*s" QHIST_END, (int)(z - p), p);
        p = z + 1;
    }
    *on = k;
    return out;
}

/* The last QHIST_READ_MAX bytes of a regular file, from the first whole line.  Anything else at the path (a FIFO,
 * a device, a directory) or an error turns history off. */
static char* qhist_read(size_t* n) {
    struct stat st;
    if (stat(g_qhist_path, &st) != 0) return errno == ENOENT ? (*n = 0, (char*)calloc(1, 1)) : NULL;
    if (!S_ISREG(st.st_mode)) return NULL;
    int fd = open(g_qhist_path, O_BINARY | O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    int64_t off = st.st_size > QHIST_READ_MAX ? (int64_t)st.st_size - QHIST_READ_MAX : 0;
    size_t  want = (size_t)((int64_t)st.st_size - off);
    char*   b = (char*)malloc(want + 1);
    ssize_t r = b && lseek(fd, (off_t)off, SEEK_SET) == (off_t)off ? read(fd, b, want) : -1;
    close(fd);
    if (r != (ssize_t)want) { free(b); return NULL; }
    char* nl = off ? (char*)memchr(b, '\n', want) : NULL;
    size_t skip = nl ? (size_t)(nl + 1 - b) : 0;
    memmove(b, b + skip, want - skip);
    *n = want - skip;
    return b;
}

/* Recall gets the newest HIST_MAX_ENTRIES records; the file is cut back to those once it holds twice as many. */
static void qhist_open(ray_hist_t* h) {
    char pbuf[4096];
    snprintf(g_qhist_path, sizeof g_qhist_path, "%s", i_hist_path(pbuf, sizeof pbuf));
    size_t n;
    char*  b = qhist_read(&n);
    g_qhist_on = b != NULL;
    if (b && memchr(b, '\0', n)) {
        size_t mn;
        char*  m = qhist_migrate(b, n, &mn);
        free(b);
        if (!m || qhist_replace(m, mn)) { free(m); g_qhist_on = 0; return; }
        b = m;
        n = mn;
    }
    const char *p = b, *rec, *q, *keep = NULL;
    size_t      qn;
    int64_t     total = 0, i = 0;
    while (b && qhist_next(&p, b + n, &rec, &q, &qn)) total++;
    for (p = b; b && qhist_next(&p, b + n, &rec, &q, &qn);)
        if (i++ >= total - HIST_MAX_ENTRIES) {
            if (!keep) keep = rec;
            ray_hist_add(h, q, (int32_t)qn);
        }
    if (total > 2 * HIST_MAX_ENTRIES) {
        size_t kn  = (size_t)(p - keep);
        char*  out = (char*)malloc(sizeof QHIST_HEADER + kn);
        if (out) {
            memcpy(out, QHIST_HEADER, sizeof QHIST_HEADER - 1);
            memcpy(out + sizeof QHIST_HEADER - 1, keep, kn);
            if (qhist_replace(out, sizeof QHIST_HEADER - 1 + kn)) g_qhist_on = 0;
            free(out);
        }
    }
    free(b);
    q_ctx_set_line_done(qhist_line);
}


/* kdb's `q)` console is line-at-a-time: every Return submits, whatever is left open. */
static int32_t no_continuation(const char* mbuf, int32_t mbuf_len,
                                 const char* buf, int32_t buf_len) {
    (void)mbuf; (void)mbuf_len; (void)buf; (void)buf_len;
    return 0;
}

static int repl_tty_dbg_read(const char* prompt, char* buf, size_t cap);

/* Autosuggest: a submitted line that was exactly one name token with a
 * .help one-liner arms the next prompt's hint — `\?name / <one-liner>`, Tab/→
 * accepting just the `\?name` part.  The lookup is LOCAL (.help.oneline; no
 * network) and it never loads the builtin help db, because it fires on EVERY
 * line typed.  Anything else disarms. */
static void repl_update_hint(ray_term_t* t, const char* s, size_t n) {
    ray_term_set_hint(t, NULL, 0);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\n')) n--;
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    if (n == 0 || n > 64) return;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '.')) return;
    for (size_t i = 1; i < n; i++)
        if (!(isalnum((unsigned char)s[i]) || s[i] == '.' || s[i] == '_')) return;
    char src[96];
    int  sl = snprintf(src, sizeof src, ".help.oneline\"%.*s\"", (int)n, s);
    ray_t* ast = q_parse(src);
    (void)sl;
    if (RAY_IS_ERR(ast)) { ray_release(ast); return; }
    ray_t* r = q_eval(ast);
    ray_release(ast);
    if (!RAY_IS_ERR(r) && r && r->type == RAY_CHARV && q_count(r) > 0) {
        char hint[256];
        int  cmd = snprintf(hint, sizeof hint, "\\?%.*s", (int)n, s);
        snprintf(hint + cmd, sizeof hint - (size_t)cmd, " / %.*s",
                 (int) q_count(r), (const char*)ray_data(r));
        ray_term_set_hint(t, hint, cmd);
    }
    ray_release(r);
}

/* First-session teach: an empty history means a fresh user — arm the empty-
 * prompt ghost with the help door (Tab/→ accepts `\?`).  Modern only; the
 * first evaluated line replaces or clears it. */
static void repl_teach_hint(ray_term_t* t) {
    if (t->hist.count == 0 && !q_classic_on() && !q_dotz_quiet())
        ray_term_set_hint(t, "\\? / help", 2);
}

static void tty_install_signals(ray_term_t* t);

/* The tty's eval window: Ctrl-C is SIGINT (POSIX, ISIG) / CTRL_C_EVENT (Windows) ONLY between begin and end — no
 * early exits inside the bracket; end re-derives the prompt (`\d` switched context; the debugger left `q))`). */
static int g_tty_eval;   /* a console line is running: a suspension inside it hands the editor back on its own */
static volatile sig_atomic_t g_tty_idle;   /* the editor waits for a line: a SIGINT there only clears it (served) */
static volatile sig_atomic_t g_dbg_idle;   /* the q)) reader waits for a line, even inside a suspended callback */

static void tty_eval_begin(ray_term_t* t) {
    q_ctx_interrupt_take(1);
    g_tty_idle = 0;
    g_tty_eval = 1;
    ray_term_eval_begin(t);
}

/* a SIGINT at the prompt: the typed line goes, `^C`, a fresh prompt — served */
static void tty_ctrl_c(ray_term_t* t, FILE* out) {
    q_ctx_interrupt_take(1);
    t->comp_cycling = 0;
    t->esc_state = 0;
    t->buf_len = 0;
    t->buf_pos = 0;
    t->multiline_len = 0;
    fputs("^C\n", out);
    fflush(out);
    ray_term_prompt(t);
}

_Static_assert(sizeof ((ray_term_t*)0)->prompt_override >= Q_SYS_PROMPT_CAP + 16, "the line editor must hold every q prompt, q_dbg's depth parens included");

static void tty_prompt(ray_term_t* t) {
    char prompt[Q_SYS_PROMPT_CAP];
    int  pl = q_sys_prompt(prompt, sizeof prompt);
    ray_term_set_prompt(t, prompt, pl);
}

static void tty_eval_end(ray_term_t* t) {
    g_tty_eval = 0;
    ray_term_eval_end(t);
    tty_prompt(t);
    g_tty_idle = 1;
}

static const char* const* g_startup;   /* q_repl_prime's queue; taken by the first tty loop to run */

void q_repl_prime(const char* const* startup) { g_startup = startup; }

static const char* const* startup_take(void) {
    const char* const* s = g_startup;
    g_startup = NULL;
    return s;
}

/* under -q the startup texts load non-interactively: an error dumps its stack and never suspends (debug.md "Mode 2
 * ... default for loading scripts non-interactively (e.g. with -q)") */
static void tty_startup(ray_term_t* t, FILE* out, FILE* err) {
    int rc = 0;
    for (const char* const* s = startup_take(); s && *s && rc == 0; s++) {   /* an abort skips the rest, as in batch */
        tty_eval_begin(t);
        rc = q_dotz_quiet() ? q_ctx_run_src(*s, out, err, NULL) : q_ctx_run_console_src(*s, out, err);
        tty_eval_end(t);
    }
}

/* no editor: the queue runs the non-tty way — the script seam, an abort exits non-zero as `q file.q </dev/null` does */
static void batch_startup(FILE* out, FILE* err) {
    for (const char* const* s = startup_take(); s && *s; s++) {
        int rc = q_ctx_run_src(*s, out, err, NULL);
        if (rc) q_sys_exit(rc);
    }
}

static void repl_interactive(FILE* out, FILE* err) {
    ray_term_t* t = ray_term_create_console(0);
    if (!t) {
        fprintf(err, "q: terminal init failed\n");
        batch_startup(out, err);
        return;
    }

    g_live_term = t;
    qhist_open(&t->hist);
    ray_term_set_highlighter(t, q_highlight);
    tty_prompt(t);   /* exact kdb-style prompt, no glyph */
    ray_term_set_continuation_fn(t, no_continuation);  /* kdb: line-at-a-time */

    /* SIGINT/console-ctrl plumbing (mirrors rayforce's repl.c contract):
     * at the prompt interrupts stay raw keypresses (0x03 clears the line);
     * ray_term_eval_begin below arms them only for the eval window. */
    tty_install_signals(t);
    q_dbg_set_reader(repl_tty_dbg_read);   /* `\e 1` debugger over this editor */

    tty_startup(t, out, err);
    g_tty_idle = 1;
    repl_teach_hint(t);
    ray_term_begin(t);
    if (t->hint_len > 0)
        ray_term_redraw(t);   /* paint the teach ghost before the first keypress */
    for (;;) {
        int64_t sz = ray_term_getc(t);
        if (sz <= 0) {
            if (sz == -2) { tty_ctrl_c(t, out); continue; }
            break; /* EOF */
        }

        ray_t* line = ray_term_feed(t);
        if (line == RAY_TERM_EOF)
            break;
        if (!line)
            continue;

        const char* str = ray_str_ptr(line);
        size_t len = ray_str_len(line);

        tty_eval_begin(t);
        q_ctx_run_line(str, len, out, err, 1);
        tty_eval_end(t);
        repl_update_hint(t, str, len);
        ray_release(line);
        ray_term_begin(t);
        if (t->hint_len > 0)
            ray_term_redraw(t);   /* paint the hint before the first keypress */
    }

    q_dbg_set_reader(NULL);
    ray_term_destroy(t);
    g_live_term = NULL;
}

/* ===== Poll-driven REPL (concurrent console + IPC) =====
 *
 * stdin is registered as a selector on the SAME poll that carries the IPC listener,
 * so one single-threaded ray_poll_run services keystrokes AND client
 * sockets — a client round-trips while the console sits at its prompt.
 *
 * Two stdin flavours share one context:
 *   - tty:   ray_term_getc/feed per byte (read_fn) + line dispatch (data_fn),
 *            byte-for-byte the repl_interactive behaviour.
 *   - piped: a line accumulator over plain read(2); each complete line is
 *            processed with the same prompt/echo shape as the fgets loop so
 *            the transcript is unchanged.
 * `\\` / `exit x` terminate inside the eval (q_sys_exit — kdb: process exit).
 * With a listener live, a tty ^D KEEPS the console (soft eof) and a real stdin
 * EOF keeps serving with stdin dropped; with none, either ends the session. */


typedef struct {
    ray_term_t* term;            /* tty console; NULL in piped mode / after teardown */
    FILE*       out;
    FILE*       err;
    int         eof_done;        /* stdin EOF handled once (EPOLLIN and/or EPOLLHUP) */
    /* piped mode */
    int         echo;
    size_t      acc_len;         /* bytes accumulated toward the next line */
    char        acc[4096];       /* mirrors the fgets loop's 4096 line buffer */
} q_poll_repl_t;

static q_poll_repl_t g_q_poll_repl;

/* ===== SIGINT ===== a SIGINT is `'stop` for the running statement (errors.md), never an exit; the count of
 * unserviced ones warns at two and exits at three — the way out of an operation "coded so tightly the interrupt
 * might not be registered" (syscmds.md).  term.c keeps SIGTERM/SIGQUIT (restore the tty, re-raise). */
#ifndef RAY_OS_WINDOWS
static int g_sigint_wake = -1;   /* the poll loop's self-pipe: an idle tty prompt under `-p` has no EINTR to answer */

static void sigint_handler(int sig) {
    int n = q_eval_interrupt_post();
    ray_term_request_interrupt();          /* the editor's EINTR read answers the prompt-time signal with ^C */
    if (g_sigint_wake >= 0) (void)!write(g_sigint_wake, "", 1);   /* a full pipe is already a wake */
    if (g_dbg_idle || (g_tty_idle && !q_ctx_in_callback())) { q_eval_interrupt_served(); return; }   /* clears the line */
    if (n == 2) {
        static const char w[] = "interrupt pending; ^C again to exit\n";
        if (write(2, w, sizeof w - 1) < 0) return;
    }
    if (n < 3) return;
    ray_term_t* t = g_live_term ? g_live_term : g_q_poll_repl.term;
    if (t && t->owns_console) tcsetattr(STDIN_FILENO, TCSAFLUSH, &t->oldattr);
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Ctrl-Z is job control, as on kdb's cooked console: the terminal goes back to how q found it, the process stops,
 * and on SIGCONT the editor's mode returns and the prompt and the half-typed line are redrawn (by the poll loop, off
 * the wake pipe).  Its mode is read here, not assumed: a stop inside `read0 0` resumes in that line mode. */
static volatile sig_atomic_t g_tty_redraw;

static void sigtstp_handler(int sig) {
    int e = errno;
    ray_term_t* t = g_live_term ? g_live_term : g_q_poll_repl.term;
    struct termios mode;
    int own = t && t->owns_console && tcgetattr(STDIN_FILENO, &mode) == 0;
    if (own) tcsetattr(STDIN_FILENO, TCSANOW, &t->oldattr);
    signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(sig);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = sigtstp_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTSTP, &sa, NULL);
    if (own) tcsetattr(STDIN_FILENO, TCSANOW, &mode);
    g_tty_redraw = 1;
    if (g_sigint_wake >= 0) (void)!write(g_sigint_wake, "", 1);
    errno = e;
}
#else
/* registered after term.c's, so the console calls it first; TRUE ends the chain (the editor's eval window has
 * turned Ctrl-C into this event) */
static BOOL WINAPI win_ctrl_handler(DWORD type) {
    if (type != CTRL_C_EVENT) return FALSE;
    q_eval_interrupt_post();
    ray_term_request_interrupt();
    return TRUE;
}
#endif

void q_repl_install_signals(void) {
#ifdef RAY_OS_WINDOWS
    SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = sigint_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
#endif
}

/* the editor's installer puts term.c's SIGINT back; ours goes on top of it.  Ctrl-C is SIGINT in the raw editor too
 * (ISIG stays on): a console line, a timer and a client's handler all see it, and an idle prompt clears its line
 * through the wake pipe; Ctrl-Z and Ctrl-\ keep their job-control meaning (owner 2026-11-09) */
static void tty_install_signals(ray_term_t* t) {
    ray_term_install_signals(t);
    q_repl_install_signals();
#ifndef RAY_OS_WINDOWS
    if (t->owns_console) {
        t->newattr.c_lflag |= ISIG;
        tcsetattr(STDIN_FILENO, TCSANOW, &t->newattr);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = sigtstp_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTSTP, &sa, NULL);
#endif
}

#ifndef RAY_OS_WINDOWS
/* the wake pipe fired: a signal still pending at the prompt (none arrived mid-eval, that one was taken) is answered
 * as the editor's EINTR path answers it */
static ray_t* poll_sigint_read(ray_poll_t* poll, ray_selector_t* sel) {
    q_poll_repl_t* c = (q_poll_repl_t*)sel->data;
    char drain[64];
    while (read((int)sel->fd, drain, sizeof drain) > 0) {}
    if (c->term && g_tty_redraw) { g_tty_redraw = 0; ray_term_redraw(c->term); }
    if (c->term && (q_eval_stop_pending || ray_term_interrupted())) tty_ctrl_c(c->term, c->out);
    return NULL;
}

static void poll_sigint_wake_register(ray_poll_t* poll, q_poll_repl_t* c) {
    int fds[2];
    if (pipe(fds) < 0) return;
    for (int i = 0; i < 2; i++) { fcntl(fds[i], F_SETFL, O_NONBLOCK); fcntl(fds[i], F_SETFD, FD_CLOEXEC); }
    ray_poll_reg_t reg = {0};
    reg.fd      = fds[0];
    reg.type    = RAY_SEL_STDIN;
    reg.data    = c;
    reg.read_fn = poll_sigint_read;
    if (ray_poll_register(poll, &reg) < 0) { close(fds[0]); close(fds[1]); return; }
    g_sigint_wake = fds[1];
}
#endif

/* Restore the terminal exactly once (idempotent). */
static void poll_close_term(q_poll_repl_t* c) {
    if (!c->term)
        return;
    ray_term_destroy(c->term);
    c->term = NULL;
}

/* The console teardown registered into q_ctx by the entry points below:
 * whichever REPL flavour holds a live terminal, restore it
 * BEFORE `.z.exit` runs (its 0N! output must land on a cooked terminal).
 * Idempotent; no-op when piped. */
static void repl_console_close(void) {
    poll_close_term(&g_q_poll_repl);
    if (g_live_term) {
        ray_term_destroy(g_live_term);
        g_live_term = NULL;
    }
}

/* A stdin that is really GONE (a closed pipe, a dead tty): a LIVE `\p` listener
 * keeps the process serving with stdin dropped from the poll, else the session
 * ends.  Must stay a QUERY — a snapshot or a latch regresses to #40/#41. */
static void poll_serve_or_exit(ray_poll_t* poll, int64_t sel_id) {
    if (q_sys_listen_port() > 0)
        ray_poll_deregister(poll, sel_id);
    else
        ray_poll_exit(poll, 0);
}

/* --- tty flavour: same callbacks shape as repl.c's repl_read/repl_on_data --- */

static ray_t* poll_tty_read(ray_poll_t* poll, ray_selector_t* sel) {
    q_poll_repl_t* c = (q_poll_repl_t*)sel->data;
    ray_term_t*    t = c->term;

    int64_t sz = ray_term_getc(t);
    if (sz <= 0) {
        if (sz == -2) { tty_ctrl_c(t, c->out); return NULL; }
        goto stdin_gone;   /* the tty itself died — re-prompting would spin */
    }

    {
        ray_t* line = ray_term_feed(t);
        if (line != RAY_TERM_EOF)
            return line;   /* complete line (or NULL: keep accumulating) */
    }

    /* ^D is a SOFT eof — a byte, not a closed fd, so the tty stays readable and a
     * serving process keeps its console rather than being stranded with a live
     * listener and no reader (feed already echoed the newline; `\\`/`exit` stay the
     * real quit).  ^D ONLY: Windows idle-prompt ^C shares this sentinel to QUIT. */
    if (t->input[0] == KEYCODE_CTRL_D && q_sys_listen_port() > 0) {
        ray_term_begin(t);
        return NULL;
    }

stdin_gone:
    poll_close_term(c);
    poll_serve_or_exit(poll, sel->id);
    return NULL;
}

static ray_t* poll_tty_data(ray_poll_t* poll, ray_selector_t* sel, void* data) {
    q_poll_repl_t* c = (q_poll_repl_t*)sel->data;
    ray_t* line = (ray_t*)data;

    const char* str = ray_str_ptr(line);
    size_t      len = ray_str_len(line);

    if (len == 0) {
        ray_release(line);
        ray_term_set_hint(c->term, NULL, 0);   /* Enter dismisses the hint */
        ray_term_begin(c->term);
        return NULL;
    }

    tty_eval_begin(c->term);
    q_ctx_run_line(str, len, c->out, c->err, 1);
    tty_eval_end(c->term);
    repl_update_hint(c->term, str, len);
    ray_release(line);
    ray_term_begin(c->term);
    if (c->term->hint_len > 0)
        ray_term_redraw(c->term);   /* paint the hint before the first keypress */
    return NULL;
}

/* --- piped flavour: fgets-loop transcript over poll-driven read(2) --- */

static void pipe_prompt(q_poll_repl_t* c) {
    char prompt[Q_SYS_PROMPT_CAP];
    q_sys_prompt(prompt, sizeof prompt);
    fputs(prompt, c->out);
    fflush(c->out);
}

/* Process one complete piped line (prompt already showing, mirrors the fgets
 * loop's prompt-then-read order).  `\\`/`exit x` terminate inside q_sys_exit, so
 * there is no quit signal to propagate. */
static void pipe_line(q_poll_repl_t* c, char* line, size_t n) {
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
        n--;
    line[n] = '\0';

    if (c->echo) {
        fputs(line, c->out);
        fputc('\n', c->out);
    }

    if (n)
        q_ctx_run_line(line, n, c->out, c->err, 1);
    pipe_prompt(c);
}

/* Single-home stdin-EOF handling.  Reached from BOTH a draining read()==0
 * (EPOLLIN) and a bare EPOLLHUP (an empty pipe whose writer closed reports HUP
 * with NO EPOLLIN, so the read_fn never runs — see poll_stdin_hup).  Flush any
 * partial final line, then hand the disposition to poll_serve_or_exit.  Idempotent
 * via eof_done so an EPOLLIN|EPOLLHUP event can't double-process (double prompt
 * / double-free). */
static void poll_stdin_eof(ray_poll_t* poll, ray_selector_t* sel, q_poll_repl_t* c) {
    if (c->eof_done) return;
    c->eof_done = 1;
    if (c->acc_len) {   /* final line without a trailing newline */
        size_t n = c->acc_len;
        c->acc_len = 0;
        pipe_line(c, c->acc, n);
    }
    if (!q_dotz_quiet()) fputc('\n', c->out);   /* fgets loop prints '\n' after the EOF prompt */
    fflush(c->out);
    poll_serve_or_exit(poll, sel->id);
}

/* stdin hangup handler (registered as the stdin selector's error_fn).  The
 * frozen epoll loop's default HUP action is a bare deregister — for a client
 * that strands ray_poll_run with poll->code still < 0 (an idle hang, the whole
 * point of Bundle 3).  Route HUP through the same EOF path instead. */
static void poll_stdin_hup(ray_poll_t* poll, ray_selector_t* sel) {
    if (sel && sel->data) poll_stdin_eof(poll, sel, (q_poll_repl_t*)sel->data);
}

/* Append raw bytes to the line accumulator; returns the count consumed. */
static size_t pipe_acc_push(q_poll_repl_t* c, const char* p, size_t n) {
    size_t room = sizeof(c->acc) - 1 - c->acc_len;
    if (n > room) n = room;
    memcpy(c->acc + c->acc_len, p, n);
    c->acc_len += n;
    return n;
}

/* Pop one complete line off the accumulator FRONT into dst (no trailing
 * newline), or -1 if none is buffered yet.  A full accumulator with no
 * newline flushes as its own line — the same split the fgets loop's 4096
 * buffer produced.  Lines stay IN the accumulator until popped, so a
 * debugger suspension mid-line leaves the rest of the input intact for the
 * nested read loop (repl_poll_dbg_read below). */
static int pipe_pop_line(q_poll_repl_t* c, char* dst, size_t cap) {
    size_t i = 0;
    while (i < c->acc_len && c->acc[i] != '\n') i++;
    int newline = (i < c->acc_len);
    if (!newline && c->acc_len < sizeof(c->acc) - 1) return -1;
    size_t n = i;
    if (n >= cap) n = cap - 1;
    memcpy(dst, c->acc, n);
    dst[n] = '\0';
    size_t consumed = newline ? i + 1 : c->acc_len;
    memmove(c->acc, c->acc + consumed, c->acc_len - consumed);
    c->acc_len -= consumed;
    return (int)n;
}

static ray_t* poll_pipe_read(ray_poll_t* poll, ray_selector_t* sel) {
    q_poll_repl_t* c = (q_poll_repl_t*)sel->data;
    char tmp[1024];

    /* One read per readable event: the fd is blocking, and a single read
     * after EPOLLIN/EVFILT_READ never blocks; level-triggered polling
     * re-fires while more input is pending. */
    ssize_t rd = read((int)sel->fd, tmp, sizeof tmp);
    if (rd < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return NULL;
        rd = 0;   /* real error → treat as EOF */
    }

    if (rd == 0) {
        poll_stdin_eof(poll, sel, c);
        return NULL;
    }

    size_t off = 0;
    while (off < (size_t)rd) {
        off += pipe_acc_push(c, tmp + off, (size_t)rd - off);
        char line[4096];
        int n;
        while ((n = pipe_pop_line(c, line, sizeof line)) >= 0)
            pipe_line(c, line, (size_t)n);
    }
    return NULL;
}

/* piped debug readers own the transcript shape: prompt, then input echo */
static int pipe_dbg_echo(char* buf, int n) {
    if (n < 0 || q_dotz_quiet()) return n;
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
    return n;
}

/* Debug-loop reader for the poll-piped console: drain buffered lines first,
 * then block on stdin directly — the poll loop is parked beneath us on the C
 * stack, so a plain read(2) cannot race it. */
static int repl_poll_dbg_read(const char* prompt, char* buf, size_t cap) {
    if (!prompt) return 0;
    fputs(prompt, stdout);
    fflush(stdout);
    q_poll_repl_t* c = &g_q_poll_repl;
    for (;;) {
        int n = pipe_pop_line(c, buf, cap);
        if (n >= 0) {
            while (n && buf[n - 1] == '\r') buf[--n] = '\0';
            return pipe_dbg_echo(buf, n);
        }
        char tmp[1024];
        ssize_t rd = read(STDIN_FILENO, tmp, sizeof tmp);
        if (rd < 0 && errno == EINTR) { q_ctx_interrupt_take(0); continue; }   /* a SIGINT at q)) is not EOF */
        if (rd <= 0) return -1;
        size_t off = 0;
        while (off < (size_t)rd)
            off += pipe_acc_push(c, tmp + off, (size_t)rd - off);
    }
}

/* Debug-loop reader for the interactive tty: run the SAME line editor the
 * outer loop uses, nested — flip the terminal back to edit state, draw the
 * debug prompt, feed bytes until a line, then re-arm the eval window before
 * returning (Ctrl-C during the nested EVAL is the interrupt again).  SIGINT
 * at the debug prompt clears the line and re-prompts (the repl.c prompt
 * contract) — it never exits the process and never pops a debug level. */
static int repl_tty_dbg_read(const char* prompt, char* buf, size_t cap) {
    ray_term_t* t = g_live_term ? g_live_term : g_q_poll_repl.term;
    if (!t) return -1;
    if (!prompt) {   /* a suspension from the idle prompt (an async/HTTP callback) ended: the editor is the console's again */
        if (!g_tty_eval) {
            ray_term_eval_end(t);
            tty_prompt(t);
            ray_term_begin(t);
        }
        return 0;
    }
    q_ctx_interrupt_take(1);
    ray_term_eval_end(t);
    ray_term_set_prompt(t, prompt, (int32_t)strlen(prompt));
    ray_term_begin(t);
    g_dbg_idle = 1;
    int out = -1;
    for (;;) {
        int64_t sz = ray_term_getc(t);
        if (sz <= 0) {
            if (sz == -2) { tty_ctrl_c(t, stdout); continue; }
            break;                                     /* EOF: abort */
        }
        ray_t* line = ray_term_feed(t);
        if (line == RAY_TERM_EOF)
            break;
        if (!line)
            continue;
        size_t n = ray_str_len(line);
        if (n >= cap) n = cap - 1;
        memcpy(buf, ray_str_ptr(line), n);
        buf[n] = '\0';
        ray_release(line);
        out = (int)n;
        break;
    }
    g_dbg_idle = 0;
    q_ctx_interrupt_take(1);
    ray_term_eval_begin(t);
    return out;
}

int q_repl_run_poll(ray_poll_t* poll, FILE* out, FILE* err, int stdin_tty) {
    q_ctx_set_console_close(repl_console_close);
    q_poll_repl_t* c = &g_q_poll_repl;
    memset(c, 0, sizeof *c);
    c->out = out;
    c->err = err;

    ray_poll_reg_t reg = {0};
    reg.fd       = STDIN_FILENO;
    reg.type     = RAY_SEL_STDIN;
    reg.data     = c;
    reg.error_fn = poll_stdin_hup;   /* HUP → same EOF path (else a client hangs) */

    if (stdin_tty) {
        ray_term_t* t = ray_term_create_console(0);
        if (!t) {
            fprintf(err, "q: terminal init failed\n");
            return -1;
        }
        /* Same setup as repl_interactive: q history, q highlighter, the
         * context prompt, line-at-a-time (no continuation), SIGINT plumbing. */
        qhist_open(&t->hist);
        ray_term_set_highlighter(t, q_highlight);
        tty_prompt(t);
        ray_term_set_continuation_fn(t, no_continuation);
        tty_install_signals(t);
        c->term = t;
        reg.read_fn = poll_tty_read;
        q_dbg_set_reader(repl_tty_dbg_read);   /* `\e 1` debugger over this editor */
        reg.data_fn = poll_tty_data;
    } else {
        c->echo = !q_dotz_quiet();   /* piped transcript: echo input after the prompt; `-q` shows neither */
        reg.read_fn = poll_pipe_read;
        /* piped console: arm the `\e 1` debugger's nested line reader */
        q_dbg_set_reader(repl_poll_dbg_read);
    }

    if (ray_poll_register(poll, &reg) < 0) {
        /* Backend can't watch this stdin (e.g. epoll + regular-file
         * redirect): restore the terminal and let the caller fall back. */
        if (c->term) {
            ray_term_destroy(c->term);
            c->term = NULL;
        }
        return -1;
    }

    if (c->term) {
#ifndef RAY_OS_WINDOWS
        poll_sigint_wake_register(poll, c);
#endif
        tty_startup(c->term, out, err);
        g_tty_idle = 1;
        repl_teach_hint(c->term);
        ray_term_begin(c->term);   /* draw the first prompt */
        if (c->term->hint_len > 0)
            ray_term_redraw(c->term);
    } else
        pipe_prompt(c);

    ray_poll_run(poll);

    q_dbg_set_reader(NULL);
    /* Loop exited with the console still live (e.g. a remote-initiated
     * exit): restore the terminal before returning. */
    poll_close_term(c);
    return 0;
}

/* Debug-loop reader for the fgets-piped console: the same FILE* buffering as
 * the outer loop, so the nested read continues exactly where it stopped. */
static int repl_fgets_dbg_read(const char* prompt, char* buf, size_t cap) {
    if (!prompt) return 0;
    fputs(prompt, stdout);
    fflush(stdout);
    while (!fgets(buf, (int)cap, stdin)) {
        if (!(ferror(stdin) && errno == EINTR)) return -1;
        clearerr(stdin);
        q_ctx_interrupt_take(0);
    }
    size_t n = strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) buf[--n] = '\0';
    return pipe_dbg_echo(buf, (int)n);
}

void q_repl_run(FILE* in, FILE* out, FILE* err, int echo) {
    q_ctx_set_console_close(repl_console_close);
    /* Interactive TTY (echo == 0): reuse rayforce's line editor. */
    if (echo == 0) {
        repl_interactive(out, err);
        return;
    }

    /* Piped / redirected stdin: original fgets loop, kept byte-for-byte
     * identical so the qcmd transcript tests stay stable.  The prompt is
     * context-derived: `q)` at root, `q.foo)` after `\d .foo`, none under `-q`. */
    char line[4096];
    int  quiet = q_dotz_quiet();

    if (in == stdin)
        q_dbg_set_reader(repl_fgets_dbg_read);

    for (;;) {
        char prompt[Q_SYS_PROMPT_CAP];
        q_sys_prompt(prompt, sizeof prompt);
        fputs(prompt, out);
        fflush(out);

        if (!fgets(line, sizeof line, in)) {
            if (ferror(in) && errno == EINTR) { clearerr(in); q_ctx_interrupt_take(0); continue; }   /* a SIGINT is not EOF */
            if (!quiet) fputc('\n', out);
            break;
        }

        size_t n = strlen(line);
        while (n && (line[n-1] == '\n' || line[n-1] == '\r')) line[--n] = '\0';

        if (echo && !quiet) { fputs(line, out); fputc('\n', out); }

        if (n == 0) continue;
        q_ctx_run_line(line, n, out, err, 1);
    }
    q_dbg_set_reader(NULL);
}

/* Run a q startup script (`q file.q`): evaluate each line with NO `q)` prompt,
 * NO input echo, and NO auto-display of top-level results — only explicit
 * console side-effects (show / 0N!) reach `out`, matching kdb script-load
 * semantics.  Line-at-a-time (multi-line constructs are a follow-on).  Returns
 * 0 on success, non-zero if the file could not be opened. */
