// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_vecop.c — the typed elementwise loops behind q_vecop.h.
 *
 * Three lanes carry every numeric pair this file admits: BYTE (the 1-byte tags, whose
 * only null is the char blank, and no tolerance), INT (int64, nulls as NULL_I64)
 * and DBL (double, nulls as NaN).  A same-type temporal rides INT on its own
 * PAYLOAD — a common unit would buy nothing and overflow i64 past year 2292.  % alone reads it on DBL, below.
 * A symbol rides INT for = and <> alone, as its interned id.  A guid pair rides a fourth, GUID, for = <> & | ^,
 * as its sixteen bytes, the scalar kernel's memcmp: a null is all zero bytes, so a null equals a null
 * (basics/comparison.md:187).  Each operand is brought to its lane's width a run at a time — an already-wide
 * vector in place, a narrow one widened into stack scratch, an atom read once (a short or int pair is read in
 * place on INT instead: narrow_body) —
 * and one loop per operand shape decides that run.  Which lane a pair
 * lands on is not a preference: it reproduces the kernels' own split, so the
 * answer is the kernels' answer.
 *   ordering (< <= > >=)  ops/cmp.c int_cmp_lane: INT only when both operands
 *                         are int-lane tags, else the double tail with the
 *                         tolerance band; bool is NOT an int-lane tag there.
 *   equality (= <>)       ops/cmp.c ray_eq_fn's is_float_op test: the double
 *                         tail (tolerant) when either side is a float, else
 *                         the integer read.
 *   min/max/fill (& | ^)  the result tag is q_type_common, the published
 *                         mixed-pair law, and the lane follows it.  A bool
 *                         operand can therefore land on a lane the scalar
 *                         kernel would not have picked; 0 and 1 order the same
 *                         way on all three, which is why that is safe.
 * ops/cmp.c's cmp_pick compares with tolerance OFF, so & and | never tolerate.
 *
 * + - * div mod ride INT on the integer tags (div and mod on every int-backed
 * count, + - * on a temporal pair that counts in one unit, + - on any other
 * clock or instant pair through the kernel's nanosecond law).  Their result tag is
 * not the operands' — ops/arith.c promotes (`5h+3h` is an int) — so the lane
 * computes in i64 and CONSTRUCTS the promoted tag, read off lang/internal.h's
 * arith_int_type / div_type / mod_type, or for a temporal off the kernel itself
 * (temporal_rt), never a table.
 * Overflow is left alone: two's-complement wrap in unsigned space, whose
 * landing on a sentinel (`0W+1` is 0N) is incidental and stays so.
 *
 * + - * div mod beside a float or real, % on every plain number or temporal, and xexp xlog on every plain number,
 * ride DBL instead: ops/arith.c answers a null for either null operand, else
 * reads each through as_f64 (`0W` a large finite), applies one IEEE op and
 * answers promote_float_type's tag (mod its grid's, div x's, % xexp xlog a float).  The
 * lane reads nulls as NaN, which every op propagates, narrows a real through
 * `float` and writes every NaN as the null.  A char stays out.  A temporal rides DBL under %, and under + - * div
 * mod beside a float, real or datetime where the kernel reads it through as_f64 too (temporal_float_rt); an
 * int-backed answer lands as float_lane_atom's.
 */
#include "qlang/q_count.h"
#include "qlang/ops/q_vecop.h"
#include "qlang/ops/q_dollar.h"        /* q_dollar_float_lane — q div rounds its float divisor */
#include "qlang/q_registry_internal.h" /* the compare/min2/max2/fill/null/xbar wrapper roster */
#include "qlang/base/q_type.h"         /* q_type_common + the numeric/float tag memberships */
#include "qlang/q_builtins.h"         /* q_string_fn — a byte vector strings whole */
#include "lang/eval.h"                 /* ray_lt_fn/ray_gt_fn/..., ray_cmp_tol_far, ray_xbar_fn */
#include "lang/internal.h"             /* as_f64 / as_i64 / arith_int_type — the atom lane reads */
#include "lang/cal.h"                  /* NS_PER_DAY */
#include "table/sym.h"
#include "core/pardbg.h"
#include "core/runner.h"
#include <math.h>
#include <string.h>

typedef enum {
    VO_NONE = 0, VO_LT, VO_LE, VO_GT, VO_GE, VO_EQ, VO_NE, VO_MIN, VO_MAX, VO_FILL,
    VO_ADD, VO_SUB, VO_MUL, VO_IDIV, VO_MOD, VO_DIV, VO_XEXP, VO_XLOG, VO_XBAR
} vop_t;
typedef enum { VU_NONE = 0, VU_ABS, VU_NEG, VU_FLOOR, VU_CEIL, VU_FLT } vuop_t;
typedef enum { LN_BYTE = 1, LN_INT, LN_DBL, LN_GUID } lane_t;

static vop_t op_of(ray_t* (*f)(ray_t*, ray_t*)) {
    uintptr_t p = (uintptr_t)f;
    if (p == (uintptr_t)ray_lt_fn) return VO_LT;
    if (p == (uintptr_t)ray_lte_fn) return VO_LE;
    if (p == (uintptr_t)ray_gt_fn) return VO_GT;
    if (p == (uintptr_t)ray_gte_fn) return VO_GE;
    if (p == (uintptr_t)q_eq_wrap) return VO_EQ;
    if (p == (uintptr_t)q_ne_wrap) return VO_NE;
    if (p == (uintptr_t)q_min2_wrap) return VO_MIN;
    if (p == (uintptr_t)q_max2_wrap) return VO_MAX;
    if (p == (uintptr_t)q_fill_wrap) return VO_FILL;
    if (p == (uintptr_t)ray_add_fn) return VO_ADD;
    if (p == (uintptr_t)ray_sub_fn) return VO_SUB;
    if (p == (uintptr_t)ray_mul_fn) return VO_MUL;
    if (p == (uintptr_t)ray_idiv_fn || p == (uintptr_t)q_div_wrap) return VO_IDIV;
    if (p == (uintptr_t)ray_mod_fn || p == (uintptr_t)q_mod_wrap) return VO_MOD;
    if (p == (uintptr_t)ray_div_fn) return VO_DIV;
    if (p == (uintptr_t)q_xexp_wrap) return VO_XEXP;
    if (p == (uintptr_t)q_xlog_wrap) return VO_XLOG;
    if (p == (uintptr_t)q_xbar_wrap) return VO_XBAR;
    return VO_NONE;
}

static int is_arith(vop_t op) { return op >= VO_ADD && op <= VO_XLOG; }

/* the lane memberships ops/cmp.c turns on and the type axis does not name: the
 * 1-byte payloads, and int_cmp_lane's own set (which excludes bool) */
static int byte_tag(int8_t t) { return t == RAY_BOOL || ray_is_bytelike(t); }
static int int_tag(int8_t t) {
    return t == RAY_I64 || t == RAY_I32 || t == RAY_I16 || ray_is_bytelike(t) || RAY_IS_TEMPORAL(t);
}
/* Every tag the compare and pick lanes read; the datetime stays out, its tolerance band being
 * one q_type_is_float_tag does not name. */
static int lane_tag(int8_t t) { return q_type_is_num_tag(t) || t == RAY_CHARV || RAY_IS_TEMPORAL(t); }
/* = <> and ^ read a symbol as its interned id, which a vector holds only on the runtime domain: a loaded file's ids
 * are positions in its own. */
static int runtime_ids(ray_t* v, int vec) { return !vec || ray_sym_vec_domain(v) == ray_sym_runtime_domain(); }
static int sym_lane(vop_t op, ray_t* v, int8_t t, int vec) {
    return t == RAY_SYM && (op == VO_EQ || op == VO_NE) && runtime_ids(v, vec);
}
static int guid_lane(vop_t op, int8_t t) { return t == RAY_GUID && op >= VO_EQ && op <= VO_FILL; }
static int answers_bool(vop_t op) { return op >= VO_LT && op <= VO_NE; }

/* ===== operand widening ==================================================
 * The vectorized form of lang/internal.h's as_f64 / as_i64 — the LANE READ the
 * scalar kernels perform on each atom, with the source's null sentinel carried
 * to the lane's own.  `$` would ANSWER the same: ref/cast.md:195-203 rules a
 * narrowing infinity finite in the wider type (`float$0Wh` is 32767f), which
 * is as_f64's reading too, and the sweep pins the two together.  It is not
 * called because a hot elementwise loop has no business routing through the
 * user-visible cast verb — layering, not disagreement. */

static void widen_f(double* o, const void* s, int8_t t, int64_t n) {
    switch (t) {
        case RAY_BOOL: {
            const uint8_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] ? 1.0 : 0.0;
            break;
        }
        RAY_BYTE_CASES: {
            const uint8_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = (double)p[i];
            break;
        }
        case RAY_I16: {
            const int16_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] == NULL_I16 ? NULL_F64 : (double)p[i];
            break;
        }
        case RAY_I32:
        RAY_TEMPORAL32_CASES: {
            const int32_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] == NULL_I32 ? NULL_F64 : (double)p[i];
            break;
        }
        case RAY_I64:
        RAY_TEMPORAL64_CASES: {
            const int64_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] == NULL_I64 ? NULL_F64 : (double)p[i];
            break;
        }
        default: {
            const float* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = (double)p[i];
            break;
        }
    }
}

