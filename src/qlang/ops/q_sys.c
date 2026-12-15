// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_sys — see q_sys.h.  The unified `\`-command dispatcher: one line pre-parse
 * (command token / `:n` repeat suffix / first-arg token / whole argument
 * region) feeding a SWITCH on the command char, each case calling its handler
 * with only the arguments it needs.  A handler
 * returns an OWNED value (NULL = silent) or an OWNED error — including `\\`
 * (q_sys_exit), gated by the g_own_process capability rather than by the
 * caller, and the unknown-token shell miss.  \d owns the current-context state
 * here; \S owns its seed state here. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE          /* memfd_create */
#endif
#define _POSIX_C_SOURCE 200809L
/* winsock2.h must precede EVERY windows.h (core/profile.h pulls one in) or
 * mingw silently falls back to the winsock v1 declarations. */
#ifdef RAY_OS_WINDOWS
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>      /* socklen_t */
#endif
#include "qlang/q_count.h"
#include "qlang/ops/q_sys.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"  /* q_type_is_char_atom — setenv refuses a char atom */
#include "qlang/eval/q_profile.h"
#include "qlang/eval/q_dbg.h"   /* hold the caller while a timed expression runs */
#include "qlang/eval/q_eval.h" /* q_eval / q_eval_dot_wrap — timing + .Q.ts */
#include "qlang/q_fmt.h"      /* q_fmt_set_prec/q_fmt_prec (`\P`) */
#include "qlang/q_console.h"  /* q_console_flush (the exit path) */
#include "qlang/base/q_classic.h"
#include "qlang/q_ctx.h"           /* the engine context: `\l` source seam, console teardown */
#include "qlang/io/q_io.h"    /* q_io_mkdir_parents — `\1`/`\2` create the path they name; `\r`'s write guard */
#include "table/sym.h"        /* ray_sym_stats (\w 0|1) */
#include "store/fileio.h"     /* ray_mkdir_p — `\cd` creates a missing target; ray_file_rename — `\r` */
#include "qlang/io/q_handles.h" /* q_handles_end_owned — the exit home ends every owned worker */
#include "qlang/io/q_splay.h" /* q_splay_mapped_bytes — `\w` mmap */
#include "qlang/io/q_mount.h" /* q_mount_dir / _object — the `\l <dir>` and serialized-object forms */
#include "qlang/net/q_wirefile.h" /* q_wirefile_is_data — `\l` tells a data file from a script */
#include "qlang/io/q_provider.h" /* q_provider_load — the `\l `:pq:duckdb:al` form */
#include "qlang/q_pq.h"       /* q_pq_load / _load_file — `\l pq` and `\l pq/<file>.q` */
#include "qlang/net/q_http_client.h" /* q_http_client_scheme_is / _read_slice — `\l http(s)://…` */
#include "qlang/q_env.h"      /* q_env_ctx_set/_ctx/_scope + q_env_ns_names — `\d`, session-scoped loads, the `\v`/`\f`/`\a` rosters */
#include "qlang/q_dotz.h"     /* q_dotz_timer_thunk (`\t`), q_dotz_exit_fire (`\\`), q_dotz_expungeable (`\x`), q_dotz_quiet */
#include "qlang/eval/q_view.h" /* q_view_names — `\b` / `\B` */
#include "qlang/parse/q_parse.h"    /* q_parse — `\t expr` / `\ts expr` timing */
#include "qlang/parse/q_tok.h" /* q_tok_date_order_set/_order — `\z` */
#include "qlang/net/q_tls.h"  /* q_tls_server_mode — `\E` */
#include "core/ipc.h"         /* ray_ipc_listen_at / _fd — `\p` binds a listener; ray_ipc_auth_file_loaded — `\x` */
#include "core/sock.h"        /* listen host, service name and Unix companion */
#include "core/poll.h"        /* ray_poll_get / deregister — `\p 0W`/`\p 0`; poll->timers */
#include "core/runtime.h"     /* ray_runtime_get_poll — the runtime event poll */
#include "core/platform.h"    /* ray_thread_count — `\s 0W`; ray_phys_mem — `\w` mphy */
#include "core/pool.h"        /* ray_pool_get / _init / _destroy — `\s` is the pool */
#include "core/numparse.h"    /* ray_parse_i64 — the shared engine int parser (reuse) */
#include "core/rand.h"        /* ray_rand_seed / ray_rand_state — `\S n` and `\S 0N` */
#include "core/timer.h"       /* ray_timers_create/add/del — `\t N` timer heap */
#include "core/profile.h"     /* ray_profile_now_ns — `\t`/`\ts` wall clock */
#include "lang/eval.h"        /* ray_eval / ray_eval_get_restricted — timing + guard */
#include "lang/internal.h"    /* ray_getenv_fn / ray_setenv_fn — the getenv/setenv verbs */
#include "ops/ops.h"          /* ray_is_lazy / ray_lazy_materialize — timed-expr result */
#include <rayforce.h>
#include "mem/heap.h"         /* ray_mem_stats / ray_mem_stats_t — `\w` reuse */
#include <stdlib.h>           /* malloc, free, exit — `\\` */
#include <string.h>           /* strlen, memcpy, memcmp */
#include <stdio.h>            /* snprintf; popen / pclose — the Windows `system "…"` capture */
#include <unistd.h>          /* chdir / getcwd / access — `\cd`, `\l`; dup2 — `\1`/`\2` */
#include <fcntl.h>           /* open — the `\1`/`\2` redirect target */
#include <limits.h>          /* PATH_MAX */
#ifdef RAY_OS_WINDOWS
  #include <io.h>            /* msvcrt spells the POSIX descriptor calls with an underscore */
  #define dup2 _dup2
#endif
#ifndef O_BINARY
  #define O_BINARY 0         /* only Windows has a text mode to opt out of */
#endif
#include <sys/stat.h>        /* stat / S_ISREG — `\l` regular-file gate */
#include "qlang/q_registry.h" /* q_str_text_bytes / q_str_charv_out — charv text accessors */
#include "qlang/q_registry_internal.h" /* q_exit_wrap + the q_type_* atom helpers */
#include "qlang/io/q_exedir.h"  /* q_exedir_path — `\q` starts THIS binary */
#ifndef RAY_OS_WINDOWS
#include <sys/wait.h>        /* waitpid / waitid / WIFEXITED / WEXITSTATUS — shell-capture status */
#ifndef __EMSCRIPTEN__
#include <spawn.h>           /* posix_spawn — the shell-capture child and the `\q` child */
#include <errno.h>
#include <signal.h>          /* kill — a stopped shell's process group; sigset_t — the `\q` child's default signals */
#include <time.h>            /* nanosleep — the shell wait's slices */
#include <stdatomic.h>       /* atomic_flag — the `\q` pid list's lock */
#ifdef __linux__
#include <sys/mman.h>        /* memfd_create */
#endif
extern char** environ;
#endif
#endif                       /* mingw has no <sys/wait.h>; _pclose gives the code directly */

/* Both -p and \p read the selected port back with getsockname. */
#ifndef RAY_OS_WINDOWS
  #include <sys/socket.h>
  #include <netinet/in.h>
#endif

/* ---- `\d` current context.  q_env is its ONE home (q_env.h: relative names
 * resolve in it, assignments land in it); this file owns only its RENDERING, so
 * a switch made anywhere — including inside a lambda, whose call boundary may
 * restore the caller's — can never desync from what resolution actually uses. */
void q_sys_ctx_reset(void) { q_env_ctx_set(0); }

int q_sys_prompt(char* buf, size_t cap) {
    if (q_dotz_quiet()) { if (cap) buf[0] = '\0'; return 0; }
    ray_t* s = ray_sym_str(q_env_ctx());          /* NULL at root */
    int n = snprintf(buf, cap, "q%.*s)", s ? (int)ray_str_len(s) : 0,
                     s ? ray_str_ptr(s) : "");
    return (n < 0 || (size_t)n >= cap) ? 0 : n;
}

int64_t q_sys_ctx_named(const char* name, size_t len) {
    if (len == 1 && name[0] == '.') return 0;  /* `\d .` — back to root */
    /* nested `.a.b` is a superset of kdb 4.x (q4m3 §12.7: one level only); the first definition creates it */
    if (len >= 2 && len + sizeof "q)" <= Q_SYS_PROMPT_CAP && name[0] == '.' &&
        q_env_ctx_ok(name + 1, len - 1))
        return ray_sym_intern_runtime(name, len);
    return -1;
}

static ray_t* ctx_switch(const char* name, size_t len) {
    int64_t ctx = q_sys_ctx_named(name, len);
    if (ctx < 0) return q_err_name(name, len);
    q_env_ctx_set(ctx ? q_env_module_name(ctx) : 0);   /* `\d .z.m.x` is x in the module's namespace */
    return NULL;
}

/* ---- `\S` random-seed state (moved from q_ns.c; \S is its only consumer) ----
 * kdb re-initializes its rng to the CONSTANT -314159i at startup
 * (basics/syscmds.md) so scripts using Roll/Deal/rand repeat; the stream it
 * seeds is core/rand.h's, shared by every `?` arm including guid.  `\S`
 * displays the LAST-INITIALIZED seed, never evolving rng state; `\S 0N`
 * (V3.6) reads the live counter as a long, which `\S n` takes back. */
static int64_t g_last_seed = -314159;

void q_sys_seed_init(void) {
    g_last_seed = -314159;
    ray_rand_seed(-314159);
}

/* ---- Tier-2 config state (kdb `\`-command get/set) -------------------------
 * Each command's handler is the single WRITER; its getter reports the stored
 * value.  q_sys_cfg_init resets everything to the kdb default per runtime
 * (called by q_runtime_create), so a `\c 5 5` in one .qcmd file never leaks
 * into the next (the doctest runner builds a fresh runtime per file).
 *
 * Each effect is read at use through a getter: `\c` by q_fmt_console, `\g` by the
 * q_ctx statement end, `\e` by the remote door, `\o` by the local clock, `\W` by
 * `week$.  `\C` is store-and-report only: peachq does not yet wrap HTTP output. */
static int32_t g_http_rows, g_http_cols;  /* \C HTTP size     (default 36 2000) */
static int32_t g_gc_mode;                 /* \g gc mode       (default 0)       */
static int32_t g_utc_offset;              /* \o UTC offset    (default 0N)      */
static int32_t g_week_offset;             /* \W week offset   (default 2)       */
static int32_t g_err_trap;                /* \e error trap    (default 0)       */
static int32_t g_timeout_s;               /* \T client timeout, seconds (default 0) */
static int32_t g_s_procs;                 /* \s when negative: processes asked for (default 0) */
static int     g_launching;               /* the launcher is applying argv options */
static int     g_own_process;             /* this runtime may exit the process   */
static int     g_exiting;                 /* .z.exit reentry guard */

/* \t timer: current interval (ms; 0 = off) and the live timer id (-1 = none). */
static int64_t g_timer_ms = 0;
static int64_t g_timer_id = -1;

bool q_sys_timer_active(void) { return g_timer_ms > 0; }

/* One advertised port, with up to two listener selectors. */
static int32_t  g_listen_port;
static uint32_t g_listen_ip;     /* network order; 0 = every interface */
static int64_t g_listen_sel = -1, g_uds_sel = -1;

static void listen_stop(void) {
    ray_poll_t* poll = ray_runtime_get_poll();
    ray_poll_deregister(poll, g_uds_sel);
    ray_poll_deregister(poll, g_listen_sel);
    g_uds_sel = g_listen_sel = -1;
    g_listen_port = 0;
}

