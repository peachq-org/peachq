// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_handles — see q_handles.h.  A compact grow-on-demand array of open-time
 * handle records, fd-keyed by linear scan (a process holds few handles; kdb's
 * own connection tables are small).  Register on hopen-file/fifo/stream/socket,
 * deregister on hclose.  Redaction runs at CAPTURE so a password never enters a
 * record.  The `hopen`/`hclose` verb bodies sit at the tail, on top of the
 * transport open / kind dispatch / close they delegate to. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_prim.h"     /* q_hsym_wrap — a directory read names its file */
#include "qlang/io/q_handles.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h" /* q_type_elem_tag — a boolean console write */
#include "qlang/q_registry_internal.h" /* q_str_text_bytes, q_type_strict_i64 */
#include "qlang/q_console.h" /* q_console_write/_err — the 1 -1 2 -2 console handles */
#include "qlang/q_dotz.h"   /* q_dotz_now_ns — the portable wall clock; q_dotz_resolve — `.z.h`, hopen's own host */
#include "qlang/ops/q_sys.h" /* q_sys_listen_port — hopen of the own listener is handle 0 */
#include "qlang/io/q_io.h"   /* q_io_mkdir_parents — hopen creates missing directories; q_io_write_fd, q_io_read_fd;
                               * q_io_member_stream — an archive member opened forward */
#include "qlang/io/q_provider.h" /* the `:pq:` aliases: `:pq:q:`, `:pq:qfork:`, `:pq:qspawn:`, `:pq:duckdb:` */
#include "qlang/net/q_wirefile.h"    /* q_wirefile_append_path — typed handle append */
#include "qlang/net/q_ws.h"          /* q_ws_client_open — `:ws:// sym handles */
#include "qlang/net/q_http_client.h" /* q_http_client_raw + the scheme spelling — `:http:// sym handles */
#include "qlang/net/q_tls.h"         /* q_tls_client_start — `:tcps:// handles */
#include "qlang/eval/q_eval.h"       /* q_eval_value_wrap / q_eval_apply_value — handle 0 IS `.z.ps`/value */
#include "qlang/q_env.h"            /* q_env_resolve — `.z.ps` is an ordinary global */
#include "lang/eval.h"       /* ray_eval_get_restricted, ray_at_fn */
#include "lang/internal.h"   /* make_i32/make_i64, ray_hsend_fn/ray_hpost_fn/ray_hclose_fn */
#include "core/runtime.h"    /* __VM->ipc_handle — the handle context handle 0 swaps */
#include "table/sym.h"       /* ray_sym_intern_runtime, ray_sym_str */
#include "core/ipc.h"        /* ray_ipc_connect_desc_over; ray_ipc_handle_of_fd/fd_of_handle — q true-fd handle <-> selector id;
                                ray_ipc_recv_async — `h[]`, ray_ipc_flush — `neg[h][]` */
#include "core/sock.h"       /* ray_sock_resolve4 — hopen of an interface-bound own listener */
#include "core/numparse.h"   /* ray_parse_i64 — hopen's own-listener port */
#include <rayforce.h>
#include <stdio.h>           /* snprintf — hopen descriptor normalization */
#include <limits.h>          /* INT_MAX — the connect timeout's int budget */
#include <errno.h>           /* EINTR; a failed connect's OS clause */
#include <stdlib.h>
#include <string.h>
#include <ctype.h>           /* isalpha — a drive letter in a hopen path */
#include <sys/stat.h>       /* existing regular files may also be read for the log header */
#include <fcntl.h>           /* open — file/fifo transport handles */
#include <unistd.h>          /* close — raw handle IO */
#ifdef RAY_OS_WINDOWS
#include <io.h>              /* _dup/_close — msvcrt has no fcntl/F_DUPFD */
#include <windows.h>         /* OpenProcess/TerminateProcess — an owned worker dies with its link */
#else
#include <signal.h>          /* kill — an owned worker dies with its link */
#include <sys/wait.h>        /* waitpid */
#include <time.h>            /* nanosleep */
#endif

typedef struct {
    int64_t       fd;
    q_handle_kind kind;
    int           initiated_out;
    int64_t       user_sym;
    int64_t       open_time_ns;
    ray_t*        open_args;   /* owned redacted charv */
    q_io_stream_t* stream;     /* owned: a Q_HANDLE_STREAM's bytes */
} q_handle_rec;

static q_handle_rec* g_recs = NULL;
static int64_t       g_cap  = 0;
static int64_t       g_n    = 0;

/* on Windows `pin` holds the process open, so its pid is not reused before the reap */
typedef struct { int64_t fd, pid; void* pin; } q_owned;
static q_owned* g_owned = NULL;
static int64_t  g_owned_cap = 0, g_owned_n = 0;

void q_handles_init(void) {
    g_recs = NULL; g_cap = 0; g_n = 0;
    g_owned = NULL; g_owned_cap = 0; g_owned_n = 0;
    ray_ipc_set_closed_fn(q_handles_owned_closed);
}

void q_handles_destroy(void) {
    q_handles_end_owned();
    ray_ipc_set_closed_fn(NULL);
    free(g_owned);
    g_owned = NULL; g_owned_cap = 0; g_owned_n = 0;
    for (int64_t i = 0; i < g_n; i++) {
        /* file/fifo fds were opened directly by this registry — no other owner
         * closes them (sockets are the IPC layer's).  Close on teardown so
         * repeated runtime create/destroy cannot leak descriptors. */
        if (g_recs[i].kind == Q_HANDLE_FILE || g_recs[i].kind == Q_HANDLE_FIFO)
            close((int)g_recs[i].fd);
        if (g_recs[i].kind == Q_HANDLE_STREAM) close((int)g_recs[i].fd);
        q_io_stream_close(g_recs[i].stream);
        if (g_recs[i].open_args) ray_release(g_recs[i].open_args);
    }
    free(g_recs);
    g_recs = NULL; g_cap = 0; g_n = 0;
}

void q_handles_forget(void) {
    for (int64_t i = 0; i < g_n; i++) {
        q_io_stream_close(g_recs[i].stream);
        if (g_recs[i].open_args) ray_release(g_recs[i].open_args);
    }
    g_n = 0;
    g_owned_n = 0;
}

int q_handles_own(int64_t fd, int64_t pid) {
    if (g_owned_n == g_owned_cap) {
        int64_t nc = g_owned_cap ? g_owned_cap * 2 : 8;
        q_owned* no = (q_owned*)realloc(g_owned, (size_t)nc * sizeof *no);
        if (!no) return 0;
        g_owned = no; g_owned_cap = nc;
    }
    void* pin = NULL;
#ifdef RAY_OS_WINDOWS
    pin = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
#endif
    g_owned[g_owned_n++] = (q_owned){ fd, pid, pin };
    return 1;
}

int64_t q_handles_owned_pid(int64_t fd) {
    for (int64_t i = 0; i < g_owned_n; i++) if (g_owned[i].fd == fd) return g_owned[i].pid;
    return -1;
}

/* TERM hurries a busy worker, KILL ends a stuck one; one grace covers them all.  The wait retries an interrupted call
 * and a worker is done (pid 0) once reaped or no child of ours.  Windows has no TERM: every worker is terminated
 * outright, then each is waited for and its pin let go. */
static void reap(q_owned* w, int64_t n) {
#ifndef RAY_OS_WINDOWS
    pid_t r;
    int64_t live = n;
    for (int64_t i = 0; i < n; i++) kill((pid_t)w[i].pid, SIGTERM);
    for (int ms = 0; live && ms < 1000; ms++) {
        for (int64_t i = 0; i < n; i++) {
            if (!w[i].pid) continue;
            while ((r = waitpid((pid_t)w[i].pid, NULL, WNOHANG)) < 0 && errno == EINTR) {}
            if (r != 0) { w[i].pid = 0; live--; }
        }
        if (live) nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
    }
    for (int64_t i = 0; i < n; i++) {
        if (!w[i].pid) continue;
        kill((pid_t)w[i].pid, SIGKILL);
        while (waitpid((pid_t)w[i].pid, NULL, 0) < 0 && errno == EINTR) {}
    }
#else
    for (int64_t i = 0; i < n; i++) {
        HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)w[i].pid);
        if (p) { TerminateProcess(p, 1); CloseHandle(p); }
    }
    for (int64_t i = 0; i < n; i++) {
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)w[i].pid);
        if (p) { WaitForSingleObject(p, INFINITE); CloseHandle(p); }
        if (w[i].pin) CloseHandle((HANDLE)w[i].pin);
    }