static void widen_j(int64_t* o, const void* s, int8_t t, int64_t n) {
    switch (t) {
        case RAY_BOOL: {
            const uint8_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] ? 1 : 0;
            break;
        }
        RAY_BYTE_CASES: {
            const uint8_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = (int64_t)p[i];
            break;
        }
        case RAY_I16: {
            const int16_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] == NULL_I16 ? NULL_I64 : (int64_t)p[i];
            break;
        }
        default: {
            const int32_t* p = s;
            for (int64_t i = 0; i < n; i++) o[i] = p[i] == NULL_I32 ? NULL_I64 : (int64_t)p[i];
            break;
        }
    }
}

static double atom_f(ray_t* v) { return RAY_ATOM_IS_NULL(v) ? NULL_F64 : as_f64(v); }
static int64_t atom_j(ray_t* v) { return atom_is_oob_null(v) ? NULL_I64 : as_i64(v); }

/* One operand as its lane reads it: a vector's payload (NULL for an atom, which broadcasts) or the atom's value,
 * read once at the lane's width. */
typedef struct {
    const void* p;
    int8_t t;
    uint8_t attrs;                         /* a symbol vector's id width */
    union { double d; int64_t j; int32_t i; int16_t h; uint8_t b; uint8_t g[16]; } a;
} arg_t;

static arg_t arg_make(ray_t* v, int8_t tag, int vec, lane_t ln) {
    arg_t o = {.p = !vec ? NULL : tag == RAY_SYM ? ray_vec_get(v, 0) : ray_data(v), .t = tag, .attrs = v->attrs};
    if (vec) return o;
    switch (ln) {
        case LN_BYTE: o.a.b = tag == RAY_BOOL ? (v->b8 ? 1 : 0) : v->u8; break;
        case LN_INT: o.a.j = tag == RAY_SYM ? v->i64 : atom_j(v); break;
        case LN_GUID: memcpy(o.a.g, ray_guid_bytes(v), 16); break;
        default: o.a.d = atom_f(v); break;
    }
    return o;
}

/* Widened in cache-sized runs, not whole: a narrow operand of a big vector would otherwise cost a heap buffer the
 * size of the answer, which outweighs the work.  Rows [i, i+m) of an operand at its lane's width, m <= LANE_RUN:
 * the payload itself where it is already that wide, else `buf`. */
enum { LANE_RUN = 1024 };

static const double* flt_run(double* buf, const arg_t* a, int64_t i, int64_t m) {
    if (!a->p) return &a->a.d;
    if (a->t == RAY_F64 || RAY_IS_TEMPORALF(a->t)) return (const double*)a->p + i;
    widen_f(buf, (const char*)a->p + i * ray_type_sizes[a->t], a->t, m);
    return buf;
}

static const int64_t* int_run(int64_t* buf, const arg_t* a, int64_t i, int64_t m) {
    if (!a->p) return &a->a.j;
    int sym = a->t == RAY_SYM;
    if (a->t == RAY_I64 || RAY_IS_TEMPORAL64(a->t) || (sym && (a->attrs & RAY_SYM_W_MASK) == RAY_SYM_W64))
        return (const int64_t*)a->p + i;
    if (sym) for (int64_t k = 0; k < m; k++) buf[k] = ray_read_sym(a->p, i + k, RAY_SYM, a->attrs);
    else widen_j(buf, (const char*)a->p + i * ray_type_sizes[a->t], a->t, m);
    return buf;
}

/* q div's float divisor as the long it casts to, so the int lane divides it exactly; a NaN is the long null */
static const int64_t* count_run(int64_t* buf, const arg_t* a, int64_t i, int64_t m) {
    double fbuf[LANE_RUN];
    const double* p = flt_run(fbuf, a, i, m);
    for (int64_t k = 0; k < (a->p ? m : 1); k++) buf[k] = p[k] != p[k] ? NULL_I64 : q_dollar_float_lane(RAY_I64, p[k]);
    return buf;
}

static const uint8_t* byte_run(const arg_t* a, int64_t i) { return a->p ? (const uint8_t*)a->p + i : &a->a.b; }

/* Everything one call decides, fixed before the first row.  A lane BODY answers rows [i0, i0+m) of `out`, m <=
 * LANE_RUN: it reads the context and the operands, writes those rows and its own stack scratch, nothing else, and
 * returns whether it wrote a null. */
typedef struct vctx_s vctx_t;
struct vctx_s {
    int (*body)(const vctx_t* c, int64_t i0, int64_t m);
    arg_t x, y;
    void* out;
    int8_t rt;
    vop_t op;
    int tol, bnul;                         /* decide_d's tolerance and decide_b's fill null */
    int64_t sx, sy;                        /* temporal_rt's ns factors */
    vuop_t uop;
    double (*fn)(double);                  /* VU_FLT's libm function */
    int round_y;                           /* q div's and mod's float divisor is the long it casts to */
    int int_width;                         /* narrow_body's operand width */
};

/* THE lane kernel: rows [start, end) of the answer, for ANY range, cut into the runs a body's scratch holds.  Ranges
 * that do not overlap may run at once: a kernel shares nothing it writes, which is why the null flag is returned
 * and not set on the vector. */
static int lane_kernel(void* ctx, int64_t start, int64_t end) {
    const vctx_t* c = ctx;
    int any = 0;
    for (int64_t i0 = start; i0 < end; i0 += LANE_RUN) any |= c->body(c, i0, end - i0 < LANE_RUN ? end - i0 : LANE_RUN);
    return any;
}

/* THE driver: it allocates the answer, has the rows walked and sets the combined flag — after the join, never from
 * a task.  The loops write the sentinels themselves and a fresh vector has no index to drop, so the attr is all
 * ray_vec_set_null would add — once, not per null.  A lane cannot fail, so there is no error to carry back. */