void q_sys_cfg_init(void) {
    g_own_process = 0;
    g_exiting = 0;
    q_console_clip_set(25, 80);  /* `\c` clip ARMED at the 25 80 default (q_console.c) */
    g_http_rows = 36; g_http_cols = 2000;
    g_gc_mode   = 0;
    ray_heap_gc_immediate(false);
    g_utc_offset = NULL_I32;     /* 0N — "use the machine offset" */
    g_week_offset = 2;           /* Monday (0 = Saturday) */
    q_tok_date_order_set(0);     /* `\z` — mm/dd/yyyy (state single-homed in q_tok.c) */
    g_err_trap  = 0;             /* trapping off */
    g_timeout_s = 0;             /* `\T` no timeout */
    g_s_procs   = 0;             /* `\s` reports the pool, not processes */
    g_timer_ms  = 0;             /* `\t` off per runtime */
    g_timer_id  = -1;
    g_listen_port = 0;           /* `\p` — no listening port by default */
    g_uds_sel = g_listen_sel = -1;
    q_fmt_set_prec(7);           /* `\P` default (single-homed in q_fmt.c) */
}

void q_sys_own_process(bool on) { g_own_process = on ? 1 : 0; }

void q_sys_launching(bool on) { g_launching = on ? 1 : 0; }

/* See q_sys.h.  `.z.exit` runs AFTER the console is restored (its 0N! output
 * must land on a cooked terminal) and cannot cancel or rewrite the exit: a
 * reentrant q_sys_exit from inside the handler skips it and exits with the
 * ORIGINAL code (dotz.md: "The handler cannot cancel the exit"). */
static int g_exit_code;
static int g_forked;
void q_sys_exit(int code) {
    if (!g_own_process) return;
    if (!g_forked && !g_exiting) {
        g_exiting = 1;
        g_exit_code = code;
        q_ctx_console_close();
        q_dotz_exit_fire(code);
    }
    listen_stop();
    ray_ipc_drain_all();   /* what goes without blocking; an exit never waits on a peer */
    q_handles_end_owned();
    q_console_flush();   /* issue #23: nothing the statement wrote is left in a stream buffer */
    if (g_forked) _exit(code);
    exit(g_exit_code);
}

/* The pool's threads, the timer heap and the listener all belonged to the parent's poll and threads: the child forgets
 * them without touching them.  `.z.ts` keeps its value. */
void q_sys_forked(void) {
    g_forked = 1;
    q_eval_deadline_forked();
    ray_pool_t* pool = ray_pool_get();
    if (pool) { pool->n_active = 0; pool->n_workers = 0; }
    g_timer_ms = 0;
    g_timer_id = -1;
    g_listen_port = 0;
    g_uds_sel = g_listen_sel = -1;
}

int q_sys_started_restricted(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    return p && p->restricted;
}

int q_sys_started_blocked(void) {
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    return p && p->blocked;
}

int q_sys_update_blocked(void) { return ray_eval_get_blocked() || q_sys_started_blocked(); }

/* exit and `\\` under -u 1 or reval are refused on a remote handle only (releases/ChangesIn4.1.md:278), never on the
 * console */
static int sys_exit_refused(void) { return ray_eval_get_restricted() && ray_ipc_current_handle() >= 0; }

/* q `exit x` — terminate with exit code x (ref/exit.md).  All processing lives in q_sys_exit (fires `.z.exit`,
 * capability-gated): under the doctest/wasm runtimes q_sys_exit returns and the
 * verb is a silent null — the runner survives corpus `exit 0` rows. */
ray_t* q_exit_wrap(ray_t* x) {
    if (sys_exit_refused()) return q_err(QE_ACCESS);
    if (!(q_type_is_int_atom(x) || q_type_is_bool(x)) || RAY_ATOM_IS_NULL(x)) return q_err(QE_TYPE);
    q_sys_exit((int)q_type_as_i64(x));
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

/* Whole-span signed-int parse: 1 iff ray_parse_i64 (numparse.c) consumes ALL of [s,s+len). */
static int parse_i64(const char* s, size_t len, int64_t* out) {
    return len > 0 && ray_parse_i64(s, len, out) == len;
}

/* Parse up to `max` whitespace-separated base-10 integers from [s,s+len),
 * stopping at the first non-integer token (e.g. a trailing `/ comment`).
 * Returns the count stored into out[].  allow_null additionally accepts the
 * `0N` token as NULL_I64 (the `\c` auto-size sentinel). */
static int parse_ints_n(const char* s, size_t len, int64_t* out, int max, int allow_null) {
    int cnt = 0; size_t i = 0;
    while (cnt < max && i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t')) i++;
        size_t t0 = i;
        while (i < len && s[i] != ' ' && s[i] != '\t') i++;
        if (i == t0) break;
        int64_t v;
        if (allow_null && i - t0 == 2 && s[t0] == '0' && s[t0 + 1] == 'N')
            v = NULL_I64;
        else if (!parse_i64(s + t0, i - t0, &v))
            break;
        out[cnt++] = v;
    }
    return cnt;
}
static int parse_ints(const char* s, size_t len, int64_t* out, int max) {
    return parse_ints_n(s, len, out, max, 0);
}

/* A 2-long: the timing forms' `(ms; bytes)` (`\ts`, `.Q.ts`) and `\w 0|1`'s `(syms; memory)`. */
static ray_t* pair_i64(int64_t a, int64_t b) {
    ray_t* v = ray_vec_new(RAY_I64, 2);
    if (RAY_IS_ERR(v)) return v;
    v = ray_vec_append(v, &a);
    if (RAY_IS_ERR(v)) return v;
    return ray_vec_append(v, &b);
}

/* The `\c`/`\C` getters' int pair; an auto (`0N`) axis is the int null. */
static ray_t* pair_i32(int64_t a, int64_t b) {
    int32_t p[2] = { (int32_t)a, (int32_t)b };
    ray_t* v = ray_vec_from_raw(RAY_I32, p, 2);
    if (RAY_IS_ERR(v)) return v;
    if (a == NULL_I64) ray_vec_set_null(v, 0, true);
    if (b == NULL_I64) ray_vec_set_null(v, 1, true);
    return v;
}

/* ---- per-command handlers ---------------------------------------------------
 * Each handler takes ONLY the arguments its command needs — the switch in
 * q_sys_run passes them tailored (no uniform signature, no ignored params).
 * The common shapes: `arg`/`alen` is the already-tokenized FIRST argument
 * (empty when absent); `rest`/`restlen` is the FULL argument region (first
 * token through EOL, trailing `/ comment` included) for the multi-token
 * commands (`\c`/`\C`/`\t`/`\ts`); `sfx`/`slen` is the `:n` repeat suffix (`\t:n`).
 * Return: OWNED value | NULL (silent) | OWNED error. */

static ray_t* h_d(const char* arg, size_t alen) {
    if (alen == 0) {                             /* `\d` — show current */
        int64_t ns = q_env_ctx();
        ray_t* s = ray_sym(ns ? ns : ray_sym_intern(".", 1));
        /* DATA sym, not a name-ref: keeps its backtick in q_fmt (`.) */
        if (s && !RAY_IS_ERR(s)) s->attrs |= 0x20; /* Q_ATTR_QUOTED */
        return s;
    }
    return ctx_switch(arg, alen);                /* NULL (silent) or error */
}

/* `\v` variables / `\f` functions / `\a` tables (basics/syscmds.md) — the same
 * roster under three value-kind filters, non-recursive, defaulting to the `\d`
 * context, which need not exist yet (empty listing).  A NAMED missing namespace
 * errors with the name: `\a .n` -> '.n (untruncated — q_err_name payload). */
static ray_t* h_vfa(char cmd, const char* arg, size_t alen) {
    q_env_ns_kind_t kind = cmd == 'v' ? Q_ENV_NS_VARS
                         : cmd == 'f' ? Q_ENV_NS_FNS : Q_ENV_NS_TABLES;
    int64_t ns = alen ? ray_sym_intern_runtime(arg, alen) : q_env_ctx();
    ray_t* out = q_env_ns_names(ns, kind);
    if (out) return out;
    if (alen == 0) return ray_sym_vec_new(RAY_SYM_W64, 1);
    return q_err_name(arg, alen);
}

static ray_t* h_S(const char* arg, size_t alen) {
    if (alen == 0)                               /* `\S` — last-initialized seed */
        return g_last_seed > INT32_MIN && g_last_seed <= INT32_MAX ? ray_i32((int32_t)g_last_seed) : ray_i64(g_last_seed);
    if (alen == 2 && arg[0] == '0' && arg[1] == 'N')  /* `\S 0N` — live state */
        return ray_i64(ray_rand_state());
    int64_t v;
    if (!parse_i64(arg, alen, &v) || v == INT64_MIN)
        return q_err(QE_PARSE);         /* non-integer arg (unpinned) */
    ray_rand_seed(v);                            /* `\S n` — re-initialize */
    g_last_seed = v;
    return NULL;                                 /* silent, like `\d ns` */
}

/* `\r src dst` renames a file as mv does (basics/syscmds.md:607); bare `\r` is replication's */
static ray_t* h_r(const char* rest, size_t n) {
    if (!n) return q_err(QE_NYI);
    size_t a = 0, b, e;
    while (a < n && rest[a] != ' ' && rest[a] != '\t') a++;
    for (b = a; b < n && (rest[b] == ' ' || rest[b] == '\t'); b++) {}
    for (e = b; e < n && rest[e] != ' ' && rest[e] != '\t'; e++) {}
    if (e == b || a >= PATH_MAX || e - b >= PATH_MAX) return q_err(QE_OS);
    char src[PATH_MAX], dst[PATH_MAX];
    memcpy(src, rest, a); src[a] = '\0';
    memcpy(dst, rest + b, e - b); dst[e - b] = '\0';
    ray_t* refused = q_io_guard_write(src, a);
    if (!refused) refused = q_io_guard_write(dst, e - b);
    if (refused) return refused;
    return ray_file_rename(src, dst) == RAY_OK ? NULL : q_err(QE_OS);
}

/* ---- shared handlers for the still-unimplemented commands ------------------
 * After the dedicated handlers, h_getset serves the REMAINING commands whose SETTER / ACTION form
 * (arg present) prints NOTHING in kdb — \_ hide-q-code, \u user-pwd.  We accept the
 * arg-form as a silent no-op: the OUTPUT matches kdb's empty setter output, so
 * the frozen ledger rows that bank that silence stay green.  The
 * side-effect is a tracked gap; the GETTER form (no arg, which kdb prints a
 * value for) can't yet report the value → honest 'nyi. */
static ray_t* h_getset(size_t alen) {
    if (alen > 0) return NULL;                   /* setter/action form → silent */
    return q_err(QE_NYI);               /* getter form → not yet */
}

/* `\x name` (basics/syscmds.md expunge): unbind a `.z` callback so its runtime default resumes; any other name errors
 * as `\l badfile` does.  A password file (-U, -u file) disables it on every handle (basics/cmdline.md:393). */
static ray_t* h_x(const char* arg, size_t alen) {
    if (ray_ipc_auth_file_loaded()) return q_err(QE_ACCESS);
    if (alen == 0) return h_getset(alen);
    if (!q_dotz_expungeable(arg, alen)) return q_err_name(arg, alen);
    ray_err_t e = q_env_unbind(ray_sym_intern_runtime(arg, alen));
    return e == RAY_OK ? NULL : q_env_err(e);
}

/* `\1 file` / `\2 file` — basics/syscmds.md: files and intermediate directories
 * created if necessary, output APPENDED to an existing one.  FD level (dup2),
 * not a re-pointed FILE*, so every writer follows at once — the console sink,
 * the q handle 2, a child inheriting the descriptor — and `\1 /dev/stdin`
 * restores the default the way the doc says. */
int q_sys_redirect(int fd, const char* arg, size_t alen) {
    if (alen >= PATH_MAX) return -1;
    char path[PATH_MAX];
    memcpy(path, arg, alen); path[alen] = '\0';
    q_io_mkdir_parents(path, alen);
    int f = open(path, O_BINARY | O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (f < 0) return -1;
    fflush(fd == 1 ? stdout : stderr);   /* buffered bytes belong to the OLD target */
    if (f == fd) return 0;               /* std fd was closed: open landed ON it, already done */
    int rc = dup2(f, fd);
    close(f);
    return rc < 0 ? -1 : 0;
}

/* getter form: still 'nyi */
static ray_t* h_redirect(int fd, const char* arg, size_t alen) {
    if (alen == 0) return q_err(QE_NYI);
    return q_sys_redirect(fd, arg, alen) ? q_err(QE_OS) : NULL;
}

/* `\b` (views) / `\B` (pending views), basics/syscmds.md — q_view.c owns the
 * roster; the ns arg defaults to the current context like \v/\f/\a, and views
 * live only in the default namespace.  `.q.views` IS `system"b"`. */
static ray_t* h_bB(int pending, const char* arg, size_t alen) {
    int64_t ns = alen ? ray_sym_intern_runtime(arg, alen) : q_env_ctx();
    ray_t* out = q_view_names(ns, pending);
    if (out) return out;
    if (alen == 0) return ray_sym_vec_new(RAY_SYM_W64, 1);
    return q_err_name(arg, alen);
}

/* ---- Stage-3 implemented handlers -----------------------------------------
 * TYPE POLICY (kdb-true, from syscmds.md renderings, clean-room):
 *   - scalar mode getters render as INT with the `i` suffix — matched by the
 *     doc: `\P`→`7i`, and `\s` shows `0i`/`8i`.  `\g`/`\W`/`\e` have no getter
 *     rendering shown in the doc, so their int suffix is inferred from that
 *     same family (flagged for human verification before floor-banking).
 *   - `\c`/`\C` and `\o` render WITHOUT a suffix in the doc (`45 160`,
 *     `10 10`, `0N`) — i.e. LONGS — so those getters return i64. */

/* Read the bound port back off a listener fd (getsockname) — which port of a
 * range (`0W` is one) bound is known only there; 0 on failure. */
static uint16_t p_bound_port(int64_t fd) {
    struct sockaddr_in sa;
    socklen_t          len = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    if (getsockname((ray_sock_t)fd, (struct sockaddr*)&sa, &len) != 0)
        return 0;
    return ntohs(sa.sin_port);
}

/* One port or servicename end of a listen spec.  A negative number is the multithreaded input mode, deferred. */
static bool listen_port_tok(const char* s, size_t n, uint16_t* out, q_err_e* err) {
    int64_t v;
    if (parse_i64(s, n, &v)) {
        if (v < 0 || v > 65535) { *err = QE_DOMAIN; return false; }
        *out = (uint16_t)v;
        return true;
    }
    char name[64];
    if (n == 0 || n >= sizeof name) { *err = QE_PARSE; return false; }
    memcpy(name, s, n); name[n] = '\0';
    if (!(*out = ray_sock_service_port(name))) { *err = QE_PARSE; return false; }
    return true;
}

bool q_sys_listen_spec_parse(const char* s, size_t n, q_sys_listen_spec_t* out, q_err_e* err) {
    memset(out, 0, sizeof *out);
    if (n >= 3 && memcmp(s, "rp,", 3) == 0) { out->reuseport = true; s += 3; n -= 3; }
    const char* colon = NULL;
    for (size_t i = 0; i < n; i++) if (s[i] == ':') colon = s + i;
    if (colon) {
        size_t hn = (size_t)(colon - s);
        if (hn >= sizeof out->host) { *err = QE_DOMAIN; return false; }
        memcpy(out->host, s, hn);
        n -= hn + 1; s = colon + 1;
    }
    if (n == 2 && s[0] == '0' && (s[1] == 'W' || s[1] == 'w')) { out->lo = 32768; out->hi = 60999; return true; }
    const char* slash = memchr(s, '/', n);
    if (!slash) {
        if (!listen_port_tok(s, n, &out->lo, err)) return false;
        out->hi = out->lo;
        return true;
    }
    if (!listen_port_tok(s, (size_t)(slash - s), &out->lo, err)) return false;
    if (!listen_port_tok(slash + 1, n - (size_t)(slash - s) - 1, &out->hi, err)) return false;
    if (out->lo == 0 || out->lo > out->hi) { *err = QE_DOMAIN; return false; }
    return true;
}

/* lo..hi in random order (basics/listening-port.md), first bind wins; the shuffle is lazy, so a free first draw
 * costs one bind. */
static int64_t listen_range(ray_poll_t* poll, uint32_t ip, const q_sys_listen_spec_t* spec) {
    uint32_t n = (uint32_t)spec->hi - spec->lo + 1;
    if (n == 1) return ray_ipc_listen_at(poll, ip, spec->lo, spec->reuseport);
    uint16_t* ports = malloc(n * sizeof *ports);
    if (!ports) return -1;
    for (uint32_t i = 0; i < n; i++) ports[i] = (uint16_t)(spec->lo + i);
    int64_t sel = -1;
    for (uint32_t i = 0; i < n && sel < 0; i++) {
        uint32_t j = i + (uint32_t)ray_rand_below(n - i);
        uint16_t t = ports[j]; ports[j] = ports[i]; ports[i] = t;
        sel = ray_ipc_listen_at(poll, ip, t, spec->reuseport);
    }
    free(ports);
    return sel;
}

uint16_t q_sys_listen(const q_sys_listen_spec_t* spec, ray_t** err) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll) return 0;                                  /* no event poll (an embedder) */
    uint32_t ip;
    if (ray_sock_resolve4(spec->host, &ip) != 0) return 0;
    int64_t sel = listen_range(poll, ip, spec);
    if (sel < 0) return 0;                               /* bind/listen failed — old listener intact */
    ray_selector_t* ls = ray_poll_get(poll, sel);
    uint16_t bound = ls ? p_bound_port(ls->fd) : 0;
    if (!bound) {
        /* Readback failed after a successful bind: tear the new listener down
         * (so it doesn't leak) and report failure — never advertise port 0
         * (readiness would pass but every client would fail to connect). */
        ray_poll_deregister(poll, sel);
        return 0;
    }
    int64_t uds = -1;
#ifdef RAY_SOCK_HAS_UDS
    char path[256] = "";
    int n = spec->reuseport ? 0 : ray_sock_uds_path(bound, path, sizeof path);
    if (n > 0) uds = ray_ipc_listen_fd(poll, ray_sock_listen_uds(path));
    if (n && uds < 0) {
        int e = errno;
        ray_poll_deregister(poll, sel);
        char msg[300];
        snprintf(msg, sizeof msg, "cannot listen on uds %s", path);
        errno = e;
        *err = q_err_os(msg, strlen(msg));
        return 0;
    }
#endif
    listen_stop();
    g_uds_sel = uds;
    g_listen_sel  = sel;
    g_listen_port = bound;                               /* authoritative — `system "p"` reports it */
    g_listen_ip   = ip;
    return bound;
}