#endif
}

void q_handles_reap(int64_t pid) { reap(&(q_owned){ -1, pid, NULL }, 1); }

void q_handles_end_owned(void) {
    reap(g_owned, g_owned_n);
    g_owned_n = 0;
}

void q_handles_owned_closed(int64_t fd) {
    int64_t i = 0;
    while (i < g_owned_n && g_owned[i].fd != fd) i++;
    if (i == g_owned_n) return;
    q_owned o = g_owned[i];
    g_owned[i] = g_owned[--g_owned_n];
    reap(&o, 1);
}

static int64_t find_slot(int64_t fd) {
    for (int64_t i = 0; i < g_n; i++) if (g_recs[i].fd == fd) return i;
    return -1;
}

/* Redact a "host:port:user:password" descriptor: everything after the 3rd colon
 * becomes "***", and the user (between the 2nd and 3rd colon) is interned.  A
 * descriptor with fewer than 3 colons (a bare file/fifo path, or host:port) is
 * stored verbatim with an empty user. */
static ray_t* redact(const char* s, size_t n, int64_t* user_sym) {
    *user_sym = ray_sym_intern_runtime("", 0);
    int64_t c2 = -1, c3 = -1, seen = 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] == ':') { seen++; if (seen == 2) c2 = (int64_t)i; else if (seen == 3) { c3 = (int64_t)i; break; } }
    if (c3 < 0) return ray_charv(s, (int64_t)n);
    *user_sym = ray_sym_intern_runtime(s + c2 + 1, (size_t)(c3 - c2 - 1));
    size_t head = (size_t)c3 + 1;
    char* buf = (char*)malloc(head + 3);
    if (!buf) return ray_charv(s, (int64_t)head);   /* head omits the password — never store cleartext */
    memcpy(buf, s, head);
    memcpy(buf + head, "***", 3);
    ray_t* r = ray_charv(buf, (int64_t)(head + 3));
    free(buf);
    return r;
}

int q_handles_register(int64_t fd, q_handle_kind kind, int initiated_out,
                       const char* args, size_t args_len) {
    int64_t existing = find_slot(fd);   /* an fd reused after close: overwrite */
    if (existing >= 0) {
        if (g_recs[existing].open_args) ray_release(g_recs[existing].open_args);
        q_io_stream_close(g_recs[existing].stream);
        g_recs[existing].open_args = NULL;
    }
    if (existing < 0) {
        if (g_n == g_cap) {
            int64_t nc = g_cap ? g_cap * 2 : 16;
            q_handle_rec* nr = (q_handle_rec*)realloc(g_recs, (size_t)nc * sizeof *nr);
            if (!nr) return 0;   /* caller closes the fd — an unregistered raw handle is unusable */
            g_recs = nr; g_cap = nc;
        }
        existing = g_n++;
    }
    /* Credential redaction is IPC-specific (host:port:user:password).  A file /
     * fifo PATH may legitimately hold colons (`:logs/a:b:c`) and must be stored
     * verbatim with an empty user — only a socket descriptor is parsed. */
    int64_t user_sym;
    ray_t* red;
    if (kind == Q_HANDLE_SOCKET) {
        red = redact(args ? args : "", args ? args_len : 0, &user_sym);
    } else {
        user_sym = ray_sym_intern_runtime("", 0);
        red = ray_charv(args ? args : "", args ? (int64_t)args_len : 0);
    }
    g_recs[existing].fd            = fd;
    g_recs[existing].stream        = NULL;
    g_recs[existing].kind          = kind;
    g_recs[existing].initiated_out = initiated_out;
    g_recs[existing].user_sym      = user_sym;
    g_recs[existing].open_time_ns  = q_dotz_now_ns(0);
    g_recs[existing].open_args     = red;
    return 1;
}

void q_handles_deregister(int64_t fd) {
    int64_t i = find_slot(fd);
    if (i < 0) return;
    if (g_recs[i].open_args) ray_release(g_recs[i].open_args);
    q_io_stream_close(g_recs[i].stream);
    g_recs[i] = g_recs[--g_n];   /* swap-remove */
}

int q_handles_kind(int64_t fd) {
    int64_t i = find_slot(fd);
    return i < 0 ? -1 : (int)g_recs[i].kind;
}

ray_t* q_handles_open_args(int64_t fd) {
    int64_t i = find_slot(fd);
    return i < 0 ? NULL : g_recs[i].open_args;
}

int64_t q_handles_user_sym(int64_t fd) {
    int64_t i = find_slot(fd);
    return i < 0 ? -1 : g_recs[i].user_sym;
}

int64_t q_handles_count(void) { return g_n; }

int q_handles_get(int64_t i, q_handle_info_t* out) {
    if (i < 0 || i >= g_n) return 0;
    out->fd            = g_recs[i].fd;
    out->kind          = g_recs[i].kind;
    out->initiated_out = g_recs[i].initiated_out;
    out->user_sym      = g_recs[i].user_sym;
    out->open_time_ns  = g_recs[i].open_time_ns;
    out->open_args     = g_recs[i].open_args;
    return 1;
}

/* ---- open: file/fifo transport (hopen `:path` / `:fifo://path`) ---------- */

#ifndef O_BINARY
#define O_BINARY 0           /* only Windows has a text mode to opt out of */
#endif

/* fcntl(fd, F_DUPFD_CLOEXEC, 3) — a duplicate >= 3, fd left open for the caller.
 * The CLOEXEC twin, because a plain F_DUPFD would drop the flag off the original
 * and hand the copy to every `system`/`\q` child. */
#ifdef RAY_OS_WINDOWS
static int dup_above_std(int fd) {
    int low[3], n = 0, hi;
    while ((hi = _dup(fd)) >= 0 && hi < 3) low[n++] = hi;
    while (n--) _close(low[n]);
    return hi;
}
#else
static int dup_above_std(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }
#endif

/* A real fd (>= 3) reserved on the null device — a collision-free int in the
 * one handle space with no I/O behind it (provider handles). */
int q_handles_reserve_fd(void) {
#ifdef RAY_OS_WINDOWS
    int fd = open("NUL", O_RDONLY | O_CLOEXEC);
#else
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
#endif
    if (fd >= 0 && fd < 3) {
        int hi = dup_above_std(fd);
        close(fd);
        fd = hi;
    }
    return fd;
}

/* POSIX open, NOT .ipc.open (IPC-only).  Handle = the real fd; registered so
 * apply/hclose/read1 recognise it.  q_io_locked refuses it (writes the fs). */
ray_t* q_handles_open(const char* path, size_t plen, int is_fifo) {
    if (q_io_locked()) return q_err(QE_ACCESS);
    char* p = (char*)malloc(plen + 1);
    if (!p) return q_err(QE_OOM);
    memcpy(p, path, plen); p[plen] = '\0';
    if (!is_fifo)                    /* hopen.md: a missing filepath "is created,
                                      * including directories" (fifos must exist) */
        q_io_mkdir_parents(p, plen);
    int flags = O_BINARY | O_CLOEXEC |  /* a handle writes/reads bytes VERBATIM */
                (is_fifo ? O_RDONLY : (O_WRONLY | O_CREAT | O_APPEND));
#ifndef RAY_OS_WINDOWS
    if (is_fifo == 2) flags |= O_NONBLOCK;
#endif
    int fd = -1;
#ifndef RAY_OS_WINDOWS
    /* Read the log header on the same append handle. Never require read
     * access for hopen, or change the opening mode of a device or FIFO. */
    struct stat st;
    if (!is_fifo && stat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 8)
        fd = open(p, O_BINARY | O_CLOEXEC | O_RDWR | O_APPEND);
#endif
    if (fd < 0) fd = open(p, flags, 0666);
    if (fd < 0) { ray_t* e = q_err_os(p, plen); free(p); return e; }
#ifndef RAY_OS_WINDOWS
    /* read1.md:65-75: the open returns with no writer, the read then blocks until EOF */
    if (is_fifo == 2) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
#endif
    if (fd < 3) {                    /* std fds closed: 0 is rejected by dispatch,
                                      * 1/2 are console handles — force fd >= 3 */
        int hi = dup_above_std(fd);
        close(fd);
        if (hi < 0) { free(p); return q_err(QE_IO); }
        fd = hi;
    }
    if (!q_handles_register((int64_t)fd, is_fifo ? Q_HANDLE_FIFO : Q_HANDLE_FILE, 1, p, plen)) {
        close(fd);                   /* an unregistered raw handle is unusable — fail cleanly */
        free(p);
        return q_err(QE_OOM);
    }
    free(p);
    return make_i32(fd);
}

