/* q_fmt — the q-style value formatter (q_fmt.h); non-q shapes -> ray_fmt. */
#include "qlang/q_count.h"
#include "qlang/q_fmt.h"
#include "qlang/q_console.h"
#include "qlang/base/q_classic.h"
#include "qlang/q_registry.h" /* q_registry_list_value — hidden literal head */
#include "qlang/q_builtins.h" /* q_type_is_fn — a lone function item prints bare */
#include "qlang/base/q_calendar.h" /* q_calendar_days_from_civil — date display domain */
#include "qlang/base/q_type.h" /* q_type_char — a sentinel run's one type letter */
#include "qlang/base/q_err.h" /* QE_WSFULL — the allocating krepr's one failure */
#include "qlang/q_registry_internal.h" /* q_type_qname — the guarded type-name home */
#include "qlang/parse/q_parse_internal.h" /* ADVERB_NAMES — the one adverb-spelling table */
#include "qlang/eval/q_eval.h" /* carrier read-out accessors — RAY_QFN display;
                                * q_eval_apply_concrete — the display boundary force */
#include "qlang/eval/q_view.h" /* q_view_text — a view displays as its text */
#include "qlang/io/q_splay.h"  /* an unresolved flip displays as its k-form */
#include "qlang/io/q_provider.h" /* a provider carrier displays as provider truth */
#include "lang/format.h"   /* ray_fmt */
#include "lang/eval.h"     /* ray_at_fn — dict/table element access */
#include "lang/env.h"      /* ray_fn_unary — the .pq.c.facts native */
#include "qlang/q_env.h"   /* q_env_bind_native — the .pq.c.facts native */
#include "lang/internal.h" /* is_collection — THE boxed-list-or-typed-vector predicate */
#include "ops/hash.h"    /* ray_hash_bytes — pipe digest distinct keys */
#include "core/types.h"  /* ray_elem_size — pipe digest */

#include "table/sym.h"     /* ray_sym_vec_cell — resolve a sym-vector cell */
#include "core/platform.h" /* RAY_TLS — per-thread render scratch */
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdbool.h>
#include <math.h>

/* `\P n` float precision (default 7, 0=max 17); writer q_sys.c h_P, reader q_fmt_float. */
#define Q_PRINT_PREC_DEFAULT 7
static int g_print_prec = Q_PRINT_PREC_DEFAULT;

void q_fmt_set_prec(int p) { g_print_prec = p; }
int  q_fmt_prec(void)      { return g_print_prec; }

/* Name-ref syms of these chars print bare (kdb `(/;+)`, basics/parsetrees.md). */
static const char Q_VERBS[] = ":+-*%!&|<>=~,^#_$?@./\\'";

static int sym_bare(const char* nm, size_t l) {
    if (l == 1 && nm[0] && strchr(Q_VERBS, nm[0])) return 1;
    if (l == 2 && nm[1] == ':' && nm[0] && strchr(Q_VERBS, nm[0])) return 1;
    if (l == 3 && nm[2] == ':' && ((nm[0] == '<' && (nm[1] == '>' || nm[1] == '=')) || (nm[0] == '>' && nm[1] == '=')))
        return 1;
    return 0;
}

/* ---- console emitter (qe_*): THE single write path.  q_fmt = plain target;
 * q_fmt_console = the one CLIP-armed target with the `\c rows cols` rule
 * (2026-07-13 golden spec): width — over cols-1 keeps cols-3 chars + `..`
 * (fixed-column, type-blind); height — over rows-2 lines shows rows-3 + a
 * bare `..` row.  All clip logic is in qe_putc/qe_flush_line; early exits
 * are OPTIONAL (overflow is counted-then-swallowed); only the OUTERMOST
 * console render clips. */

typedef struct {
    char*  buf;   /* caller-owned output buffer (NUL-terminated throughout) */
    size_t cap;   /* total bytes incl. the NUL */
    size_t pos;   /* write position */
    int    clip;  /* 1 = the (single) `\c`-armed console target */
    int    trunc; /* bytes were dropped for want of room in THIS buffer (never the `\c` clip,
                   * which shows itself as `..`); per-target, so a nested render into its own
                   * staging array cannot make the caller's buffer look short */
} qe_tgt;

#define QE_MAX 128
static RAY_TLS qe_tgt g_qe[QE_MAX];   /* render scratch is per thread: a peach worker renders too */
static RAY_TLS int    g_qe_n;          /* stack depth; deeper-than-QE_MAX renders empty */
static RAY_TLS qe_tgt g_qe_void;       /* overflow sink (buf NULL — all writes no-op) */

static RAY_TLS struct {
    int32_t rows, cols;   /* live `\c` size (already clamped to [10,2000]) */
    int32_t nlines;       /* completed (flushed) display lines */
    int     stop;         /* height cap decided — swallow everything else */
    char*   line;         /* physical prefix of the current line (<= cols): line0, grown on the heap past it */
    size_t  lcap;
    char    line0[2048];
    size_t  llen;         /* buffered physical chars (<= cols) */
    size_t  llog;         /* LOGICAL chars on the line, incl. swallowed overflow */
} g_clip;
static RAY_TLS int g_clip_active;

static qe_tgt* qe_top(void) {
    return (g_qe_n > 0 && g_qe_n <= QE_MAX) ? &g_qe[g_qe_n - 1] : &g_qe_void;
}

static void qe_push(char* buf, size_t cap, int clip) {
    g_qe_n++;
    if (g_qe_n > QE_MAX) return;               /* absurd nesting: render empty */
    qe_tgt* t = &g_qe[g_qe_n - 1];
    t->buf = buf; t->cap = cap; t->pos = 0; t->clip = clip; t->trunc = 0;
    if (buf && cap > 0) buf[0] = '\0';
}

static void qe_raw(qe_tgt* t, const char* s, size_t n) {
    if (!t->buf || t->cap == 0) return;
    size_t avail = t->cap - 1 - t->pos;
    if (n > avail) { n = avail; t->trunc = 1; }
    memcpy(t->buf + t->pos, s, n);
    t->pos += n;
    t->buf[t->pos] = '\0';
}

static void qe_flush_line(qe_tgt* t) {
    if (g_clip.llog > (size_t)(g_clip.cols - 1)) {
        qe_raw(t, g_clip.line, (size_t)(g_clip.cols - 3));
        qe_raw(t, "..", 2);
    } else {
        qe_raw(t, g_clip.line, g_clip.llen);
    }
    g_clip.llen = g_clip.llog = 0;
}

static int qe_line_grow(qe_tgt* t) {
    char* nl = g_clip.line == g_clip.line0 ? malloc(g_clip.lcap * 2) : realloc(g_clip.line, g_clip.lcap * 2);
    if (!nl) { t->trunc = 1; g_clip.stop = 1; return 0; }   /* stop: a flush would read past the short line */
    if (g_clip.line == g_clip.line0) memcpy(nl, g_clip.line0, g_clip.lcap);
    g_clip.line = nl;
    g_clip.lcap *= 2;
    return 1;
}

static void qe_putc(char c) {
    qe_tgt* t = qe_top();
    if (!t->clip) {
        if (t->buf && t->pos + 1 < t->cap) {
            t->buf[t->pos++] = c;
            t->buf[t->pos] = '\0';
        } else if (t->buf) t->trunc = 1;
        return;
    }
    if (g_clip.stop) return;
    if (c == '\n') {
        if (g_clip.nlines + 1 >= g_clip.rows - 2) {
            /* output never ends in '\n', so more follows: this line becomes `..` */
            g_clip.llen = g_clip.llog = 0;
            qe_raw(t, "..", 2);
            g_clip.stop = 1;
            return;
        }
        qe_flush_line(t);
        qe_raw(t, "\n", 1);
        g_clip.nlines++;
        return;
    }
    g_clip.llog++;
    if (g_clip.llen < (size_t)g_clip.cols && (g_clip.llen < g_clip.lcap || qe_line_grow(t)))
        g_clip.line[g_clip.llen++] = c;
}

static void qe_putn(const char* s, size_t n) {
    qe_tgt* t = qe_top();
    if (!t->clip) { qe_raw(t, s, n); return; }
    for (size_t i = 0; i < n && !g_clip.stop; i++) qe_putc(s[i]);
}

static void qe_puts(const char* s) { qe_putn(s, strlen(s)); }

static void qe_printf(const char* fmt, ...) {
    char tmp[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof tmp) n = sizeof tmp - 1;
    qe_putn(tmp, (size_t)n);
}

/* Fits? unclipped: whole-token buffer guard; clipped: only the height stop.  A refusal here
 * SKIPS a whole token, so it must be reported: it leaves slack, and a caller that grew the
 * buffer by comparing rendered lengths would read that as "the display fit". */
static int qe_fits(size_t need) {
    qe_tgt* t = qe_top();
    if (t->clip) return !g_clip.stop;
    if (t->buf && t->pos + need + 1 <= t->cap) return 1;
    if (t->buf) t->trunc = 1;
    return 0;
}

/* qe_done: height cap hit; qe_line_done: line over width, or an unclipped sink full. */
static int qe_done(void) {
    qe_tgt* t = qe_top();
    return t->clip && g_clip.stop;
}
static int qe_line_done(void) {
    qe_tgt* t = qe_top();
    if (!t->clip) return t->trunc;
    return g_clip.stop || g_clip.llog > (size_t)(g_clip.cols - 1);
}

static void qe_pad(const char* s, int w) {
    int l = (int)strlen(s);
    for (int i = 0; i < w; i++) qe_putc(i < l ? s[i] : ' ');
}

static void qe_pop(void) {
    if (g_qe_n > QE_MAX) { g_qe_n--; return; }
    qe_tgt* t = qe_top();
    if (t->clip && !g_clip.stop) qe_flush_line(t);   /* pending last line */
    g_qe_n--;
}

/* Clip-armed row budget for column sizing (spec §1.4); 0 = all rows. */
static int64_t qe_clip_rows(void) {
    qe_tgt* t = qe_top();
    return t->clip ? (int64_t)g_clip.rows : 0;
}

static int64_t qe_clip_cols(void) {
    qe_tgt* t = qe_top();
    return t->clip ? (int64_t)g_clip.cols : 0;
}

/* Sym atom: verb/null name-refs bare, else backticked; a DATA sym (Q_ATTR_QUOTED) never bare. */
static void qe_sym(ray_t* val) {
    ray_t* s = ray_sym_str(val->i64);
    const char* nm = ray_str_ptr(s);
    size_t l = ray_str_len(s);
    int bare = sym_bare(nm, l) && !(val->attrs & 0x20 /* Q_ATTR_QUOTED */);
    if (!bare) qe_putc('`');
    qe_putn(nm, l);
    ray_release(s);
}

static void qe_ray_fallback(ray_t* val) {
    ray_t* s = ray_fmt(val, 0);
    if (s && !RAY_IS_ERR(s) && s->type == -RAY_STR)
        qe_putn(ray_str_ptr(s), ray_str_len(s));
    if (s && !RAY_IS_ERR(s)) ray_release(s);
}

static void ray_fallback(ray_t* val, char* buf, size_t bufsz) {
    ray_t* s = ray_fmt(val, 0);
    if (s && !RAY_IS_ERR(s) && s->type == -RAY_STR) {
        size_t n = ray_str_len(s);
        if (n >= bufsz) n = bufsz - 1;
        memcpy(buf, ray_str_ptr(s), n);
        buf[n] = '\0';
    }
    if (s && !RAY_IS_ERR(s)) ray_release(s);
}

void q_fmt(ray_t* val, char* buf, size_t bufsz);   /* fwd */
void q_fmt_krepr(ray_t* val, char* buf, size_t bufsz);   /* fwd (impl at EOF) */
static size_t char_esc(unsigned char ch, char out[8]);   /* fwd — fmt_dict_elem shares it */
static int elem_tok(ray_t* a, char* out, size_t n);      /* fwd — THE cell law, defined below */
static int col_uniform_type(ray_t* col, int64_t nr);     /* fwd — the gate on elem_tok */

/* A token that fills its buffer is read as a cut one; an exact fit costs the caller one retry. */
static int tok_filled(const char* out, size_t n) { return strlen(out) + 1 >= n; }

/* Tables: every cell, the last column's too, pads to its column width, so each line is as wide as its dashed rule;
 * keyed tables put key columns left of `|`. */

#define QF_MAXCOL 64
#define QF_CELL   256   /* a cell's stack stage; a wider cell grows on the heap */
#define QF_TOK    64    /* no number, temporal or guid token is longer: a render that ran out of room stops within this */

/* Growth cap: 16 MiB of rendered text.  A `\c`-armed display cannot approach it (rows*cols is
 * capped at 2000*2000), so it binds only the deliberately unclipped paths. */
#define FMT_GROW_MAX (1u << 24)

/* A cell's staging text.  Only the `\c` clip may cut a cell, and it says so with `..` (peachq-org/peachq#119), so the
 * stage grows while the render reports dropped bytes: to the visible line when one is set (cols; a cell that wide
 * already forces the `..`), else whole.  `lost` = bytes dropped that nothing will mark, which the caller reports. */
typedef struct { char* s; size_t cap, lim; int lost; char st[QF_CELL]; } qcell;

static void qcell_init(qcell* b, int64_t cols) {
    b->s = b->st; b->cap = sizeof b->st; b->lost = 0; b->st[0] = '\0';
    b->lim = (cols > 0 && cols + QF_TOK < FMT_GROW_MAX) ? (size_t)cols + QF_TOK : FMT_GROW_MAX;
}

static void qcell_done(qcell* b, int* trunc) {
    if (b->lost && trunc) *trunc = 1;
    if (b->s != b->st) free(b->s);
}