static ray_t* lane_drive(vctx_t* c, int64_t n) {
    ray_t* out = ray_vec_new(c->rt, n);
    if (!out || RAY_IS_ERR(out)) return out;
    out->len = n;
    c->out = ray_data(out);
    if (ray_run_any(n, ray_pardbg_min(RAY_PARALLEL_THRESHOLD), lane_kernel, c)) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* One loop per operand shape (vector-vector, vector-atom, atom-vector), so every
 * loop reads at a compile-time stride and vectorizes; BODY sees x, y and i.  The users below name a body's own
 * locals: px/py (the run), xv/yv (is a vector), m, i0, c and any. */
#define SHAPED(T, PX, PY, XV, YV, N, BODY)                                         \
    do {                                                                           \
        const T *px_ = (const T*)(PX), *py_ = (const T*)(PY);                      \
        if ((XV) && (YV)) {                                                        \
            for (int64_t i = 0; i < (N); i++) {                                    \
                T x = px_[i], y = py_[i];                                          \
                (void)x;                   /* ^ on the int lane reads y alone */   \
                BODY;                                                              \
            }                                                                      \
        } else if (XV) {                                                           \
            const T y = *py_;                                                      \
            for (int64_t i = 0; i < (N); i++) { T x = px_[i]; (void)x; BODY; }     \
        } else {                                                                   \
            const T x = *px_;                                                      \
            (void)x;                                                               \
            for (int64_t i = 0; i < (N); i++) { T y = py_[i]; BODY; }              \
        }                                                                          \
    } while (0)

/* The double lane's store: V is the answer, Z whether it is the null, which
 * lands as the result tag's own sentinel; a real result narrows through float. */
#define DBL_W(T, NUL, V, Z)                                                        \
    do {                                                                           \
        T* d = (T*)c->out + i0;                                                    \
        SHAPED(double, px, py, xv, yv, m, {                                        \
            double v = (V);                                                        \
            int z = (Z);                                                           \
            d[i] = z ? (NUL) : (T)v;                                               \
            any |= z;                                                              \
        });                                                                        \
    } while (0)
#define DBL_STORE(V, Z)                                                            \
    do {                                                                           \
        if (c->rt == RAY_F32) DBL_W(float, NULL_F32, V, Z);                        \
        else DBL_W(double, NULL_F64, V, Z);                                        \
    } while (0)

/* ===== the decision pass =================================================
 * One byte per element: a comparison's own answer, or for & | ^ the mask
 * "take the LEFT operand here".  Branch-free, so the null cases select rather
 * than jump. */

#define NUL_J(v) ((v) == NULL_I64)
#define NUL_B(v) ((int)(v) == bnul)
/* The exact lanes order by value alone: NULL_I64 is the least int64, so a null
 * already sits under each value and equals itself, and the byte lane's blank is
 * an in-band 32 (basics/comparison.md).  Only ^ asks for the null. */
#define DEC_V(T, E) SHAPED(T, px, py, xv, yv, n, m[i] = (uint8_t)(E))
#define DEC_EXACT(T, ISNUL)                                                        \
    switch (op) {                                                                  \
        case VO_LT: case VO_MIN: DEC_V(T, x < y); break;                           \
        case VO_LE: DEC_V(T, x <= y); break;                                       \
        case VO_GT: case VO_MAX: DEC_V(T, x > y); break;                           \
        case VO_GE: DEC_V(T, x >= y); break;                                       \
        case VO_EQ: DEC_V(T, x == y); break;                                       \
        case VO_NE: DEC_V(T, x != y); break;                                       \
        default: DEC_V(T, ISNUL(y)); break;                                        \
    }

/* The double lane: a NaN is the least value and equals itself; > <= >= are < with its operands swapped or negated. */
RAY_INLINE int less_d(double x, double y, int tol) {
    return ((x != x) & (y == y)) | ((x < y) & (!tol || ray_cmp_tol_far(x, y)));
}
RAY_INLINE int equal_d(double x, double y) { return ((x != x) == (y != y)) & !ray_cmp_tol_far(x, y); }

/* `tol` is ops/cmp.c's tol_pair for this pair, which only the orderings consult:
 * = and <> tolerate on the double lane whatever the pair.  `bnul` is the null ^
 * fills: 0x20 for a char (kdb-true `null " "`), and a value no byte can hold for
 * the bool/byte tags, which have none. */
static void decide_d(uint8_t* m, vop_t op, int tol, const double* px, const double* py, int xv, int yv, int64_t n) {
    /* `tol` is hoisted out of the loops: a run-time flag in the body stops GCC vectorizing it */
    switch (op) {
        case VO_LT: if (tol) DEC_V(double, less_d(x, y, 1)); else DEC_V(double, less_d(x, y, 0)); break;
        case VO_GT: if (tol) DEC_V(double, less_d(y, x, 1)); else DEC_V(double, less_d(y, x, 0)); break;
        case VO_GE: if (tol) DEC_V(double, !less_d(x, y, 1)); else DEC_V(double, !less_d(x, y, 0)); break;
        case VO_LE: if (tol) DEC_V(double, !less_d(y, x, 1)); else DEC_V(double, !less_d(y, x, 0)); break;
        case VO_EQ: DEC_V(double, equal_d(x, y)); break;
        case VO_NE: DEC_V(double, !equal_d(x, y)); break;
        default: break;                    /* & | ^ decide as they pick: sel_dbl_body */
    }
}

static void decide_j(uint8_t* m, vop_t op, const int64_t* px, const int64_t* py, int xv, int yv, int64_t n) {
    DEC_EXACT(int64_t, NUL_J);
}

static void decide_b(uint8_t* m, vop_t op, int bnul, const uint8_t* px, const uint8_t* py, int xv, int yv, int64_t n) {
    DEC_EXACT(uint8_t, NUL_B);
}

#define NUL_H(v) ((v) == NULL_I16)
#define NUL_I(v) ((v) == NULL_I32)
static void decide_h(uint8_t* m, vop_t op, const int16_t* px, const int16_t* py, int xv, int yv, int64_t n) {
    DEC_EXACT(int16_t, NUL_H);
}

static void decide_i(uint8_t* m, vop_t op, const int32_t* px, const int32_t* py, int xv, int yv, int64_t n) {
    DEC_EXACT(int32_t, NUL_I);
}

/* ===== the compare and pick bodies =======================================
 * A comparison's decision IS its result, so it lands in the answer itself; & | ^ on the exact lanes decide into a
 * stack mask and pick through it. */
static int sel_byte_body(const vctx_t* c, int64_t i0, int64_t m) {
    const uint8_t *px = byte_run(&c->x, i0), *py = byte_run(&c->y, i0);
    int xv = c->x.p != NULL, yv = c->y.p != NULL;
    uint8_t mask[LANE_RUN], *d = (uint8_t*)c->out + i0;
    decide_b(answers_bool(c->op) ? d : mask, c->op, c->bnul, px, py, xv, yv, m);
    if (!answers_bool(c->op)) SHAPED(uint8_t, px, py, xv, yv, m, d[i] = mask[i] ? x : y);
    return 0;                              /* a byte lane's only null is the blank, which is in-band */
}

/* The picked operand's value, carried to the result tag.  Both operands are
 * already the lane's width and a lane null is the lane's own sentinel, so the
 * narrowing here is the whole of what the cast home would have done. */
#define PICK_J(T, NUL)                                                             \
    do {                                                                           \
        T* d = (T*)c->out + i0;                                                    \
        SHAPED(int64_t, px, py, xv, yv, m, {                                       \
            int64_t v = mask[i] ? x : y;                                           \
            int z = v == NULL_I64;                                                 \
            d[i] = z ? (NUL) : (T)v;                                               \
            any |= z;                                                              \
        });                                                                        \
    } while (0)

static int sel_int_body(const vctx_t* c, int64_t i0, int64_t m) {
    int64_t xbuf[LANE_RUN], ybuf[LANE_RUN];
    const int64_t *px = int_run(xbuf, &c->x, i0, m), *py = int_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    uint8_t mask[LANE_RUN];
    decide_j(answers_bool(c->op) ? (uint8_t*)c->out + i0 : mask, c->op, px, py, xv, yv, m);
    if (answers_bool(c->op)) return 0;
    int w = ray_type_sizes[c->rt];       /* a temporal narrows by its payload width, not its tag */
    if (w == 2) PICK_J(int16_t, NULL_I16);
    else if (w == 4) PICK_J(int32_t, NULL_I32);
    else PICK_J(int64_t, NULL_I64);
    return any;
}
#undef PICK_J

/* & | ^ on the double lane are decided and picked in one pass, each a plain select
 * GCC can vectorize.  Nulls are the least value: & is null where either side is,
 * | reads a null y as -0w and is null only where both are, ^ takes x exactly
 * where y is null.  Ties take y, as the exact lanes' decision does. */
#define NUL_LEAST(v) ((v) != (v) ? -INFINITY : (v))
static int sel_dbl_body(const vctx_t* c, int64_t i0, int64_t m) {
    double xbuf[LANE_RUN], ybuf[LANE_RUN];
    const double *px = flt_run(xbuf, &c->x, i0, m), *py = flt_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    switch (c->op) {
        case VO_MIN: DBL_STORE(x < y ? x : y, (x != x) | (y != y)); break;
        case VO_MAX: DBL_STORE(x > NUL_LEAST(y) ? x : NUL_LEAST(y), (x != x) & (y != y)); break;
        case VO_FILL: DBL_STORE(y != y ? x : y, (x != x) & (y != y)); break;
        default: decide_d((uint8_t*)c->out + i0, c->op, c->tol, px, py, xv, yv, m); break;
    }
    return any;
}
#undef NUL_LEAST

static int guid_zero(const uint8_t* p) {
    uint64_t a, b;
    memcpy(&a, p, 8);
    memcpy(&b, p + 8, 8);
    return (a | b) == 0;
}

/* ^ takes x exactly where y is the all-zero guid, and is null only where both are; & and | pick by unsigned byte
 * order, where the null is the least guid */
static int guid_body(const vctx_t* c, int64_t i0, int64_t m) {
    size_t sx = c->x.p ? 16 : 0, sy = c->y.p ? 16 : 0;
    const uint8_t* px = c->x.p ? (const uint8_t*)c->x.p + i0 * 16 : c->x.a.g;
    const uint8_t* py = c->y.p ? (const uint8_t*)c->y.p + i0 * 16 : c->y.a.g;
    if (c->op == VO_MIN || c->op == VO_MAX) {
        uint8_t* g = (uint8_t*)c->out + i0 * 16;
        int any = 0, lt = c->op == VO_MIN;
        for (int64_t i = 0; i < m; i++, px += sx, py += sy, g += 16) {
            memcpy(g, (memcmp(px, py, 16) < 0) == lt ? px : py, 16);
            any |= guid_zero(g);
        }
        return any;
    }
    if (c->op == VO_FILL) {
        uint8_t* g = (uint8_t*)c->out + i0 * 16;
        int any = 0;
        for (int64_t i = 0; i < m; i++, px += sx, py += sy, g += 16) {
            int yn = guid_zero(py);
            memcpy(g, yn ? px : py, 16);
            any |= yn && guid_zero(px);
        }
        return any;
    }
    uint8_t* d = (uint8_t*)c->out + i0;
    uint8_t ne = c->op == VO_NE;
    for (int64_t i = 0; i < m; i++, px += sx, py += sy) d[i] = (uint8_t)ray_guid_eq(px, py) ^ ne;
    return 0;
}

/* ^ over runtime-domain symbol ids into a W64 answer: id 0 is the null symbol, which no flag marks */
static int sym_fill_body(const vctx_t* c, int64_t i0, int64_t m) {
    int64_t xbuf[LANE_RUN], ybuf[LANE_RUN];
    const int64_t *px = int_run(xbuf, &c->x, i0, m), *py = int_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL;
    int64_t* d = (int64_t*)c->out + i0;
    SHAPED(int64_t, px, py, xv, yv, m, d[i] = y ? y : x);
    return 0;
}

/* ===== the arithmetic lane ===============================================
 * The plain integer tags + - * read on INT.  A char is out (its 0x20 null is
 * in-band, and the byte lane's own reading of it is not arithmetic's); a float
 * goes to DBL; a temporal is temporal_rt's, or temporal_float_rt's beside a float side.  ray_is_byte_only keeps a byte,
 * which widens like any other operand.
 * div and mod read every int-backed count, a char's code point included. */
static int arith_tag(int8_t t) {
    return t == RAY_BOOL || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || ray_is_byte_only(t);
}
static int counts_tag(vop_t op, int8_t t) {
    return op == VO_IDIV || op == VO_MOD ? int_tag(t) || t == RAY_BOOL : arith_tag(t);
}

/* The tag map_binary would have built for this pair: the kernel's own atom
 * answer, raised to the widest int operand by its "integer width follows the
 * wider vector operand" rule (bool is not one of those widths).  Where the two
 * disagree the lane DECLINES, so the per-element road decides it.  div and mod
 * answer their published grid as it stands: the kernel's tag, never widened.
 * 0 = not this lane's. */
static int8_t arith_rt(vop_t op, int8_t xt, int8_t yt) {
    if (op == VO_IDIV || op == VO_MOD) {
        int8_t rt = op == VO_IDIV ? div_type(xt, yt) : mod_type(xt, yt);
        return rt == RAY_I16 || rt == RAY_I32 || rt == RAY_I64 || RAY_IS_TEMPORAL(rt) ? rt : 0;
    }
    int8_t w = 0;
    if (xt != RAY_BOOL && xt > w) w = xt;
    if (yt != RAY_BOOL && yt > w) w = yt;
    int8_t rt = arith_int_type(xt, yt);
    if (rt != RAY_I16 && rt != RAY_I32 && rt != RAY_I64) return 0;
    return rt >= w ? rt : 0;
}

/* + - * beside a temporal ride INT on the payloads where both operands count in one unit: a plain integer beside a
 * temporal (an offset or a scale), two of one kind, or a timestamp beside a timespan, both nanoseconds.  The tag is
 * the kernel's own answer for the pair, asked once of two zeros; a pair it refuses, or answers off the integer lane,
 * declines.  A char or real offset stays the kernel's.  0 = not this lane's.
 * Any other + or - of two clock or instant kinds (a minute pair, `d+t`, `p-u`) is the kernel's nanosecond law
 * instead: both read through temporal_as_ns, wrapped, then cut to the answer's unit as duration_pair does.  *sx and
 * *sy come back as those ns factors, y's negated for -, and 0 when the payloads combine as they stand.  A month
 * counts civil months and a datetime is a float, so neither has a factor. */
static int64_t ns_per(int8_t t) {
    return t == RAY_TIMESTAMP ? 1 : t == RAY_DATE ? NS_PER_DAY : duration_unit_ns((int8_t)-t);
}
static int8_t temporal_rt(ray_t* (*f)(ray_t*, ray_t*), vop_t op, int8_t xt, int8_t yt, int64_t* sx, int64_t* sy) {
    int tx = RAY_IS_TEMPORAL(xt), ty = RAY_IS_TEMPORAL(yt);
    int via_ns = xt == RAY_MINUTE || xt == RAY_SECOND;
    int one_unit = tx && ty ? (xt == yt && !via_ns) || (RAY_IS_TEMPORAL64(xt) && RAY_IS_TEMPORAL64(yt))
                            : arith_tag(tx ? yt : xt);
    int by_ns = !one_unit && tx && ty && op != VO_MUL && ns_per(xt) && ns_per(yt);
    if (!one_unit && !by_ns) return 0;
    ray_t* a = make_typed_int((int8_t)-xt, 0);
    ray_t* b = make_typed_int((int8_t)-yt, 0);
    ray_t* r = f(a, b);
    int8_t rt = RAY_IS_ERR(r) ? 0 : (int8_t)-r->type;
    if (RAY_IS_ERR(r)) ray_error_free(r);
    else ray_release(r);
    ray_release(a);
    ray_release(b);
    if (!by_ns) return rt == RAY_I32 || RAY_IS_TEMPORAL(rt) ? rt : 0;
    if (rt != RAY_TIMESTAMP && !duration_unit_ns((int8_t)-rt)) return 0;
    *sx = ns_per(xt);
    *sy = op == VO_SUB ? -ns_per(yt) : ns_per(yt);
    return rt;
}

/* One loop per (verb, result width).  The width is loop-invariant, so hoisting
 * it out is what leaves a plain typed loop behind.  A null operand, or a zero
 * divisor (ZERO), answers the result's own sentinel; a WRAPPED value that
 * narrows onto that sentinel is a null too, which is how `0Wi+1i` is 0Ni — so
 * the test is on the narrowed value (`2000.01.02+0W` wraps to the long null
 * and narrows to 2000.01.01). */
#define ARI_W(T, NUL, EXPR, ZERO) ARI_RUN(int64_t, NULL_I64, T, NUL, EXPR, ZERO)
/* TI and NULI the operands' width and null: the wide lane's int64, or narrow_body's own */
#define ARI_RUN(TI, NULI, T, NUL, EXPR, ZERO)                                      \
    do {                                                                           \
        T* d = (T*)c->out + i0;                                                    \
        SHAPED(TI, px, py, xv, yv, m, {                                            \
            T r = (x == (NULI) || y == (NULI) || (ZERO)) ? (NUL) : (T)(EXPR);      \
            d[i] = r;                                                              \
            any |= r == (NUL);                                                     \
        });                                                                        \
    } while (0)

#define ARI_OP(EXPR, ZERO)                                                         \
    do {                                                                           \
        if (w == 8) ARI_W(int64_t, NULL_I64, EXPR, ZERO);                          \
        else if (w == 4) ARI_W(int32_t, NULL_I32, EXPR, ZERO);                     \
        else ARI_W(int16_t, NULL_I16, EXPR, ZERO);                                 \
    } while (0)

static int arith_body(const vctx_t* c, int64_t i0, int64_t m) {
    int64_t xbuf[LANE_RUN], ybuf[LANE_RUN];
    const int64_t *px = int_run(xbuf, &c->x, i0, m);
    const int64_t *py = c->round_y ? count_run(ybuf, &c->y, i0, m) : int_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    int w = ray_type_sizes[c->rt];
    switch (c->op) {
        case VO_ADD: ARI_OP((int64_t)((uint64_t)x + (uint64_t)y), 0); break;
        case VO_SUB: ARI_OP((int64_t)((uint64_t)x - (uint64_t)y), 0); break;
        case VO_MUL: ARI_OP((int64_t)((uint64_t)x * (uint64_t)y), 0); break;
        case VO_IDIV: ARI_OP(floor_div64(x, y), y == 0); break;
        default: ARI_OP(floor_mod64(x, y), y == 0); break;
    }
    return any;
}

/* A short or int pair of one tag, beside it an atom that tag holds, is read in place at its own width: + - *
 * answer an int, which 32-bit wrapping arithmetic gives exactly as the wide lane's low 32 bits, and the tag's least
 * value is its null, ordered under every value as NULL_I64 is on the wide lane. */
#define NARROW_RUN(T, NUL, DECIDE)                                                               \
    do {                                                                                         \
        const T *px = c->x.p ? (const T*)c->x.p + i0 : (const T*)&c->x.a;                        \
        const T *py = c->y.p ? (const T*)c->y.p + i0 : (const T*)&c->y.a;                        \
        switch (c->op) {                                                                         \
            case VO_ADD: ARI_RUN(T, NUL, int32_t, NULL_I32, (uint32_t)x + (uint32_t)y, 0); break;    \
            case VO_SUB: ARI_RUN(T, NUL, int32_t, NULL_I32, (uint32_t)x - (uint32_t)y, 0); break;    \
            case VO_MUL: ARI_RUN(T, NUL, int32_t, NULL_I32, (uint32_t)x * (uint32_t)y, 0); break;    \
            default: DECIDE((uint8_t*)c->out + i0, c->op, px, py, xv, yv, m); break;               \
        }                                                                                        \
    } while (0)

static int narrow_body(const vctx_t* c, int64_t i0, int64_t m) {
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    if (c->int_width == 2) NARROW_RUN(int16_t, NULL_I16, decide_h);
    else NARROW_RUN(int32_t, NULL_I32, decide_i);
    return any;
}
#undef NARROW_RUN

/* Whether an atom holds its value at tag t: a plain integer above t's least value, which is t's null. */
static int narrow_fits(const arg_t* a, int8_t t) {
    int64_t v = a->a.j, hi = t == RAY_I16 ? INT16_MAX : INT32_MAX;
    return arith_tag(a->t) && (v == NULL_I64 || (v >= -hi && v <= hi));
}
static void narrow_atom(arg_t* a, int8_t t) {
    int64_t v = a->a.j;
    if (t == RAY_I16) a->a.h = v == NULL_I64 ? NULL_I16 : (int16_t)v;
    else a->a.i = v == NULL_I64 ? NULL_I32 : (int32_t)v;
}
/* narrow_body's operand width, 0 = the wide lane's: every vector one short or int tag and any atom fitting it, which
 * is then rewritten at that width (a vector's atom slot is unread, so both are) */
static int narrow_args(vctx_t* c) {
    int8_t t = c->x.p ? c->x.t : c->y.t;
    if ((t != RAY_I16 && t != RAY_I32) || (c->x.p ? c->x.t != t : !narrow_fits(&c->x, t)) ||
        (c->y.p ? c->y.t != t : !narrow_fits(&c->y, t)))
        return 0;
    narrow_atom(&c->x, t);
    narrow_atom(&c->y, t);
    return ray_type_sizes[t];
}

/* temporal_rt's nanosecond law: the scaled sum wraps in unsigned space and truncates to the answer's unit, one case
 * per unit so the divisor folds to a constant. */
#define NS_W(T, NUL, UR)                                                                                    \
    do {                                                                                                    \
        T* d = (T*)c->out + i0;                                                                             \
        SHAPED(int64_t, px, py, xv, yv, m, {                                                                \
            T r = x == NULL_I64 || y == NULL_I64                                                            \
                      ? (NUL)                                                                               \
                      : (T)((int64_t)((uint64_t)x * (uint64_t)sx + (uint64_t)y * (uint64_t)sy) / (UR));    \
            d[i] = r;                                                                                       \
            any |= r == (NUL);                                                                              \
        });                                                                                                 \
    } while (0)

static int ns_body(const vctx_t* c, int64_t i0, int64_t m) {
    int64_t xbuf[LANE_RUN], ybuf[LANE_RUN], sx = c->sx, sy = c->sy;
    const int64_t *px = int_run(xbuf, &c->x, i0, m), *py = int_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    switch (c->rt) {
        case RAY_MINUTE: NS_W(int32_t, NULL_I32, duration_unit_ns(-RAY_MINUTE)); break;
        case RAY_SECOND: NS_W(int32_t, NULL_I32, duration_unit_ns(-RAY_SECOND)); break;
        case RAY_TIME: NS_W(int32_t, NULL_I32, duration_unit_ns(-RAY_TIME)); break;
        default: NS_W(int64_t, NULL_I64, 1); break;
    }
    return any;
}

/* The double lane's tag: % xexp xlog answer make_f64 for every pair, + - * div mod need a float side, mod answers
 * its grid and div x's (div_type: an int x floors to its int).  0 = not this lane's. */
/* % reads a temporal as its payload, as ray_div_fn's as_f64 does */
static int float_operand(vop_t op, int8_t t) { return q_type_is_num_tag(t) || (op == VO_DIV && temporal_tag(t)); }

/* + - * div mod beside a temporal ride DBL where the kernel takes its float lane, a float, real or datetime side,
 * and reads both through as_f64 into float_lane_atom.  Two cases keep the kernel's own reading: + or - of a real
 * beside an int temporal offsets by as_i64, and two temporals under + - * mod (two datetimes aside) convert units.
 * div and mod answer their grids; + - * the kernel's own tag, asked of two nulls as temporal_rt asks of two zeros.
 * A tag the lane cannot store declines. */
static int8_t temporal_float_rt(ray_t* (*f)(ray_t*, ray_t*), vop_t op, int8_t xt, int8_t yt) {
    int tx = temporal_tag(xt), ty = temporal_tag(yt), dx = RAY_IS_TEMPORALF(xt), dy = RAY_IS_TEMPORALF(yt);
    int real_offset = op <= VO_SUB && (RAY_IS_TEMPORAL(xt) || RAY_IS_TEMPORAL(yt)) && (xt == RAY_F32 || yt == RAY_F32);
    int converts = tx && ty && !(dx && dy) && op != VO_IDIV;
    if (op > VO_MOD || !(tx || q_type_is_num_tag(xt)) || !(ty || q_type_is_num_tag(yt)) ||
        !(dx || dy || q_type_is_float_tag(xt) || q_type_is_float_tag(yt)) || converts || real_offset)
        return 0;
    int8_t rt = op == VO_IDIV ? div_type(xt, yt) : op == VO_MOD ? mod_type(xt, yt) : 0;
    if (op <= VO_MUL) {
        ray_t* a = ray_typed_null((int8_t)-xt);
        ray_t* b = ray_typed_null((int8_t)-yt);
        ray_t* r = f(a, b);
        rt = RAY_IS_ERR(r) ? 0 : (int8_t)-r->type;
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else ray_release(r);
        ray_release(a);
        ray_release(b);
    }
    int float_backed = q_type_is_float_tag(rt) || RAY_IS_TEMPORALF(rt);
    return float_backed || rt == RAY_I32 || rt == RAY_I64 || RAY_IS_TEMPORAL(rt) ? rt : 0;
}

static int8_t float_rt(ray_t* (*f)(ray_t*, ray_t*), vop_t op, int8_t xt, int8_t yt) {
    if (op != VO_DIV && (temporal_tag(xt) || temporal_tag(yt))) return temporal_float_rt(f, op, xt, yt);
    if (!float_operand(op, xt) || !float_operand(op, yt)) return 0;
    if (op >= VO_DIV) return RAY_F64;
    if (!q_type_is_float_tag(xt) && !q_type_is_float_tag(yt)) return 0;
    if (op == VO_MOD) return mod_type(xt, yt);
    if (op == VO_IDIV) return div_type(xt, yt);
    return (int8_t)-promote_float_type((int8_t)-xt, (int8_t)-yt);
}

/* q_xexp_wrap: a null either side, or a negative base under a fractional or infinite power, is the null */
static inline double xexp_f(double x, double y) {
    return x != x || y != y || (x < 0 && (!isfinite(y) || y != floor(y))) ? NAN : pow(x, y);
}

#define FLT_OP(EXPR) DBL_STORE(EXPR, v != v)
#define FLT_INT_OP(EXPR)                                                               \
    do {                                                                               \
        if (int_width == 8) DBL_INT_W(int64_t, NULL_I64, EXPR);                        \
        else if (int_width == 4) DBL_INT_W(int32_t, NULL_I32, EXPR);                   \
        else FLT_OP(EXPR);                                                             \
    } while (0)

/* A double answer on an int-backed tag (an int x div a float y, a real scale or remainder of an int temporal) lands
 * as float_lane_atom does: a NaN, or a value off the int64 range, is the null.  Only * div mod answer one. */
#define DBL_INT_W(T, NUL, EXPR)                                                            \
    do {                                                                               \
        T* d = (T*)c->out + i0;                                                        \
        SHAPED(double, px, py, xv, yv, m, {                                            \
            double v = (EXPR);                                                         \
            T r = v >= -0x1p63 && v < 0x1p63 ? (T)(int64_t)v : (NUL);                  \
            d[i] = r;                                                                  \
            any |= r == (NUL);                                                         \
        });                                                                            \
    } while (0)

static int float_body(const vctx_t* c, int64_t i0, int64_t m) {
    double xbuf[LANE_RUN], ybuf[LANE_RUN];
    const double *px = flt_run(xbuf, &c->x, i0, m), *py = flt_run(ybuf, &c->y, i0, m);
    int xv = c->x.p != NULL, yv = c->y.p != NULL, any = 0;
    int int_width = q_type_is_float_tag(c->rt) || RAY_IS_TEMPORALF(c->rt) ? 0 : ray_type_sizes[c->rt];
    switch (c->op) {
        case VO_ADD: FLT_OP(x + y); break;
        case VO_SUB: FLT_OP(x - y); break;
        case VO_MUL: FLT_INT_OP(x * y); break;
        case VO_IDIV: FLT_INT_OP(y == 0.0 ? NAN : floor(x / y)); break;
        case VO_MOD: FLT_INT_OP(c->round_y ? q_math_round_mod(x, y) : y == 0.0 ? NAN : floor_mod_f64(x, y)); break;
        case VO_XEXP: FLT_OP(xexp_f(x, y)); break;
        case VO_XLOG: FLT_OP(x != x || y != y ? NAN : log(y) / log(x)); break;
        default: FLT_OP(x / y); break;
    }
    return any;
}

static ray_t* arith_binary(ray_t* (*f)(ray_t*, ray_t*), vop_t op, ray_t* x, ray_t* y, int8_t xt, int8_t yt, int xv,
                           int yv, int64_t n) {
    vctx_t c = {.op = op, .rt = float_rt(f, op, xt, yt)};
    /* q_math.c's div_rounds: a float divisor of an x neither float nor datetime is the long it casts to; mod only
     * where it answers a float */
    int rounds = !q_type_is_float_tag(xt) && !RAY_IS_TEMPORALF(xt) && q_type_is_float_tag(yt);
    c.round_y = rounds && c.rt && (f == q_div_wrap || (f == q_mod_wrap && q_type_is_float_tag(c.rt)));
    lane_t ln = c.rt && !(c.round_y && op == VO_IDIV) ? LN_DBL : LN_INT;
    if (!c.rt) {
        if (op >= VO_DIV) return NULL;
        if (op <= VO_MUL && (RAY_IS_TEMPORAL(xt) || RAY_IS_TEMPORAL(yt))) c.rt = temporal_rt(f, op, xt, yt, &c.sx, &c.sy);
        else if (counts_tag(op, xt) && counts_tag(op, yt)) c.rt = arith_rt(op, xt, yt);
        if (!c.rt) return NULL;
    }
    c.x = arg_make(x, xt, xv, ln);
    c.y = arg_make(y, yt, yv, c.round_y ? LN_DBL : ln);
    int narrow = ln == LN_INT && !c.sx && op <= VO_MUL && c.rt == RAY_I32 && (c.int_width = narrow_args(&c));
    c.body = ln == LN_DBL ? float_body : c.sx ? ns_body : narrow ? narrow_body : arith_body;
    return lane_drive(&c, n);
}

/* xbar over a column, on the base kernel: taken only where the kernel's answer (the column's own type, floor
 * division by an integer count) is the law's — q_xbar_wrap on the bucket and a null of the column's type names
 * that type.  A zero or null bucket, a float one, and every other pair are the composition's. */
static ray_t* xbar_kernel(ray_t* bucket, ray_t* col, int8_t bt, int8_t ct) {
    if (!ray_is_atom(bucket) || !ray_is_vec(col) || !int_tag(ct) || q_type_is_float_tag(bt) || q_type_is_bool(bucket)
        || RAY_ATOM_IS_NULL(bucket))
        return NULL;
    int64_t count = as_i64(bucket);
    if (!count) return NULL;
    ray_t* probe = ray_typed_null((int8_t)-ct);
    ray_t* law = q_xbar_wrap(bucket, probe);
    ray_release(probe);
    int same = !RAY_IS_ERR(law) && law->type == -ct;
    if (RAY_IS_ERR(law)) ray_error_free(law);
    else ray_release(law);
    if (!same) return NULL;
    ray_t* b = ray_i64(count);
    ray_t* r = ray_xbar_fn(col, b);
    ray_release(b);
    return r;
}

static ray_t* xbar_binary(ray_t* bucket, ray_t* col, int8_t bt, int8_t ct) {
    ray_t* r = xbar_kernel(bucket, col, bt, ct);
    return r ? r : q_xbar_wrap(bucket, col);
}

/* ===== the binary seam =================================================== */

ray_t* q_vecop_binary(ray_t* (*f)(ray_t*, ray_t*), ray_t* x, ray_t* y) {
    vop_t op = op_of(f);
    if (op == VO_NONE || !x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y)) return NULL;

    int xv = ray_is_vec(x), yv = ray_is_vec(y);
    if (!xv && !yv) return NULL;                       /* an atom pair IS the kernel's own call */
    if ((!xv && !ray_is_atom(x)) || (!yv && !ray_is_atom(y))) return NULL;
    int8_t xt = xv ? x->type : (int8_t)-x->type;
    int8_t yt = yv ? y->type : (int8_t)-y->type;
    if (xv && yv && x->len != y->len) return NULL;     /* 'length stays the caller's to raise */
    int64_t n = xv ? x->len : y->len;
    if (n <= 0) return NULL;                           /* so does the empty's carried type */
    if (op == VO_XBAR) return xbar_binary(x, y, xt, yt);
    if (is_arith(op)) return arith_binary(f, op, x, y, xt, yt, xv, yv, n);
    if (op == VO_FILL && xt == RAY_SYM && yt == RAY_SYM) {
        if (!runtime_ids(x, xv) || !runtime_ids(y, yv)) return NULL;
        vctx_t c = {.body = sym_fill_body, .op = op, .rt = RAY_SYM};
        c.x = arg_make(x, xt, xv, LN_INT);
        c.y = arg_make(y, yt, yv, LN_INT);
        return lane_drive(&c, n);
    }
    if (!(lane_tag(xt) || sym_lane(op, x, xt, xv) || guid_lane(op, xt)) ||
        !(lane_tag(yt) || sym_lane(op, y, yt, yv) || guid_lane(op, yt)))
        return NULL;
    /* Across a type difference the lanes take the plain numerics only.  A
     * cross-type temporal pair keeps the kernel's own reading (the pairs
     * q_type_cmp_as narrows arrive here already one type); a char beside a
     * byte or bool puts ONE in-band null (the blank) on a lane whose other side
     * has none. */
    if (xt != yt && !(q_type_is_num_tag(xt) && q_type_is_num_tag(yt))) return NULL;

    int8_t rt;
    lane_t ln;
    if (answers_bool(op)) {
        rt = RAY_BOOL;
        if (xt == RAY_GUID) ln = LN_GUID;
        else if (byte_tag(xt) && byte_tag(yt)) ln = LN_BYTE;
        else if (op == VO_EQ || op == VO_NE) ln = (q_type_is_float_tag(xt) || q_type_is_float_tag(yt)) ? LN_DBL : LN_INT;
        else ln = (int_tag(xt) && int_tag(yt)) ? LN_INT : LN_DBL;
    } else if (xt == RAY_GUID) {
        rt = RAY_GUID;
        ln = LN_GUID;
    } else {
        rt = q_type_common(xt, yt);
        if (!lane_tag(rt)) return NULL;
        ln = byte_tag(rt) ? LN_BYTE : q_type_is_float_tag(rt) ? LN_DBL : LN_INT;
    }

    vctx_t c = {.op = op, .rt = rt};
    c.tol = (op == VO_MIN || op == VO_MAX) ? 0 : (q_type_is_float_tag(xt) || q_type_is_float_tag(yt));
    c.bnul = xt == RAY_CHARV ? 0x20 : 0x100;
    c.x = arg_make(x, xt, xv, ln);
    c.y = arg_make(y, yt, yv, ln);
    int narrow = ln == LN_INT && rt == RAY_BOOL && (c.int_width = narrow_args(&c));
    c.body = ln == LN_BYTE ? sel_byte_body : narrow ? narrow_body : ln == LN_INT ? sel_int_body
             : ln == LN_DBL ? sel_dbl_body : guid_body;
    return lane_drive(&c, n);
}