/* hopen of an archive member: its stream, keyed by a reserved fd.  NULL when the path is no member. */
static ray_t* handles_open_stream(const char* path, size_t plen) {
    if (q_io_locked()) return q_err(QE_ACCESS);
    ray_t* ps = ray_str(path, plen);
    if (!ps || RAY_IS_ERR(ps)) return q_err(QE_OOM);
    q_io_stream_t* s;
    ray_t* bad = q_io_member_stream(ps, &s);
    ray_release(ps);
    if (bad || !s) return bad;
    int64_t fd = q_handles_reserve_fd();
    if (fd < 0 || !q_handles_register(fd, Q_HANDLE_STREAM, 1, path, plen)) {
        if (fd >= 0) close((int)fd);
        q_io_stream_close(s);
        return q_err(fd < 0 ? QE_IO : QE_OOM);
    }
    g_recs[find_slot(fd)].stream = s;
    return make_i32((int32_t)fd);
}

/* ---- apply: `h x` ------------------------------------------------------- */

/* Raw file write.  A POSITIVE handle writes the payload bytes verbatim — NO
 * newline framing (the primitive the streaming PR lacked); a NEGATIVE handle
 * appends '\n' after the string / after each list item (basics/handles.md:
 * `neg[h] x` appends x,"\n" / x,'"\n").  NULL on success, else the error. */
static ray_t* raw_write(int64_t qh, ray_t* y) {
    int fd = (int)(qh < 0 ? -qh : qh);
    int nl = qh < 0;
    const char* yp; int64_t yn;
    if (y && y->type == RAY_BYTE_ONLY) { yp = (const char*)ray_data(y); yn = q_count(y); }
    else if (!(y && q_str_text_bytes(y, &yp, &yn))) yp = NULL;
    if (yp) {
        if (yn > 0 && q_io_write_fd(fd, yp, (size_t)yn) < 0) return q_err(QE_IO);
        if (nl && q_io_write_fd(fd, "\n", 1) < 0) return q_err(QE_IO);
        return NULL;
    }
    if (y && (y->type == RAY_LIST || y->type == RAY_STR)) {
        int64_t m = q_count(y);
        for (int64_t i = 0; i < m; i++) {
            ray_t* ia = make_i64(i);
            ray_t* it = ray_at_fn(y, ia);
            ray_release(ia);
            if (!it || RAY_IS_ERR(it)) return it ? it : q_err(QE_OOM);
            const char* ip; int64_t in_;
            if (!q_str_text_bytes(it, &ip, &in_)) { ray_release(it); return q_err(QE_TYPE); }
            if (in_ > 0 && q_io_write_fd(fd, ip, (size_t)in_) < 0) { ray_release(it); return q_err(QE_IO); }
            ray_release(it);
            if (nl && q_io_write_fd(fd, "\n", 1) < 0) return q_err(QE_IO);
        }
        return NULL;
    }
    return q_err(QE_TYPE);
}

/* `0 x` — basics/handles.md § Console: "evaluates .z.ps (which defaults to
 * value) on x and returns the result", so a parse list `(+;2;2)` works as well
 * as source text — both are what `value` already means.  The handle context is
 * the CONSOLE's for the duration (ref/dotz.md: .z.w 0i, .z.u the process user),
 * written straight through __VM as q_err.c writes raise_val — the base is frozen
 * and owns no scoped setter.  DIVERGENCE (deliberate, kdb is silent): restricted
 * mode DENIES it — `0".z.u"` IS the identity escape -b/-U exists to close. */
/* docs/text-entry-law.md: `0 "…"` is the IPC column */
ray_t* q_handles_console_eval(ray_t* y) {
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    ray_t* zps = q_env_resolve(ray_sym_intern_runtime(".z.ps", 5));   /* owned; NULL = the `value` default */
    int64_t saved = __VM ? __VM->ipc_handle : -1;
    if (__VM) __VM->ipc_handle = -1;                 /* -1 IS "no connection" — the console */
    ray_t* r = zps ? q_eval_apply_value(zps, &y, 1) : q_eval_value_wrap(y);
    if (__VM) __VM->ipc_handle = saved;
    if (zps) ray_release(zps);
    return r;
}

/* Console handles (kdb basics/handles.md): 1/-1 stdout, 2/-2 stderr, all through
 * the one console sink; a NEGATIVE handle appends '\n' after each string, in the
 * same write.  A boolean is written as nothing (what kdb prints is unwitnessed;
 * owner 2026-12-04); any other value is 'type.  NULL on success, else the error. */
static ray_t* console_write_h(int64_t qh, ray_t* y) {
    int  nl  = qh < 0;
    int  fd2 = qh == 2 || qh == -2;
    int  (*emit)(const char*, size_t, bool) = fd2 ? q_console_write_err : q_console_write;
    q_err_e fail = fd2 ? QE_IO : QE_WSFULL;
    const char* yp; int64_t yn;
    if (fd2 && y && y->type == RAY_BYTE_ONLY) {
        if (emit((const char*)ray_data(y), (size_t)q_count(y), nl)) return q_err(fail);
    } else if (y && q_str_text_bytes(y, &yp, &yn)) {
        if (emit(yp, (size_t)yn, nl)) return q_err(fail);
    } else if (y && (y->type == RAY_LIST || y->type == RAY_STR)) {
        int64_t m = q_count(y);
        for (int64_t i = 0; i < m; i++) {
            ray_t* ia = make_i64(i);
            ray_t* it = ray_at_fn(y, ia);
            ray_release(ia);
            if (!it || RAY_IS_ERR(it)) return it ? it : q_err(QE_OOM);
            const char* ip; int64_t in_;
            if (!q_str_text_bytes(it, &ip, &in_)) {
                ray_release(it);
                return q_err(QE_TYPE);
            }
            int rc = emit(ip, (size_t)in_, nl);
            ray_release(it);
            if (rc) return q_err(fail);
        }
    } else if (q_type_elem_tag(y) != -RAY_BOOL)
        return q_err(QE_TYPE);
    return NULL;
}

/* The kind dispatch (q_handles.h contract).  File/fifo before IPC so a
 * filesystem fd never routes to `.ipc.*`; a Phase-1 fifo is a READER, so
 * writing it is a clean 'nyi, not an 'io.  A q handle IS the socket fd
 * (kdb-faithful, >= 3); translate to the poll selector id `.ipc.*` expect.
 * Those primitives are RAY_FN_RESTRICTED and called directly, so re-assert
 * restricted per arm (console handles stay usable under it).  A write "returns
 * itself" (basics/handles.md:37): the applied atom, so `1 x` echoes 1 and an
 * int handle echoes 3i — never a freshly minted atom of some other width. */
static ray_t* echo(ray_t* h, ray_t* bad) {
    if (bad) return bad;
    ray_retain(h);
    return h;
}