static int qcell_reserve(qcell* b, size_t need) {
    if (need <= b->cap) return 1;
    char* nb = need <= FMT_GROW_MAX ? malloc(need) : NULL;
    if (!nb) { b->lost = 1; return 0; }
    if (b->s != b->st) free(b->s);
    b->s = nb; b->cap = need; nb[0] = '\0';
    return 1;
}

/* After a cut render: 1 = wider, render again. */
static int qcell_grow(qcell* b) {
    if (b->cap < b->lim) return qcell_reserve(b, b->cap * 2 < b->lim ? b->cap * 2 : b->lim);
    if (b->lim == FMT_GROW_MAX) b->lost = 1;
    return 0;
}

static void fmt_into(ray_t* val, char* buf, size_t bufsz, int* trunc);         /* fwd */
static void fmt_krepr_into(ray_t* val, char* buf, size_t bufsz, int* trunc);   /* fwd */

/* THE inline-cell law (ref/trim.md, ref/dotq.md:1655): a dict row, a table
 * cell and a list-row cell are ELEMENTS, and an element renders single-line —
 * every NON-ATOM via the k-repr renderer, never the top-level layout.  Non-zero = cut for want of room. */
static int fmt_elem_inline(ray_t* e, char* out, size_t cap) {
    int cut = 0;
    if (e && !RAY_IS_ERR(e) && !ray_is_atom(e)) fmt_krepr_into(e, out, cap, &cut);
    else fmt_into(e, out, cap, &cut);
    return cut;
}

/* Uniformly-singleton nested column collapses (`1| 10`); mixed keeps `,50`. */
static int col_uniform_singleton(ray_t* col, int64_t nr) {
    if (!col || col->type != RAY_LIST) return 0;
    int64_t n = q_count(col) < nr ? q_count(col) : nr;
    if (n == 0) return 0;
    ray_t** e = (ray_t**)ray_data(col);
    for (int64_t i = 0; i < n; i++) {
        ray_t* c = e[i];
        if (!c || c->type == -RAY_STR || ray_is_atom(c)) return 0;
        if (!(ray_is_vec(c) || c->type == RAY_LIST) || q_count(c) != 1) return 0;
    }
    return 1;
}

/* A column's facts over its first nr rows, the rows the display prints: asked ONCE per column, never per cell, so
 * drawing r rows of an n-row table costs r (owner 2026-12-08).  An empty-list cell is a gap only in a column of
 * nothing else (peachq#101's all-() column; a kdb .Q.s golden prints () beside other values). */
enum { CELL_GAP_EMPTY = 1, CELL_TYPED = 2, CELL_SINGLETON = 4 };
static int cell_facts(ray_t* col, int64_t nr) {
    int f = (col_uniform_type(col, nr) ? CELL_TYPED : 0) | (col_uniform_singleton(col, nr) ? CELL_SINGLETON : 0);
    if (!col || col->type != RAY_LIST) return f;
    int64_t n = q_count(col) < nr ? q_count(col) : nr;
    ray_t** e = (ray_t**)ray_data(col);
    for (int64_t i = 0; i < n; i++)
        if (!q_type_is_empty_list(e[i])) return f;
    return f | CELL_GAP_EMPTY;
}

/* THE cell renderer — table, keyed table, dict and aligned row.  A cell shows as a gap when it is a typed null
 * (ref/lj.md, ref/log.md:50-52), or an empty general list `()` under CELL_GAP_EMPTY; a general list keeps its token,
 * and so does the generic null `::` in any cell (owner witness 2026-10-08).  A cell sheds the suffix only where the
 * CONTAINER names the type (CELL_TYPED, the `col_uniform_type` gate the dict rows use), and its enlist comma only in
 * a column of one-item lists (CELL_SINGLETON).  `facts` is cell_facts of the COLUMN. */
static int cell_into(ray_t* col, int64_t row, int facts, char* out, size_t outsz) {
    out[0] = '\0';
    if (col && col->type == -RAY_STR) {     /* char-column shim: bare char */
        size_t l = ray_str_len(col);
        if (row >= 0 && (size_t)row < l && outsz > 1) {
            out[0] = ray_str_ptr(col)[row];
            out[1] = '\0';
        }
        return 0;
    }
    if (col && col->type == RAY_CHARV) {    /* char column: bare char cell */
        if (row >= 0 && row < q_count(col) && outsz > 1) {
            out[0] = ((const char*)ray_data(col))[row];
            out[1] = '\0';
        }
        return 0;
    }
    if (col && col->type == RAY_ENUM) {     /* enum cell by DOMAIN SHAPE (R5):
                                             * value-list domain -> resolved
                                             * value; reference/unbound -> the
                                             * raw position */
        if (row < 0 || row >= q_count(col)) return 0;
        int64_t p = ((const int64_t*)ray_data(col))[row];
        if (p == NULL_I64) return 0;        /* null position: gap, like a null cell */
        int cut = 0;
        ray_t* e1 = q_enum_stamp(ray_i64(p), q_enum_domain(col));
        ray_t* s = (e1 && !RAY_IS_ERR(e1)) ? q_enum_resolve(e1) : NULL;
        if (e1 && !RAY_IS_ERR(e1)) ray_release(e1);
        else if (e1) ray_error_free(e1);
        if (s && RAY_IS_ERR(s)) { ray_error_free(s); s = NULL; }
        if (s) {
            if (s->type == -RAY_SYM) {      /* bare sym; other key types (an
                                             * int-keyed FK domain) render as
                                             * their value */
                ray_t* nm = ray_sym_str(s->i64);
                if (nm) {
                    cut = (size_t)snprintf(out, outsz, "%.*s", (int)ray_str_len(nm), ray_str_ptr(nm)) >= outsz;
                    ray_release(nm);
                }
            } else
                cut = fmt_elem_inline(s, out, outsz);
            ray_release(s);
        } else
            snprintf(out, outsz, "%lld", (long long)p);
        return cut;
    }
    ray_t* ia = ray_i64(row);
    ray_t* c  = ray_at_fn(col, ia);
    ray_release(ia);
    if (!c || RAY_IS_ERR(c)) { if (c) ray_release(c); return 0; }
    if ((facts & CELL_GAP_EMPTY) && q_type_is_empty_list(c)) {
        ray_release(c);
        return 0;
    }
    if (ray_is_atom(c) && c->type != -RAY_STR &&
        c->type != -RAY_SYM && !Q_IS_GENERIC_NULL(c) && RAY_ATOM_IS_NULL(c)) {
        ray_release(c);
        return 0;
    }
    int cut;
    if ((facts & CELL_TYPED) && elem_tok(c, out, outsz)) cut = tok_filled(out, outsz);
    else {
        cut = fmt_elem_inline(c, out, outsz);
        if (out[0] == ',' && (facts & CELL_SINGLETON))
            memmove(out, out + 1, strlen(out));
    }
    ray_release(c);
    return cut;
}

/* The cell whole, or as wide as b may get. */
static const char* cell_text(ray_t* col, int64_t row, int facts, qcell* b) {
    while (cell_into(col, row, facts, b->s, b->cap) && qcell_grow(b)) {}
    return b->s;
}

/* One side of a table-sided dict: a table is its columns, any other list is ONE headerless column. */
static int64_t side_ncols(ray_t* x) { return x->type == RAY_TABLE ? ray_table_ncols(x) : 1; }
static ray_t* side_col(ray_t* x, int64_t c) { return x->type == RAY_TABLE ? ray_table_get_col_idx(x, c) : x; }

static void side_name(ray_t* x, int64_t c, qcell* b) {
    ray_t* s = x->type == RAY_TABLE ? ray_sym_str(ray_table_col_name(x, c)) : NULL;
    size_t l = s ? ray_str_len(s) : 0;
    if (!qcell_reserve(b, l + 1)) l = 0;
    if (l) memcpy(b->s, ray_str_ptr(s), l);
    b->s[l] = '\0';
    if (s) ray_release(s);
}

/* A dict with a table on either side displays as a table (ref/exec.md:80, :88). */
static int dict_is_tabular(ray_t* val) {
    if (!val || val->type != RAY_DICT) return 0;
    ray_t* k = ray_dict_keys(val);
    ray_t* v = ray_dict_vals(val);
    return (q_type_is_table(k) || q_type_is_table(v)) && q_type_is_iter(k) && q_type_is_iter(v);
}

/* A list of cells that is itself a matrix: its first n cells laid out as lines, else `line` is NULL and cells render
 * alone. */
typedef struct { int64_t n; char** line; int facts; } col_mx;

static int is_matrix(ray_t** e, int64_t n);        /* fwd */
static char** matrix_lines(ray_t** e, int64_t nr);  /* fwd */

/* Lays out col's first nr cells, judged by those cells alone.  A table column aligns simple vectors only; `boxed`
 * admits general-list cells (a dict's value rows, a list's own items). */
static void col_mx_init(col_mx* m, ray_t* col, int64_t nr, int boxed) {
    m->n = 0; m->line = NULL; m->facts = cell_facts(col, nr);
    int64_t n = col && col->type == RAY_LIST ? q_count(col) : 0;
    if (n > nr) n = nr;
    ray_t** e = n > 0 ? (ray_t**)ray_data(col) : NULL;
    for (int64_t i = 0; i < n && !boxed; i++)
        if (!e[i] || e[i]->type <= 0 || e[i]->type == RAY_LIST) return;
    if (!e || !is_matrix(e, n)) return;
    m->line = matrix_lines(e, n);
    if (m->line) m->n = n;
}

static void col_mx_free(col_mx* m, int64_t nc) {
    for (int64_t c = 0; c < nc; c++) {
        for (int64_t r = 0; r < m[c].n; r++) free(m[c].line[r]);
        free(m[c].line);
    }
}

/* A table cell and a dict's value row end at their last character; only a list's own lines keep the padding. */
static void col_mx_trim(col_mx* m) {
    for (int64_t r = 0; r < m->n; r++)
        for (size_t l = strlen(m->line[r]); l && m->line[r][l - 1] == ' ';) m->line[r][--l] = '\0';
}

/* A cell past the laid-out lines is past what the page or the line shows. */
static const char* col_cell(ray_t* col, const col_mx* m, int64_t r, qcell* b) {
    if (!m->line) return cell_text(col, r, m->facts, b);
    return r < m->n ? m->line[r] : "";
}

/* Sizes nc columns over nr rows and stages their names in hdr[0..nc), which table_grid_done frees. */
static void table_widths(ray_t* tbl, int64_t nc, int64_t nr, int* widths, qcell* hdr, col_mx* mx) {
    qcell cb;
    qcell_init(&cb, qe_clip_cols());
    for (int64_t c = 0; c < nc; c++) {
        qcell_init(&hdr[c], 0);
        side_name(tbl, c, &hdr[c]);
        int w = (int)strlen(hdr[c].s);
        ray_t* col = side_col(tbl, c);
        col_mx_init(&mx[c], col, nr, 0);
        col_mx_trim(&mx[c]);
        for (int64_t r = 0; r < nr; r++) {
            int l = (int)strlen(col_cell(col, &mx[c], r, &cb)); if (l > w) w = l;
        }
        widths[c] = w;
    }
    qcell_done(&cb, &qe_top()->trunc);
}

static void table_grid(int64_t nc, const int* widths, const qcell* hdr) {
    for (int64_t c = 0; c < nc; c++) {
        if (c) qe_putc(' ');
        qe_pad(hdr[c].s, widths[c]);
    }
}

static void table_grid_done(qcell* hdr, col_mx* mx, int64_t nc) {
    for (int64_t c = 0; c < nc; c++) qcell_done(&hdr[c], &qe_top()->trunc);
    col_mx_free(mx, nc);
}

static void grid_cells(ray_t* t, int64_t nc, const int* w, const col_mx* mx, int64_t r, qcell* cb) {
    for (int64_t c = 0; c < nc; c++) {
        if (c) qe_putc(' ');
        qe_pad(col_cell(side_col(t, c), &mx[c], r, cb), w[c]);
    }
}

static void grid_rule(int64_t nc, const int* w) {
    int total = (int)(nc - 1);
    for (int64_t c = 0; c < nc; c++) total += w[c];
    for (int i = 0; i < total; i++) qe_putc('-');
}

static int64_t size_rows(int64_t nr) {
    int64_t cr = qe_clip_rows();
    return (cr && cr < nr) ? cr : nr;
}

static void q_fmt_table(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    int64_t nr = q_count(tbl);
    if (nc <= 0) { qe_puts("+`!()"); return; }   /* empty schema */
    if (nc > QF_MAXCOL) nc = QF_MAXCOL;
    int  widths[QF_MAXCOL];
    qcell hdr[QF_MAXCOL], cb;
    col_mx mx[QF_MAXCOL];
    table_widths(tbl, nc, size_rows(nr), widths, hdr, mx);

    table_grid(nc, widths, hdr);
    qe_putc('\n');
    grid_rule(nc, widths);
    if (nr) qe_putc('\n');
    qcell_init(&cb, qe_clip_cols());
    for (int64_t r = 0; r < nr; r++) {
        grid_cells(tbl, nc, widths, mx, r, &cb);
        if (r + 1 < nr) qe_putc('\n');
        if (qe_done()) break;                    /* height cap hit — early exit */
    }
    qcell_done(&cb, &qe_top()->trunc);
    table_grid_done(hdr, mx, nc);
}