int q_vecop_is_compare(ray_t* (*f)(ray_t*, ray_t*)) { return answers_bool(op_of(f)); }
/* a kernel whose answer is an item of one argument (Fill), so one domain's enums keep their domain through it */
int q_vecop_picks(ray_t* (*f)(ray_t*, ray_t*)) { return op_of(f) == VO_FILL; }
/* `~:`, whose symbol item is a file name (hdel), so a symbol vector is no list of numbers to compare with zero */
int q_vecop_is_not(ray_t* (*f)(ray_t*)) { return (uintptr_t)f == (uintptr_t)q_not_wrap; }

/* ===== the monadic seam: `null x`, `not x`, signum, reciprocal, the sign and libm verbs ====== */

/* `not x` is `x=0` (ref/not.md), asked of the binary seam: a zero of x's own int-backed type, a long beside a float,
 * and every pair the seam refuses goes the per-element road. */
static ray_t* not_vec(ray_t* x) {
    ray_t* z = make_typed_int((int8_t)-x->type, 0);
    if (!z || RAY_IS_ERR(z)) return NULL;
    ray_t* r = q_vecop_binary(q_eq_wrap, x, z);
    ray_release(z);
    return r;
}

/* abs/neg keep the tag; floor/ceiling take a float to a long; the libm verbs take a number to a float.  Each lane
 * is the atom kernel's own reading (ops/arith.c ray_abs_fn/ray_neg_fn, ops/q_math.c): a null answers the null of
 * the result tag, the int MIN being that null, and every NaN result is the float null. */