/* neg[h]'s payload: a string, or a list of them (basics/handles.md:70-76) */
static int text_lines(ray_t* y) {
    const char* p; int64_t n;
    if (q_str_text_bytes(y, &p, &n) || y->type == RAY_STR) return 1;
    if (y->type != RAY_LIST) return 0;
    for (int64_t i = 0; i < q_count(y); i++)
        if (!q_str_text_bytes(((ray_t**)ray_data(y))[i], &p, &n)) return 0;
    return 1;
}

/* A handle no file or socket holds: the write type-checks, then signals the EBADF the OS gives an unopened fd,
 * touching none (basics/exposed-infrastructure.md:91).  It writes data, so a function or :: is 'type
 * (ref/identity.md:65 3[::], basics/application.md:339 1000/[+]); neg[h] writes lines; () writes nothing
 * (IsItQ 90_enumerated.q:8732) */
static ray_t* unopened_write(ray_t* h, int64_t qh, ray_t* y) {
    if (RAY_IS_NULL(y) || q_eval_apply_is_fn(y) || (qh < 0 && !text_lines(y))) return q_err(QE_TYPE);
    if (y->type == RAY_LIST && q_count(y) == 0) return echo(h, NULL);
    char what[48];
    int  m = snprintf(what, sizeof what, "Cannot write to handle %lld", (long long)qh);
    errno = EBADF;
    return q_err_os(what, (size_t)m);
}

ray_t* q_handles_apply(ray_t* h, ray_t* y) {
    int64_t qh = (h->type == -RAY_I64) ? h->i64 : (int64_t)h->i32;
    if (qh == 1 || qh == -1 || qh == 2 || qh == -2) return echo(h, console_write_h(qh, y));
    if (qh == 0) return q_handles_console_eval(y);
    int64_t afd = (qh == INT64_MIN) ? 0 : (qh < 0 ? -qh : qh);   /* neg h = same fd */
    if (afd >= 3) {
        int hk = q_handles_kind(afd);
        if (hk == Q_HANDLE_FILE) {
            if (ray_eval_get_restricted() || ray_eval_get_blocked()) return q_err(QE_ACCESS);
            /* text and bytes are raw; neg[h] keeps its line law over a list of
             * strings (basics/handles.md:70-76); every other payload is records
             * (kb/logging.md § Log writing) */
            const char* tp; int64_t tn;
            int raw = y && (y->type == RAY_BYTE_ONLY || q_str_text_bytes(y, &tp, &tn) ||
                            (qh < 0 && (y->type == RAY_LIST || y->type == RAY_STR)));
            if (raw) return echo(h, raw_write(qh, y));
            ray_t* oa = q_handles_open_args(afd);           /* borrowed charv path */
            if (!oa) return q_err(QE_TYPE);
            ray_t* p = ray_str((const char*)ray_data(oa),
                               (size_t) q_count(oa));
            if (!p) return q_err(QE_OOM);
            ray_t* bad = q_wirefile_append_path(p, y, (int)afd);
            ray_release(p);
            return echo(h, bad);
        }
        if (hk == Q_HANDLE_FIFO || hk == Q_HANDLE_STREAM) {
            if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
            return q_err(QE_NYI);
        }
        if (hk == Q_HANDLE_PROVIDER) {
            if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
            return q_provider_apply(qh, y);
        }
    }
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    int64_t raw = afd ? ray_ipc_handle_of_fd(afd) : -1;   /* the q handle is the socket fd; 0N names none */
    if (raw < 0) return unopened_write(h, qh, y);
    /* `h[]` waits for the next async message (basics/ipc.md:294-300); `neg[h][]` is the flush (basics/ipc.md:222) */
    if (RAY_IS_NULL(y)) return qh > 0 ? ray_ipc_recv_async(raw) : ray_ipc_flush(raw);
    ray_t* rawh = make_i64(raw);
    ray_t* r    = (qh > 0) ? ray_hsend_fn(rawh, y)   /* sync  */
                           : ray_hpost_fn(rawh, y);  /* async */
    ray_release(rawh);
    return r;
}

/* `-25!(handles;msg)` — the same fd -> selector-id translation as the socket
 * arm above, for every handle up front, so a bad handle anywhere in the list
 * is refused before the kernel writes (a file/fifo/provider fd is not a peer).
 * The doc asks for a vector; an atom is accepted as its 1-vector. */
ray_t* q_handles_broadcast(ray_t* handles, ray_t* msg) {
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    int atom = handles->type == -RAY_I64 || handles->type == -RAY_I32;
    if (!atom && handles->type != RAY_I64 && handles->type != RAY_I32) return q_err(QE_TYPE);
    int64_t  n   = atom ? 1 : q_count(handles);
    if (n < 0 || n > INT64_MAX / (int64_t)sizeof(int64_t)) return q_err(QE_LIMIT);
    int64_t* ids = n ? (int64_t*)malloc((size_t)n * sizeof(int64_t)) : NULL;
    if (n && !ids) return q_err(QE_OOM);
    for (int64_t i = 0; i < n; i++) {
        int64_t fd = atom ? q_type_iatom_val(handles) : q_type_ivec_get(handles, i);
        int     hk = q_handles_kind(fd);
        ids[i] = (hk < 0 || hk == Q_HANDLE_SOCKET) ? ray_ipc_handle_of_fd(fd) : -1;
        if (ids[i] < 0) {
            free(ids);
            char msg[48];
            int  m = snprintf(msg, sizeof msg, "%lld is not an ipc handle", (long long)fd);
            return q_err_from_text(msg, (size_t)m);
        }
    }
    ray_t*    flushed = RAY_NULL_OBJ;   /* `-25!(handles; ::)` flushes them (kdbx/ref/internal.md:288) */
    for (int64_t i = 0; i < n && RAY_IS_NULL(msg) && flushed == RAY_NULL_OBJ; i++) flushed = ray_ipc_flush(ids[i]);
    ray_err_t rc = RAY_IS_NULL(msg) ? RAY_OK : ray_ipc_send_async_many(ids, n, msg);
    free(ids);
    if (rc == RAY_OK) return flushed;
    return q_err(rc == RAY_ERR_IO ? QE_IO : rc == RAY_ERR_OOM ? QE_OOM : rc == RAY_ERR_UTF8 ? QE_UTF8 : QE_TYPE);
}

ray_t* q_handles_deferred(ray_t* y) {
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    if (RAY_IS_NULL(y))
        return ray_ipc_defer_response() == RAY_OK ? RAY_NULL_OBJ : q_err(QE_DOMAIN);
    if (y->type != RAY_LIST || q_count(y) != 3) return q_err(QE_TYPE);
    ray_t* h = ray_list_get(y, 0);
    ray_t* b = ray_list_get(y, 1);
    ray_t* m = ray_list_get(y, 2);
    if (!q_type_is_int_atom(h) || !q_type_is_bool(b)) return q_err(QE_TYPE);
    int64_t fd = q_type_iatom_val(h);
    int     hk = q_handles_kind(fd);
    int64_t id = (fd > 0 && (hk < 0 || hk == Q_HANDLE_SOCKET)) ? ray_ipc_handle_of_fd(fd) : -1;
    if (id < 0) return q_err(QE_DOMAIN);
    ray_t* err = NULL;
    if (q_type_as_i64(b)) {
        const char* tp; int64_t tn;
        if (!q_str_subject_bytes(m, &tp, &tn)) return q_err(QE_TYPE);
        err = q_err_from_text(tp, (size_t)tn);
        m = err;
    }
    ray_err_t rc = ray_ipc_send_deferred(id, m);
    if (err) ray_error_free(err);
    if (rc == RAY_OK) return RAY_NULL_OBJ;
    if (rc == RAY_ERR_RANGE) {   /* kdbx/ref/internal.md:381-386 */
        char msg[64];
        int  n = snprintf(msg, sizeof msg, "Handle %lld was not expecting a response msg", (long long)fd);
        return q_err_from_text(msg, (size_t)n);
    }
    return q_err(rc == RAY_ERR_DOMAIN ? QE_DOMAIN : rc == RAY_ERR_OOM ? QE_OOM : QE_TYPE);
}

static int is_text_atom(ray_t* v) {
    return v && (v->type == -RAY_STR || v->type == RAY_CHARV ||
                 v->type == -RAY_CHARV);
}