static void fmt_keyed(ray_t* kt, ray_t* vt) {
    int64_t knc = side_ncols(kt), knr = q_count(kt);
    int64_t vnc = side_ncols(vt), vnr = q_count(vt);
    int64_t nr  = knr < vnr ? knr : vnr;
    if (knc > QF_MAXCOL) knc = QF_MAXCOL;
    if (vnc > QF_MAXCOL) vnc = QF_MAXCOL;
    int  kw[QF_MAXCOL], vw[QF_MAXCOL];
    qcell kh[QF_MAXCOL], vh[QF_MAXCOL], cb;
    col_mx km[QF_MAXCOL], vm[QF_MAXCOL];
    table_widths(kt, knc, size_rows(nr), kw, kh, km);
    table_widths(vt, vnc, size_rows(nr), vw, vh, vm);

    table_grid(knc, kw, kh);
    qe_putc('|'); qe_putc(' ');
    table_grid(vnc, vw, vh);
    qe_putc('\n');
    grid_rule(knc, kw);
    qe_putc('|'); qe_putc(' ');
    grid_rule(vnc, vw);
    if (nr) qe_putc('\n');
    qcell_init(&cb, qe_clip_cols());
    for (int64_t r = 0; r < nr; r++) {
        grid_cells(kt, knc, kw, km, r, &cb);
        qe_putc('|'); qe_putc(' ');
        grid_cells(vt, vnc, vw, vm, r, &cb);
        if (r + 1 < nr) qe_putc('\n');
        if (qe_done()) break;                    /* height cap hit — early exit */
    }
    qcell_done(&cb, &qe_top()->trunc);
    table_grid_done(kh, km, knc);
    table_grid_done(vh, vm, vnc);
}

/* Integer-backed sentinels (kdb datatypes table): MIN->0N, MAX->0W, -MAX->-0W, + suffix (0=bare). */
static int sentinel_tok(int64_t v, int width, char suffix, char* out, size_t n) {
    int64_t vmax = (width == 2) ? INT16_MAX : (width == 4) ? INT32_MAX : INT64_MAX;
    const char* base = (v == -vmax - 1) ? "0N"
                     : (v == vmax)      ? "0W"
                     : (v == -vmax)     ? "-0W" : NULL;
    if (!base) return 0;
    char sfx[2] = { suffix, '\0' };
    snprintf(out, n, "%s%s", base, sfx);
    return 1;
}

static void int_tok(int64_t v, int width, char suffix, char* out, size_t n) {
    if (sentinel_tok(v, width, suffix, out, n)) return;
    char sfx[2] = { suffix, '\0' };
    snprintf(out, n, "%lld%s", (long long)v, sfx);
}

/* Float token: NaN->0n/0Ne, ±inf->0w/-0w (0we/-0we for reals — the display
 * form, datatypes/real.qcmd); wholes within `\P` print integral (`5`), past
 * the horizon exponent-form (timespan.qcmd:162 pins 3e+11); else %.*g.  The
 * 10^prec horizon must be EXACT powers of 10 (pow() drift would move the
 * `\P 7` boundary off 1e7). */
void q_fmt_float(double v, int f32, char* out, size_t n) {
    if (isnan(v)) { snprintf(out, n, f32 ? "0Ne" : "0n"); return; }
    if (isinf(v)) {
        snprintf(out, n, "%s%s", v < 0 ? "-0w" : "0w", f32 ? "e" : "");
        return;
    }
    int prec = g_print_prec ? g_print_prec : 17;
    static const double POW10[18] = {
        1e0,1e1,1e2,1e3,1e4,1e5,1e6,1e7,1e8,1e9,
        1e10,1e11,1e12,1e13,1e14,1e15,1e16,1e17 };
    double horizon = POW10[prec < 0 ? 0 : prec > 17 ? 17 : prec];
    if (isfinite(v) && v == floor(v) && v > -horizon && v < horizon) {
        snprintf(out, n, "%lld%s", (long long)v, f32 ? "e" : "");
        return;
    }
    char mag[64];
    snprintf(mag, sizeof mag, "%.*g", prec, v);
    snprintf(out, n, "%.48s%s", mag, f32 ? "e" : "");
}

/* The DISPLAY float token: q_fmt_float, plus the sign of a negative zero (`-0f`, `-0 1f`, `-0e`: q 5's console in
 * kdb-q-ext-vscode test/fixtures/corpus.ipc.json:149-150,161).  The bits are read, since the release build compiles
 * with -fno-signed-zeros; `string` keeps q_fmt_float's unsigned "0". */
static void float_tok(double v, int f32, char* out, size_t n) {
    uint64_t bits;
    memcpy(&bits, &v, sizeof bits);
    if (bits == UINT64_C(1) << 63) snprintf(out, n, f32 ? "-0e" : "-0");
    else q_fmt_float(v, f32, out, n);
}

/* An f32 token is payload + `e` (`0Ne`, `0we`, `1.5e`) — drop the letter where
 * the CONTAINER prints it instead. */
static void real_shed_e(char* out) {
    size_t l = strlen(out);
    if (l) out[l - 1] = '\0';
}

/* Digit-only token — the shape test behind the f64 `f` suffix (`256f`). */
static int fmt_tok_is_bare_int(const char* tok) {
    if (*tok == '-') tok++;
    if (!*tok) return 0;
    for (; *tok; tok++)
        if (*tok < '0' || *tok > '9') return 0;
    return 1;
}

/* Payload via a temp base atom (base fmt owns the math); consumes `a`. */
static void tok_via_atom(ray_t* a, char* out, size_t n) {
    out[0] = '\0';
    if (a && !RAY_IS_ERR(a)) {
        ray_fallback(a, out, n);
        ray_release(a);
    }
}

/* Date payload; out-of-civil-range displays 0000.00.00 (datatypes.md). */
static void date_payload(int64_t v, char* out, size_t n) {
    if (v < q_calendar_days_from_civil(1, 1, 1) || v > q_calendar_days_from_civil(9999, 12, 31)) {
        snprintf(out, n, "0000.00.00");
        return;
    }
    tok_via_atom(ray_date(v), out, n);
}

/* Month payload: months since 2000.01; outside year [0,9999] -> `0000.00`.  Year 0 keeps its month (`month$-23989` is
 * `0000.12m`: q 5, kdb-q-ext-vscode test/fixtures/corpus.ipc.json:36). */
static void month_payload(int64_t p, char* out, size_t n) {
    int64_t y = 2000 + (p >= 0 ? p / 12 : -((-p + 11) / 12));
    int64_t m = 1 + (p % 12 + 12) % 12;
    if (y < 0 || y > 9999) { snprintf(out, n, "0000.00"); return; }
    snprintf(out, n, "%04lld.%02lld", (long long)y, (long long)m);
}

/* Minute payload: an hour count past two digits prints `**` (`"u"$6000` is `**:00`: q 5, kdb-q-ext-vscode
 * test/fixtures/corpus.ipc.json:37).  Only the minute type and only the positive side are witnessed. */
static void minute_payload(int64_t v, char* out, size_t n) {
    if (v < 6000) tok_via_atom(ray_minute(v), out, n);
    else snprintf(out, n, "**:%02lld", (long long)(v % 60));
}

/* GUID: 8-4-4-4-12 lowercase hex; null = zero UUID, never 0Ng (datatypes.md). */
static void guid_tok(const uint8_t* b16, char* out, size_t n) {
    if (n == 0) return;
    static const char hx[] = "0123456789abcdef";
    static const int groups[] = {4, 2, 2, 2, 6};
    size_t pos = 0; int bi = 0;
    for (int g = 0; g < 5; g++) {
        if (g && pos + 1 < n) out[pos++] = '-';
        for (int j = 0; j < groups[g] && pos + 2 < n; j++) {
            out[pos++] = hx[b16[bi] >> 4];
            out[pos++] = hx[b16[bi] & 0xf];
            bi++;
        }
    }
    out[pos < n ? pos : n - 1] = '\0';
}

/* Datetime (f64 — Q_TTOK width 0): float-backed, so its infinity is the lowercase `0w` (basics/datatypes.md:30).
 * The days round to the microsecond, half away from zero, and the microseconds are then dropped (q 5,
 * kdb-q-ext-vscode test/fixtures/corpus.ipc.json:42-45); a day outside the civil range zeroes the time too. */
static int datetime_tok(double v, char* out, size_t n) {
    if (v != v) { snprintf(out, n, "0N"); return 1; }
    if (isinf(v)) { snprintf(out, n, v < 0 ? "-0w" : "0w"); return 1; }
    int64_t first = q_calendar_days_from_civil(1, 1, 1), end = q_calendar_days_from_civil(9999, 12, 31) + 1;
    int64_t ms = v < (double)first || v >= (double)end ? end * 86400000LL
                                                       : floor_div64(llround(v * 86400e6), 1000);
    int64_t day = floor_div64(ms, 86400000LL);
    char date[16], time[16];
    date_payload(day, date, sizeof date);
    tok_via_atom(ray_time(day < end ? ms - day * 86400000LL : 0), time, sizeof time);
    snprintf(out, n, "%sT%s", date, time);
    return 0;
}

/* THE temporal token table: whether the type letter trails every value (month's `m`,
 * basics/syntax.md:164), width (0 = f64), ctor-or-payload. */
typedef struct {
    int8_t  type;                               /* RAY_* vector type (atom: -type) */
    uint8_t lettered;                           /* the letter trails every value */
    int     width;                              /* element bytes; 0 = f64 */
    ray_t* (*ctor)(int64_t);                    /* payload via temp atom … */
    void   (*payload)(int64_t, char*, size_t);  /* … unless overridden here */
} q_ttok_t;

static const q_ttok_t Q_TTOK[] = {
    { RAY_DATE,      0,   4, NULL,          date_payload },
    { RAY_MONTH,     1,   4, NULL,          month_payload },
    { RAY_TIME,      0,   4, ray_time,      NULL },
    { RAY_MINUTE,    0,   4, NULL,          minute_payload },
    { RAY_SECOND,    0,   4, ray_second,    NULL },
    { RAY_TIMESPAN,  0,   8, ray_timespan,  NULL },
    { RAY_TIMESTAMP, 0,   8, ray_timestamp, NULL },
    { RAY_DATETIME,  0,   0, NULL,          NULL },
};

static const q_ttok_t* ttok_find(int8_t t) {
    for (size_t i = 0; i < sizeof Q_TTOK / sizeof *Q_TTOK; i++)
        if (Q_TTOK[i].type == t) return &Q_TTOK[i];
    return NULL;
}

/* One element's token; a sentinel is BARE and answers 1, since it names no type and the caller owes the letter. */
static int ttok_elem(const q_ttok_t* r, ray_t* v, int64_t i, char* out, size_t n) {
    if (r->width == 0)
        return datetime_tok(i < 0 ? v->f64 : ((const double*)ray_data(v))[i], out, n);
    int64_t x = (i < 0)
        ? (r->width == 4 ? (int64_t)v->i32 : v->i64)
        : (r->width == 4 ? (int64_t)((const int32_t*)ray_data(v))[i]
                         : ((const int64_t*)ray_data(v))[i]);
    if (sentinel_tok(x, r->width, 0, out, n)) return 1;
    if (r->payload) r->payload(x, out, n);
    else tok_via_atom(r->ctor(x), out, n);
    return 0;
}

static void tok_append(char* out, size_t n, char c) {
    size_t l = strlen(out);
    if (l + 1 < n) { out[l] = c; out[l + 1] = '\0'; }
}

/* One token per atom.  `suffixed` = the VALUE form, which names its own type
 * (`1h`, `1b`, `5f`, `2017.05m`); clear it for the ELEMENT form below.  A
 * -RAY_SYM never reaches the value form — q_fmt_body backticks it first. */
static int atom_tok(ray_t* a, int suffixed, char* out, size_t n) {
    out[0] = '\0';
    if (!a || RAY_IS_ERR(a) || a->type >= 0) return 0;
    const q_ttok_t* tr = ttok_find((int8_t)-a->type);
    if (tr) {
        int sentinel = ttok_elem(tr, a, -1, out, n);
        if (tr->lettered ? suffixed : sentinel) tok_append(out, n, q_type_char(tr->type));
        return 1;
    }
    switch (a->type) {
    case -RAY_BOOL:      snprintf(out, n, "%d%s", a->u8 ? 1 : 0, suffixed ? "b" : "");
                                                                     return 1;
    case -RAY_BYTE_ONLY: snprintf(out, n, "0x%02x", a->u8);          return 1;
    case -RAY_I16:       int_tok((int64_t)a->i16, 2, suffixed ? 'h' : 0, out, n);
                                                                     return 1;
    case -RAY_I32:       int_tok((int64_t)a->i32, 4, suffixed ? 'i' : 0, out, n);
                                                                     return 1;
    case -RAY_I64:       int_tok(a->i64,          8, 0, out, n);     return 1;
    case -RAY_F32:
        /* the value form narrows through float first; the element form never has */
        float_tok(suffixed ? (double)(float)a->f64 : a->f64, 1, out, n);
        /* the container carries the `e`; a SENTINEL keeps its own (`0Ne`/`0we`) */
        if (!suffixed && isfinite(a->f64)) real_shed_e(out);
        return 1;
    case -RAY_F64:
        float_tok(a->f64, 0, out, n);
        /* digit-only tokens take `f` (`5f`); `3e+11` self-identifies */
        if (suffixed && fmt_tok_is_bare_int(out)) tok_append(out, n, 'f');
        return 1;
    case -RAY_GUID:
        guid_tok(ray_guid_bytes(a), out, n);
        return 1;
    case -RAY_SYM: {
        ray_t* s = ray_sym_str(a->i64);   /* borrowed — never released (sym.h:105) */
        if (s) snprintf(out, n, "%.*s", (int)ray_str_len(s), ray_str_ptr(s));
        return 1;
    }
    default: return 0;
    }
}

/* THE display cell law (#367, ARCHITECTURE.md "One predicate at every cell
 * site", ref/join.md:177): a cell is
 * one ELEMENT, so it sheds the suffix naming a type its container already
 * carries (`1i`->`1`, `2017.05m`->`2017.05`, `1.5e`->`1.5`).  Intrinsic syntax
 * survives — the `0x` radix, guid/temporal punctuation, the sentinels.
 * 0 = no element form; the caller renders the whole value. */
static int elem_tok(ray_t* a, char* out, size_t n) {
    return atom_tok(a, 0, out, n);
}