static double (*libm_of(ray_t* (*f)(ray_t*)))(double) {
    uintptr_t p = (uintptr_t)f;
    if (p == (uintptr_t)q_sqrt_wrap) return sqrt;
    if (p == (uintptr_t)ray_exp_fn) return exp;
    if (p == (uintptr_t)ray_log_fn) return log;
    if (p == (uintptr_t)q_sin_wrap) return sin;
    if (p == (uintptr_t)q_cos_wrap) return cos;
    if (p == (uintptr_t)q_tan_wrap) return tan;
    if (p == (uintptr_t)q_asin_wrap) return asin;
    if (p == (uintptr_t)q_acos_wrap) return acos;
    if (p == (uintptr_t)q_atan_wrap) return atan;
    return NULL;
}

static vuop_t uop_of(ray_t* (*f)(ray_t*)) {
    uintptr_t p = (uintptr_t)f;
    if (p == (uintptr_t)q_abs_wrap) return VU_ABS;
    if (p == (uintptr_t)q_neg_wrap) return VU_NEG;
    if (p == (uintptr_t)q_floor_wrap) return VU_FLOOR;
    if (p == (uintptr_t)q_ceiling_wrap) return VU_CEIL;
    return libm_of(f) ? VU_FLT : VU_NONE;
}