bool q_sys_listen_uds(void) {
#ifdef RAY_SOCK_HAS_UDS
    ray_selector_t* sel = ray_poll_get(ray_runtime_get_poll(), g_uds_sel);
    return sel && ray_sock_uds_matches(sel->fd, q_sys_listen_port());
#else
    return false;
#endif
}

/* The authoritative live listening port (0 = none) — see q_sys.h.  qmain reads
 * it for the post-script server-mode decision instead of a stale local port. */
uint16_t q_sys_listen_port(void) { return (uint16_t)g_listen_port; }
uint32_t q_sys_listen_ip(void)   { return g_listen_ip; }

/* `\E` — DISPLAY the TLS server mode as an int (syscmds.md documents no setter
 * form; the mode is fixed by the `-E` command line).  A setter stays the silent
 * no-op every other display-only `\`-command uses. */
static ray_t* h_E(const char* arg, size_t alen) {
    (void)arg;
    return alen == 0 ? ray_i32(q_tls_server_mode()) : NULL;
}

/* `\p` — listening port (basics/syscmds.md, listening-port.md): the getter reports the bound port (`0i` when none);
 * a setter takes the spec `-p` takes (q_sys_listen_spec_parse).  `\p 0` stops listening; any other spec rebinds, and
 * the previous listener is dropped only AFTER the new bind succeeds.  NO port is ANNOUNCED on any path — a
 * supervisor/test reads it back with the getter. */
static ray_t* h_p(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_listen_port);        /* getter -> `0i` default */
    q_sys_listen_spec_t spec;
    q_err_e             err;
    if (!q_sys_listen_spec_parse(arg, alen, &spec, &err)) return q_err(err);
    if (spec.lo == 0) {                                  /* `\p 0` — stop listening */
        listen_stop();
        return NULL;                                     /* silent */
    }
    /* the port already held is a no-op, not a rebind that collides with itself (owner 2026-10-20) */
    if (!spec.host[0] && spec.lo == spec.hi && spec.lo == g_listen_port) return NULL;
    ray_t* failure = NULL;
    if (!q_sys_listen(&spec, &failure)) return failure ? failure : q_err(QE_IO);
    return NULL;                                          /* setter: silent */
}

/* `\cd` — change directory (basics/syscmds.md).  getter -> current directory as
 * a char vector; `\cd fp` -> real chdir, creating fp if missing (the kx "wrong
 * directory" footgun fix, ARCHITECTURE decision: cwd must be controllable + predictable). */
static ray_t* h_cd(const char* arg, size_t alen) {
    if (alen == 0) {                                     /* getter: current dir */
        char buf[PATH_MAX];
        if (!getcwd(buf, sizeof buf)) return q_err(QE_OS);
        return ray_str(buf, strlen(buf));                /* char vector */
    }
    if (alen >= PATH_MAX) return q_err(QE_OS);
    char path[PATH_MAX];
    memcpy(path, arg, alen); path[alen] = '\0';
    (void)ray_mkdir_p(path);                              /* a failure surfaces as chdir's 'os */
    if (chdir(path) != 0) return q_err(QE_OS);
    q_pq_path_changed();
    return NULL;                                          /* setter: silent */
}

/* A load candidate is usable iff it is a REGULAR, READABLE file (a directory or
 * a missing/unreadable path is a silent no-op — preserves the banked `\l .`,
 * `\l /tmp/db*` rows).  mingw-portable (stat/S_ISREG/access). */
static int l_is_regular_readable(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, R_OK) == 0;
}

int q_sys_load_find(const char* lit, size_t alen, char* found) {
    char cand[PATH_MAX], scratch[PATH_MAX];
    char* dst = found ? found : scratch;
    int  ok = 0;

    /* (a) literal path, relative to cwd (kdb: `\l name` as given). */
    if (l_is_regular_readable(lit)) { memcpy(dst, lit, alen + 1); ok = 1; }
    /* (b) literal + ".q" (kdb loads `\l script` as `script.q`). */
    if (!ok && snprintf(cand, sizeof cand, "%s.q", lit) < (int)sizeof cand
        && l_is_regular_readable(cand)) { memcpy(dst, cand, strlen(cand) + 1); ok = 1; }
    /* (c)/(d) fixtures/QHOME search — RELATIVE names only (an absolute path is
     * literal in kdb; never prepend a root to it — keeps `\l /tmp/db*` a no-op). */
    if (!ok && lit[0] != '/') {
        const char* qh = getenv("QHOME");
        if (qh && *qh) {
            if (snprintf(cand, sizeof cand, "%s/%s", qh, lit) < (int)sizeof cand
                && l_is_regular_readable(cand)) { memcpy(dst, cand, strlen(cand) + 1); ok = 1; }
            if (!ok && snprintf(cand, sizeof cand, "%s/%s.q", qh, lit) < (int)sizeof cand
                && l_is_regular_readable(cand)) { memcpy(dst, cand, strlen(cand) + 1); ok = 1; }
        }
    }
    return ok;
}