/* THE cell-law predicate, over the first nr items, asked once per container: does this container NAME a
 * type its elements may shed?  A typed vector does, and so does a boxed list of
 * one atom type (ref/apply.md's bare sym column).  A general list names none —
 * `meta ([]a:(1;3f))` reports a blank `t` — so its elements keep their own
 * (`xyz| 321f`, `([]a:(1;3f))` -> `3f`). */
static int col_uniform_type(ray_t* col, int64_t nr) {
    if (!col || col->type < 0) return 0;
    if (col->type != RAY_LIST) return 1;
    int64_t n = q_count(col) < nr ? q_count(col) : nr;
    if (n == 0) return 0;
    ray_t** e = (ray_t**)ray_data(col);
    for (int64_t i = 0; i < n; i++)
        if (!e[i] || !ray_is_atom(e[i]) || e[i]->type != e[0]->type) return 0;
    return 1;
}

/* A dict key and a dict value row are both ELEMENTS of a column; `typed` is its col_uniform_type.
 * The char atom is the exception: bare like a sym key but via char_esc, keeping
 * control/non-ASCII bytes safe (#320) — an escape a grid cell must not carry,
 * char_esc also quoting `"`. */
static int fmt_dict_elem(int typed, ray_t* e, char* out, size_t cap) {
    out[0] = '\0';
    if (!e || RAY_IS_ERR(e)) return 0;
    if (typed) {
        if (e->type == -RAY_CHARV) {
            char esc[8];
            size_t el = char_esc(e->u8, esc);
            if (el < cap) { memcpy(out, esc, el); out[el] = '\0'; }
            return 0;
        }
        if (elem_tok(e, out, cap)) return tok_filled(out, cap);
    }
    return fmt_elem_inline(e, out, cap);
}

static void qe_join(const char* tok, int first) {
    size_t tl = strlen(tok);
    if (!qe_fits(tl + (first ? 0 : 1))) return;   /* historical whole-token skip */
    if (!first) qe_putc(' ');
    qe_putn(tok, tl);
}

/* Parse-tree probe — sole consumer: the q_fmt_console clip exemption (parse
 * display is byte-for-byte contract, CLAUDE.md rule 2, never clips).  Tree
 * iff head is a ctor, fn value, name-ref sym (0x20 clear) or clause list. */
#define Q_ATTR_QUOTED 0x20
static int list_is_parse_tree(ray_t* v, int depth) {
    if (!v || v->type != RAY_LIST || depth > 64) return 0;
    int64_t n = q_count(v);
    if (n < 1) return 0;
    ray_t* h = ((ray_t**)ray_data(v))[0];
    if (!h) return 0;
    if (h == q_registry_list_value()) return 1;
    if (h->type == RAY_UNARY || h->type == RAY_BINARY || h->type == RAY_VARY)
        return 1;
    if (h->type == -RAY_SYM && !(h->attrs & Q_ATTR_QUOTED)) return 1;
    if (h->type == RAY_LIST) return list_is_parse_tree(h, depth + 1);
    return 0;
}

/* Escape one byte kdb-style — THE display-inverse of the scanner decode. */
static size_t char_esc(unsigned char ch, char out[8]) {
    switch (ch) {
    case '"':  out[0] = '\\'; out[1] = '"';  return 2;
    case '\\': out[0] = '\\'; out[1] = '\\'; return 2;
    case '\n': out[0] = '\\'; out[1] = 'n';  return 2;
    case '\t': out[0] = '\\'; out[1] = 't';  return 2;
    case '\r': out[0] = '\\'; out[1] = 'r';  return 2;
    default:
        /* non-printable + non-ASCII bytes octal-escaped `\ooo` (basics/datatypes.md) */
        if (ch < 32 || ch > 126) return (size_t)snprintf(out, 8, "\\%03o", ch);
        out[0] = (char)ch;
        return 1;
    }
}

/* Quoted-text renderer over raw bytes — shared by the -RAY_STR atom form and the charv
 * vector/atom forms.  Non-zero if it stopped short for want of room: the growth loops need that
 * answer; the display cell callers, whose buffer is fixed by the `\c` grid, ignore it. */
static int fmt_qtext(const char* p, size_t n, char* buf, size_t bufsz) {
    if (bufsz == 0) return 1;                  /* nowhere to write, not even the NUL */
    size_t w = 0;
    int cut = 0;
    if (w + 1 < bufsz) buf[w++] = '"'; else cut = 1;
    size_t i = 0;
    for (; i < n && w + 6 < bufsz; i++) {
        char e[8];
        size_t el = char_esc((unsigned char)p[i], e);
        memcpy(buf + w, e, el);
        w += el;
    }
    if (i < n) cut = 1;
    if (w + 1 < bufsz) buf[w++] = '"'; else cut = 1;
    buf[w < bufsz ? w : bufsz - 1] = '\0';
    return cut;
}

static int fmt_qstring(ray_t* val, char* buf, size_t bufsz) {
    return fmt_qtext(ray_str_ptr(val), ray_str_len(val), buf, bufsz);
}

static void qe_qstring(ray_t* val) {
    const char* p = ray_str_ptr(val);
    size_t n = ray_str_len(val);
    qe_putc('"');
    for (size_t i = 0; i < n; i++) {
        if (qe_line_done()) break;               /* clip: line already decided */
        char e[8];
        qe_putn(e, char_esc((unsigned char)p[i], e));
    }
    qe_putc('"');
}

/* Lists of one count are a matrix (kdb 5.0's console text, kdb-q-ext-vscode corpus.ipc.json): each item is a COLUMN
 * of cells laid across its line.  Items all of ONE type whose vector form has no spaces (boolean, byte, char) keep a
 * line each: `(101b;010b)`, `("ab";"cd")`.  A lone item is a row only when its cells are data atoms or strings
 * (ref/value.md:63); otherwise it keeps its enlist k-repr (Dpeefe). */
static int is_matrix(ray_t** e, int64_t n) {
    if (n < 1 || !is_collection(e[0])) return 0;
    int64_t w = q_count(e[0]);
    if (n == 1 && w == 0 && e[0]->type != RAY_LIST) return 0;   /* `enlist 0#0` is `long$() (peachq#88) */
    if (n == 1 && e[0]->type == RAY_LIST)
        for (int64_t c = 0; c < w; c++) {
            ray_t* x = ((ray_t**)ray_data(e[0]))[c];
            if (x->type >= 0 && x->type != RAY_CHARV) return 0;
        }
    int solid = e[0]->type == RAY_BOOL || ray_is_bytelike(e[0]->type);
    for (int64_t i = 1; i < n; i++) {
        if (!is_collection(e[i]) || q_count(e[i]) != w) return 0;
        if (e[i]->type != e[0]->type) solid = 0;
    }
    return !solid;
}

/* The first nr rows of a matrix as lines.  A row's cells are what it shows as a column, laid across its line.  Pass
 * one lays each row's own cells out, once, and sizes the columns; pass two pads every column to its widest cell,
 * the last included, while a column starts inside the staged line (column c starts at >= c).  The lines and their
 * array are the caller's (col_mx_free); NULL on OOM. */
static char** matrix_lines(ray_t** e, int64_t nr) {
    qcell cb;
    qcell_init(&cb, qe_clip_cols());
    int64_t nc = q_count(e[0]), cap = (int64_t)cb.lim < nc ? (int64_t)cb.lim : nc, nw = 0;
    char**  line = calloc((size_t)nr + 1, sizeof *line);
    col_mx* mx = calloc((size_t)nr + 1, sizeof *mx);
    int*    w = calloc((size_t)cap + 1, sizeof *w);
    size_t  len = 0;
    int     ok = line && mx && w;
    for (int64_t r = 0; ok && r < nr; r++) {
        col_mx_init(&mx[r], e[r], cap, 1);
        for (int64_t c = 0; c < cap; c++) {
            int l = (int)strlen(col_cell(e[r], &mx[r], c, &cb)); if (l > w[c]) w[c] = l;
        }
    }
    for (; ok && nw < cap && len < cb.lim; nw++) len += (size_t)w[nw] + 1;
    for (int64_t r = 0; ok && r < nr; r++) {
        line[r] = malloc(len + 1);
        ok = line[r] != NULL;
        if (!ok) break;
        qe_push(line[r], len + 1, 0);
        for (int64_t c = 0; c < nw; c++) {
            if (c) qe_putc(' ');
            qe_pad(col_cell(e[r], &mx[r], c, &cb), w[c]);
        }
        qe_pop();
    }
    if (mx) col_mx_free(mx, nr);
    free(mx);
    free(w);
    qcell_done(&cb, &qe_top()->trunc);
    if (ok) return line;
    for (int64_t r = 0; line && r < nr; r++) free(line[r]);
    free(line);
    return NULL;
}

static void q_fmt_body(ray_t* val);   /* fwd */

/* Attributed vectors get `` `s#`` (q_attr_letter — shared with `attr`); table columns stay bare via cell_into. */
static void fmt_render(ray_t* val) {
    if (!val) return;
    char al = (ray_is_vec(val) || val->type == RAY_ENUM)
            ? q_attr_letter(val) : 0;          /* lists/containers carry s invisibly (asc.md:33) */
    if (al) {
        qe_putc('`'); qe_putc(al); qe_putc('#');
    }
    q_fmt_body(val);
}

/* Render unclipped and report whether anything was dropped for want of room (see qe_tgt.trunc). */
static void fmt_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    *trunc = 0;
    if (bufsz == 0 || !buf) return;
    qe_push(buf, bufsz, 0);
    fmt_render(val);
    qe_tgt* t = qe_top();
    qe_pop();
    *trunc = t->trunc;
}

/* Public entry, UNCLIPPED (`string`, CSV, recursive renders, the `-3!` text before q_bang.c cuts it). */
void q_fmt(ray_t* val, char* buf, size_t bufsz) {
    int trunc;
    fmt_into(val, buf, bufsz, &trunc);
}

/* ---- pipe-table display: a FORMATTING MODE (the switch is base/q_classic).
 * The renderer is value->text; its one caller is fmt_modern_into below. ---- */
/* ---- modern pipe-table mode ---------------------------------------------- */

#define QP_MAXCOL   64
#define QP_CELL     64
#define QP_DIGEST   2      /* digest line cap (spec decision 6) */
#define QP_DGLINE   2048
#define QP_DIST_CAP 10000  /* bounded distinct (spec decision 7 = DBHelper MAX_SIZE) */
#define QP_HT       16384  /* open-addressed slots; load <= 0.61 at the cap */
#define QP_FIXED    3      /* name row + type row + divider (no rows/cols banner) */
#define QP_MIN_ROWS 10     /* digest fires only past this many TABLE rows */

static bool fmt_pipe_is_table(ray_t* val) {
    return q_type_is_table(val) || dict_is_tabular(val);
}

/* ---- output: one line at a time, under the `\c` cols width rule ---------- */

typedef struct { char* buf; size_t cap; size_t pos; int64_t nlines; int trunc; } qp_out;

static void qp_raw(qp_out* o, const char* s, size_t n) {
    size_t avail = o->cap - 1 - o->pos;
    if (n > avail) { n = avail; o->trunc = 1; }
    memcpy(o->buf + o->pos, s, n);
    o->pos += n;
    o->buf[o->pos] = '\0';
}

/* Width rule mirrors the legacy emitter: over cols-1 keeps cols-3 chars + `..`.
 * cols == 0 (unarmed `\c`) means unlimited. */
static void qp_line(qp_out* o, const char* s, int32_t cols) {
    if (o->nlines++) qp_raw(o, "\n", 1);
    size_t l = strlen(s);
    if (cols > 0 && l > (size_t)(cols - 1)) {
        qp_raw(o, s, (size_t)(cols - 3));
        qp_raw(o, "..", 2);
    } else {
        qp_raw(o, s, l);
    }
}

/* ---- columns ------------------------------------------------------------- */

typedef struct { ray_t* col; ray_t* side; int64_t at; char name[QP_CELL]; const char* type; int facts; } qp_col;

/* Type-row name via q_type_qname (the cast home); char-column shim = `char`
 * (as `key x` names it); a nested/mixed list has no vector-type name — blank. */
static const char* qp_typename(ray_t* col) {
    const char* n = col ? q_type_qname(col->type) : NULL;
    if (n) return n;
    if (col && (col->type == -RAY_STR || col->type == RAY_CHARV)) return "char";
    return "";
}

static int64_t qp_take(ray_t* t, qp_col* cs, int64_t at, int64_t max) {
    int64_t nc = side_ncols(t);
    for (int64_t c = 0; c < nc && at < max; c++, at++) {
        qcell nm;
        qcell_init(&nm, 0);
        side_name(t, c, &nm);
        snprintf(cs[at].name, QP_CELL, "%s", nm.s);  /* the digest's short name; the grid reads side/at whole */
        qcell_done(&nm, NULL);
        cs[at].side = t;                             /* borrowed */
        cs[at].at   = c;
        cs[at].col  = side_col(t, c);                /* borrowed */
        cs[at].type = qp_typename(cs[at].col);
    }
    return at;
}

/* Flatten val to columns (keyed table = key cols then value cols, one grid).
 * Returns the count TAKEN (<= max); *nkey = how many of those are KEY columns,
 * already capped by max because it IS the key qp_take's return. */
static int64_t qp_gather(ray_t* val, qp_col* cs, int64_t max, int64_t* nrows, int64_t* nkey) {
    *nkey = 0;
    if (val->type == RAY_TABLE) {
        *nrows = q_count(val);
        return qp_take(val, cs, 0, max);
    }
    ray_t* kk = ray_dict_keys(val);                  /* borrowed */
    ray_t* vv = ray_dict_vals(val);                  /* borrowed */
    int64_t kn = q_count(kk), vn = q_count(vv);
    *nrows = kn < vn ? kn : vn;
    int64_t nk = qp_take(kk, cs, 0, max);
    *nkey = nk;
    return qp_take(vv, cs, nk, max);
}