#define INT_SIGN(T, NUL, EXPR)                                                     \
    do {                                                                           \
        const T* p = (const T*)c->x.p + i0;                                        \
        T* d = (T*)c->out + i0;                                                    \
        for (int64_t i = 0; i < m; i++) {                                          \
            T x = p[i];                                                            \
            int z = x == (NUL);                                                    \
            d[i] = z ? (NUL) : (T)(EXPR);                                          \
            any |= z;                                                              \
        }                                                                          \
    } while (0)
#define FLT_MAP(TI, TO, NUL, EXPR)                                                 \
    do {                                                                           \
        const TI* p = (const TI*)c->x.p + i0;                                      \
        TO* d = (TO*)c->out + i0;                                                  \
        for (int64_t i = 0; i < m; i++) {                                          \
            TI x = p[i];                                                           \
            TO v = (EXPR);                                                         \
            int z = x != x || v != v;                                              \
            d[i] = z ? (NUL) : v;                                                  \
            any |= z;                                                              \
        }                                                                          \
    } while (0)
#define LIBM_RUN(EXPR)                                                             \
    do {                                                                           \
        for (int64_t i = 0; i < m; i++) {                                          \
            double x = p[i], v = (EXPR);                                           \
            int z = v != v;                                                        \
            d[i] = z ? NULL_F64 : v;                                               \
            any |= z;                                                              \
        }                                                                          \
    } while (0)