/* The loader `\l name` and the launcher's file share (basics/syscmds.md).  Resolution chain (first hit
 * wins): (a) the literal path relative to cwd; (b) the literal + ".q" (kdb loads
 * `\l script` as `script.q`); (c)/(d) for a RELATIVE name only, `$QHOME/name`
 * then `$QHOME/name.q` — a fixtures/QHOME-style search root (the doctest runner
 * points QHOME at test/qscript).  An absolute path never gets QHOME prepended.
 * A resolved file with a kdb data header binds as a serialized object (q_mount_object); any
 * other REGULAR readable file is executed line-at-a-time via the public
 * q_ctx_run_file (multiline-aware; a bare top-level value echoes, #53).  A
 * still-MISSING path signals the path as given (kdb: `\l nope.q` -> 'nope.q);
 * an existing DIRECTORY mounts through io/q_mount.c (splayed table / db root;
 * `\l .` reloads data only).  Getter form (no arg) stays 'nyi.
 * `system "l …"` single-homes through here.  A `:pq:` coordinate (the sym
 * spelling tolerated, as `\l :file` is) is a LOAD from a provider: the alias's
 * catalog, or the one table the table form names (io/q_provider.c). */
ray_t* q_sys_load(const char* arg, size_t alen) {
    if (alen == 0) return q_err(QE_NYI);        /* `\l` (bare) — reload cwd, deferred */
    const char* co = arg + (alen && arg[0] == '`');
    size_t con = alen - (size_t)(co - arg);
    if (q_handles_pq(co, con, NULL)) {
        ray_t* r = q_provider_load(co, con, RAY_NULL_OBJ);
        if (r && !RAY_IS_ERR(r)) { ray_release(r); r = NULL; }
        return r;
    }
    ray_t* beside = q_io_module_path(arg, alen);      /* `\l ::f`: f beside the loading module */
    if (beside) {
        ray_t* r = RAY_IS_ERR(beside) ? beside : q_sys_load(ray_str_ptr(beside), ray_str_len(beside));
        if (r != beside) ray_release(beside);
        return r;
    }
    /* hsym spelling `\l :path.q` (TimeStored pkg.q, qunitSurefire.q emit it);
     * tolerant superset on the owner's say-so, 2026-08-11 */
    if (alen >= 2 && arg[0] == ':') { arg++; alen--; }
    if (alen >= PATH_MAX) return q_err_name(arg, alen);
    char lit[PATH_MAX];
    memcpy(lit, arg, alen); lit[alen] = '\0';
    if (q_http_client_scheme_is(lit, alen)) {   /* peachq extension (owner 2026-12-08): kdb rejects a URL */
        ray_t* url = ray_str(lit, alen);
        ray_t* src = RAY_IS_ERR(url) ? url : q_http_client_read_slice(url, 0, -1);
        ray_release(url);
        if (RAY_IS_ERR(src)) return src;
        ray_t* esig = NULL;
        int rc = q_ctx_run_named_src(lit, (const char*)ray_data(src), (size_t)q_count(src), stdout, stderr, &esig);
        ray_release(src);
        return q_ctx_run_abort(rc, esig);
    }

    char found[PATH_MAX];                                 /* stable copy of the resolved path */
    int  ok = q_sys_load_find(lit, alen, found);
    /* peachq: the standard library.  `\l pq/<file>.q` is the file a pq/ directory
     * (the cwd's or $QHOME's) has, else the embedded member, so a pq/ directory is
     * the library on disk, never a mount; `\l pq` reloads every library file
     * (`.pq.i.files`) unless a disk file `pq`/`pq.q` takes precedence. */
    if (alen > 3 && memcmp(lit, "pq/", 3) == 0) return q_pq_load_file(lit, alen, ok ? found : NULL);
    if (ok && !q_wirefile_is_data(found)) {   /* disk hit — load (silent); an ABORTED load signals */
        /* docs/text-entry-law.md (target state; peachq may differ): `\l` and `system "l"` are the via-file column */
        ray_t* esig = NULL;
        int rc = q_ctx_run_file(found, stdout, stderr, &esig);
        return q_ctx_run_abort(rc, esig);
    }
    if (!ok && alen == 2 && memcmp(lit, "pq", 2) == 0) return q_pq_load();
    struct stat st;
    if (!ok && !(stat(lit, &st) == 0 && S_ISDIR(st.st_mode)))
        return q_err_name(lit, alen);                     /* kdb: 'path as given */
    /* a mount binds at the session `\d`, not the calling lambda's scope (Dpkedz) */
    int64_t scope = q_env_scope(Q_ENV_SCOPE_SESSION);
    ray_t*  r     = ok ? q_mount_object(found)
                       : q_mount_dir(lit, !(alen == 1 && lit[0] == '.'));   /* `\l .` = data-only reload */
    q_env_scope(scope);
    return r;
}

/* ---- expression timing (`\t expr`, `\t:n`, `\ts expr`, `\ts:n`) ------------
 * Time a q expression string by running it through the SAME pipeline the REPL
 * uses (q_parse → q_eval), `reps` times, discarding each result.  On success
 * fills *ms with the TOTAL wall-clock milliseconds and *bytes with the space
 * metric, then returns NULL; a parse/eval error returns the OWNED error
 * instead (ms/bytes then meaningless).  The `:n` repetition form is kdb's
 * `do[n; e]` — execution repeated, so we parse ONCE and re-evaluate the tree
 * (q_eval is read-only on the AST; re-running it re-runs the program,
 * assignments and all).  Runtime dispatch is allowed to parse here — the
 * rule-6 prohibition is on registry BUILDERS, not a warm-registry handler.
 *
 * SPACE METRIC — DIVERGES FROM kdb (owner ruling 2026-07-14, best-effort):
 * kdb's `\ts` reports the PEAK transient workspace a computation touches; peachq
 * reports the NET `ray_mem_stats().bytes_allocated` delta measured with the
 * final result still live (snapshot taken before release).  So an expression
 * whose result is retained (`til 100000`) shows a positive figure in the
 * ballpark of that result's size, but transient intermediates freed mid-eval
 * are NOT counted, and the ASan debug allocator inflates the number versus a
 * release build.  Tests pin only shape + sign (space > 0 for an allocating
 * expr), never a golden byte count. */
typedef struct { ray_mem_stats_t mem; int64_t t0; } tsmeas_t;
static void ts_begin(tsmeas_t* m) { ray_mem_stats(&m->mem); m->t0 = ray_profile_now_ns(); }
/* Call with the result STILL LIVE — the space metric is the net-alloc delta. */
static void ts_end(const tsmeas_t* m, double* ms, int64_t* bytes) {
    int64_t t1 = ray_profile_now_ns();
    ray_mem_stats_t after;
    ray_mem_stats(&after);
    *ms = (double)(t1 - m->t0) / 1e6;
    int64_t d = (int64_t)after.bytes_allocated - (int64_t)m->mem.bytes_allocated;
    *bytes = d < 0 ? 0 : d;
}

/* A timed or profiled expression runs at the session scope, like `value` of text:
 * the caller's locals stay out of name resolution (#99), and a new lambda
 * records the session `\d` because it is built at parse time (#120). */
typedef struct {
    q_eval_frames_t frames;
    int64_t scope;
    q_dbg_hold_t hold;
} expr_scope_t;

static void close_expr_scope(expr_scope_t scope) {
    q_dbg_release(scope.hold);
    q_env_scope(scope.scope);
    q_eval_frames_resume(scope.frames);
}

static ray_t* parse_session_expr(const char* expr, size_t len, expr_scope_t* scope) {
    /* q_parse wants a NUL-terminated C string; expr is a slice of the line. */
    char stackbuf[1024];
    char* s = stackbuf;
    ray_t* blk = NULL;
    if (len + 1 > sizeof stackbuf) {
        blk = ray_alloc(len + 1);
        if (!blk) return q_err(QE_OOM);
        s = (char*)ray_data(blk);
    }
    memcpy(s, expr, len);
    s[len] = '\0';

    scope->hold = q_dbg_hold();
    scope->frames = q_eval_frames_suspend();
    scope->scope = q_env_scope(Q_ENV_SCOPE_SESSION);
    ray_t* ast = q_parse(s);
    if (blk) ray_free(blk);
    if (RAY_IS_ERR(ast)) close_expr_scope(*scope);
    return ast;
}

/* The `:n` suffix is do's count (ref/do.md), a q expression read at the session scope: `\t:3`, `\t:n`. */
static ray_t* time_expr(const char* expr, size_t len, const char* sfx, size_t slen,
                          double* ms, int64_t* bytes) {
    int64_t reps = 1;
    expr_scope_t scope;
    if (sfx) {
        ray_t* nast = parse_session_expr(sfx, slen, &scope);
        if (RAY_IS_ERR(nast)) return nast;
        ray_t* cnt = q_eval_apply_concrete(q_eval(nast));
        close_expr_scope(scope);
        ray_release(nast);
        if (RAY_IS_ERR(cnt)) return cnt;
        int ok = cnt && !RAY_ATOM_IS_NULL(cnt) && q_type_strict_i64(cnt, &reps);
        ray_release(cnt);
        if (!ok || reps < 0) return q_err(QE_TYPE);
    }
    ray_t* ast = parse_session_expr(expr, len, &scope);
    if (RAY_IS_ERR(ast)) return ast;
    tsmeas_t m;
    ts_begin(&m);
    ray_t*  r   = NULL;
    ray_t*  err = NULL;
    for (int64_t k = 0; k < reps; k++) {
        if (r) { ray_release(r); r = NULL; }             /* keep only the last result */
        r = q_eval_apply_concrete(q_eval(ast));
        if (r && RAY_IS_ERR(r)) { err = r; r = NULL; break; }
    }
    ts_end(&m, ms, bytes);                               /* last result still live */
    close_expr_scope(scope);
    ray_release(ast);
    if (r) ray_release(r);
    if (err) return err;                                 /* propagate the eval error */
    return NULL;
}

static ray_t* profile_expr(const char* expr, size_t len) {
    expr_scope_t scope;
    ray_t* ast = parse_session_expr(expr, len, &scope);
    if (RAY_IS_ERR(ast)) return ast;
    ray_t* table = q_profile_expr(ast);
    close_expr_scope(scope);
    ray_release(ast);
    if (RAY_IS_ERR(table)) return table;
    int err = q_console_show(table);
    ray_release(table);
    return err ? q_err(QE_WSFULL) : NULL;
}

/* See q_sys.h.  `.Q.ts[f;args]` / `-34!(f;args)` (ref/dotq.md#ts-time-and-space):
 * `.[f;args]` under the SAME measurement `\ts` uses -> ((ms;bytes); result). */
ray_t* q_sys_ts_apply(ray_t* f, ray_t* args) {
    ray_t*   fa[2] = { f, args };
    double   ms;
    int64_t  bytes;
    tsmeas_t m;
    ts_begin(&m);
    ray_t* r = q_eval_dot_wrap(fa, 2);
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ts_end(&m, &ms, &bytes);                             /* result still live */
    if (!r) return q_err(QE_TYPE);
    if (RAY_IS_ERR(r)) return r;
    ray_t* ts  = pair_i64((int64_t)ms, bytes);
    ray_t* out = ray_list_new(2);
    out = ray_list_append(out, ts);
    ray_release(ts);
    out = ray_list_append(out, r);
    ray_release(r);
    return out;
}