static int64_t qp_ncols(ray_t* val) {
    return val->type == RAY_TABLE ? ray_table_ncols(val)
         : side_ncols(ray_dict_keys(val)) + side_ncols(ray_dict_vals(val));
}

static void qp_widths(qp_col* cs, int64_t nc, int64_t shown, int* w, qcell* cb) {
    for (int64_t c = 0; c < nc; c++) {
        side_name(cs[c].side, cs[c].at, cb);
        int m = (int)strlen(cb->s);
        int t = (int)strlen(cs[c].type);
        if (t > m) m = t;
        for (int64_t r = 0; r < shown; r++) {
            int l = (int)strlen(cell_text(cs[c].col, r, cs[c].facts, cb));
            if (l > m) m = l;
        }
        w[c] = m;
    }
}

/* ---- per-column facts ---------------------------------------------------- */

static bool qp_is_temporal(int8_t t) {
    return t == RAY_DATE || t == RAY_MONTH || t == RAY_MINUTE || t == RAY_SECOND ||
           t == RAY_TIME || t == RAY_TIMESPAN || t == RAY_TIMESTAMP || t == RAY_DATETIME;
}

static bool qp_is_numeric(int8_t t) {
    return t == RAY_BYTE_ONLY || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_F32 || t == RAY_F64;
}

/* Display boundary seam (materialization phase 1): settle a lazy DAG handle
 * before read.  q_eval_apply_concrete CONSUMES its input (cf. src/ops/sort.c). */
static ray_t* qp_solid(ray_t* v) {
    return q_eval_apply_concrete(v);
}

static int64_t qp_agg_i64(ray_t* v, int64_t dflt) {
    v = qp_solid(v);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_release(v); return dflt; }
    int64_t r = q_type_is_int_atom(v) && !RAY_ATOM_IS_NULL(v) ? q_type_iatom_val(v) : dflt;
    ray_release(v);
    return r;
}

/* Nulls compose on the `null`+`sum` PRIMITIVES (no per-type ladder).  q_sum_wrap
 * not ray_sum_fn: q's sum counts a boolean vector, the engine's rejects it. */
static int64_t qp_nulls(ray_t* col) {
    ray_t* nb = qp_solid(q_null_wrap(col));
    if (!nb || RAY_IS_ERR(nb)) { if (nb) ray_release(nb); return 0; }
    int64_t n = qp_agg_i64(q_sum_wrap(nb), 0);
    ray_release(nb);
    return n;
}

static bool qp_ht_add(uint64_t* ht, int64_t* n, uint64_t h) {
    if (!h) h = 1;                                   /* 0 marks an empty slot */
    size_t m = QP_HT - 1, i = h & m;
    while (ht[i]) { if (ht[i] == h) return false; i = (i + 1) & m; }
    ht[i] = h; (*n)++;
    return true;
}

/* Distinct, bounded at QP_DIST_CAP (stop + report `+`).  Keys = the raw
 * fixed-width payload (exact for the sym ids / temporal ints this fact uses),
 * else the rendered cell.  A 64-bit hash collision undercounts — a display
 * digest, not a ledger. */
static int64_t qp_distinct(ray_t* col, int64_t nr, bool* capped) {
    *capped = false;
    uint64_t* ht = calloc(QP_HT, sizeof *ht);
    if (!ht) return 0;
    int esz = (ray_is_vec(col) && col->type != RAY_LIST) ? ray_elem_size(col->type) : 0;
    const char* d = esz > 0 ? (const char*)ray_data(col) : NULL;
    int facts = d ? 0 : cell_facts(col, nr);
    int64_t n = 0;
    for (int64_t i = 0; i < nr; i++) {
        if (n >= QP_DIST_CAP) { *capped = true; break; }
        uint64_t h;
        if (d) {
            h = ray_hash_bytes(d + i * esz, (size_t)esz);
        } else {
            char cb[QP_CELL];
            cell_into(col, i, facts, cb, sizeof cb);
            h = ray_hash_bytes(cb, strlen(cb));
        }
        qp_ht_add(ht, &n, h);
    }
    free(ht);
    return n;
}

/* A float/real atom carries an `f`/`e` the TYPE ROW already names — drop it, as
 * the shared cell renderer does.  Never touches a null token (`0n`/`0Ne`). */
static void qp_atom_tok(ray_t* a, int8_t ct, char* out, size_t outsz) {
    out[0] = '\0';
    if (!a || RAY_IS_ERR(a)) return;
    q_fmt(a, out, outsz);
    if (ct != RAY_F64 && ct != RAY_F32) return;
    if (strchr(out, 'n') || strchr(out, 'N')) return;
    size_t l = strlen(out);
    if (l && (out[l - 1] == 'f' || out[l - 1] == 'e')) out[l - 1] = '\0';
}

static void qp_minmax(ray_t* col, char* out, size_t outsz) {
    ray_t* lo = qp_solid(ray_min_fn(col));
    ray_t* hi = qp_solid(ray_max_fn(col));
    char a[QP_CELL], b[QP_CELL];
    qp_atom_tok(lo, col->type, a, sizeof a);
    qp_atom_tok(hi, col->type, b, sizeof b);
    if (lo) ray_release(lo);
    if (hi) ray_release(hi);
    snprintf(out, outsz, "%s to %s", a, b);
}

/* One fact per column, in column order (spec "Digest content").  `all distinct`
 * is the phrasing whenever distinct == count; the cap can never say it. */
static void qp_fact(qp_col* c, int64_t nr, char* out, size_t outsz) {
    int8_t t = c->col ? c->col->type : 0;
    int64_t nulls = qp_nulls(c->col);
    char f[QP_CELL * 4];

    if (t == RAY_BOOL) {
        int64_t nt = qp_agg_i64(q_sum_wrap(c->col), 0);
        snprintf(f, sizeof f, "%lld%% true",
                 (long long)(nr ? (nt * 100 + nr / 2) / nr : 0));
    } else if (qp_is_numeric(t)) {
        qp_minmax(c->col, f, sizeof f);
    } else {
        bool capped = false;
        int64_t d = qp_distinct(c->col, nr, &capped);
        if (capped)            snprintf(f, sizeof f, "%d+ distinct", QP_DIST_CAP);
        else if (d == nr)      snprintf(f, sizeof f, "all distinct");
        else if (qp_is_temporal(t)) qp_minmax(c->col, f, sizeof f);
        else                   snprintf(f, sizeof f, "%lld distinct", (long long)d);
    }

    if (nulls > 0)
        snprintf(out, outsz, "%s=%s (%lld nulls)", c->name, f, (long long)nulls);
    else
        snprintf(out, outsz, "%s=%s", c->name, f);
}

/* ---- digest -------------------------------------------------------------- */

static void qp_mark_overflow(char* line, size_t lim) {
    size_t l = strlen(line);
    if (l + 4 > lim) { if (lim < 4) return; line[lim - 4] = '\0'; }
    strcat(line, " ...");
}

/* Facts left-to-right, wrapped at the `\c` cols budget, hard-capped at QP_DIGEST
 * lines with `...` marking what did not fit.  nc = columns with a fact (display
 * cap).  The row/column counts live once, in the footer.  Returns lines used. */
static int qp_digest(qp_col* cs, int64_t nc, int64_t nr, int32_t cols,
                     char lines[QP_DIGEST][QP_DGLINE]) {
    size_t lim = (size_t)(cols - 1);
    if (lim > QP_DGLINE - 1) lim = QP_DGLINE - 1;
    for (int i = 0; i < QP_DIGEST; i++) lines[i][0] = '\0';

    char tok[QP_CELL * 6];
    int  li = 0;
    for (int64_t c = 0; c < nc; c++) {
        qp_fact(&cs[c], nr, tok, sizeof tok);
        size_t have = strlen(lines[li]), need = strlen(tok);
        if (have + (have ? 2 : 0) + need <= lim) {
            if (have) strcat(lines[li], "  ");
            strcat(lines[li], tok);
            continue;
        }
        if (li + 1 < QP_DIGEST && need <= lim) {
            strcpy(lines[++li], tok);
            continue;
        }
        qp_mark_overflow(lines[li], lim);
        break;
    }
    return lines[1][0] ? 2 : 1;
}

/* `.pq.c.facts[t]` — the digest's facts as q strings, one per column, uncapped
 * and unwrapped: `.pq.summary` joins them, so a summary can never drift from
 * what the console digest says. */
static ray_t* qp_facts_fn(ray_t* t) {
    if (!fmt_pipe_is_table(t)) return q_err(QE_TYPE);
    int64_t max = qp_ncols(t);                       /* every column, no display cap */
    qp_col* cs = calloc((size_t)(max > 0 ? max : 1), sizeof *cs);
    if (!cs) return q_err(QE_WSFULL);
    int64_t nr = 0, nk = 0;
    int64_t nc  = qp_gather(t, cs, max, &nr, &nk);
    ray_t*  out = ray_list_new(nc > 0 ? nc : 1);
    char    tok[QP_CELL * 6];
    for (int64_t c = 0; c < nc; c++) {
        qp_fact(&cs[c], nr, tok, sizeof tok);
        ray_t* s = ray_charv(tok, (int64_t)strlen(tok));
        out = ray_list_append(out, s);
        ray_release(s);
    }
    free(cs);
    return out;
}

static ray_t* render_modern_fn(ray_t* x) { return q_fmt_display_charv(x, 1); }

static void fmt_bind(const char* nm, ray_unary_fn fn) {
    ray_t* obj = ray_fn_unary(nm, RAY_FN_NONE, fn);
    q_env_bind_native(nm, obj, 1);
    ray_release(obj);
}

void q_fmt_pq_register(void) {
    fmt_bind(".pq.c.facts", qp_facts_fn);
    fmt_bind(".pq.c.render_modern", render_modern_fn);
}

/* ---- render -------------------------------------------------------------- */

/* The rule line is the ONLY place a keyed table's key boundary shows: `=` fills
 * the key columns, `-` the value columns, junctions stay `|` (owner ruling). */
static void qp_bar(char* line, size_t lsz, const int* w, int64_t nc, int64_t nk) {
    size_t p = 0;
    if (p + 1 < lsz) line[p++] = '|';
    for (int64_t c = 0; c < nc; c++) {
        char fill = c < nk ? '=' : '-';
        for (int k = 0; k < w[c] + 2 && p + 1 < lsz; k++) line[p++] = fill;
        if (p + 1 < lsz) line[p++] = '|';
    }
    line[p] = '\0';
}

/* One `| cell ` onto the line at *p, or the closing `|` (s NULL); a line longer than its stage ends there, and the
 * `\c` cut in qp_line marks it. */
static void qp_cell(char* line, size_t lsz, size_t* p, const char* s, int w) {
    if (*p + 1 >= lsz) return;
    *p += s ? (size_t)snprintf(line + *p, lsz - *p, "| %-*s ", w, s) : (size_t)snprintf(line + *p, lsz - *p, "|");
    if (*p >= lsz) *p = lsz - 1;
}

static void fmt_pipe_render(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    *trunc = 0;
    if (!buf || bufsz == 0) return;
    buf[0] = '\0';
    qp_out o = { buf, bufsz, 0, 0, 0 };

    int32_t crows = 0, ccols = 0;
    bool armed = q_console_clip(&crows, &ccols);
    if (armed && (crows < 10 || ccols < 10 || ccols > 2000)) armed = false;
    int32_t cols = armed ? ccols : 0;

    qp_col  cs[QP_MAXCOL];
    int64_t nr = 0, nk = 0;
    int64_t nc = qp_gather(val, cs, QP_MAXCOL, &nr, &nk);
    if (nc <= 0) { qp_line(&o, "+`!()", cols); *trunc = o.trunc; return; }

    /* Budget (spec decision 4): the WHOLE render fits `\c` rows, so the digest
     * costs data rows rather than growing the output (crows-2 = legacy height). */
    int64_t budget  = armed ? crows - 2 : 0;
    int64_t shown   = nr;
    bool    clipped = armed && nr > (budget - QP_FIXED > 1 ? budget - QP_FIXED : 1);

    char dl[QP_DIGEST][QP_DGLINE];
    int  dn = (clipped && nr > QP_MIN_ROWS) ? qp_digest(cs, nc, nr, cols, dl) : 0;
    if (clipped) {
        shown = budget - QP_FIXED - 1 - dn;                  /* footer + digest */
        if (shown < 1) shown = 1;
    }

    int   w[QP_MAXCOL];
    qcell cb;
    qcell_init(&cb, cols);
    for (int64_t c = 0; c < nc; c++) cs[c].facts = cell_facts(cs[c].col, shown);
    qp_widths(cs, nc, shown, w, &cb);

    /* a grid line is staged only as far as it shows: two bytes past `\c`, which is what makes qp_line cut it */
    size_t lsz = 64;
    for (int64_t c = 0; c < nc; c++) lsz += (size_t)w[c] + 3;
    if (cols > 0 && lsz > (size_t)cols + 2) lsz = (size_t)cols + 2;
    char* line = lsz <= FMT_GROW_MAX ? malloc(lsz) : NULL;
    if (!line) { qcell_done(&cb, trunc); *trunc = 1; return; }
    size_t p = 0;

    for (int64_t c = 0; c < nc; c++) { side_name(cs[c].side, cs[c].at, &cb); qp_cell(line, lsz, &p, cb.s, w[c]); }
    qp_cell(line, lsz, &p, NULL, 0);
    qp_line(&o, line, cols);
    bool cols_hidden = cols > 0 && strlen(line) > (size_t)(cols - 1);

    p = 0;
    for (int64_t c = 0; c < nc; c++) qp_cell(line, lsz, &p, cs[c].type, w[c]);
    qp_cell(line, lsz, &p, NULL, 0);
    qp_line(&o, line, cols);

    qp_bar(line, lsz, w, nc, nk);
    qp_line(&o, line, cols);

    for (int64_t r = 0; r < shown; r++) {
        p = 0;
        for (int64_t c = 0; c < nc; c++) qp_cell(line, lsz, &p, cell_text(cs[c].col, r, cs[c].facts, &cb), w[c]);
        qp_cell(line, lsz, &p, NULL, 0);
        qp_line(&o, line, cols);
    }

    if (clipped) {
        int64_t mc = qp_ncols(val);
        if (cols_hidden || mc > 8)
            snprintf(line, lsz, "... %lld rows, %lld cols", (long long)nr, (long long)mc);
        else
            snprintf(line, lsz, "... %lld rows", (long long)nr);
        qp_line(&o, line, cols);
        for (int i = 0; i < dn; i++) qp_line(&o, dl[i], cols);
    }
    free(line);
    *trunc = o.trunc;
    qcell_done(&cb, trunc);
}