#define FLT_LONG(TI, EXPR)                                                         \
    do {                                                                           \
        const TI* p = (const TI*)c->x.p + i0;                                      \
        int64_t* d = (int64_t*)c->out + i0;                                        \
        for (int64_t i = 0; i < m; i++) {                                          \
            TI x = p[i];                                                           \
            int64_t v = x != x ? NULL_I64 : (int64_t)(EXPR);                       \
            d[i] = v;                                                              \
            any |= v == NULL_I64;                                                  \
        }                                                                          \
    } while (0)

static int math_body(const vctx_t* c, int64_t i0, int64_t m) {
    vuop_t op = c->uop;
    int8_t t = c->x.t;
    int any = 0;
    if (op == VU_FLT) {
        double *d = (double*)c->out + i0, (*fn)(double) = c->fn;
        const double* p = flt_run(d, &c->x, i0, m);    /* a narrow run widens straight into the rows it answers */
        /* a direct sqrt is the packed instruction under -fno-math-errno, bit for bit libm's (IEEE rounds it exactly) */
        if (fn == sqrt) LIBM_RUN(sqrt(x));
        else LIBM_RUN(x != x ? x : fn(x));
    } else if (op == VU_ABS || op == VU_NEG) {
        int neg = op == VU_NEG;
        switch (t) {
            case RAY_I16: INT_SIGN(int16_t, NULL_I16, neg ? -x : (x < 0 ? -x : x)); break;
            case RAY_I32: INT_SIGN(int32_t, NULL_I32, neg ? -x : (x < 0 ? -x : x)); break;
            case RAY_I64: INT_SIGN(int64_t, NULL_I64, neg ? -x : (x < 0 ? -x : x)); break;
            case RAY_F32: FLT_MAP(float, float, NULL_F32, neg ? -x : fabsf(x)); break;
            default: FLT_MAP(double, double, NULL_F64, neg ? -x : fabs(x)); break;
        }
    } else if (t == RAY_F32) {
        if (op == VU_FLOOR) FLT_LONG(float, floorf(x));
        else FLT_LONG(float, ceilf(x));
    } else {
        if (op == VU_FLOOR) FLT_LONG(double, floor(x));
        else FLT_LONG(double, ceil(x));
    }
    return any;
}
#undef INT_SIGN
#undef FLT_MAP
#undef FLT_LONG
#undef LIBM_RUN