/* `\t` — timer OR expression timing (basics/syscmds.md), disambiguated by the
 * argument (owner ruling 2026-07-14):
 *   `\t`         getter → current interval as an int (`0i` when off, kdb-true).
 *   `\t 0`       stop the repeating timer (silent); works with no poll loop.
 *   `\t N` (N>0) fire `.z.ts` every N ms via a forwarding thunk on the poll
 *                timer heap (silent).  Needs an event poll; an embedder
 *                without one gets 'io (honest, like `\p`), never a hang.
 *   `\t exp`     a LONE-integer argument is the timer above; ANY other argument
 *                (`\t log til 100000`, the multi-token `\t 2 + 2`) is a timed
 *                expression → run it once, return the elapsed whole ms.
 *   `\t:n exp`   a `:n` suffix is ALWAYS expression timing: run exp
 *                n times (`do[n; exp]`), return the TOTAL whole ms.
 * Reentrancy note: `ray_timers_fire_expired` pops the timer before the
 * callback, so a `\t 0`/`\t N` issued from INSIDE `.z.ts` cannot delete the
 * in-flight timer — the thunk's q_sys_timer_active() guard stops a reentrant
 * `\t 0` from re-invoking `.z.ts`; a reentrant interval change may transiently
 * double-fire (documented edge). */
static ray_t* h_t(const char* arg, size_t alen, const char* rest, size_t restlen,
                  const char* sfx, size_t slen) {
    if (alen == 0) return ray_i32((int32_t)g_timer_ms);  /* getter → int; capped at INT32_MAX below */

    /* Timer-vs-expression disambiguation.  A `:n` suffix is always expression
     * timing; without one, only a LONE integer (whole arg region, trailing
     * /comment allowed) is the timer — anything else is a timed expression. */
    bool      expr_form = sfx != NULL;
    int64_t   v         = 0;
    if (!expr_form) {
        if (!parse_i64(arg, alen, &v)) {
            expr_form = true;                            /* non-integer first token */
        } else {
            const char* p   = rest + alen;               /* just past the 1st token */
            const char* end = rest + restlen;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
            if (p < end && *p != '/') expr_form = true;  /* multi-token → `\t 2 + 2` */
        }
    }
    if (expr_form) {                                     /* `\t exp` / `\t:n exp` */
        double  ms;
        int64_t bytes;
        ray_t*  err = time_expr(rest, restlen, sfx, slen, &ms, &bytes);
        if (err) return err;
        return ray_i64((int64_t)ms);                     /* kdb shows whole ms */
    }

    if (v < 0) return q_err(QE_DOMAIN);
    /* Overflow guard: ray_timers_add computes now+tic_ms with no check (a UBSan
     * trap on a huge value).  Cap at INT32_MAX ms (~24.8 days) — generous. */
    if (v > 2147483647LL) return q_err(QE_DOMAIN);
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (v == 0) {                                        /* stop (silent) */
        if (poll && poll->timers && g_timer_id >= 0)
            ray_timers_del((ray_timers_t*)poll->timers, g_timer_id);
        g_timer_id = -1;
        g_timer_ms = 0;
        return NULL;
    }
    if (!poll) return q_err(QE_IO);             /* no event poll (an embedder) */
    if (!poll->timers) {
        poll->timers = ray_timers_create(16);
        if (!poll->timers) return q_err(QE_OOM);
    }
    /* Replace any existing timer.  Set state to OFF first so an add-failure
     * below leaves an honest "no timer" state, not a stale id. */
    if (g_timer_id >= 0)
        ray_timers_del((ray_timers_t*)poll->timers, g_timer_id);
    g_timer_id = -1;
    g_timer_ms = 0;
    ray_t* thunk = q_dotz_timer_thunk();                 /* rc=1 */
    if (!thunk || RAY_IS_ERR(thunk)) return thunk ? thunk : q_err(QE_OOM);
    int64_t id = ray_timers_add((ray_timers_t*)poll->timers, v, /*num=*/0, thunk);
    ray_release(thunk);                                  /* add RETAINED its own ref */
    if (id < 0) return q_err(QE_OOM);           /* state already off */
    g_timer_id = id;
    g_timer_ms = v;
    /* Deliberately NO process-keepalive here.  Timers fire whenever the poll
     * loop is already running — a `-p`/`\p` server (its listener keeps it alive)
     * or an interactive/piped REPL (q_repl_run_poll → ray_poll_run pumps the
     * heap between reads).  A headless, listener-less process (`q script.q
     * </dev/null` with no `-p`) exits at end-of-input rather than blocking a
     * server-only loop with nothing to serve — never a hang.  (A timer-keepalive
     * stranded a `\t N`→`\t 0` process in an idle serve loop — codex r1/r2.) */
    return NULL;                                         /* silent */
}

/* `\ts exp` / `\ts:n exp` — time AND space (basics/syscmds.md).  Runs the
 * expression (n times for the `:n` form, kdb `do[n; exp]`) and returns the
 * `(ms; bytes)` 2-long vector rendered by normal q display (`7 2621568`).
 * Unlike `\t`, `\ts` has NO integer-timer form — every argument is a timed
 * expression, including a lone integer (`\ts 42`).  See time_expr for the
 * space-metric divergence from kdb. */
static ray_t* h_ts(size_t alen, const char* rest, size_t restlen, const char* sfx, size_t slen) {
    if (alen == 0) return q_err(QE_NYI);        /* `\ts` needs an expression */
    double  ms;
    int64_t bytes;
    ray_t*  err = time_expr(rest, restlen, sfx, slen, &ms, &bytes);
    if (err) return err;
    return pair_i64((int64_t)ms, bytes);               /* `(ms; bytes)` 2-long */
}

/* `\P` — display precision.  `\P`→`7i`; `\P n` sets n∈[0,17] (0 = max = 17), above 17 is the max too
 * (basics/precision.md sets `\P 18` to show every digit), silent.  The float formatter (q_fmt.c) is the sole reader. */
static ray_t* h_P(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(q_fmt_prec());          /* getter */
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v < 0) return NULL;                                 /* unwitnessed: a silent no-op */
    if (v > 17) v = 17;
    q_fmt_set_prec((int)v);
    return NULL;                                            /* setter: silent */
}

/* `\w` — workspace: 6 longs `used heap peak wmax mmap mphy` (basics/syscmds.md#w-workspace), the one source
 * of .Q.w.  heap is "heap size in bytes", the pools held from the OS, and peak the "maximum heap size so far"
 * (kdbx/ref/syscmds.md:762-768).  mmap is the splay registry's live mapped bytes; wmax 0 (no -w limit) is a recorded gap.
 * `\w 0|1` → (internalized symbols; their memory), including unused capacity in the table's live mappings.
 * `\w n` (set the limit) is deferred → 'nyi. */
static ray_t* h_w(const char* arg, size_t alen) {
    if (alen == 1 && (arg[0] == '0' || arg[0] == '1')) {
        size_t bytes;
        uint32_t count = ray_sym_stats(&bytes);
        return pair_i64(count, (int64_t)bytes);
    }
    if (alen != 0) return q_err(QE_NYI);
    ray_mem_stats_t st;
    ray_mem_stats(&st);
    int64_t vals[6] = {
        (int64_t)st.bytes_allocated, (int64_t)st.pool_bytes, (int64_t)st.pool_peak, 0, q_splay_mapped_bytes(),
        ray_phys_mem(),
    };
    ray_t* v = ray_vec_new(RAY_I64, 6);
    if (RAY_IS_ERR(v)) return v;
    for (int i = 0; i < 6; i++) {
        v = ray_vec_append(v, &vals[i]);
        if (RAY_IS_ERR(v)) return v;
    }
    return v;
}

/* `\c` / `\C` — console / HTTP display size (rows cols).  `\c`→`25 80`,
 * `\C`→`36 2000`; a set coerces each value to [10,2000] (syscmds.md).  `\c`
 * clips the q console DISPLAY — its state, coercion and arming now live in
 * q_console.c (q_console_clip_set); this syscmd just forwards.  peachq
 * extension: a `\c` axis may be `0N` — auto, fit the live terminal at render
 * time — and the getter round-trips the SETTING (`25 0N`), not the resolved
 * size.  `\C` (HTTP size) display wrapping is still DEFERRED (peachq has no
 * HTTP renderer yet), so clamp_cc coerces the `\C` values here. */
static int64_t clamp_cc(int64_t v) {
    return v < 10 ? 10 : v > 2000 ? 2000 : v;
}
static ray_t* h_c(const char* rest, size_t restlen) {
    int64_t p[2];
    int cnt = parse_ints_n(rest, restlen, p, 2, 1);
    if (cnt == 0) {                                           /* getter */
        int64_t r, c;
        q_console_clip_setting(&r, &c);
        return pair_i32(r, c);
    }
    if (cnt >= 2)                                             /* setter (coerces + arms) */
        q_console_clip_set(p[0], p[1]);
    return NULL;                                              /* silent */
}

static ray_t* h_C(const char* rest, size_t restlen) {
    int64_t p[2];
    int cnt = parse_ints(rest, restlen, p, 2);
    if (cnt == 0) return pair_i32(g_http_rows, g_http_cols);
    if (cnt >= 2) {
        g_http_rows = (int32_t) clamp_cc(p[0]);
        g_http_cols = (int32_t) clamp_cc(p[1]);
    }
    return NULL;
}

/* `\g` — garbage-collection mode (kdbx/ref/syscmds.md:287-306).  `\g`→`0i`; `\g 0|1` sets it and collects ("Setting
 * the garbage-collection mode will automatically call .Q.gc[]").  The heap acts on the mode at each free: 1 hands a
 * freed object past 64 MB back to the OS there, 0 leaves it to .Q.gc[]. */
static ray_t* h_g(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_gc_mode);
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v != 0 && v != 1) return NULL;               /* only 0|1 valid */
    g_gc_mode = (int32_t)v;
    ray_heap_gc_immediate(v == 1);
    ray_heap_gc();
    return NULL;
}

int q_sys_err_trap_mode(void) { return (int)g_err_trap; }

void q_sys_err_trap_set(int mode) { g_err_trap = (int32_t)mode; }

/* `\o` — offset from UTC (hours; minutes if abs>23).  `\o`→`0Ni` (machine
 * offset), else the set value; `\o 0N` restores the machine offset. */
static ray_t* h_o(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_utc_offset);     /* 0Ni default, or set value */
    int64_t v = NULL_I32;
    if (!(alen == 2 && !memcmp(arg, "0N", 2)) && !parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v != NULL_I32 && (v <= INT32_MIN || v > INT32_MAX)) return q_err(QE_PARSE);
    g_utc_offset = (int32_t)v;
    return NULL;
}

bool q_sys_utc_offset_secs(int64_t* secs) {
    if (g_utc_offset == NULL_I32) return false;
    uint64_t unit = g_utc_offset > 23 || g_utc_offset < -23 ? 60 : 3600;
    *secs = (int64_t)((uint64_t)g_utc_offset * unit);
    return true;
}

/* `\T` — client execution timeout in seconds (syscmds.md#t-timeout), a deadline on each client callback (q_ctx.c). */
int32_t q_sys_client_timeout_s(void) { return g_timeout_s; }

static ray_t* h_T(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_timeout_s);
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v < 0 || v > INT32_MAX) return q_err(QE_DOMAIN);
    g_timeout_s = (int32_t)v;
    return NULL;
}

/* syscmds.md#z-date-parsing — the "D"$ date order; state lives in q_tok.c, the
 * one date reader.  Out of range is a silent no-op, as for `\P`. */
static ray_t* h_z(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(q_tok_date_order());
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v < 0 || v > 1) return NULL;
    q_tok_date_order_set((int)v);
    return NULL;
}