/* val under the `\c rows cols` clip: over rows-2 lines ends in a `..` line, a line over cols-1 chars in `..`.  Inside
 * another clip, or for a parse tree, it renders unclipped. */
static void fmt_sized_into(ray_t* val, int32_t rows, int32_t cols, char* buf, size_t bufsz, int* trunc) {
    if (g_clip_active || (val && val->type == RAY_LIST && list_is_parse_tree(val, 0))) {
        fmt_into(val, buf, bufsz, trunc);
        return;
    }
    *trunc = 0;
    if (bufsz == 0 || !buf) return;
    g_clip_active = 1;
    g_clip.rows = rows;   g_clip.cols = cols;
    g_clip.nlines = 0;    g_clip.stop = 0;
    g_clip.llen = g_clip.llog = 0;
    g_clip.line = g_clip.line0; g_clip.lcap = sizeof g_clip.line0;
    qe_push(buf, bufsz, 1);
    fmt_render(val);
    qe_tgt* t = qe_top();
    qe_pop();
    *trunc = t->trunc;
    if (g_clip.line != g_clip.line0) free(g_clip.line);
    g_clip_active = 0;
}

/* The classic console text under the `\c` clip, whatever the display mode. */
static void fmt_classic_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    int32_t rows = 0, cols = 0;
    if (!q_console_clip(&rows, &cols) || rows < 10 || cols < 10 || cols > 2000) fmt_into(val, buf, bufsz, trunc);
    else fmt_sized_into(val, rows, cols, buf, bufsz, trunc);
}

/* The modern display: tables as the pipe table, everything else as the classic console text. */
static void fmt_modern_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    *trunc = 0;
    if (bufsz == 0 || !buf) return;
    ray_t* dm = val && val->type == RAY_TABLE ? q_splay_deferred_shown(val, INT64_MAX) : NULL;
    if (dm && !RAY_IS_ERR(dm)) { fmt_pipe_render(dm, buf, bufsz, trunc); ray_release(dm); return; }
    if (dm) ray_error_free(dm);
    else if (fmt_pipe_is_table(val) && !q_splay_table_deferred(val)) { fmt_pipe_render(val, buf, bufsz, trunc); return; }
    if (q_provider_carrier_is(val)) {   /* a pointer IS a table here; unreadable -> legacy */
        ray_t* mt = q_provider_carrier_table(val);
        if (mt && !RAY_IS_ERR(mt) && mt->type == RAY_TABLE) { fmt_pipe_render(mt, buf, bufsz, trunc); ray_release(mt); return; }
        if (mt && RAY_IS_ERR(mt)) ray_error_free(mt);
        else if (mt) ray_release(mt);
    }
    fmt_classic_into(val, buf, bufsz, trunc);
}

/* Only what prints follows the mode: gated HERE, never in q_fmt_body, which `string`, `-3!`, CSV and every cell share. */
static void fmt_console_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    if (!q_classic_on()) fmt_modern_into(val, buf, bufsz, trunc);
    else fmt_classic_into(val, buf, bufsz, trunc);
}

/* Public entry, CONSOLE: the `\c` clip when armed; unarmed — or a parse tree — equals q_fmt. */
void q_fmt_console(ray_t* val, char* buf, size_t bufsz) {
    int trunc;
    fmt_console_into(val, buf, bufsz, &trunc);
}

/* a registry spelling that is a GLYPH (`+`, `%`, `0:`) rather than a keyword —
 * glyphs take the `:` monadic marker on display, keywords never do */
static int fn_glyph_spelling(const char* s) {
    char c = s[0];
    return !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
}

/* a fn value's provenance spelling, `:` after a monadic glyph when mark is set; 0 when it has none */
static int fmt_fn_spelling(ray_t* v, int mark) {
    q_provenance_t pv;
    if (!q_registry_provenance(v, &pv) || !pv.spelling || !pv.spelling[0]) return 0;
    qe_puts(pv.spelling);
    if (mark && pv.valence == Q_MONADIC && fn_glyph_spelling(pv.spelling)) qe_putc(':');
    return 1;
}

/* A composition's part: a primitive by its spelling, so kdb's `'[not;=]` prints `~=` and `'[neg;abs]` `-abs`
 * (owner kdb transcript 2026-11-08); anything else as itself.  Only the LAST part keeps a monadic glyph's colon,
 * `{x}-:`, and the identity is the monadic `:`, so `'[::;neg]` is `:-:` (kdb 5.0, kdb-q-ext-vscode corpus). */
static void fmt_comp_part(ray_t* p, int last) {
    if (Q_IS_GENERIC_NULL(p)) qe_puts(last ? "::" : ":");
    else if (!q_eval_apply_is_fnval(p) || !fmt_fn_spelling(p, last)) fmt_render(p);
}

static void fmt_bound_arg(ray_t* a);   /* fwd — over fmt_grow, below */

/* RAY_QFN carrier display over the apply module's read-out accessors (the
 * slot layout stays opaque): lambda = verbatim source, iterator/derived =
 * head + adverb glyph, composition = its parts run together, projection = verbatim head +
 * the bound-argument echo, holes empty — {x+y}[1;], +[;2] — but never the
 * rank padding the call did not write: {x+y}[1], 10# is #[10], -8! is ![-8] (owner rulings
 * 2026-07-23, 2026-11-06 Dyrheb, 2026-11-08).  Straight into the emitter: source text is unbounded. */
static void carrier_fmt(ray_t* v) {
    q_car_kind_t kind = q_eval_apply_carrier_kind(v);
    if (kind == Q_EVAL_CAR_NONE) return;
    const char* nm = q_eval_apply_car_head_name(v);
    ray_t* head = q_eval_apply_car_head(v);
    switch (kind) {
    case Q_EVAL_CAR_VIEW: {                /* `. `d shows the bare text: b+a */
        ray_t* t = q_view_text(v);
        if (t) { qe_putn((const char*)ray_data(t), (size_t)q_count(t)); ray_release(t); }
        return;
    }
    case Q_EVAL_CAR_LAMBDA: {
        ray_t* src = q_eval_apply_lambda_src(v);
        if (src) qe_putn(ray_str_ptr(src), ray_str_len(src));
        else qe_puts("{..}");
        return;
    }
    case Q_EVAL_CAR_FOREIGN:               /* an opaque pointer: nothing to show but what it is */
        qe_puts("foreign");
        return;
    case Q_EVAL_CAR_KFN: {                 /* the `2:` call that made it, read back off the slots */
        int64_t rank = 0, lib = 0, sym = 0;
        q_eval_apply_kfn_parts(v, NULL, &rank, &lib, &sym);
        ray_t* ls = ray_sym_str(lib);
        ray_t* fs = ray_sym_str(sym);
        /* `dl` mints the same carrier from a pointer the extension already held: no library, no
         * dlsym name, and no `2:` call that would reproduce it (owner ruling 2026-09-22). */
        if (!ls || ray_str_len(ls) == 0) {
            qe_printf("dl(%lld)", (long long)rank);
            return;
        }
        qe_putc('`');
        qe_putn(ray_str_ptr(ls), ray_str_len(ls));
        qe_puts(" 2:(`");
        if (fs) qe_putn(ray_str_ptr(fs), ray_str_len(fs));
        qe_printf(";%lld)", (long long)rank);
        return;
    }
    case Q_EVAL_CAR_ITER: {
        int adv = q_eval_apply_iter_id(v);
        if (adv >= 0 && adv < 6) qe_puts(ADVERB_NAMES[adv]);
        return;
    }
    case Q_EVAL_CAR_DERIV: {
        int adv = q_eval_apply_deriv_adv(v);
        if (nm) qe_puts(nm);
        else fmt_render(head);
        if (adv >= 0 && adv < 6) qe_puts(ADVERB_NAMES[adv]);
        return;
    }
    case Q_EVAL_CAR_COMP:
        fmt_comp_part(head, 0);
        fmt_comp_part(q_eval_apply_comp_inner(v), 1);
        return;
    case Q_EVAL_CAR_NONE: case Q_EVAL_CAR_PROJ: break;
    }
    if (nm) qe_puts(nm);
    else fmt_render(head);
    qe_putc('[');
    int64_t slots = q_eval_apply_proj_nslots(v);
    while (slots > 0 && !q_eval_apply_proj_arg(v, slots - 1)) slots--;
    for (int64_t i = 0; i < slots; i++) {
        if (i) qe_putc(';');
        ray_t* a = q_eval_apply_proj_arg(v, i);
        if (a && !Q_IS_HOLE(a)) fmt_bound_arg(a);
    }
    qe_putc(']');
}

/* A list item: single-line k-repr through a fixed stage, except a carrier, whose source spans lines. */
static void fmt_list_elem(ray_t* e) {
    if (e && e->type == RAY_QFN) { fmt_render(e); return; }
    char elem[2048]; elem[0] = '\0';
    q_fmt_krepr(e, elem, sizeof elem);
    qe_puts(elem);
}

/* `()`, or a one-item list of such: a nest of enlists round the empty list has nothing to put on its line. */
static int item_shows_nothing(ray_t* v) {
    while (v && v->type == RAY_LIST && q_count(v) == 1) v = ((ray_t**)ray_data(v))[0];
    return q_type_is_empty_list(v);
}

/* What an enum shows after its domain name, by the domain's shape at render time (the constructor is irrelevant):
 * `$` and the resolved values over a value list (out of range -> null); `$` and the raw positions when the domain is
 * not loaded (owner witness 2026-11-12, Ddwkts: `sym$0 1 2 9 8 7 — a link's file page differs from an enum's only in
 * the name, so the two cannot show differently); `!` and the positions over a bound table.  Owned, or NULL. */
static ray_t* enum_shown(ray_t* val, char* glyph) {
    ray_t* vals = NULL;
    q_edom_t kind = q_enum_domain_kind(q_enum_domain(val), &vals);
    *glyph = vals || kind == Q_EDOM_UNBOUND ? '$' : '!';
    ray_t* r = q_enum_val_image(val);
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); r = NULL; }
    if (r && *glyph == '$' && !q_count(r)) {       /* `sym$(), never `sym$`symbol$() (ref/dotq.md:2233) */
        ray_release(r);
        r = ray_list_new(0);
    }
    return r;
}