enum { SCHEME_NONE, SCHEME_WS, SCHEME_HTTP };
static int sym_scheme(const char* sp, size_t sl) {
    if ((sl >= 6 && memcmp(sp, ":ws://", 6) == 0) || (sl >= 7 && memcmp(sp, ":wss://", 7) == 0))
        return SCHEME_WS;
    return sl && sp[0] == ':' && q_http_client_scheme_is(sp + 1, sl - 1) ? SCHEME_HTTP : SCHEME_NONE;
}

static const char* const PQ_KINDS[] = { NULL, "q", "qfork", "qspawn", "duckdb", "kafka" };

const char* q_handles_pq_kind_name(q_pq_kind k) { return k > Q_PQ_NONE && k < Q_PQ_BAD ? PQ_KINDS[k] : NULL; }

int q_handles_name_ok(const char* p, size_t n) {
    if (!n || !((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z'))) return 0;
    for (size_t i = 1; i < n; i++) {
        char c = p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return 0;
    }
    return 1;
}

q_pq_kind q_handles_pq(const char* s, size_t n, q_pq_parts* parts) {
    if (n < 4 || memcmp(s, ":pq:", 4) != 0) return Q_PQ_NONE;
    int tbl = s[n - 1] == '/';
    size_t e = tbl ? n - 1 : n, i = 4;
    const char* f[3] = { NULL, NULL, NULL };
    size_t fn[3] = { 0, 0, 0 };
    int nf = 0, extra = 0;
    while (i <= e) {                           /* the `:`-separated segments after `:pq:` */
        size_t j = i;
        while (j < e && s[j] != ':') j++;
        if (nf < 3) { f[nf] = s + i; fn[nf] = j - i; nf++; } else extra = 1;
        i = j + 1;
    }
    q_pq_kind kind = Q_PQ_BAD;
    for (int k = Q_PQ_Q; k < Q_PQ_BAD && nf; k++)
        if (strlen(PQ_KINDS[k]) == fn[0] && memcmp(f[0], PQ_KINDS[k], fn[0]) == 0) kind = (q_pq_kind)k;
    if (!parts) return kind;
    *parts = (q_pq_parts){ f[1], fn[1], tbl ? (f[2] ? f[2] : s + e) : NULL, tbl ? fn[2] : 0, 0 };
    parts->ok = kind != Q_PQ_BAD && !extra && nf == (tbl ? 3 : 2) && q_handles_name_ok(f[1], fn[1]) &&
                (!tbl || fn[2]);   /* a table name goes to its provider as written: the provider judges it */
    return kind;
}

ray_t* q_handles_pq_neg(ray_t* x) {
    ray_t* str = x && x->type == -RAY_SYM ? ray_sym_str(x->i64) : NULL;   /* borrowed */
    if (!str) return NULL;
    const char* s = ray_str_ptr(str);
    size_t n = ray_str_len(str);
    q_pq_parts p;
    if (!q_handles_pq(s, n, &p) || !p.alias) return NULL;
    size_t at = (size_t)(p.alias - s);
    int neg = p.alias_n && p.alias[0] == '-';
    size_t m = neg ? n - 1 : n + 1;
    char* out = (char*)malloc(m);
    if (!out) return q_err(QE_OOM);
    memcpy(out, s, at);
    if (neg) memcpy(out + at, s + at + 1, n - at - 1);
    else { out[at] = '-'; memcpy(out + at + 1, s + at, n - at); }
    q_handles_pq(neg ? out : s, neg ? m : n, &p);
    ray_t* r = p.ok ? ray_sym(ray_sym_intern_runtime(out, m)) : NULL;
    free(out);
    return r;
}

/* ---- close -------------------------------------------------------------- */

ray_t* q_handles_close(int64_t qh) {
    int k = q_handles_kind(qh);
    if (k == Q_HANDLE_PROVIDER) return q_provider_close(qh);
    if (k == Q_HANDLE_FILE || k == Q_HANDLE_FIFO || k == Q_HANDLE_STREAM) {
        close((int)qh);
        q_handles_deregister(qh);
        return RAY_NULL_OBJ;
    }
    q_handles_deregister(qh);                 /* drop any socket record (no-op if absent) */
    int64_t id = ray_ipc_handle_of_fd(qh);
    if (id < 0) return RAY_NULL_OBJ;          /* not a live handle — no-op */
    ray_ipc_close_local(id);
    return RAY_NULL_OBJ;
}

/* ---- read1 on a fifo handle --------------------------------------------- */

/* One blocking read of up to `count` bytes.  A fifo blocks for data; an empty
 * read is EOF (all writers closed) — the `.Q.fpn`/`.Q.fps` `while[count b]`
 * loop terminates on it.  No count reads to EOF (read1.md:67).  A member stream
 * gives its next `count` bytes.  Restricted mode refuses (reads the pipe). */
ray_t* q_handles_read1(int64_t fd, ray_t* count) {
    int kind = q_handles_kind(fd);
    if (kind != Q_HANDLE_FIFO && kind != Q_HANDLE_STREAM) return NULL;
    int64_t want = 0;
    if (count && !q_type_strict_i64(count, &want)) return q_err(QE_TYPE);
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    if (kind == Q_HANDLE_STREAM) {
        q_io_stream_t* s = g_recs[find_slot(fd)].stream;
        return want < 0 ? q_err(QE_DOMAIN) : q_io_stream_slice(s, s->pos, count ? want : -1);
    }
    if (want <= 0) want = 65536;
    uint8_t* buf = NULL;
    size_t   n = 0, cap = 0;
    ssize_t  got;
    do {
        if (n + (size_t)want > cap) {
            cap = n + (size_t)want;
            uint8_t* nb = (uint8_t*)realloc(buf, cap);
            if (!nb) { free(buf); return q_err(QE_OOM); }
            buf = nb;
        }
        got = q_io_read_fd((int)fd, buf + n, (size_t)want);
        if (got < 0) { free(buf); return q_err(errno == EINTR ? QE_STOP : QE_IO); }
        n += (size_t)got;
    } while (!count && got > 0);
    ray_t* out = ray_vec_from_raw(RAY_BYTE_ONLY, buf, (int64_t)n);
    free(buf);
    return out;
}

/* ---- the q verbs: hopen / hclose ---------------------------------------
 * (feat/q-ipc-client Phase D; hsym Bundle 2b; moved off ops/q_io.c 2026-07-31.)
 * hopen connects through ray_ipc_connect_desc_over, which takes a
 * "host:port[:user:password]" string + optional connect-timeout.  q `hopen`
 * accepts a long PORT (localhost), a "host:port[:user:pass]" STRING or the
 * equivalent hsym SYMBOL (both with the kdb "::PORT"/":host:port" leading-colon
 * conventions — the leading-`:` scanner lexes `` `::5000 ``/`` `:host:port `` as
 * one colon-bearing symbol, so both surfaces reach hopen_norm_descriptor and
 * share ONE parser), or a 2-list (conn; timeout-ms).  A `:pq:` alias is
 * `(`:pq:<kind>:alias; arg)` or the bare spec (arg `::`) and answers the alias SYM,
 * not an int (q_provider_hopen).  A `:path` / `:fifo://path`
 * descriptor is NOT IPC — hopen_transport routes it to q_handles_open above.
 * `tcps://` is the same connection with TLS run beneath the kdb handshake.
 * DEFERRED (clean 'nyi, not a silent TCP attempt): the transport schemes
 * `unix://` / `unixs://`, which need a transport layer peachq lacks. */

/* Normalize a "host:port[:user:password]" descriptor string (raw name text of a
 * string atom or an hsym symbol) into the form .ipc.open expects.  Applies the
 * kdb leading-colon conventions ("::rest" = localhost, ":rest" = strip one ':'),
 * strips `tcps://` into *tls, and rejects the not-yet-supported transport
 * schemes with a clean 'nyi (so BOTH the string and symbol surfaces decline them
 * the same way, rather than feeding e.g. "unix://5000" into a TCP connect).
 * Owned RAY_STR or error. */
static ray_t* hopen_norm_descriptor(const char* s, size_t n, bool* tls) {
    if (n > 512) return q_err(QE_DOMAIN);
    /* Strip the leading-colon marker: "::rest" localhost, single ":rest" strip 1. */
    const char* rest = s;
    size_t      rn   = n;
    bool        localhost = false;
    if (rn >= 2 && rest[0] == ':' && rest[1] == ':') { rest += 2; rn -= 2; localhost = true; }
    else if (rn >= 1 && rest[0] == ':')              { rest += 1; rn -= 1; }
    if (!localhost && rn >= 7 && memcmp(rest, "tcps://", 7) == 0) { rest += 7; rn -= 7; *tls = true; }
    /* Deferred transports: a "scheme://" prefix after the leading colon(s). */
    static const char* const schemes[] = { "unixs://", "unix://", "fifo://" };
    for (size_t i = 0; i < sizeof schemes / sizeof *schemes; i++) {
        size_t sl = strlen(schemes[i]);
        if (rn >= sl && memcmp(rest, schemes[i], sl) == 0)
            return q_err(QE_NYI);   /* scheme sans "://" */
    }
    if (localhost) {
        char buf[600];
        int m = snprintf(buf, sizeof buf, "127.0.0.1:%.*s", (int)rn, rest);
        if (m <= 0 || m >= (int)sizeof buf)
            return q_err(QE_DOMAIN);
        return ray_str(buf, (size_t)m);
    }
    return ray_str(rest, rn);   /* "host:port[:user:pass]" (host omitted = as-is) */
}

/* Normalize a connection descriptor (long atom, string atom, or hsym symbol)
 * into the "host:port[:user:password]" form .ipc.open expects.  Owned RAY_STR
 * or error. */
static ray_t* hopen_connstr(ray_t* c, bool* tls) {
    if (c && c->type == -RAY_I64) {
        int64_t p = c->i64;
        if (p <= 0 || p > 65535)
            return q_err(QE_DOMAIN);
        char buf[32];
        int m = snprintf(buf, sizeof buf, "127.0.0.1:%lld", (long long)p);
        if (m <= 0 || m >= (int)sizeof buf) return q_err(QE_DOMAIN);
        return ray_str(buf, (size_t)m);
    }
    if (c && c->type == -RAY_STR)
        return hopen_norm_descriptor(ray_str_ptr(c), ray_str_len(c), tls);
    if (c && c->type == -RAY_SYM) {
        /* ray_sym_str returns a BORROWED interned string (table/sym.c) — do NOT
         * release it (that over-releases the sym table's own ref; the
         * q_io_file_path precedent).  hopen_norm_descriptor copies a new atom. */
        ray_t* nm = ray_sym_str(c->i64);
        if (!nm) return q_err(QE_TYPE);
        return hopen_norm_descriptor(ray_str_ptr(nm), ray_str_len(nm), tls);
    }
    return q_err(QE_TYPE);
}

/* Classify a hopen descriptor into a transport (handle-registry Phase 1).  `s`/`n`
 * are the raw descriptor bytes (leading colon conventions intact).  On FILE/FIFO,
 * path and plen receive the filesystem path inside `s`.  IPC covers `::port`,
 * `:host:port[:user:pass]`, a bare `:port`, `tcps://` and the deferred `scheme://`
 * forms (hopen_norm_descriptor rejects those with 'nyi); a `:fifo://path` is a
 * FIFO, a single-colon `fifo:path` a FIFO opened without waiting for a writer,
 * and any other `:path` is a FILE (an archive member among them, read forward). */
enum { HT_IPC = 0, HT_FILE = 1, HT_FIFO = 2, HT_FIFO_NB = 3 };
static int hopen_transport(const char* s, size_t n, const char** path, size_t* plen) {
    *path = s; *plen = n;
    if (n >= 2 && s[0] == ':' && s[1] == ':') return HT_IPC;   /* ::port localhost */
    size_t off = (n >= 1 && s[0] == ':') ? 1 : 0;
    const char* r = s + off;
    size_t      rn = n - off;
    if (rn >= 5 && memcmp(r, "fifo:", 5) == 0) {
        if (rn >= 7 && r[5] == '/' && r[6] == '/') { *path = r + 7; *plen = rn - 7; return HT_FIFO; }
        *path = r + 5; *plen = rn - 5;
        return HT_FIFO_NB;
    }
    static const char* const sch[] = { "unixs://", "unix://", "tcps://" };
    for (size_t i = 0; i < sizeof sch / sizeof *sch; i++)
        if (rn >= strlen(sch[i]) && memcmp(r, sch[i], strlen(sch[i])) == 0) return HT_IPC;
    int alldig = rn > 0;
    for (size_t i = 0; i < rn; i++) if (r[i] < '0' || r[i] > '9') { alldig = 0; break; }
    if (alldig) return HT_IPC;                                 /* bare :port */
    int64_t c1 = -1;
    for (size_t i = 0; i < rn; i++) if (r[i] == ':') { c1 = (int64_t)i; break; }
    if (c1 >= 0) {                                             /* host:PORT[...] iff field2 numeric */
        size_t fs = (size_t)c1 + 1, fe = fs;
        while (fe < rn && r[fe] != ':') fe++;
        int port = fe > fs;
        for (size_t i = fs; i < fe; i++) if (r[i] < '0' || r[i] > '9') { port = 0; break; }
        if (port) return HT_IPC;
    }
    *path = r; *plen = rn;
    return HT_FILE;
}

q_sym_kind q_handles_sym_kind(ray_t* sym) {
    ray_t* s = ray_sym_str(sym->i64);               /* borrowed */
    const char* sp = s ? ray_str_ptr(s) : NULL;
    size_t sl = s ? ray_str_len(s) : 0;
    if (!sl || sp[0] != ':') return Q_SYM_NAME;
    q_pq_parts parts;
    if (q_handles_pq(sp, sl, &parts)) return parts.table ? Q_SYM_PATH : Q_SYM_PROCESS;
    if (sym_scheme(sp, sl) != SCHEME_NONE) return Q_SYM_PROCESS;
    const char* path; size_t plen;
    return hopen_transport(sp, sl, &path, &plen) == HT_IPC ? Q_SYM_PROCESS : Q_SYM_PATH;
}

/* q `hopen y` — connect: an int handle (a `:pq:` alias: its sym).  Restricted connections must not
 * open outbound sockets.  socket_only (a one-shot) refuses a file, fifo or alias descriptor with 'type. */
static ray_t* hopen_wrap_impl(ray_t* x, ray_t* given, bool socket_only);
static ray_t* hopen_conn(ray_t* x, bool socket_only) {
    ray_t* xs = q_str_in(x);            /* charv args -> legacy STR forms */
    ray_t* r = hopen_wrap_impl(xs, x, socket_only);
    ray_release(xs);
    return r;
}
ray_t* q_hopen_wrap(ray_t* x) { return hopen_conn(x, false); }

/* ref/hopen.md:136-151 — connect, sync-apply any payload `h x` takes (owner 2026-08-16), close whatever the answer */
static ray_t* hopen_oneshot(ray_t* conn, ray_t* x) {
    ray_t* h = hopen_conn(conn, true);           /* owned fd handle or error */
    if (!h || RAY_IS_ERR(h)) return h;
    ray_t* r = q_handles_apply(h, x);
    ray_t* c = q_hclose_wrap(h);
    if (c) ray_release(c);
    ray_release(h);
    return r;
}

/* `` `:dir `f `` ≡ get .Q.dd[`:dir;`f]; a symbol vector maps (wp/hdb-analysis/index.md:568) */
static ray_t* dir_read(ray_t* dir, ray_t* s) {
    if (s->type == RAY_SYM) return q_adverb_apply(0 /* `'` each */, dir, NULL, &s, 1);
    ray_t* nm = ray_sym_str(s->i64);                 /* borrowed */
    ray_t* p = nm ? q_io_dir_path(dir, ray_str_ptr(nm), ray_str_len(nm)) : NULL;
    if (!p) return q_err(QE_TYPE);
    ray_t* ps = ray_sym(ray_sym_intern_runtime(ray_str_ptr(p), ray_str_len(p)));
    ray_release(p);
    ray_t* f = q_hsym_wrap(ps);
    ray_release(ps);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_TYPE);
    ray_t* r = q_eval_value_wrap(f);
    ray_release(f);
    return r;
}

/* The `:`-prefixed SYM arm of the same abstraction: protocol dispatch on the
 * descriptor text — ws/wss and http/https clients, a directory read on symbols,
 * else a one-shot sync IPC request: `` `:h:p x `` or the V4.0 `` `::[conn;x] ``.
 * Any other file-path SYM applies only through an opened handle (q_handles_apply's FILE arm). */
ray_t* q_handles_sym_apply(ray_t* head, ray_t** args, int64_t n) {
    ray_t* s = ray_sym_str(head->i64);               /* borrowed */
    const char* sp = ray_str_ptr(s);
    size_t sl = ray_str_len(s);
    if (q_handles_pq(sp, sl, NULL))
        return q_provider_sym_apply(head, args, n);
    int scheme = sym_scheme(sp, sl);
    if (scheme == SCHEME_WS) {
        if (n == 1 && is_text_atom(args[0]))
            return q_ws_client_open(head, args[0]);
        return q_err(QE_TYPE);
    }
    if (scheme == SCHEME_HTTP) {
        if (n == 1 && is_text_atom(args[0]))
            return q_http_client_raw(head, args[0]);
        return q_err(QE_TYPE);
    }
    if (n == 2 && sl == 2 && !memcmp(sp, "::", 2)) return hopen_oneshot(args[0], args[1]);
    if (n == 1 && (args[0]->type == -RAY_SYM || args[0]->type == RAY_SYM)
        && q_handles_sym_kind(head) == Q_SYM_PATH && q_io_names_dir(head))
        return dir_read(head, args[0]);
    if (n == 1) return hopen_oneshot(head, args[0]);
    return q_err(QE_TYPE);
}

/* raw descriptor bytes of a string/hsym conn (borrowed), 0 otherwise.
 * ray_sym_str returns the INTERNED string — never release it. */
static int hopen_conn_text(ray_t* c, const char** ds, size_t* dn) {
    if (c && c->type == -RAY_STR) { *ds = ray_str_ptr(c); *dn = ray_str_len(c); return 1; }
    if (c && c->type == -RAY_SYM) {
        ray_t* s = ray_sym_str(c->i64);
        if (!s) return 0;
        *ds = ray_str_ptr(s); *dn = ray_str_len(s);
        return 1;
    }
    return 0;
}

/* the sym vector `(`:pq:q:srv;`::5000)` collapses to has its head by id, a general list as an item */
q_pq_kind q_handles_pq_of(ray_t* x, const char** s, size_t* n) {
    int64_t cn;
    if (x && x->type == RAY_SYM && q_count(x) >= 1) {
        ray_t* h = ray_sym_str(ray_vec_get_sym_id(x, 0));
        if (!h) return Q_PQ_NONE;
        *s = ray_str_ptr(h); *n = ray_str_len(h);
        return q_handles_pq(*s, *n, NULL);
    }
    if (x && x->type == RAY_LIST && q_count(x) >= 1) x = ((ray_t**)ray_data(x))[0];
    if (hopen_conn_text(x, s, n)) return q_handles_pq(*s, *n, NULL);
    if (!q_str_text_bytes(x, s, &cn)) return Q_PQ_NONE;
    *n = (size_t)cn;
    return q_handles_pq(*s, *n, NULL);
}

/* "host:port[:…]" names this process's live listener: its port, and a host that is an empty host, a loopback name
 * or `.z.h` — or, when the listener is bound to one interface, any host resolving to that address.  IPv6 `::1`
 * has no spelling here: a leading `::` is already localhost. */
static bool hopen_is_self(const char* s, size_t n) {
    uint16_t lp = q_sys_listen_port();
    const char* c = memchr(s, ':', n);
    if (!lp || !c) return false;
    size_t      hn = (size_t)(c - s), rn = n - hn - 1;
    const char* pe = memchr(c + 1, ':', rn);
    size_t      pn = pe ? (size_t)(pe - c - 1) : rn;
    int64_t     port;
    if (!pn || ray_parse_i64(c + 1, pn, &port) != pn || port != lp) return false;
    uint32_t lip = q_sys_listen_ip(), hip;
    if (lip) {
        char   host[600];
        size_t hl = hn ? hn : 9;
        if (hl >= sizeof host) return false;
        memcpy(host, hn ? s : "127.0.0.1", hl);
        host[hl] = '\0';
        return ray_sock_resolve4(host, &hip) == 0 && hip == lip;
    }
    if (hn == 0 || (hn == 9 && (!memcmp(s, "localhost", 9) || !memcmp(s, "127.0.0.1", 9)))) return true;
    ray_t* zh = q_dotz_resolve(ray_sym_intern(".z.h", 4));   /* owned sym atom */
    ray_t* hs = zh ? ray_sym_str(zh->i64) : NULL;             /* borrowed */
    bool   me = hs && ray_str_len(hs) == hn && !memcmp(ray_str_ptr(hs), s, hn);
    if (zh) ray_release(zh);
    return me;
}

/* A failed connect in kdb's classes (basics/errors.md:192,488); the text after the class is ours, the OS clause in
 * kdb's "OS reports:" form (basics/ipc.md:180).  `d` is the normalized descriptor: only its host:port is shown.
 * A TLS-layer failure (-8) is 'conn (kb/ssl.md:296), `why` its class word. */
static ray_t* hopen_fail(int64_t code, const char* why, const char* d, size_t n, int64_t tmo) {
    const char* os = strerror(errno);
    if (code == -7) return q_err(QE_DOMAIN);
    if (code == -8 && why && strcmp(why, "conn")) return q_err_from_text(why, strlen(why));
    q_err_e cls = code == -3 ? QE_ACCESS : code == -5 ? QE_TIMEOUT : code == -8 ? QE_CONN : QE_HOP;
    const char* c = memchr(d, ':', n);
    const char* u = c ? memchr(c + 1, ':', n - (size_t)(c + 1 - d)) : NULL;
    int hp = (int)(u ? (size_t)(u - d) : n);
    ray_t* e = q_err(cls);
    const char* cn = q_err_class(e);
    char buf[800];
    int m = code == -3 ? snprintf(buf, sizeof buf, "%s. %.*s: credentials or handshake rejected", cn, hp, d)
          : code == -5 && tmo ? snprintf(buf, sizeof buf, "%s. %.*s: no reply within %lldms", cn, hp, d, (long long)tmo)
          : code == -5 ? snprintf(buf, sizeof buf, "%s. %.*s: no reply in time", cn, hp, d)
          : code == -6 ? snprintf(buf, sizeof buf, "%s. %.*s: host not found", cn, hp, d)
          : code == -8 ? snprintf(buf, sizeof buf, "%s. %.*s: TLS %s", cn, hp, d, q_tls_last_error())
          : snprintf(buf, sizeof buf, "%s. %.*s. OS reports: %s", cn, hp, d, os);
    ray_t* t = m > 0 ? ray_charv(buf, m < (int)sizeof buf ? m : (int)sizeof buf - 1) : NULL;
    if (t && !RAY_IS_ERR(t)) q_err_put(t);
    return e;
}

static int hopen_tls(ray_sock_t fd, const char* host, void* why) {
    return q_tls_client_start(fd, host, true, (const char**)why);
}

static ray_t* hopen_wrap_impl(ray_t* x, ray_t* given, bool socket_only) {
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    ray_t* conn      = x;
    ray_t* timeout   = NULL;
    ray_t* pair_conn = NULL;   /* owned when a pair was a long VECTOR */
    ray_t* pair_to   = NULL;
    const char* ds; size_t dn;
    if (x && (x->type == RAY_LIST || x->type == RAY_SYM) && q_handles_pq_of(x, &ds, &dn)) {   /* (spec; arg) */
        if (socket_only) return q_err(QE_TYPE);
        if (q_count(x) != 2) return q_err(QE_RANK);
        if (x->type == RAY_LIST) return q_provider_hopen(ds, dn, ((ray_t**)ray_data(given))[1]);
        ray_t* arg = ray_sym(ray_vec_get_sym_id(x, 1));
        ray_t* r = q_provider_hopen(ds, dn, arg);
        ray_release(arg);
        return r;
    }
    if (x && x->type == RAY_LIST && q_count(x) == 2) {   /* (conn; timeout-ms) */
        ray_t** e = (ray_t**)ray_data(x);
        conn = e[0]; timeout = e[1];                     /* borrowed */
    } else if (x && x->type == RAY_I64 && q_count(x) == 2) {
        /* a (port; timeout-ms) pair collapses to a long VECTOR — recover the two atoms */
        pair_conn = ray_i64(ray_vec_get_i64(x, 0));
        pair_to   = ray_i64(ray_vec_get_i64(x, 1));
        conn = pair_conn; timeout = pair_to;
    }
    /* File/FIFO transport (Phase 1): a `:path` / `:fifo://path` descriptor opens a
     * filesystem fd directly, never an IPC socket.  A bare long port / `::port` /
     * `:host:port` classifies IPC and falls through. */
    if (hopen_conn_text(conn, &ds, &dn)) {
        if (q_handles_pq(ds, dn, NULL))
            return socket_only ? q_err(QE_TYPE) : q_provider_hopen(ds, dn, NULL);
        const char* path; size_t plen;
        int ht = hopen_transport(ds, dn, &path, &plen);
        const char* col = ht == HT_FILE ? memchr(path, ':', plen) : NULL;
        bool drive = col == path + 1 && isalpha((unsigned char)path[0]) && plen > 2
                  && (path[2] == '/' || path[2] == '\\');
        if (col && !drive) ht = HT_IPC;   /* a colon marks a process, a drive path aside (kdbx/ref/hopen.md:66) */
        if (ht != HT_IPC) {
            if (pair_conn) ray_release(pair_conn);
            if (pair_to)   ray_release(pair_to);
            if (socket_only)
                return q_err(QE_TYPE);
            if (plen >= 2 && path[0] == 'p' && path[1] == 'q' && (plen == 2 || path[2] == ':'))
                return q_err(QE_DOMAIN);   /* `pq` is the alias namespace, never a file */
            ray_t* member = ht == HT_FILE ? handles_open_stream(path, plen) : NULL;
            return member ? member : q_handles_open(path, plen, ht == HT_FIFO ? 1 : ht == HT_FIFO_NB ? 2 : 0);
        }
    }
    bool tls = false;
    ray_t* cs = hopen_connstr(conn, &tls);             /* owned or error */
    if (!cs || RAY_IS_ERR(cs)) {
        if (pair_conn) ray_release(pair_conn);
        if (pair_to)   ray_release(pair_to);
        return cs;
    }
    int64_t tmo = timeout && timeout->type == -RAY_I64 ? timeout->i64 : 0;
    ray_t* terr = timeout && timeout->type != -RAY_I64 ? q_err(QE_TYPE) : tmo < 0 ? q_err(QE_DOMAIN) : NULL;
    if (terr) {
        ray_release(cs);
        if (pair_conn) ray_release(pair_conn);
        if (pair_to)   ray_release(pair_to);
        return terr;
    }
    /* Own listener: handle 0, no socket, no credential check — a single-threaded server cannot answer its own
     * handshake, and the user means nothing locally (owner 2026-10-03). */
    if (hopen_is_self(ray_str_ptr(cs), ray_str_len(cs))) {
        ray_release(cs);
        if (pair_conn) ray_release(pair_conn);
        if (pair_to)   ray_release(pair_to);
        return make_i32(0);
    }
    /* Snapshot the descriptor for the socket registry BEFORE cs is released (the
     * fd it keys off is only known after the connect + fd translation below). */
    char descbuf[640];
    size_t desclen = ray_str_len(cs);
    if (desclen >= sizeof descbuf) desclen = sizeof descbuf - 1;
    memcpy(descbuf, ray_str_ptr(cs), desclen);
    const char* why = NULL;
    int64_t raw = ray_ipc_connect_desc_over(ray_str_ptr(cs), ray_str_len(cs), tmo > INT_MAX ? INT_MAX : (int)tmo,
                                            tls ? hopen_tls : NULL, &why);
    ray_release(cs);
    if (pair_conn) ray_release(pair_conn);
    if (pair_to)   ray_release(pair_to);
    if (raw < 0) return hopen_fail(raw, why, descbuf, desclen, tmo);
    /* kdb-faithful "true fd" handle model: a q connection handle IS the socket
     * fd (qdocs basics/handles.md — 0 console, 1 stdout, 2 stderr, connections
     * at 3+).  ray_ipc_connect_desc returns the rayfall poll SELECTOR ID (dense, starts
     * at 0); translate it to the connection's socket fd, which is always >= 3
     * (0/1/2 held by the std streams) and thus disjoint from the console-write
     * handles.  handle-apply / hclose translate the fd back to the selector id
     * the .ipc.* primitives expect. */
    int64_t fd = ray_ipc_fd_of_handle(raw);
    if (fd < 0) {
        /* Connection vanished between connect and fd lookup — close the raw
         * selector and surface, rather than hand back a bogus handle. */
        ray_t* rid = make_i64(raw);
        ray_t* cr = ray_hclose_fn(rid);
        ray_release(rid);
        if (cr) ray_release(cr);
        return q_err(QE_IO);
    }
    /* Outbound socket: capture the open-time metadata (redacted descriptor,
     * user).  The Phase-2 byte/msg counters + last-activity live in the frozen
     * read/write path and are NOT captured here. */
    (void)q_handles_register(fd, Q_HANDLE_SOCKET, 1, descbuf, desclen);  /* best-effort: the socket works via the IPC path regardless */
    return make_i32((int32_t)fd);
}

/* Does x name a connection — an atom, a string, a `:`-led symbol list, or a list led by a handle ((handle;timeout),
 * (alias;port;timeout))? */
static int conn_shaped(ray_t* x) {
    if (!x) return 0;
    if (x->type < 0 || x->type == RAY_CHARV) return 1;
    if (x->type == RAY_SYM && q_count(x) > 0) {
        ray_t* s = ray_sym_str(ray_vec_get_sym_id(x, 0));   /* borrowed */
        return s && ray_str_len(s) > 0 && ray_str_ptr(s)[0] == ':';
    }
    if (x->type == RAY_LIST && q_count(x) > 0) {
        ray_t* h = ((ray_t**)ray_data(x))[0];
        return h && (h->type == -RAY_SYM || h->type == -RAY_STR || h->type == RAY_CHARV);
    }
    return 0;
}

/* `<:` and `>:` are hopen and hclose (basics/funsql.md:908, `.q?(<:;>:)` is `hopen`hclose`), and grade a list that
 * names no connection — the same page's sort phrase `,(<:;`price)` */
ray_t* q_hopen_grade_wrap(ray_t* x) { return conn_shaped(x) ? q_hopen_wrap(x) : q_iasc_wrap(x); }
ray_t* q_hclose_grade_wrap(ray_t* x) { return x && x->type < 0 ? q_hclose_wrap(x) : q_idesc_wrap(x); }

/* q `hclose h` — validate the handle, then delegate the file/fifo-vs-IPC
 * dispatch to this file's q_handles_close; a SYM is a `:pq:` alias
 * (what hopen `:pq:<kind>:alias` answers).  Restricted connections are refused, matching
 * hopen / the handle-apply path. */
ray_t* q_hclose_wrap(ray_t* x) {
    if (ray_eval_get_restricted()) return q_err(QE_ACCESS);
    if (x && x->type == -RAY_SYM) return q_provider_close_sym(x);
    int64_t qh;
    if (!q_type_strict_i64(x, &qh) || RAY_ATOM_IS_NULL(x) || qh <= 0)
        return q_err(QE_TYPE);
    return q_handles_close(qh);
}