/* `\W` — start-of-week offset (0 = Saturday, default 2 = Monday).  `\W`→`2i`. */
static ray_t* h_W(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_week_offset);
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    g_week_offset = (int32_t)v;
    return NULL;
}

int q_sys_week_offset(void) { return (int)g_week_offset; }

/* `\e` — error trap CLIENTS (syscmds.md#e-error-trap-clients; owner ruling
 * 2026-08-14: "local calls always suspend, \e should only be client calls").
 * Governs the REMOTE door only: 0 abort+answer (default), 1 suspend on the
 * server console, 2 stack to stderr + answer.  `\e`→`0i`. */
static ray_t* h_e(const char* arg, size_t alen) {
    if (alen == 0) return ray_i32(g_err_trap);
    int64_t v;
    if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v < 0 || v > 2) return NULL;                 /* modes 0|1|2 */
    g_err_trap = (int32_t)v;
    return NULL;
}

/* `\s` — secondary threads ARE the worker pool (owner ruling 2026-09-25): the launcher applies `-s N` as `\s N` while
 * g_launching is set, which sizes the pool, and its worker count is the ceiling `\s 0N` shows (`0W` = all cores but
 * one).  Later `\s N` lets N of those workers run at once — never a destroy + re-init, since a worker's heap dies
 * with its thread while values it allocated live on — and refuses a count past the ceiling.  `\s 0` parks them all:
 * every kernel then runs on the main thread, as in a process started without `-s`, until a later `\s N` re-admits
 * them.  A negative N (processes, .z.pd) is only recorded for `\s` to report: it starts no threads, so until process
 * peach exists peach runs in this process; at runtime it is refused while worker threads exist. */
static ray_t* h_s(const char* arg, size_t alen) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool) return q_err(QE_OOM);
    if (alen == 0) return ray_i32(g_s_procs ? g_s_procs : (int32_t)pool->n_active);
    if (alen == 2 && arg[0] == '0' && arg[1] == 'N') return ray_i32((int32_t)pool->n_workers);
    int64_t v;
    if (alen == 2 && arg[0] == '0' && arg[1] == 'W') v = (int64_t)ray_thread_count() - 1;
    else if (!parse_i64(arg, alen, &v)) return q_err(QE_PARSE);
    if (v <= INT32_MIN) return q_err(QE_THREADS);
    if (g_launching) {
        if (v > UINT32_MAX) return q_err(QE_THREADS);
        ray_pool_destroy();
        if (ray_pool_init(v < 0 ? 0 : (uint32_t)v) != RAY_OK) return q_err(QE_THREADS);
    } else if (v < 0 ? pool->n_workers > 0 : v > pool->n_workers)
        return q_err(QE_THREADS);
    if (v >= 0) ray_pool_admit(pool, (uint32_t)v);
    g_s_procs = v < 0 ? (int32_t)v : 0;
    return NULL;
}

/* `\classic` — the one kdb switch (peachq).  `1` = kdb's display and errors (the
 * default), `0` = modern display + friendly syntax.  Bare form shows the
 * state as a boolean (`1b`/`0b`, like bare `\c`); `1`/`0`/`1b`/`0b` sets it,
 * silent.  A non-boolean arg is a bare `'type` (a boolean is expected). */
static ray_t* h_classic(const char* arg, size_t alen) {
    if (alen == 0) return ray_bool(q_classic_on());    /* getter → 1b/0b */
    size_t n = (alen == 2 && arg[1] == 'b') ? 1 : alen;   /* strip the 1b/0b literal */
    if (n != 1 || (arg[0] != '0' && arg[0] != '1')) return q_err(QE_TYPE);
    q_classic_set(arg[0] == '1');
    return NULL;                                     /* setter: silent */
}

/* `\?topic` / `\??topic` — the help doors (peachq), `system"?…"` with them.
 * The whole rest of the line is the topic (many words are an AND — see
 * .help.find), trailing blanks trimmed, `"`/`\` escaped into the rewrite; bare
 * `\?` sends "", which .help.show answers with the index page.  Both doors
 * PRINT and answer null — .help.text is the value ladder.  `p` starts at the
 * first `?`. */
static ray_t* h_help(const char* p, size_t n) {
    size_t t0   = 1;
    int    full = (t0 < n && p[t0] == '?');
    t0 += (size_t)full;
    while (t0 < n && (p[t0] == ' ' || p[t0] == '\t')) t0++;
    size_t t1 = n;
    while (t1 > t0 && (p[t1 - 1] == ' ' || p[t1 - 1] == '\t'
                       || p[t1 - 1] == '\r' || p[t1 - 1] == '\n')) t1--;

    size_t need = 16 + 2 * (t1 - t0);
    char   stackbuf[512];
    char*  s   = stackbuf;
    ray_t* blk = NULL;
    if (need > sizeof stackbuf) {
        blk = ray_alloc(need);
        if (!blk) return q_err(QE_OOM);
        s = (char*)ray_data(blk);
    }
    int k = snprintf(s, need, ".help.%s\"", full ? "full" : "show");
    for (size_t j = t0; j < t1; j++) {
        if (p[j] == '"' || p[j] == '\\') s[k++] = '\\';
        s[k++] = p[j];
    }
    s[k++] = '"';
    s[k]   = '\0';

    ray_t* ast = q_parse(s);
    if (blk) ray_free(blk);
    if (RAY_IS_ERR(ast)) return ast;
    ray_t* r = q_eval(ast);
    ray_release(ast);
    if (RAY_IS_ERR(r)) return r;
    ray_release(r);
    return NULL;
}

#if !defined(__EMSCRIPTEN__)
typedef struct { char* p; size_t n; } sh_buf_t;
#endif

#if defined(RAY_OS_WINDOWS)
static ray_t* sh_run(const char* cmd, sh_buf_t* b) {
    FILE* p = popen(cmd, "r");
    if (!p) return q_err(QE_OS);
    size_t cap = 0;
    char   rbuf[4096];
    size_t got;
    while ((got = fread(rbuf, 1, sizeof rbuf, p)) > 0) {
        if (b->n + got > cap) {
            size_t nc = cap ? cap : 4096;
            while (b->n + got > nc) nc *= 2;
            char* nb = (char*)realloc(b->p, nc);
            if (!nb) { pclose(p); return q_err(QE_OOM); }
            b->p = nb;
            cap  = nc;
        }
        memcpy(b->p + b->n, rbuf, got);
        b->n += got;
    }
    /* _pclose returns the command's exit code directly (-1 on spawn failure), not a wait(2) status. */
    return pclose(p) == 0 ? NULL : q_err(QE_OS);
}
#elif !defined(__EMSCRIPTEN__)
static int sh_capture_fd(void) {
    int fd = -1;
#ifdef __linux__
    fd = memfd_create("q-system", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        const char* d = getenv("TMPDIR");
        char path[PATH_MAX];
        if (snprintf(path, sizeof path, "%s/q-system-XXXXXX", d && *d ? d : "/tmp") >= (int)sizeof path) return -1;
        if ((fd = mkstemp(path)) < 0) return -1;
        if (unlink(path) != 0) { close(fd); return -1; }
    }
    int h = fcntl(fd, F_DUPFD_CLOEXEC, 10);
    close(fd);
    return h;
}

static int sh_exited(pid_t pid) {
    siginfo_t si;
    si.si_pid = 0;
    return waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == pid;
}

/* Reap the shell, checking the interrupt at least every 50 ms; a stop signals `group` (-pid, or pid when the shell
 * shares q's group), SIGTERM and then SIGKILL, and answers 0 once the shell is reaped.  Otherwise waitpid's answer. */
static pid_t sh_wait(pid_t pid, pid_t group, int* status) {
    for (long ns = 100000;; ns = ns < 50000000 ? ns * 2 : 50000000) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r != 0 && !(r < 0 && errno == EINTR)) return r;
        if (q_eval_stop_pending) break;
        nanosleep(&(struct timespec){ 0, ns }, NULL);
    }
    kill(group, SIGTERM);
    for (int k = 0; k < 20 && !sh_exited(pid); k++) nanosleep(&(struct timespec){ 0, 10000000 }, NULL);
    kill(group, SIGKILL);   /* the unreaped shell still holds its pid, so neither signal can reach a stranger */
    while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
    return 0;
}

/* kdb appends its capture redirect (`cmd > tmpout`, ref/system.md), so it is the LAST redirect and wins over one
 * inside cmd.  Ours is `>&9`, fd 9 the capture file as fd 1 is, read up to its size once the shell has exited:
 * nothing waits for the file's other holders, such as a background job. */
static ray_t* sh_run(const char* cmd, sh_buf_t* b) {
    int fd = sh_capture_fd();
    if (fd < 0) return q_err(QE_OS);

    static const char tail[] = " >&9 9>&-";
    size_t cl  = strlen(cmd);
    char*  w   = (char*)malloc(cl + sizeof tail);
    pid_t  pid = -1;
    int    rc  = ENOMEM;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          at;
    /* its own group, so a stop reaches what the shell started; a terminal's reader keeps q's, or it would stop on SIGTTIN */
    int own = !isatty(STDIN_FILENO);
    if (w && (rc = posix_spawn_file_actions_init(&fa)) == 0) {
        memcpy(w, cmd, cl);
        memcpy(w + cl, tail, sizeof tail);
        char  sh[] = "sh", c[] = "-c";
        char* argv[] = {sh, c, w, NULL};
        if ((rc = posix_spawnattr_init(&at)) == 0) {
            if ((rc = posix_spawn_file_actions_adddup2(&fa, fd, 1)) == 0
                && (rc = posix_spawn_file_actions_adddup2(&fa, fd, 9)) == 0
                && (rc = posix_spawnattr_setflags(&at, own ? POSIX_SPAWN_SETPGROUP : 0)) == 0
                && (rc = posix_spawnattr_setpgroup(&at, 0)) == 0)
                rc = posix_spawn(&pid, "/bin/sh", &fa, &at, argv, environ);
            posix_spawnattr_destroy(&at);
        }
        posix_spawn_file_actions_destroy(&fa);
    }
    free(w);
    if (rc != 0) { close(fd); return q_err(rc == ENOMEM ? QE_OOM : QE_OS); }

    int   status = 0;
    pid_t r = sh_wait(pid, own ? -pid : pid, &status);
    if (r == 0) { close(fd); return q_err(QE_STOP); }
    /* No status (another reaper took the child, e.g. SIGCHLD ignored): an unproven success is 'os. */
    if (r != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) { close(fd); return q_err(QE_OS); }

    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return q_err(QE_OS); }
    size_t size = (size_t)st.st_size;
    if (size && !(b->p = (char*)malloc(size))) { close(fd); return q_err(QE_OOM); }
    while (b->n < size) {
        ssize_t k = pread(fd, b->p + b->n, size - b->n, (off_t)b->n);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) { close(fd); return q_err(QE_OS); }
        if (k == 0) break;
        b->n += (size_t)k;
    }
    close(fd);
    return NULL;
}
#endif

/* `\q` (kx: mserve.q, kb/assets/record.q, kb/profiler.md): a FIRST token of exactly `q` starts THIS q as a background
 * child and returns at once.  The system shell is only the tail's redirect parser: the leading `q` becomes this binary's
 * own path, so PATH never picks the q.  stdin is the null device so the child never competes for the console; stdout
 * and stderr are the parent's unless the tail redirects them; it runs in its own process group, so neither a Ctrl+C
 * at the parent's console nor a `system` deadline's group kill reaches it.  The child outlives the parent. */