static void q_fmt_body(ray_t* val) {
    if (!val) return;

    /* the generic null and the projection hole both print `::` (top-level silence is the CALLER's rule) */
    if (Q_IS_GENERIC_NULL(val)) {
        qe_puts("::");
        return;
    }

    if (q_enum_is(val)) {                          /* never an error at display (R5; basics/enumerations.md) */
        ray_t* s = ray_sym_str(q_enum_domain(val));
        qe_putc('`');
        if (s) { qe_putn(ray_str_ptr(s), ray_str_len(s)); ray_release(s); }
        char glyph;
        ray_t* r = enum_shown(val, &glyph);
        qe_putc(glyph);
        if (r) { q_fmt_body(r); ray_release(r); }
        return;
    }

    /* a primitive whose body q.q hosts (`wsum`, `cov`) prints its name like any other */
    if (val->type == RAY_QFN) {
        if (q_registry_kdb_op_of(val, NULL) < 0 || !fmt_fn_spelling(val, 1)) carrier_fmt(val);
        return;
    }

    /* char atom / char vector: kdb quoted forms — "a", "abc", ,"a", "" —
     * BEFORE the empty-typed-vector arm ("" is the empty charv, never `char$()) */
    if (val->type == -RAY_CHARV) {
        char e[8];
        qe_putc('"');
        qe_putn(e, char_esc(val->u8, e));
        qe_putc('"');
        return;
    }
    if (val->type == RAY_CHARV) {
        int64_t n = q_count(val);
        const char* p = (const char*)ray_data(val);
        if (n == 1) qe_putc(',');                /* len-1 vector: ,"a" */
        qe_putc('"');
        for (int64_t i = 0; i < n; i++) {
            if (qe_line_done()) break;
            char e[8];
            qe_putn(e, char_esc((unsigned char)p[i], e));
        }
        qe_putc('"');
        return;
    }

    /* empty typed vector: `` `type$() `` */
    if (val->type > 0 && ray_is_vec(val) && q_count(val) == 0) {
        const char* qn = q_type_qname(val->type);
        if (qn) { qe_printf("`%s$()", qn); return; }
    }

    if (val->type == -RAY_SYM) {
        qe_sym(val);
        return;
    }

    if (val->type == -RAY_STR) {
        qe_qstring(val);
        return;
    }

    /* string vector: one quoted line per item; `,` on singleton and len-1 */
    if (val->type == RAY_STR && ray_is_vec(val)) {
        int64_t n = q_count(val);
        if (n == 0) { qe_puts("()"); return; }   /* kdb: empty list */
        for (int64_t i = 0; i < n; i++) {
            if (qe_done()) break;                /* height cap hit — early exit */
            ray_t* ia = ray_i64(i);
            ray_t* it = ray_at_fn(val, ia);
            ray_release(ia);
            if (!it || RAY_IS_ERR(it)) { if (it) ray_release(it); return; }
            char elem[2048]; elem[0] = '\0';
            if (n == 1 || (it->type == -RAY_STR && ray_str_len(it) == 1)) {
                elem[0] = ',';
                fmt_qstring(it, elem + 1, sizeof elem - 1);
            } else
                fmt_qstring(it, elem, sizeof elem);
            ray_release(it);
            if (i) qe_putc('\n');
            qe_puts(elem);
        }
        return;
    }

    /* fn values render their provenance spelling: `+`, `-:`, keywords */
    if (val->type == RAY_UNARY || val->type == RAY_BINARY ||
        val->type == RAY_VARY) {
        /* the paren-list ctor IS kdb's enlist (basics/parsetrees.md fby) */
        if (val == q_registry_list_value()) { qe_puts("enlist"); return; }
        if (val == q_registry_compose_value()) { qe_putc('\''); return; }
        if (fmt_fn_spelling(val, 1)) return;
    }

    {
        char tok[64];
        if (atom_tok(val, 1, tok, sizeof tok)) { qe_puts(tok); return; }
    }

    if (val->type == RAY_BOOL) {            /* 1001b */
        int64_t n = q_count(val);
        const uint8_t* d = (const uint8_t*)ray_data(val);
        if (n == 1) qe_putc(',');                          /* enlist: ,0b */
        for (int64_t i = 0; i < n && !qe_line_done(); i++)
            qe_putc(d[i] ? '1' : '0');
        qe_putc('b');
        return;
    }
    /* byte vector: 0x + hex pairs (ref/sv.md) */
    if (val->type == RAY_BYTE_ONLY) {
        int64_t n = q_count(val);
        const uint8_t* d = (const uint8_t*)ray_data(val);
        static const char hx[] = "0123456789abcdef";
        if (n == 1) qe_putc(',');
        if (qe_fits(2)) { qe_putc('0'); qe_putc('x'); }
        for (int64_t i = 0; i < n && !qe_line_done(); i++) {
            if (!qe_fits(2)) break;
            qe_putc(hx[d[i] >> 4]);
            qe_putc(hx[d[i] & 0xf]);
        }
        return;
    }
    if (val->type == RAY_GUID) {
        int64_t n = q_count(val);
        const uint8_t* d = (const uint8_t*)ray_data(val);
        if (n == 1) qe_putc(',');
        for (int64_t i = 0; i < n && !qe_line_done(); i++) {
            if (i) qe_putc(' ');
            char e[40];
            guid_tok(d + i * 16, e, sizeof e);
            if (qe_fits(strlen(e))) qe_puts(e);
        }
        return;
    }
    /* int vector: bare elements + type char ONCE (`0N 0W -0W 42h`) */
    if (val->type == RAY_I16 || val->type == RAY_I32 || val->type == RAY_I64) {
        int width  = (val->type == RAY_I16) ? 2 : (val->type == RAY_I32) ? 4 : 8;
        char vsuf  = (val->type == RAY_I16) ? 'h' : (val->type == RAY_I32) ? 'i' : 0;
        int64_t n = q_count(val);
        if (n == 1) qe_putc(',');                          /* enlist: ,42h */
        for (int64_t i = 0; i < n && !qe_line_done(); i++) {
            char e[64];
            int64_t v = (width == 2) ? (int64_t)((const int16_t*)ray_data(val))[i]
                      : (width == 4) ? (int64_t)((const int32_t*)ray_data(val))[i]
                      :                ((const int64_t*)ray_data(val))[i];
            int_tok(v, width, 0, e, sizeof e);   /* bare — no per-element suffix */
            qe_join(e, i == 0);
        }
        if (vsuf) qe_putc(vsuf);
        return;
    }
    /* temporal vector: the literal grammar read back — sentinels bare, ONE trailing letter when no element names
     * the type (`0N 0W 09:30`, `0N 0Wu`); month always carries its `m` */
    {
        const q_ttok_t* tr = ttok_find(val->type);
        if (tr) {
            int64_t n = q_count(val);
            int all_sentinel = 1;
            if (n == 1) qe_putc(',');                      /* enlist: ,2000.01.01 */
            for (int64_t i = 0; i < n && !qe_line_done(); i++) {
                char e[64];
                all_sentinel &= ttok_elem(tr, val, i, e, sizeof e);
                qe_join(e, i == 0);
            }
            if (tr->lettered || all_sentinel) qe_putc(q_type_char(val->type));
            return;
        }
    }

    if (val->type == RAY_F32 || val->type == RAY_F64) {
        int is64 = (val->type == RAY_F64);
        int64_t n = q_count(val);
        if (n == 1) qe_putc(',');                          /* enlist: ,1f */
        int all_whole = (n > 0);   /* f64 gets ONE trailing `f` iff every element RENDERS digit-only */
        for (int64_t i = 0; i < n && !qe_line_done(); i++) {
            double v = is64 ? ((const double*)ray_data(val))[i]
                            : (double)((const float*)ray_data(val))[i];
            char e[64];
            float_tok(v, !is64, e, sizeof e);
            /* the f32 token minus its letter: `0N` — NOT f64's `0n` — 0w 1.5 */
            if (!is64) real_shed_e(e);
            qe_join(e, i == 0);
            if (!fmt_tok_is_bare_int(e)) all_whole = 0;
        }
        /* the real vector's `e` prints ONCE (gpus.md:81 transcript `…64 81e`);
         * all-digit-token f64 vectors take ONE trailing `f` (`1 2 3f`), and a
         * clipped early exit's stale all_whole is swallowed past the dots */
        if (!is64) qe_putc('e');
        else if (all_whole) qe_putc('f');
        return;
    }

    /* sym vector: `a`b`c — every element backticked (data must round-trip) */
    if (val->type == RAY_SYM) {
        int64_t n = q_count(val);
        if (n == 1) qe_putc(',');                          /* enlist: ,`a */
        for (int64_t i = 0; i < n && !qe_line_done(); i++) {
            ray_t* s = ray_sym_vec_cell(val, i);   /* borrowed -RAY_STR */
            const char* nm = ray_str_ptr(s);
            size_t l = ray_str_len(s);
            qe_putc('`');
            qe_putn(nm, l);
        }
        return;
    }

    if (val->type == RAY_TABLE) {
        if (q_splay_table_deferred(val)) {     /* mapped to be shown; `+(,`a)!`:./s/` when nothing is there */
            ray_t* m = q_splay_deferred_shown(val, g_clip_active ? g_clip.rows : INT64_MAX);
            if (m && !RAY_IS_ERR(m)) {
                q_fmt_table(m);
                ray_release(m);
                return;
            }
            if (m) ray_error_free(m);
            char kb[2048];
            q_fmt_krepr(val, kb, sizeof kb);
            qe_puts(kb);
            return;
        }
        q_fmt_table(val);
        return;
    }

    if (q_provider_carrier_is(val)) {
        ray_t* mt = q_provider_carrier_table(val);     /* provider truth: show the table */
        if (mt && !RAY_IS_ERR(mt) && mt->type == RAY_TABLE) {
            q_fmt_table(mt);
            ray_release(mt);
            return;
        }
        if (mt && RAY_IS_ERR(mt)) ray_error_free(mt);   /* unreadable: the raw dict shows */
        else if (mt) ray_release(mt);
    }

    if (dict_is_tabular(val)) {
        fmt_keyed(ray_dict_keys(val), ray_dict_vals(val));
        return;
    }

    if (val->type == RAY_DICT) {            /* dict: `key| value` rows */
        ray_t* k = ray_dict_keys(val);          /* borrowed */
        ray_t* v = ray_dict_vals(val);          /* borrowed */
        if (v && v->type == -RAY_SYM) {         /* `cols!`:dir/` has no value rows: its k-form (ref/flip-splayed.md) */
            char kb[2048];
            q_fmt_krepr(val, kb, sizeof kb);
            qe_puts(kb);
            return;
        }
        ray_t* img[2] = { NULL, NULL };         /* an enum side shows its values, as a table cell does */
        for (int s = 0; s < 2; s++) {
            ray_t** side = s ? &v : &k;
            if (!*side || (*side)->type != RAY_ENUM) continue;
            img[s] = q_enum_val_image(*side);
            if (img[s] && !RAY_IS_ERR(img[s])) *side = img[s];
            else { if (img[s]) ray_error_free(img[s]); img[s] = NULL; }
        }
        /* entries, not slots: a TABLE domain (the iterators re-key onto one) counts its rows */
        int64_t n = k ? q_count(k) : 0;
        if (n < 0) n = 0;
        size_t maxk = 0;
        int64_t n_size = size_rows(n);   /* clip-armed: size showable rows only */
        /* value rows column-align like a matrix (compare/lesser.qcmd `d&5`) */
        qcell kb, vb;
        col_mx vm;
        qcell_init(&kb, qe_clip_cols());
        qcell_init(&vb, qe_clip_cols());
        col_mx_init(&vm, v && q_count(v) == n ? v : NULL, n_size, 1);
        col_mx_trim(&vm);
        int ktyped = col_uniform_type(k, n_size), vtyped = col_uniform_type(v, n_size);
        for (int pass = 0; pass < 2; pass++) {
            int64_t n_pass = (pass == 0) ? n_size : n;
            for (int64_t i = 0; i < n_pass; i++) {
                ray_t* ia = ray_i64(i);
                ray_t* ke = ray_at_fn(k, ia);
                ray_release(ia);
                while (fmt_dict_elem(ktyped, ke, kb.s, kb.cap) && qcell_grow(&kb)) {}
                if (ke && !RAY_IS_ERR(ke)) ray_release(ke);
                size_t kl = strlen(kb.s);
                if (pass == 0) {
                    if (kl > maxk) maxk = kl;
                    continue;
                }
                ray_t* ve = NULL;
                vb.s[0] = '\0';
                if (!vm.line) {
                    ray_t* ja = ray_i64(i);
                    ve = v ? ray_at_fn(v, ja) : NULL;
                    ray_release(ja);
                    if (ve && RAY_IS_ERR(ve)) { ray_release(ve); ve = NULL; }
                    /* len-1 strings render "c" NOT ,"c" (list/first pins `c| "h"`); a carrier renders after the bar */
                    while (ve && ve->type != RAY_QFN && fmt_dict_elem(vtyped, ve, vb.s, vb.cap) && qcell_grow(&vb)) {}
                }
                const char* vs = vm.line ? col_cell(v, &vm, i, &vb) : vb.s;
                int fits = qe_fits((i ? 1 : 0) + (kl > maxk ? kl : maxk) + 2 + strlen(vs));
                if (fits) {
                    if (i) qe_putc('\n');
                    qe_puts(kb.s);
                    for (size_t j = kl; j < maxk; j++) qe_putc(' ');
                    qe_puts("| ");
                    qe_puts(vs);
                    if (ve && ve->type == RAY_QFN) fmt_render(ve);
                }
                if (ve) ray_release(ve);
                if (!fits) break;
            }
        }
        qcell_done(&kb, &qe_top()->trunc);
        qcell_done(&vb, &qe_top()->trunc);
        col_mx_free(&vm, 1);
        for (int s = 0; s < 2; s++) if (img[s]) ray_release(img[s]);
        return;
    }

    /* General list, kdb-true: rectangular = aligned matrix, one row included
     * (ref/mmu.md, ref/value.md:63); else one item per line, each a single-line
     * k-repr — parse trees and values alike (basics/parsetrees.md; implicit-
     * iteration.md pins nested items inline `(110b;0b)`) — where a lone item
     * prints `,x` unless it is a string: the string-list idiom at one row
     * (ref/system.md:46 `system "pwd"` -> "/home/guest/q"), a function or an
     * empty vector (peachq-org/peachq#88: kdb prints `{value}`, `byte$()), the
     * generic null (ref/identity.md:80 `enlist {1;}[]` -> `::`), or an item that
     * itself shows as nothing, whose line is empty (peachq-org/peachq#121). */
    if (val->type == RAY_LIST) {
        int64_t n = q_count(val);
        ray_t** e = (ray_t**)ray_data(val);
        if (n == 0) { qe_puts("()"); return; }
        if (q_type_is_row_list(val)) {           /* same-keyed row dicts (a stored table column) print as their table */
            ray_t* tb = q_list_collapse(val);
            int is_tb = tb && !RAY_IS_ERR(tb) && tb->type == RAY_TABLE;
            if (is_tb) q_fmt_body(tb);
            if (tb && RAY_IS_ERR(tb)) ray_error_free(tb);
            else if (tb) ray_release(tb);
            if (is_tb) return;
        }
        col_mx m;
        col_mx_init(&m, val, size_rows(n), 1);
        for (int64_t r = 0; r < m.n && !qe_done(); r++) {
            if (r) qe_putc('\n');
            qe_puts(m.line[r]);
        }
        int laid = m.line != NULL;
        col_mx_free(&m, 1);
        if (laid) return;
        if (n == 1 && item_shows_nothing(e[0])) return;
        if (n == 1 && e[0] && e[0]->type != RAY_CHARV && !q_type_is_fn(e[0])
            && !(ray_is_vec(e[0]) && q_count(e[0]) == 0)) {   /* enlist: ,x */
            qe_putc(',');
            fmt_list_elem(e[0]);
            return;
        }
        for (int64_t i = 0; i < n; i++) {
            if (qe_done()) break;                /* height cap hit — early exit */
            if (i) qe_putc('\n');
            fmt_list_elem(e[i]);
        }
        return;
    }

    qe_ray_fallback(val);
}

static void krepr_into(ray_t* val, char* buf, size_t bufsz, int* tr);   /* fwd — krepr_at recurses */

/* One ELEMENT straight into the destination at `pos`, keeping the closing `)` and the NUL in
 * reserve, and REPORTING through `tr`.  Staging it into a fixed array first capped the element AND
 * severed its report, so the growth loop saw a settled length and stopped short of the value —
 * the very trap this renderer's reporting exists to close. */