static ray_t* math_vec(ray_t* (*f)(ray_t*), ray_t* x) {
    vuop_t op = uop_of(f);
    int8_t t = x->type;
    int64_t n = x->len;
    if (!op || n <= 0) return NULL;
    if (t != RAY_I16 && t != RAY_I32 && t != RAY_I64 && t != RAY_F32 && t != RAY_F64) return NULL;
    int flt = t == RAY_F32 || t == RAY_F64;
    if ((op == VU_FLOOR || op == VU_CEIL) && !flt) return NULL;
    vctx_t c = {.body = math_body, .x = {.p = ray_data(x), .t = t}, .uop = op, .fn = libm_of(f)};
    c.rt = op == VU_FLT ? RAY_F64 : (op == VU_FLOOR || op == VU_CEIL) ? RAY_I64 : t;
    return lane_drive(&c, n);
}

/* q_signum_wrap's signum_atom over every lane it reads: a null is negative (-1i), and an int-backed null, being its
 * lane's least value, already is. */
#define SIGN_SCAN(T, NEG)                                                          \
    do {                                                                           \
        const T* p = (const T*)c->x.p + i0;                                        \
        for (int64_t i = 0; i < m; i++) d[i] = (NEG) ? -1 : p[i] > 0;              \
    } while (0)

static int signum_body(const vctx_t* c, int64_t i0, int64_t m) {
    int32_t* d = (int32_t*)c->out + i0;
    switch (c->x.t) {
        case RAY_I16: SIGN_SCAN(int16_t, p[i] < 0); break;
        case RAY_I32: RAY_TEMPORAL32_CASES: SIGN_SCAN(int32_t, p[i] < 0); break;
        case RAY_I64: RAY_TEMPORAL64_CASES: SIGN_SCAN(int64_t, p[i] < 0); break;
        case RAY_F32: SIGN_SCAN(float, !(p[i] >= 0)); break;
        case RAY_F64: RAY_TEMPORALF_CASES: SIGN_SCAN(double, !(p[i] >= 0)); break;
        default: SIGN_SCAN(uint8_t, 0); break;
    }
    return 0;
}
#undef SIGN_SCAN

static ray_t* signum_vec(ray_t* x) {
    int8_t t = x->type;
    switch (t) {
        case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_I16: case RAY_I32: case RAY_I64: case RAY_F32: case RAY_F64:
        RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES: RAY_TEMPORALF_CASES: break;
        default: return NULL;
    }
    if (x->len <= 0) return NULL;
    vctx_t c = {.body = signum_body, .x = {.p = ray_data(x), .t = t}, .rt = RAY_I32};
    return lane_drive(&c, x->len);
}

/* reciprocal is 1%x (q_reciprocal_wrap), asked of the binary seam; a temporal is ltime's */
static ray_t* reciprocal_vec(ray_t* x) {
    if (!q_type_is_num_tag(x->type)) return NULL;
    ray_t* one = ray_i64(1);
    ray_t* r = q_vecop_binary(ray_div_fn, one, x);
    ray_release(one);
    return r;
}

#define NULL_SCAN(T, ISNULL)                                                       \
    do {                                                                           \
        const T* p = (const T*)c->x.p + i0;                                        \
        for (int64_t i = 0; i < m; i++) o[i] = (uint8_t)(ISNULL);                  \
    } while (0)

/* the answer is a bool and holds no null, whatever it found */
static int null_body(const vctx_t* c, int64_t i0, int64_t m) {
    uint8_t* o = (uint8_t*)c->out + i0;
    switch (c->x.t) {
        case RAY_CHARV: NULL_SCAN(uint8_t, p[i] == 0x20); break;
        case RAY_I16: NULL_SCAN(int16_t, p[i] == NULL_I16); break;
        case RAY_I32: RAY_TEMPORAL32_CASES: NULL_SCAN(int32_t, p[i] == NULL_I32); break;
        case RAY_I64: RAY_TEMPORAL64_CASES: NULL_SCAN(int64_t, p[i] == NULL_I64); break;
        case RAY_F32: NULL_SCAN(float, p[i] != p[i]); break;
        case RAY_F64: RAY_TEMPORALF_CASES: NULL_SCAN(double, p[i] != p[i]); break;
        case RAY_GUID: {
            const uint8_t* p = (const uint8_t*)c->x.p + i0 * 16;
            for (int64_t i = 0; i < m; i++) o[i] = (uint8_t)guid_zero(p + i * 16);
            break;
        }
        default: memset(o, 0, (size_t)m); break;       /* bool and byte carry no null */
    }
    return 0;
}
#undef NULL_SCAN

ray_t* q_vecop_unary(ray_t* (*f)(ray_t*), ray_t* x) {
    if ((uintptr_t)f == (uintptr_t)q_string_fn && x && x->type == RAY_BYTE_ONLY && x->len > 0) return q_string_fn(x);
    if (!x || RAY_IS_ERR(x) || !ray_is_vec(x)) return NULL;
    if (q_vecop_is_not(f)) return not_vec(x);
    if ((uintptr_t)f == (uintptr_t)q_signum_wrap) return signum_vec(x);
    if ((uintptr_t)f == (uintptr_t)q_reciprocal_wrap) return reciprocal_vec(x);
    if ((uintptr_t)f != (uintptr_t)q_null_wrap) return math_vec(f, x);
    if (x->len <= 0) return NULL;
    int8_t t = x->type;
    switch (t) {
        case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_CHARV:
        case RAY_I16: case RAY_I32: case RAY_I64: case RAY_F32: case RAY_F64:
        RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES: RAY_TEMPORALF_CASES: case RAY_GUID: break;
        default: return NULL;             /* sym, str, list: their own null readings */
    }
    vctx_t c = {.body = null_body, .x = {.p = ray_data(x), .t = t}, .rt = RAY_BOOL};
    return lane_drive(&c, x->len);
}