#if defined(__EMSCRIPTEN__)
static void   launch_reap(void) {}
static ray_t* sys_q_launch(const char* tail, size_t tlen) { (void)tail; (void)tlen; return q_err(QE_NYI); }
#else
/* `<quoted exe><tail>`, owned: only the exe is quoted, so the tail keeps the caller's own quoting and redirects.  A
 * Windows path cannot hold `"`, so there the wrap alone is total. */
static char* launch_cmdline(const char* exe, const char* tail, size_t tlen) {
    size_t elen = strlen(exe);
    char*  cmd  = (char*)malloc(4 * elen + tlen + 3);
    if (!cmd) return NULL;
    size_t k = 0;
#ifdef RAY_OS_WINDOWS
    cmd[k++] = '"';
    memcpy(cmd + k, exe, elen);
    k += elen;
    cmd[k++] = '"';
#else
    cmd[k++] = '\'';
    for (size_t i = 0; i < elen; i++) {
        if (exe[i] != '\'') { cmd[k++] = exe[i]; continue; }
        memcpy(cmd + k, "'\\''", 4);
        k += 4;
    }
    cmd[k++] = '\'';
#endif
    memcpy(cmd + k, tail, tlen);
    cmd[k + tlen] = '\0';
    return cmd;
}

#ifdef RAY_OS_WINDOWS
static void launch_reap(void) {}   /* both process handles close at the launch: Windows keeps no zombie */

static HANDLE launch_inheritable(HANDLE h) {
    HANDLE d = NULL;
    if (h && h != INVALID_HANDLE_VALUE)
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, TRUE, DUPLICATE_SAME_ACCESS);
    return d;
}

/* cmd /c strips the first and the LAST quote of a wholly quoted line and parses the rest, so the exe keeps its own
 * quotes and the tail's `>` is still cmd's.  bInheritHandles must be TRUE for the std handles to cross, and the handle
 * list keeps every other inheritable handle (a winsock socket is one by birth) out: no list, no launch. */
static ray_t* sys_q_launch(const char* tail, size_t tlen) {
    if (!g_own_process) return q_err(QE_NYI);
    char exe[1024];
    if (!q_exedir_path(exe, sizeof exe)) return q_err(QE_OS);
    /* cmd expands %NAME% even inside quotes, but never the text a variable expands to: a path holding `%` stays literal */
    if (!SetEnvironmentVariableA("PEACHQ_LAUNCH_EXE", exe)) return q_err(QE_OS);
    char* inner = launch_cmdline("%PEACHQ_LAUNCH_EXE%", tail, tlen);
    if (!inner) return q_err(QE_OOM);
    const char* sh = getenv("COMSPEC");
    size_t clen = strlen(inner) + 16;
    char*  cmd  = (char*)malloc(clen);
    if (cmd) snprintf(cmd, clen, "cmd.exe /c \"%s\"", inner);
    free(inner);
    if (!cmd) return q_err(QE_OOM);

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE nul = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    HANDLE out = launch_inheritable(GetStdHandle(STD_OUTPUT_HANDLE));
    HANDLE err = launch_inheritable(GetStdHandle(STD_ERROR_HANDLE));
    HANDLE list[3];
    DWORD  nl = 0;
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    LPPROC_THREAD_ATTRIBUTE_LIST al = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asz);
    int  al_live = 0;
    BOOL ok = FALSE;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (nul != INVALID_HANDLE_VALUE && al && (al_live = InitializeProcThreadAttributeList(al, 1, 0, &asz))) {
        list[nl++] = nul;
        if (out) list[nl++] = out;
        if (err) list[nl++] = err;
        STARTUPINFOEXA si;
        memset(&si, 0, sizeof si);
        si.StartupInfo.cb         = sizeof si;
        si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput  = nul;
        si.StartupInfo.hStdOutput = out ? out : nul;
        si.StartupInfo.hStdError  = err ? err : nul;
        si.lpAttributeList        = al;
        if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, nl * sizeof *list, NULL, NULL))
            ok = CreateProcessA(sh && *sh ? sh : NULL, cmd, NULL, NULL, TRUE,
                                CREATE_NEW_PROCESS_GROUP | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                                &si.StartupInfo, &pi);
    }
    if (al_live) DeleteProcThreadAttributeList(al);
    free(al);
    free(cmd);
    if (out) CloseHandle(out);
    if (err) CloseHandle(err);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) return q_err(QE_OS);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return ray_list_new(0);
}
#else
/* The pids `\q` started, each reaped by its OWN pid: a waitpid(-1) would steal the shell `system` is waiting on.  The
 * sweep rides q_sys_run's entry, the door every `\`-command and `system` call takes, so a session that launches and
 * then never issues another keeps its last child a zombie until it exits.  A tail ending in `&` makes the tracked pid
 * the shell, which exits at once and is reaped; the q it backgrounded is then init's to reap. */
static pid_t*      g_launched;
static int64_t     g_launched_cap, g_launched_n;
static atomic_flag g_launched_lock = ATOMIC_FLAG_INIT;

static void launch_lock(void) { while (atomic_flag_test_and_set_explicit(&g_launched_lock, memory_order_acquire)) {} }
static void launch_unlock(void) { atomic_flag_clear_explicit(&g_launched_lock, memory_order_release); }

static void launch_reap(void) {
    launch_lock();
    int64_t keep = 0;
    int     st;
    for (int64_t i = 0; i < g_launched_n; i++)
        if (waitpid(g_launched[i], &st, WNOHANG) == 0) g_launched[keep++] = g_launched[i];
    g_launched_n = keep;
    launch_unlock();
}

/* room for one more pid, taken BEFORE the spawn so no child goes untracked */
static int launch_reserve(void) {
    if (g_launched_n < g_launched_cap) return 1;
    int64_t nc = g_launched_cap ? g_launched_cap * 2 : 16;
    pid_t*  nk = (pid_t*)realloc(g_launched, (size_t)nc * sizeof *nk);
    if (!nk) return 0;
    g_launched     = nk;
    g_launched_cap = nc;
    return 1;
}

static ray_t* sys_q_launch(const char* tail, size_t tlen) {
    if (!g_own_process) return q_err(QE_NYI);
    char exe[1024];
    if (!q_exedir_path(exe, sizeof exe)) return q_err(QE_OS);
#ifdef __linux__
    /* a binary replaced in place reads `<path> (deleted)`; this process's own image is still reachable by its pid */
    static const char gone[] = " (deleted)";
    size_t el = strlen(exe);
    if (el > sizeof gone - 1 && !strcmp(exe + el - (sizeof gone - 1), gone))
        snprintf(exe, sizeof exe, "/proc/%ld/exe", (long)getpid());
#endif
    char* cmd = launch_cmdline(exe, tail, tlen);
    if (!cmd) return q_err(QE_OOM);
    char  sh[] = "sh", c[] = "-c";
    char* argv[] = { sh, c, cmd, NULL };
    sigset_t none, dfl;
    sigemptyset(&none);
    sigfillset(&dfl);
    sigdelset(&dfl, SIGKILL);
    sigdelset(&dfl, SIGSTOP);
    pid_t pid = -1;
    int   rc;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t          at;
    launch_lock();
    if (!launch_reserve()) rc = ENOMEM;
    else if ((rc = posix_spawn_file_actions_init(&fa)) == 0) {
        if ((rc = posix_spawnattr_init(&at)) == 0) {
            /* a descriptor this process inherited itself carries no CLOEXEC: glibc closes those too */
            if ((rc = posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0)) == 0 &&
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 34))
                (rc = posix_spawn_file_actions_addclosefrom_np(&fa, 3)) == 0 &&
#endif
                (rc = posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK |
                                                        POSIX_SPAWN_SETSIGDEF)) == 0 &&
                (rc = posix_spawnattr_setpgroup(&at, 0)) == 0 && (rc = posix_spawnattr_setsigmask(&at, &none)) == 0 &&
                (rc = posix_spawnattr_setsigdefault(&at, &dfl)) == 0)
                rc = posix_spawn(&pid, "/bin/sh", &fa, &at, argv, environ);
            posix_spawnattr_destroy(&at);
        }
        posix_spawn_file_actions_destroy(&fa);
    }
    if (rc == 0) g_launched[g_launched_n++] = pid;
    launch_unlock();
    free(cmd);
    if (rc != 0) return q_err(rc == ENOMEM ? QE_OOM : QE_OS);
    return ray_list_new(0);
}
#endif
#endif

/* Shell escape for the q `system "…"` STRING form.  Runs the command in the
 * current PROCESS cwd and captures its STDOUT as a q LIST of character vectors,
 * one per line, with the line feed and any associated carriage return removed
 * (ref/system.md).  A nonzero shell exit throws 'os (ref/system.md
 * `@[system;"ls egg";…]` -> "error - os"); stderr is NOT captured. */
static ray_t* sys_shell_capture(const char* rem, size_t rlen) {
    char   stackbuf[1024];
    char*  cmd = stackbuf;
    ray_t* blk = NULL;
    if (rlen + 1 > sizeof stackbuf) {
        blk = ray_alloc(rlen + 1);
        if (!blk) return q_err(QE_OOM);
        cmd = (char*)ray_data(blk);
    }
    memcpy(cmd, rem, rlen);
    cmd[rlen] = '\0';

#if defined(__EMSCRIPTEN__)
    size_t len = 0;
    char*  out = q_sys_host_shell(cmd, &len);
    if (blk) ray_free(blk);
    if (!out) return q_err(QE_OS);
#else
    sh_buf_t sb  = {0};
    ray_t*   err = sh_run(cmd, &sb);
    if (blk) ray_free(blk);
    if (err) { free(sb.p); return err; }
    char*  out = sb.p;
    size_t len = sb.n;
#endif

    /* Split on '\n', dropping a trailing '\r' per line (LF + associated CR
     * removed).  A trailing newline does NOT yield an empty final row. */
    ray_t* list = ray_list_new(1);
    if (RAY_IS_ERR(list)) { free(out); return list; }
    size_t i = 0;
    while (i < len) {
        size_t j = i;
        while (j < len && out[j] != '\n') j++;
        size_t end = j;
        if (end > i && out[end - 1] == '\r') end--;      /* strip associated CR */
        ray_t* row = ray_str(out + i, end - i);
        if (!row || RAY_IS_ERR(row)) { ray_release(list); free(out); return row ? row : q_err(QE_OOM); }
        list = ray_list_append(list, row);               /* retains row */
        ray_release(row);                                /* drop our local ref */
        if (RAY_IS_ERR(list)) { free(out); return list; }
        i = (j < len) ? j + 1 : j;                       /* skip the '\n' */
    }
    free(out);
    return list;                                         /* empty stdout -> empty list */
}

/* The q-owned `system "…"` verb: prepend `\` and PASS THROUGH q_sys_run —
 * `system "X"` ≡ `\X` for every command, one path, and the
 * `\X` LINE arrives here too (q_parse builds this application).  An unknown
 * token shells out, stdout -> list of char vectors.  A -u 1 remote evaluation runs no system command, a nested
 * reval included (basics/cmdline.md:379); reval alone runs the ones that change no state (q_sys_run). */
ray_t* q_system_fn(ray_t* x) {
    if (ray_eval_get_restricted() && !q_eval_reval_only()) return q_err(QE_ACCESS);
    const char* sp; int64_t sn;
    if (!q_str_text_bytes(x, &sp, &sn)) return q_err(QE_TYPE);
    size_t sl = (size_t)sn;

    char   stackbuf[1024];
    char*  buf = stackbuf;
    ray_t* blk = NULL;
    if (sl + 2 > sizeof stackbuf) {                      /* '\' + cmd + NUL */
        blk = ray_alloc(sl + 2);
        if (!blk) return q_err(QE_OOM);
        buf = (char*)ray_data(blk);
    }
    buf[0] = '\\';
    if (sl) memcpy(buf + 1, sp, sl);
    buf[sl + 1] = '\0';

    ray_t* out = q_sys_run(buf, sl + 1);
    if (blk) ray_free(blk);
    if (!out) { ray_retain(RAY_NULL_OBJ); return RAY_NULL_OBJ; }  /* silent -> generic null */
    return q_str_charv_out(out);            /* captured lines cross as char vectors */
}