static size_t krepr_at(char* buf, size_t bufsz, size_t pos, ray_t* e, int* tr) {
    if (pos + 2 >= bufsz) { *tr = 1; return pos; }
    krepr_into(e, buf + pos, bufsz - pos - 1, tr);
    return pos + strlen(buf + pos);
}

/* Single-line k-repr (kdb `0N!x`, `-3!`, every item of a list that is not a matrix): lists
 * inline `(a;b;c)` / `,x`; len-1 string conflation `,"c"`; else q_fmt.
 * `tr` answers whether anything was dropped for want of room — EVERY write below reports, so a
 * caller growing the buffer never has to guess from the rendered length. */
static void krepr_into(ray_t* val, char* buf, size_t bufsz, int* tr) {
    if (bufsz == 0) return;
    buf[0] = '\0';
    if (!val) return;
    if (val->type == -RAY_STR) {
        if (ray_str_len(val) == 1 && bufsz > 1) {
            buf[0] = ',';
            *tr |= fmt_qstring(val, buf + 1, bufsz - 1);
        } else
            *tr |= fmt_qstring(val, buf, bufsz);
        return;
    }
    if (val->type == -RAY_CHARV) {                 /* char atom: "a" */
        *tr |= fmt_qtext((const char*)&val->u8, 1, buf, bufsz);
        return;
    }
    if (val->type == RAY_CHARV) {                  /* charv: "abc" / ,"a" */
        if (q_count(val) == 1 && bufsz > 1) {
            buf[0] = ',';
            *tr |= fmt_qtext((const char*)ray_data(val), 1, buf + 1, bufsz - 1);
        } else
            *tr |= fmt_qtext((const char*)ray_data(val),
                             (size_t) q_count(val), buf, bufsz);
        return;
    }
    if (q_enum_is(val)) {
        char glyph;
        ray_t* r = enum_shown(val, &glyph);
        ray_t* s = ray_sym_str(q_enum_domain(val));
        size_t off = s ? (size_t)snprintf(buf, bufsz, "`%.*s%c", (int)ray_str_len(s), ray_str_ptr(s), glyph) : 0;
        if (s) ray_release(s);
        if (off >= bufsz) { off = bufsz - 1; *tr = 1; }
        if (r) { krepr_into(r, buf + off, bufsz - off, tr); ray_release(r); }
        return;
    }
    /* whatever FLIPS to a dict prints as that flip: table, mapped splay, provider pointer alike — ref/dotq.md:308 */
    if (val->type == RAY_TABLE || q_provider_carrier_is(val)) {
        ray_t* d = q_flip_wrap(val);               /* owned: the column dict, or the pointer's plain pair */
        if (d && RAY_IS_ERR(d)) ray_error_free(d); /* OOM only: fall through, never an empty repr */
        else if (d) {
            if (bufsz > 1) { buf[0] = '+'; krepr_into(d, buf + 1, bufsz - 1, tr); } else *tr = 1;
            ray_release(d);
            return;
        }
    }
    if (val->type == RAY_DICT) {
        /* dict inline `keys!vals` (`(,`a)!,1`); a KEYED TABLE falls out as `(+K)!+V` off the table arm
         * (kb/pivoting-tables.md:86).  A sorted dict shows its own `s# before its key's: `s#`s#`a`b!1 2. */
        ray_t* kk = ray_dict_keys(val);
        ray_t* vv = ray_dict_vals(val);
        if (kk && vv) {
            if (q_attr_letter(val)) {
                if (bufsz <= 3) { *tr = 1; return; }
                memcpy(buf, "`s#", 3);
                buf += 3; bufsz -= 3;
            }
            /* boxed homogeneous runs collapse to typed vectors (`1 2`) */
            ray_t* ck = q_list_collapse(kk);   /* owned */
            ray_t* cv = q_list_collapse(vv);   /* owned */
            /* left operand of `!` takes parens when compound: a one-item VECTOR `,x`, a flip `+x`
             * (`(+(,`k)!,1 2 3)!+..`, kb/pivoting-tables.md:86), or a `$`-form typed empty `` `long$() ``; kdb 5.0
             * leaves a one-item GENERAL list bare, `,1 2!,3` (kdb-q-ext-vscode corpus).  The key lands ONE byte in,
             * so its own rendered text answers that without a staging buffer; unparenthesised, it shifts down. */
            size_t kp = krepr_at(buf, bufsz, 1, ck, tr), kl = kp - 1, pos;
            int boxed = ck && ck->type == RAY_LIST;
            ray_release(ck);
            if (kl && ((buf[1] == ',' && !boxed) || buf[1] == '+' || memchr(buf + 1, '$', kl))) {
                buf[0] = '(';
                pos = kp;
                if (pos + 1 < bufsz) buf[pos++] = ')'; else *tr = 1;
            } else {
                memmove(buf, buf + 1, kl);
                pos = kl;
            }
            if (pos + 1 < bufsz) buf[pos++] = '!'; else *tr = 1;
            pos = krepr_at(buf, bufsz, pos, cv, tr);
            ray_release(cv);
            buf[pos] = '\0';
            return;
        }
    }
    if (val->type == RAY_LIST) {
        int64_t n = q_count(val);
        ray_t** e = (ray_t**)ray_data(val);
        if (n == 0) {
            if ((size_t)snprintf(buf, bufsz, "()") >= bufsz) *tr = 1;
            return;
        }
        if (n == 1) {
            if (bufsz > 1) { buf[0] = ','; krepr_into(e[0], buf + 1, bufsz - 1, tr); } else *tr = 1;
            return;
        }
        size_t pos = 0;
        if (pos + 1 < bufsz) buf[pos++] = '('; else *tr = 1;
        for (int64_t i = 0; i < n; i++) {
            if (i) { if (pos + 1 < bufsz) buf[pos++] = ';'; else *tr = 1; }
            pos = krepr_at(buf, bufsz, pos, e[i], tr);
        }
        if (pos + 1 < bufsz) buf[pos++] = ')'; else *tr = 1;
        buf[pos] = '\0';
        return;
    }
    /* string vector inline: `("hello,world";,"1")` (ref/file-text.md:348) */
    if (val->type == RAY_STR && ray_is_vec(val)) {
        int64_t n = q_count(val);
        if (n == 0) { if ((size_t)snprintf(buf, bufsz, "()") >= bufsz) *tr = 1; return; }
        size_t pos = 0;
        if (pos + 1 < bufsz) buf[pos++] = (n == 1) ? ',' : '('; else *tr = 1;
        for (int64_t i = 0; i < n; i++) {
            if (i) { if (pos + 1 < bufsz) buf[pos++] = ';'; else *tr = 1; }
            ray_t* ia = ray_i64(i);
            ray_t* it = ray_at_fn(val, ia);
            ray_release(ia);
            if (!it || RAY_IS_ERR(it)) { if (it) ray_release(it); break; }
            if (pos + 2 >= bufsz) { *tr = 1; ray_release(it); break; }
            size_t avail = bufsz - pos - 1;          /* same reserve krepr_at keeps */
            if (n > 1 && it->type == -RAY_STR && ray_str_len(it) == 1) {
                buf[pos] = ',';
                *tr |= fmt_qstring(it, buf + pos + 1, avail - 1);
            } else if (it->type == RAY_CHARV || it->type == -RAY_CHARV) {
                krepr_into(it, buf + pos, avail, tr);
            } else
                *tr |= fmt_qstring(it, buf + pos, avail);
            ray_release(it);
            pos += strlen(buf + pos);
        }
        if (n > 1) { if (pos + 1 < bufsz) buf[pos++] = ')'; else *tr = 1; }
        buf[pos] = '\0';
        return;
    }
    int t2;
    fmt_into(val, buf, bufsz, &t2);
    *tr |= t2;
}

static void fmt_krepr_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    *trunc = 0;
    krepr_into(val, buf, bufsz, trunc);
}

void q_fmt_krepr(ray_t* val, char* buf, size_t bufsz) {
    int tr;
    fmt_krepr_into(val, buf, bufsz, &tr);
}

/* THE growth home: render into a heap buffer big enough for the WHOLE display, and hand it over
 * with *len set.  NULL means it could not be produced (allocation failure, or past the cap) —
 * never a silent prefix.  Grows while the render REPORTS it dropped bytes, which every write into
 * the DESTINATION now answers exactly: comparing rendered LENGTHS instead would be unsound, because
 * the unclipped renderer SKIPS a whole token it cannot fit (qe_fits) and so can produce the same
 * length at two capacities and far more at a third — a long enough symbol made `-3!` answer "".
 * The report does NOT cover the fixed per-ELEMENT staging of a list item or a k-form line: a bigger
 * destination cannot fix a per-element cap, so reporting one would only run growth to the cap.
 * A grid cell and a dict row are not among them: their stage grows (qcell). */
static char* fmt_grow(void (*render)(ray_t*, char*, size_t, int*), ray_t* val, size_t* len) {
    size_t cap = 8192;
    char*  buf = malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        int trunc = 0;
        render(val, buf, cap, &trunc);
        if (!trunc) { *len = strlen(buf); return buf; }
        if (cap >= FMT_GROW_MAX) { free(buf); return NULL; }
        char* nb = realloc(buf, cap * 2);
        if (!nb) { free(buf); return NULL; }
        buf = nb;
        cap *= 2;
    }
}

char* q_fmt_console_alloc(ray_t* val, size_t* len) { return fmt_grow(fmt_console_into, val, len); }

bool q_fmt_shows_nothing(ray_t* val) {
    return Q_IS_GENERIC_NULL(val) || (val && val->type == RAY_LIST && q_count(val) == 0)
        || (val && val->type == RAY_DICT && !dict_is_tabular(val) && q_count(val) == 0);
}

ray_t* q_fmt_display_charv(ray_t* val, int modern) {
    size_t len;
    /* kdb's `.Q.s enlist(::)` is ",::\n" where its console prints `::` (peachq-org/peachq#121) */
    int lone_null = !modern && val && val->type == RAY_LIST && q_count(val) == 1
                    && Q_IS_GENERIC_NULL(((ray_t**)ray_data(val))[0]);
    char*  buf = fmt_grow(lone_null ? fmt_krepr_into : modern ? fmt_modern_into : fmt_classic_into, val, &len);
    if (!buf) return q_err(QE_WSFULL);
    char* nb = realloc(buf, len + 2);
    if (!nb) { free(buf); return q_err(QE_WSFULL); }
    nb[len] = '\n';
    ray_t* r = ray_charv(nb, (int64_t)(len + 1));
    free(nb);
    return r;
}

ray_t* q_fmt_krepr_charv(ray_t* val) {
    size_t len;
    char*  buf = fmt_grow(fmt_krepr_into, val, &len);
    if (!buf) return q_err(QE_WSFULL);
    ray_t* r = ray_charv(buf, (int64_t)len);
    free(buf);
    return r;
}

/* A projection's bound argument is an item, one line of k-repr (`{x}[(1;`a)]`), grown like `-3!`: no per-item cap. */
static void fmt_bound_arg(ray_t* a) {
    size_t len;
    char*  buf = a->type == RAY_QFN ? NULL : fmt_grow(fmt_krepr_into, a, &len);
    if (!buf) { fmt_list_elem(a); return; }
    qe_putn(buf, len);
    free(buf);
}

static RAY_TLS int32_t g_lines_rows, g_lines_cols;   /* fmt_grow passes no context: q_fmt_lines' clip size */
static RAY_TLS int64_t g_cell_row;                   /* and q_fmt_cells' element */
static RAY_TLS int     g_cell_facts;

static void fmt_lines_into(ray_t* val, char* buf, size_t bufsz, int* trunc) {
    fmt_sized_into(val, g_lines_rows, g_lines_cols, buf, bufsz, trunc);
}

static void fmt_cell_into(ray_t* vec, char* buf, size_t bufsz, int* trunc) {
    *trunc = cell_into(vec, g_cell_row, g_cell_facts, buf, bufsz);
}

ray_t* q_fmt_lines(ray_t* val, int64_t rows, int64_t cols) {
    if (q_fmt_shows_nothing(val)) return ray_list_new(0);
    int32_t crows = 0, ccols = 0;
    q_console_clip(&crows, &ccols);
    g_lines_rows = rows == NULL_I64 ? crows : rows < 1 ? 3 : rows > INT32_MAX - 2 ? INT32_MAX : (int32_t)rows + 2;
    g_lines_cols = cols == NULL_I64 ? ccols : cols < 2 ? 3 : cols > INT32_MAX - 1 ? INT32_MAX : (int32_t)cols + 1;
    size_t len;
    char*  buf = fmt_grow(fmt_lines_into, val, &len);
    if (!buf) return q_err(QE_WSFULL);
    ray_t* out = ray_list_new(0);
    for (size_t at = 0; at <= len && !RAY_IS_ERR(out);) {
        const char* nl = memchr(buf + at, '\n', len - at);
        size_t l = nl ? (size_t)(nl - (buf + at)) : len - at;
        ray_t* s = ray_charv(buf + at, (int64_t)l);
        out = ray_list_append(out, s);
        ray_release(s);
        at += l + 1;
    }
    free(buf);
    return out;
}

ray_t* q_fmt_cells(ray_t* vec) {
    int64_t n = q_count(vec);
    ray_t* out = ray_list_new(n);
    g_cell_facts = cell_facts(vec, n);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(out); i++) {
        size_t len;
        g_cell_row = i;
        char* cb = fmt_grow(fmt_cell_into, vec, &len);
        if (!cb) { ray_release(out); return q_err(QE_WSFULL); }
        ray_t* s = ray_charv(cb, (int64_t)len);
        free(cb);
        out = ray_list_append(out, s);
        ray_release(s);
    }
    return out;
}