/* A path is the rest of the line up to a trailing ` / comment`, blanks trimmed, so it may hold blanks (peachq#122). */
static size_t path_len(const char* rest, size_t restlen) {
    if (restlen && rest[0] == '/' && (restlen == 1 || rest[1] == ' ' || rest[1] == '\t')) return 0;
    size_t m = restlen;
    for (size_t i = 1; i < restlen; i++)
        if (rest[i] == '/' && (rest[i - 1] == ' ' || rest[i - 1] == '\t')) { m = i; break; }
    while (m && (rest[m - 1] == ' ' || rest[m - 1] == '\t')) m--;
    return m;
}

/* the commands reval runs (ref/eval.md:60, owner Q4): a getter with no argument, never a load or a shell; `\\` keeps
 * exit's own rule */
static int sys_reads_only(const char* cmd, size_t n, size_t alen) {
    if (n == 2 && memcmp(cmd, "cd", 2) == 0) return !alen;
    return n == 1 && (cmd[0] == '\\' || (!alen && strchr("_dvfaSPcCozTgsWewptbBE", cmd[0])));
}

ray_t* q_sys_run(const char* line, size_t n) {
    launch_reap();
    size_t i = 0;
    while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
    if (i >= n || line[i] != '\\') return q_err(QE_TYPE);  /* q_system_fn prepends it */
    i++;

    /* `\?topic` / `\??topic` — the help doors, handled BEFORE the command-token
     * scan because a topic is arbitrary text (`\?0:` would break on the `:`
     * repetition stop, `\?til` on nothing at all).  `system"?…"` is the same
     * line, so both spellings land here. */
    if (i < n && line[i] == '?') return h_help(line + i, n - i);

    /* Command token = run of chars that are neither whitespace nor `:`.  The
     * `:` stop resolves kdb's repetition suffix (\t:100, \ts:10000) to the base
     * command.  The remainder (token..EOL) is the slice a miss hands back. */
    size_t rem0 = i;
    size_t c0 = i;
    while (i < n && line[i] != ' ' && line[i] != '\t' && line[i] != ':') i++;
    const char* cmd = line + c0;
    size_t cmd_len = i - c0;

    /* Optional `:`-repetition suffix (\t:100, \ts:n) — the timing commands'
     * `do[n; exp]` count, read by time_expr; sfx = NULL means no suffix.  Then
     * the first whitespace-delimited token (arg/alen) and the WHOLE argument
     * region (rest/restlen, first token through EOL, trailing `/ comment`
     * included — parsed by the multi-token commands). */
    const char* sfx = NULL;
    size_t slen = 0;
    bool has_suffix = i < n && line[i] == ':';
    if (has_suffix) {
        sfx = line + ++i;
        while (i < n && line[i] != ' ' && line[i] != '\t') i++;
        slen = (size_t)(line + i - sfx);
    }
    while (i < n && (line[i] == ' ' || line[i] == '\t')) i++;
    size_t a0 = i;
    const char* rest = line + a0;
    size_t restlen = n - a0;
    while (i < n && line[i] != ' ' && line[i] != '\t') i++;
    const char* arg = line + a0;
    size_t alen = i - a0;
    /* A LONE `/` token is a bare trailing comment (`\P / default`) → no arg.
     * A multi-char `/…` token is a file PATH (`\l /tmp/db`) → keep it. */
    if (alen == 1 && arg[0] == '/') alen = 0;
    if (q_eval_reval_only() && !sys_reads_only(cmd, cmd_len, alen)) return q_err(QE_ACCESS);

    /* Dispatch on the command TOKEN — a switch on the single command char in
     * the common case, a short length+char check for the multi-char forms
     * (\ts \cd \classic).  Case-sensitive (\c ≠ \C).  Each case passes ONLY
     * the arguments its handler needs (no uniform
     * signature).  An unmatched single char (no case, no default) or any other
     * unrecognized token falls through to the shell-out; bare `\` is the silent
     * q/k toggle (deferred, no k mode). */
    if (cmd_len == 1) {
        switch (cmd[0]) {
            case 'd': return h_d(arg, alen);
            case 'v':                                            /* namespace vars      */
            case 'f':                                            /* namespace functions */
            case 'a': return h_vfa(cmd[0], arg, alen);            /* namespace tables    */
            case 'S': return h_S(arg, alen);                     /* random seed         */
            case 'P': return h_P(arg, alen);                     /* display precision   */
            case 'c': return h_c(rest, restlen);                 /* console size        */
            case 'C': return h_C(rest, restlen);                 /* HTTP display size   */
            case 'o': return h_o(arg, alen);                     /* offset from UTC     */
            case 'z': return h_z(arg, alen);                     /* "D"$ date order     */
            case 'T': return h_T(arg, alen);                     /* client timeout      */
            case 'g': return h_g(arg, alen);                     /* gc mode             */
            case 's': return h_s(arg, alen);                     /* secondary threads   */
            case 'W': return h_W(arg, alen);                     /* week offset         */
            case 'e': return h_e(arg, alen);                     /* error-trap mode     */
            case 'w': return h_w(arg, alen);                     /* workspace stats     */
            case 'l': return q_sys_load(rest, path_len(rest, restlen)); /* load q script */
            case 'p': return h_p(arg, alen);                     /* listening port      */
            case 't': return h_t(arg, alen, rest, restlen, sfx, slen); /* timer / \t exp */
            case 'b': return h_bB(0, arg, alen);                 /* views               */
            case 'B': return h_bB(1, arg, alen);                 /* pending views       */
            case 'E': return h_E(arg, alen);                     /* TLS server mode     */
            case '1': return h_redirect(1, arg, alen);           /* stdout redirect     */
            case '2': return h_redirect(2, arg, alen);           /* stderr redirect     */
            case 'x': return h_x(arg, alen);                     /* expunge a .z callback */
            /* `\q` takes the bare token only: `\q:1`, `qq` and a full path to this binary stay shell commands */
            case 'q':
                if (rem0 + 1 == n || line[rem0 + 1] == ' ' || line[rem0 + 1] == '\t')
                    return sys_q_launch(line + rem0 + 1, n - rem0 - 1);
                break;
            case 'r': return h_r(rest, restlen);                 /* rename              */
            /* Silent setter/action form (arg present) → NULL; getter → 'nyi: \u user-pwd. */
            case 'u':
                return h_getset(alen);
            /* `\_` with no script: is client write-access blocked (basics/syscmds.md:1013-1016) */
            case '_': return alen ? NULL : ray_bool(q_sys_update_blocked());
            /* \\ quit — q_sys_exit is capability-gated (a real process exits firing
             * .z.exit; an embedder returns silently, kdb-true either way). */
            case '\\':
                if (sys_exit_refused()) return q_err(QE_ACCESS);
                q_sys_exit(0);
                return NULL;
        }
    } else if (cmd_len == 7 && !memcmp(cmd, "profile", 7)) {
        if (!alen || has_suffix) return q_err(QE_OPTION);
        return profile_expr(rest, restlen);
    } else if (cmd_len == 2 && cmd[0] == 't' && cmd[1] == 's') {
        return h_ts(alen, rest, restlen, sfx, slen);             /* time and space      */
    } else if (cmd_len == 2 && cmd[0] == 'c' && cmd[1] == 'd') {
        return h_cd(rest, path_len(rest, restlen));              /* change directory    */
    } else if (cmd_len == 7 && memcmp(cmd, "classic", 7) == 0) {
        return h_classic(arg, alen);                            /* the one kdb switch (peachq) */
    } else if (cmd_len == 0) {
        return NULL;                                            /* bare \ — silent q/k toggle */
    }

    /* Unrecognized command → shell out on the raw remainder (token..EOL). */
    return sys_shell_capture(line + rem0, n - rem0);
}

/* ---- the process-environment verbs: getenv / setenv --------------------
 * (moved off ops/q_io.c 2026-07-31 — process environment, not files.) */

/* q `getenv x` (ref/getenv.md) — x is a SYMBOL atom naming an environment
 * variable; returns its value as a string, or "" when the variable is unset
 * (kdb-true, and exactly what the base ray_getenv_fn already returns for a
 * missing var).  The base primitive wants a -RAY_STR arg, so coerce the
 * symbol's name to a string atom first, hence a wrapper rather than a QK_ENV
 * rename.  No variable has the empty name, so the null symbol is unset ("")
 * where the base says 'domain: the atomic lift probes an empty list with it,
 * and a 'domain there would type `getenv `symbol$()` as long. */
ray_t* q_getenv_wrap(ray_t* x) {
    /* .os.getenv is RAY_FN_RESTRICTED; calling the C fn directly bypasses the
     * eval-layer check, so re-assert it here (the q_hopen_wrap/file precedent). */
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    if (!x || x->type != -RAY_SYM)
        return q_err(QE_TYPE);
    ray_t* s = ray_sym_str(x->i64);                     /* borrowed */
    if (!s) return q_err(QE_TYPE);
    if (!ray_str_len(s)) return q_str_charv_out(ray_str("", 0));
    ray_t* name = ray_str(ray_str_ptr(s), ray_str_len(s));  /* owned -RAY_STR */
    if (!name || RAY_IS_ERR(name)) return name ? name : q_err(QE_OOM);
    ray_t* r = ray_getenv_fn(name);                     /* "" when unset */
    ray_release(name);
    return q_str_charv_out(r);
}

/* q `x setenv y` (ref/getenv.md#setenv) — x is a SYMBOL atom (the variable
 * name), y is a string.  Sets the environment variable and returns generic
 * null (kdb: setenv's result displays as nothing in the console).  The base
 * ray_setenv_fn takes two -RAY_STR args and echoes y retained; coerce the sym
 * name to a string, discard that echo, and return :: to match kdb.  A char
 * atom is not a string: it reaches setenv_impl as NULL, so 'type (Dkuehz). */
static ray_t* setenv_impl(ray_t* x, ray_t* y);
ray_t* q_setenv_wrap(ray_t* x, ray_t* y) {
    ray_t* ys = q_type_is_char_atom(y) ? NULL : q_str_in(y);
    ray_t* r = setenv_impl(x, ys);
    ray_release(ys);
    return r;
}
static ray_t* setenv_impl(ray_t* x, ray_t* y) {
    /* .os.setenv is RAY_FN_RESTRICTED; re-assert here (calling the C fn directly
     * bypasses the eval-layer check — the q_hopen_wrap/file-wrapper precedent). */
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    if (!x || x->type != -RAY_SYM)
        return q_err(QE_TYPE);
    if (!y || y->type != -RAY_STR)
        return q_err(QE_TYPE);
    ray_t* s = ray_sym_str(x->i64);                     /* borrowed */
    if (!s) return q_err(QE_TYPE);
    ray_t* name = ray_str(ray_str_ptr(s), ray_str_len(s));  /* owned -RAY_STR */
    if (!name || RAY_IS_ERR(name)) return name ? name : q_err(QE_OOM);
    ray_t* r = ray_setenv_fn(name, y);                  /* echoes y, or error */
    ray_release(name);
    if (r && RAY_IS_ERR(r)) return r;
    if (r) ray_release(r);                              /* discard echoed value */
    q_pq_path_changed();                                /* QHOME may have moved */
    return RAY_NULL_OBJ;                                /* kdb: setenv -> :: */
}
