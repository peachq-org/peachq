// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_tok.c — THE single string->value scanner home (contract: q_tok.h).
 * Section 1: the literal-magnitude scanner the code parser calls.
 * Section 2: the `$` Tok whole-string scanners.  Both sit on q_calendar.c. */
#include "qlang/q_count.h"
#include "qlang/q_ops.h"
#include "qlang/parse/q_tok.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"      /* q_type_char — THE tag<->type-letter map; q_type_as_i64 — a signed duration's payload */
#include "qlang/base/q_calendar.h"  /* q_calendar_days_from_civil, q_calendar_date_valid, q_calendar_ts_compose(_checked) */
#include "core/numparse.h"     /* ray_parse_f64/i64 — float twin + numeric Tok */
#include "lang/internal.h"      /* ray_typed_null, ray_guid, make_typed_int — q_tok() values */
#include "lang/cal.h"           /* THE datetime and timestamp splits — a clocked point's time of day */
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int tok_digit(char c) { return c >= '0' && c <= '9'; }

/* The digit run at s[i], bounded by n; a NUL-terminated caller passes SIZE_MAX. */
static size_t tok_dig_run_n(const char *s, size_t n, size_t i) {
    size_t k = 0;
    while (i + k < n && tok_digit(s[i + k])) k++;
    return k;
}

static int tok_all_digits(const char *p, size_t len) { return len && tok_dig_run_n(p, len, 0) == len; }

/* The clock after a day: a timestamp, datetime or day timespan literal and "P"$'s time of day read it here, and each
 * caller adds only its policy (a bare clock is q_tok_clock's).
 *     H…H[:MM[:SS[:f…]]][.f…]
 * The hour is any digit run (overflow-checked); MM and SS are exactly two digits, < 60, and a field is taken only when
 * its colon is followed by exactly two digits, so the scan stops AT a colon it cannot use and the caller reads that
 * byte.  The fourth field is the sub-second fraction, exactly like `.f` (kb/faq.md:611 `09:04:59:000`).  A `.f` after
 * it is taken only when the fourth field is all zeros (kxkdb's `D00:00:00:00.000000000`); the fraction is then the
 * dot's.  A dot is consumed after a field, or before a digit.  `fd` counts the fraction's digits uncapped (the digit cap
 * is caller policy) and `frac` is its first nine right-padded to ns.  `ok` = every field in range, no hour overflow, and a
 * well-formed fourth field.  Returns the index past the clock. */
typedef struct { int64_t secs, frac; int hd, fields, sub, dot, fd, ok; } tok_clock;

static int64_t tok_frac_ns(const char *s, size_t i, size_t fd) {
    int64_t f = 0;
    for (size_t k = 0; k < 9; k++) f = f * 10 + (k < fd ? s[i + k] - '0' : 0);
    return f;
}

static size_t tok_clock_scan(const char *s, size_t n, size_t i, tok_clock *c) {
    int64_t f[3] = {0, 0, 0};
    *c = (tok_clock){.ok = 1};
    for (; i < n && tok_digit(s[i]); i++, c->hd++)
        if (__builtin_mul_overflow(f[0], 10, &f[0]) || __builtin_add_overflow(f[0], s[i] - '0', &f[0])) c->ok = 0;
    c->fields = c->hd > 0;
    while (c->fields && c->fields < 3 && i < n && s[i] == ':' && tok_dig_run_n(s, n, i + 1) == 2) {
        f[c->fields] = (s[i + 1] - '0') * 10 + (s[i + 2] - '0');
        if (f[c->fields++] >= 60) c->ok = 0;
        i += 3;
    }
    size_t r;
    if (c->fields == 3 && i < n && s[i] == ':' && (r = tok_dig_run_n(s, n, i + 1))) {
        c->sub = c->fd = (int)r;
        c->frac = tok_frac_ns(s, i + 1, r);
        i += 1 + r;
    }
    if (i < n && s[i] == '.' && (c->fields || tok_dig_run_n(s, n, i + 1))) {
        r = tok_dig_run_n(s, n, i + 1);
        if (c->sub && (c->frac || c->sub > 9)) c->ok = 0;
        c->dot = 1;
        c->fd = (int)r;
        c->frac = tok_frac_ns(s, i + 1, r);
        i += 1 + r;
    }
    if (__builtin_mul_overflow(f[0], 3600, &c->secs) || __builtin_add_overflow(c->secs, f[1] * 60 + f[2], &c->secs))
        c->ok = 0;
    return i;
}

static int tok_clock_ns(int64_t secs, int64_t frac, int64_t *ns) {
    return !__builtin_mul_overflow(secs, 1000000000LL, ns) && !__builtin_add_overflow(*ns, frac, ns);
}

/* 1..9 fraction digits when there is a fraction at all. */
static int tok_clock_frac9(const tok_clock *c) { return !(c->dot && !c->fd) && c->fd <= 9; }

/* The clock after a date-or-day separator, ONE policy for the p (`dateD…`), z (`dateT…`) and n (`intD…`) literals,
 * running to the word's end:
 *     [H…H[:MM[:SS[:f]]]][.f{0,9}]
 * Every field defaults to zero, the bare separator included; the fraction is always the sub-second part, wherever it
 * appears (`0D08:30.5` is 08:30:00.5), and a dot may bring no digit (q 5 reads `0D1.`).  A bare hour is any digit run
 * and normalises into the payload (`0D100` is four days and four hours), but before a colon it is EXACTLY two digits:
 * `D8:30` and `D123:45` are no literal (owner transcript 2026-09-10; q-lint grammar_tokens.json, every boundary
 * here).  Nothing derives that; do not "fix" it.  A final `:` is read past as the clock readers read it: after a
 * two-digit hour, the seconds, or a fraction of all its `digits` (q 4.1: `0D12:` and `2000.01.01T12:30:45.123:` read,
 * `0D12:30:`, `0D1:` and `0D12:30:45.5:` do not; q_ls q_oracle.q). */
static int tok_clock_tail(const char *s, size_t n, size_t i, int digits, tok_clock *c, int64_t *ns) {
    size_t e = tok_clock_scan(s, n, i, c);
    int colon = e + 1 == n && s[e] == ':' && c->hd == 2 && c->fields != 2 && (!c->fd || c->fd >= digits);
    return (e == n || colon) && c->ok && !(c->fields > 1 && c->hd != 2) && c->fd <= 9 &&
           tok_clock_ns(c->secs, c->frac, ns);
}

static int tok_two(const char *s, size_t n, size_t i, int64_t *v) {
    if (tok_dig_run_n(s, n, i) < 2) return 0;
    *v = (s[i] - '0') * 10 + (s[i + 1] - '0');
    return 1;
}

/* The hour as read: it must fit 32 bits. */
static int tok_hour(const char *s, size_t k, int64_t *h) {
    *h = 0;
    for (size_t i = 0; i < k; i++)
        if ((*h = *h * 10 + (s[i] - '0')) > INT32_MAX) return 0;
    return 1;
}

static int64_t tok_per_sec(int8_t type) { return type == RAY_TIME ? 1000 : type == RAY_TIMESPAN ? 1000000000 : 1; }

/* THE clock readers, one per type: a clock literal and "U"$ "V"$ "T"$ "N"$ read the text H…H:… here, by position, as
 * q_ls models q 4.1 (hlowe352/q_ls@bcb79caf crates/lexer/src/clock.rs:1-48; KX is silent).  Minute: the hour and two
 * minute digits, whatever follows ignored.  The others: `H:` for an hour of up to four digits; in `H:MM` a longer hour
 * holds its own minutes (`123:45` is the second 01:23:45); else any non-digit separates two-digit seconds, or for t
 * and n a `.` starts the minute's fraction.  After the seconds v ignores the tail; t and n read a fraction (a `:` then
 * digits to the end too: kb/faq.md:611 `09:04:59:000`), after which any text needs all 3 or 9 digits; with none, n
 * refuses a tail.  Where clock.rs claims no reading the same rules hold, but n refuses a long hour (q 5:
 * '100:00:00.1234, q-lint refusals.cases:98) and t, for a two-digit hour, takes only a tail ending in `:` (q 4.1:
 * `12:30:45u:` reads, `12:44:53t 5t` does not; q_ls q_oracle.q).  *v is the unwrapped value in the type's unit. */
int q_tok_clock(int8_t type, const char *s, size_t n, int64_t *v) {
    size_t hd = tok_dig_run_n(s, n, 0), i = hd + 1;
    int64_t h, m, x, ps = tok_per_sec(type);
    if (!hd || i > n || s[hd] != ':') return 0;
    if (type == RAY_MINUTE) {
        m = 0;
        if (!tok_hour(s, hd, &h) || (i < n && (!tok_two(s, n, i, &m) || m >= 60))) return 0;
        *v = h * 60 + m;
        return 1;
    }
    if ((type == RAY_TIMESPAN && hd > 2) || (type == RAY_TIME && hd > 2 && n == 9 && s[8] != ':')) return 0;
    if (i == n) return hd <= 4 && tok_hour(s, hd, &h) && (*v = h * 3600 * ps, 1);
    if (!tok_two(s, n, i, &m)) return 0;
    if ((i += 2) == n) {
        int long_hour = hd > 2;
        x = long_hour ? m : 0;
        if (long_hour) m = (s[hd - 2] - '0') * 10 + (s[hd - 1] - '0');
        return tok_hour(s, hd - 2 * long_hour, &h) && m < 60 && x < 60 && (*v = (h * 3600 + m * 60 + x) * ps, 1);
    }
    char sep = s[i++];
    if (!tok_hour(s, hd, &h) || m >= 60 || tok_digit(sep) || !isgraph((unsigned char)sep)) return 0;
    int64_t secs = h * 3600 + m * 60;
    if (sep == '.' && type != RAY_SECOND) i--;
    else {
        if ((sep == 'D' && type == RAY_TIMESPAN) || !tok_two(s, n, i, &x) || x >= 60) return 0;
        secs += x;
        i += 2;
        if (type == RAY_SECOND) return *v = secs, 1;
    }
    int point = i < n && (s[i] == '.' || (s[i] == ':' && i + 1 < n && tok_dig_run_n(s, n, i + 1) == n - i - 1));
    size_t fd = point ? tok_dig_run_n(s, n, i + 1) : 0, digits = type == RAY_TIME ? 3 : 9;
    if (i + point + fd < n && (point ? fd < digits : type == RAY_TIMESPAN || (hd == 2 && s[n - 1] != ':'))) return 0;
    *v = secs * ps + (point ? tok_frac_ns(s, i + 1, fd < 9 ? fd : 9) / (1000000000 / ps) : 0);
    return 1;
}

/* q computes a minute, second or time in 32 bits, wrapping; the wrapped 0N is no value (clock.rs: `596523:14:08`). */
static int tok_clock_value(int8_t type, const char *s, size_t n, int64_t *v) {
    if (!q_tok_clock(type, s, n, v)) return 0;
    if (type == RAY_TIMESPAN) return 1;
    *v = (int32_t)(uint32_t)(uint64_t)*v;
    return *v != INT32_MIN;
}

static int64_t tok_int(const char *s, size_t a, size_t b) {
    int64_t v = 0;
    ray_parse_i64(s + a, b - a, &v);
    return v;
}

/* ===== 1. literal magnitudes (the code parser's temporal shapes) =====
 * Each is the WHOLE unsigned word s[0..n); the caller owns the sign.
 *   yyyy.mm               month-SHAPED: also a float spelling (bare `2000.01` IS the float), so it carries both
 *                         payloads and only the `m` letter reads the month
 *   yyyy.mm.dd            date, zero-padded as every published spelling is; an invalid civil date is no literal
 *   yyyy.mm.dd(D|T)clock  timestamp / datetime (datatypes.md rows 12, 15); a three-digit day only before D
 *                         (`2000.01.010D` is day 10: owner kdb transcript 2026-11-07, TorQ's dataaccess testdata)
 *   d…Dclock              timespan (`0D0`, learn/brief-introduction.md:38; the bare `1D` day count is derived) */
static int tok_temporal(const char *s, size_t n, q_tok_el *out) {
    tok_clock c;
    int64_t ns;
    if (n >= 7 && tok_dig_run_n(s, n, 0) == 4 && s[4] == '.' && tok_dig_run_n(s, n, 5) == 2) {
        int64_t y = tok_int(s, 0, 4), mo = tok_int(s, 5, 7);
        if (n == 7) {
            if (y < 1 || mo < 1 || mo > 12) return 0;
            out->kind = Q_TOK_EL_MONTH;
            out->i = (y - 2000) * 12 + (mo - 1);
            out->forces_float = 1;
            return ray_parse_f64(s, n, &out->f) == n;
        }
        size_t dd = tok_dig_run_n(s, n, 8), z = 8 + dd;
        int64_t d = tok_int(s, 8, z);
        char sep = z < n ? s[z] : 0;
        if (s[7] != '.' || dd < 2 || dd > 3 || (dd == 3 && sep != 'D') || !q_calendar_date_valid(y, mo, d)) return 0;
        out->i = q_calendar_days_from_civil(y, mo, d);
        out->kind = Q_TOK_EL_DATE;
        if (z == n) return 1;
        if ((sep != 'D' && sep != 'T') || !tok_clock_tail(s, n, z + 1, sep == 'D' ? 9 : 3, &c, &ns)) return 0;
        out->kind = sep == 'D' ? Q_TOK_EL_TS : Q_TOK_EL_DT;
        int64_t day = out->i;
        int exact = q_calendar_ts_compose_checked(day, ns, &out->i);
        if (!exact) out->i = q_calendar_ts_compose(day, ns);
        out->f = sep == 'D' && exact ? ts_to_datetime(out->i)   /* a stamp past the timestamp range keeps its day in f */
                 : (double)day + (sep == 'D' ? (double)ns / NS_PER_DAY : (double)(ns / 1000000) / 86400000.0);
        out->sep = 1;
        out->clocked = memchr(s + z, ':', n - z) != NULL;
        return 1;
    }
    size_t dg = tok_dig_run_n(s, n, 0);
    int64_t days;
    if (!dg || dg == n || s[dg] != 'D' || ray_parse_i64(s, dg, &days) != dg || !tok_clock_tail(s, n, dg + 1, 9, &c, &ns))
        return 0;
    out->kind = Q_TOK_EL_TIMESPAN;
    out->i = q_calendar_ts_compose(days, ns);
    out->sep = 1;
    return 1;
}

/* ---- whole-literal construction: a space-separated run of magnitudes plus at most one trailing type letter
 * (qlang.g4).  The magnitudes scan uniformly, the letter fixes the type (none => long, or float if any magnitude was
 * fractional); nulls and integer infinities are Specials that widen to the chosen type's sentinel.  Every TEMPORAL
 * type builds identically — admit the element kinds, atom-or-vector over one payload width — so the eight are ONE
 * table walked by one builder (eight hand-copied arms until 2026-07-30).  Doc pins: basics/datatypes.md rows 12-19. */

static int lit_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Past the gap between two strand items at src[p]: blanks, and any comment among them, a whole line or a blank and
 * `/` ending one — a script's `a:1 2` / `/c` / ` 3` is one strand (learn/startingkdb/language.md:378), and so is
 * `0  /c` / ` 5 26` (KxSystems/ax qdoc.q:10468); the statement's text keeps the comment. */
static int lit_strand_gap(const char *src, int p) {
    for (int at_line = 0;; p++) {
        if (src[p] == '\n') at_line = 1;
        else if (src[p] == '/' && (at_line || lit_ws(src[p - 1]))) {
            while (src[p + 1] && src[p + 1] != '\n') p++;
            at_line = 0;
        } else if (!lit_ws(src[p])) return p;
    }
}

/* q Specials: 0N/0n (null), 0W/0w (+inf).  The case picks the type only without a type letter: lowercase floats the
 * literal (`0w 1 2`), while `0wp` is `0Wp` (Dkmajc). */
static int lit_special(const char *s, size_t n, q_tok_el *out) {
    if (n != 2 || s[0] != '0' || !strchr("NWnw", s[1])) return 0;
    out->forces_float = s[1] == 'n' || s[1] == 'w';
    out->kind = s[1] == 'N' || s[1] == 'n' ? Q_TOK_EL_NULL : Q_TOK_EL_PINF;
    return 1;
}

/* A number: all digits is an int; anything else is whatever the float parser reads of the whole word, and floats its
 * literal only by a `.` or an `e` of its own.  An exponent (`1e5`, `1E3`) or an int past 64 bits is read only by a
 * float reader (q_ls vectors.rs: `1e5 0D` is refused). */
static int lit_number(const char *s, size_t n, q_tok_el *out) {
    size_t neg = n && s[0] == '-';
    if (n > neg && tok_dig_run_n(s, n, neg) == n - neg && ray_parse_i64(s, n, &out->i) == n) {
        out->kind = Q_TOK_EL_INT;
        out->f = copysign((double)out->i, neg ? -1.0 : 1.0);   /* `-0e` is negative zero (Dtxdfk) */
        return 1;
    }
    out->kind = Q_TOK_EL_FLOAT;
    out->forces_float = memchr(s, '.', n) || memchr(s, 'e', n);
    out->narrow = !out->forces_float || memchr(s, 'e', n) || memchr(s, 'E', n);
    return n > neg && ray_parse_f64(s, n, &out->f) == n;
}

/* Widen the long sentinels/inf to a narrow int width (2 or 4 bytes). */
static int64_t lit_narrow_special(q_tok_el_kind k, int width) {
    int64_t vmin = (width == 2) ? INT16_MIN : (width == 4) ? INT32_MIN : INT64_MIN;
    int64_t vmax = (width == 2) ? INT16_MAX : (width == 4) ? INT32_MAX : INT64_MAX;
    if (k == Q_TOK_EL_NULL) return vmin;
    if (k == Q_TOK_EL_PINF) return vmax;
    return -vmax;   /* Q_TOK_EL_NINF */
}

static int64_t lit_int(const q_tok_el *e, int width) {
    if (e->kind == Q_TOK_EL_NULL || e->kind == Q_TOK_EL_PINF || e->kind == Q_TOK_EL_NINF)
        return lit_narrow_special(e->kind, width);
    return e->i;
}

/* Resolve one element to a double.  Q_TOK_EL_MONTH returns its float TWIN (.f), never the month payload (review C1);
 * a stamp keeps its f64 day count there too.  ±inf are LIVE values, never nulls (live-infinity model 2026-07-28). */
static double lit_float(const q_tok_el *e) {
    if (e->kind == Q_TOK_EL_NULL) return NULL_F64;
    if (e->kind == Q_TOK_EL_PINF) return INFINITY;
    if (e->kind == Q_TOK_EL_NINF) return -INFINITY;
    if (e->kind == Q_TOK_EL_FLOAT || e->kind == Q_TOK_EL_MONTH ||
        e->kind == Q_TOK_EL_DT || e->kind == Q_TOK_EL_TS || e->kind == Q_TOK_EL_INT) return e->f;
    return (double)e->i;
}

static ray_t *lit_mark_nulls(ray_t *vec, const q_tok_el *buf, int m) {
    if (vec && !RAY_IS_ERR(vec))
        for (int i = 0; i < m; i++)
            if (buf[i].kind == Q_TOK_EL_NULL) ray_vec_set_null(vec, i, true);
    return vec;
}

/* One temporal literal context, carrying only the facts with no other owner (the letter is q_type_char(type), the
 * payload width ray_type_sizes[type]); `kind` stays beside `type` because the scanner's vocabulary also spans
 * INT/FLOAT/NULL/PINF/NINF.  `bare` = the shape commits on its own; month's does not (bare `2000.01` is the float). */
typedef struct {
    q_tok_el_kind  kind;
    int8_t         type;
    uint8_t        bare;
    uint8_t        int_ok;   /* a plain int of any size carries this letter (owner: p u v t only; see lit_hours) */
    uint8_t        point;    /* a calendar point (epoch 2000.01.01), not an amount of time */
    int64_t        unit;     /* ns per payload tick; 0 = converts to and from nothing */
    ray_t        *(*atom)(int64_t);
} lit_ctx;

static const lit_ctx LIT_CTX[] = {
    { Q_TOK_EL_TS,       RAY_TIMESTAMP, 1, 1, 1, 1,                ray_timestamp },
    { Q_TOK_EL_TIMESPAN, RAY_TIMESPAN,  1, 0, 0, 1,                ray_timespan  },
    { Q_TOK_EL_DT,       RAY_DATETIME,  1, 0, 1, 86400000000000LL, NULL          },
    { Q_TOK_EL_TIME,     RAY_TIME,      1, 1, 0, 1000000,          ray_time      },
    { Q_TOK_EL_SECOND,   RAY_SECOND,    1, 1, 0, 1000000000,       ray_second    },
    { Q_TOK_EL_MINUTE,   RAY_MINUTE,    1, 1, 0, 60000000000LL,    ray_minute    },
    { Q_TOK_EL_DATE,     RAY_DATE,      1, 0, 1, 86400000000000LL, ray_date      },
    { Q_TOK_EL_MONTH,    RAY_MONTH,     0, 0, 1, 0,                ray_month     },
};

/* 0N / 0W / -0W: TYPELESS, so a Special takes the literal's type. */
static int lit_el_special(const q_tok_el *e) {
    return e->kind == Q_TOK_EL_NULL || e->kind == Q_TOK_EL_PINF ||
           e->kind == Q_TOK_EL_NINF;
}

static const lit_ctx *lit_ctx_of_kind(q_tok_el_kind k) {
    for (size_t i = 0; i < sizeof LIT_CTX / sizeof *LIT_CTX; i++)
        if (LIT_CTX[i].kind == k) return &LIT_CTX[i];
    return NULL;
}

#define LIT_HOUR_NS 3600000000000LL

/* A compact suffix counts HOURS first (`10t` is 10:00, `9u` 09:00, `2p` 2000.01.01D02:00), as the `$` casts read a
 * digit run (owner ruling 2026-11-07, Dyirvt): an int of at most two digits under the letter of a type with an hour
 * field.  A longer run keeps int_ok's raw payload, and one strand never mixes the two (owner ruling 2026-11-08). */
static int lit_hours(const lit_ctx *c, const q_tok_el *e) {
    return e->kind == Q_TOK_EL_INT && e->i >= -99 && e->i <= 99 && c->unit && LIT_HOUR_NS % c->unit == 0;
}

/* The magnitudes a type letter takes on its own word: c's own shape, a Special, or a plain int; a fraction only as c's
 * own shape.  A letter DECLARES its type and converts a magnitude of the same quantity — a calendar point or an amount of time, never one relabelled as the other (`"t"$2000.01.02` is
 * 00:00:00.001): a POINT takes only a finer point, since dropping precision moves the instant (`2000.01.01T06:00:00d`,
 * owner ruling 2026-09-04), while an AMOUNT takes any other amount, coarser included, because kdb is inconsistent
 * there and `$` rescales all four freely (`"u"$00:00:10` is 00:00, owner ruling 2026-09-04).  A magnitude written with
 * a D or T separator is a count of ns, so its letter is n or p alone, which a T stamp takes once it writes a colon
 * clock (q 5: `2024.01.02T12:34n` reads, `2024.01.02T12n` and `0D12:34t` do not; q-lint grammar_tokens.json), and a
 * D stamp with a colon clock also takes z (q 4.1: `2043.05.12D12:00 0Nz`, q_ls q_oracle.q). */
static int lit_el_ok(const q_tok_el *e, const lit_ctx *c) {
    if (e->forces_float && !lit_el_special(e) && e->kind != c->kind) return 0;
    if (e->kind == Q_TOK_EL_INT || e->kind == c->kind || lit_el_special(e)) return 1;
    const lit_ctx *s = lit_ctx_of_kind(e->kind);
    if (!s || !s->unit || !c->unit) return 0;
    if (e->sep) return c->unit == 1 ? s->unit == 1 || e->clocked : e->clocked && c->kind == Q_TOK_EL_DT;
    return !RAY_IS_TEMPORALF(s->type) && s->point == c->point && (!s->point || s->unit % c->unit == 0);
}

/* The day of month of a date or a D/T stamp, and the month q's month reader makes of it: the day read as the month
 * (q_ls vectors.rs: `2020.01.02 2020.01m` reads 2020.01.02 as 2020.02). */
static int64_t lit_day_month(const q_tok_el *e, int64_t *day) {
    int64_t m, days = e->kind == Q_TOK_EL_DATE ? e->i : (int64_t)floor(e->f);
    days = e->neg ? -days : days;
    q_calendar_month_from_days(days, &m);
    int64_t year = m / 12 - (m % 12 < 0);
    *day = days - q_calendar_days_from_civil(2000 + year, m - 12 * year + 1, 1) + 1;
    return (e->neg ? -1 : 1) * (12 * year + *day - 1);
}

/* A date read in ns keeps the saturating compose (a bare multiply overflows int64 for far dates), and a fraction's
 * hours saturate to the type's infinity; a D or T stamp's date and a datetime's time of day come from its days (.f),
 * which may lie past the timestamp range;
 * a stamp read as an amount is its time of day; a fraction counts hours as a compact int does (lit_hours); every other
 * conversion is the unit ratio — a clock times 1e9 ns was checked at the scan — floored, since narrowing truncates
 * toward -inf (cast.md:168: `"u"$-00:00:10` is -00:01). */
static int64_t lit_payload(const lit_ctx *c, const q_tok_el *e, int hours) {
    const lit_ctx *s = lit_ctx_of_kind(e->kind);
    int w = ray_type_sizes[c->type];
    int64_t day, v = lit_narrow_special(Q_TOK_EL_PINF, w);
    if (hours && e->kind == Q_TOK_EL_INT) return e->i * (LIT_HOUR_NS / c->unit);
    if (s == c || lit_el_special(e) || e->kind == Q_TOK_EL_INT) return lit_int(e, w);
    if (!s || e->kind == Q_TOK_EL_MONTH) {
        double h = floor(e->f * (double)(LIT_HOUR_NS / c->unit));
        return fabs(h) < (double)v ? (int64_t)h : h > 0 ? v : -v;
    }
    if (c->kind == Q_TOK_EL_MONTH) return lit_day_month(e, &day);
    if (e->sep && s->point && c->kind == Q_TOK_EL_DATE) return (int64_t)floor(e->f);
    if (e->kind == Q_TOK_EL_DT && !c->point) {
        datetime_to_day_ns(e->f, &day, &v);
        return v / c->unit - (v % c->unit < 0);
    }
    if (c->unit == 1 && e->kind == Q_TOK_EL_DATE) return q_calendar_ts_compose(e->i, 0);
    v = e->sep ? e->i : e->i * s->unit;              /* a D or T stamp holds ns */
    if (e->sep && s->point && !c->point) v = ts_ns_in_day(v);
    return v / c->unit - (v % c->unit < 0);
}

/* THE fill: m elements into a vector of `type`, each read through its lane — f64/f32 as floats (a datetime's as
 * days), an integer lane at its width through the temporal context c when there is one. */
static ray_t *lit_vec(int8_t type, const lit_ctx *c, int hours, const q_tok_el *buf, int m) {
    ray_t *v = ray_vec_new(type, m);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = m;
    void *d = ray_data(v);
    int w = ray_type_sizes[type];
    for (int i = 0; i < m; i++) {
        const q_tok_el *e = &buf[i];
        if (type == RAY_DATETIME || type == RAY_F64) ((double *)d)[i] = lit_float(e);
        else if (type == RAY_F32) ((float *)d)[i] = (float)lit_float(e);
        else {
            ray_vec_set_i64(v, i, c ? lit_payload(c, e, hours) : lit_int(e, w));
        }
    }
    return lit_mark_nulls(v, buf, m);
}

static ray_t *lit_temporal(const lit_ctx *c, int hours, const q_tok_el *buf, int m) {
    if (m > 1) return lit_vec(c->type, c, hours, buf, m);
    if (RAY_IS_TEMPORALF(c->type))   /* a bare int (`0z`) has no datetime reading: the null */
        return buf[0].kind != Q_TOK_EL_NULL && buf[0].kind != Q_TOK_EL_INT ? ray_datetime(lit_float(&buf[0]))
                                                                          : ray_typed_null(-RAY_DATETIME);
    return buf[0].kind == Q_TOK_EL_NULL ? ray_typed_null((int8_t)-c->type) : c->atom(lit_payload(c, &buf[0], hours));
}

/* A TEMPORAL letter asks a narrower question than lit_el_ok: only p/u/v/t, or an hour count (lit_hours), let a plain
 * int CARRY the letter, so `0p` / `1t` / `4n` / `13:30 20:00t` are literals and `3d` / `3m` / `3z` are not. */
static int lit_temporal_letter(char c, const q_tok_el *last) {
    for (size_t k = 0; c && k < sizeof LIT_CTX / sizeof *LIT_CTX; k++)
        if (c == q_type_char(LIT_CTX[k].type))
            return last->kind == Q_TOK_EL_INT ? LIT_CTX[k].int_ok || lit_hours(&LIT_CTX[k], last)
                                              : lit_el_ok(last, &LIT_CTX[k]);
    return 0;
}

/* `b` is read here for the highlighter alone: q_tok_literal hands a boolean word to lit_bool. */
static int lit_letter_ok(char c, const q_tok_el *last) {
    return c && (strchr("bhijef", c) || (c == 'g' && last->kind == Q_TOK_EL_NULL) || lit_temporal_letter(c, last));
}

/* A sign negates the payload (kdb `-2012.01.01` is 1988.01.01).  `-0n` is 0n (owner ruling 2026-11-08) and `-0N` is
 * no literal (q 5: '-0N). */
static int lit_negate(q_tok_el *e) {
    if (e->kind == Q_TOK_EL_NULL) return e->forces_float;
    if (e->kind == Q_TOK_EL_PINF) e->kind = Q_TOK_EL_NINF;
    e->i = -e->i;
    e->f = -e->f;
    return 1;
}

static int lit_magnitude(const char *s, size_t n, q_tok_el *out) {
    size_t neg = n && s[0] == '-';
    *out = (q_tok_el){ .at = out->at, .neg = (int)neg };
    if (lit_special(s + neg, n - neg, out) || tok_temporal(s + neg, n - neg, out)) return !neg || lit_negate(out);
    return lit_number(s, n, out);
}

static int lit_clock_word(const char *s, size_t n) {
    size_t neg = n && s[0] == '-', hd = tok_dig_run_n(s, n, neg);
    return hd >= 2 && neg + hd < n && s[neg + hd] == ':';
}

/* A clock word's length, sign included, picks its reader (q_ls clock.rs of_word). */
static const lit_ctx *lit_clock_len(size_t n) {
    return lit_ctx_of_kind(n <= 6    ? Q_TOK_EL_MINUTE
                           : n <= 9  ? Q_TOK_EL_SECOND
                           : n <= 13 ? Q_TOK_EL_TIME
                                     : Q_TOK_EL_TIMESPAN);
}

/* The reader of a clock word: a final u/v/t/n picks its own (*letter set); another type's letter, or a D or T with no
 * letter, makes no clock (`12:30p`, `12:30D45`); else its length picks.  NULL for no clock word. */
static const lit_ctx *lit_clock_reader(const char *s, size_t n, int *letter) {
    char c = n ? s[n - 1] : 0;
    *letter = c && strchr("uvtn", c);
    if (!lit_clock_word(s, n - *letter)) return NULL;
    for (size_t k = 0; *letter && k < sizeof LIT_CTX / sizeof *LIT_CTX; k++)
        if (c == q_type_char(LIT_CTX[k].type)) return &LIT_CTX[k];
    return strchr("bcdefghijmpsz", c) || memchr(s, 'D', n) || memchr(s, 'T', n) ? NULL : lit_clock_len(n);
}

/* The clock word s[0..n) read by c's reader: the reader's value, negated by a sign, or refused.  Ending in `:` past its
 * minutes and too short for a timespan, it is read only by a clock reader (q 4.1: `12:30:45.123: 5p` is refused,
 * `12:00:00.123456789: 2020.01.01D12:00` reads; q_ls q_oracle.q). */
static int lit_clock(const char *s, size_t n, const lit_ctx *c, q_tok_el *out) {
    size_t neg = s[0] == '-';
    const char *colon = memchr(s, ':', n);
    *out = (q_tok_el){ .at = out->at, .kind = c->kind, .neg = (int)neg,
                       .narrow = s[n - 1] == ':' && colon != s + n - 1 && lit_clock_len(n)->type != RAY_TIMESPAN };
    if (!tok_clock_value(c->type, s + neg, n - neg, &out->i)) return 0;
    out->i = neg ? -out->i : out->i;
    return 1;
}

/* THE reader: one word read whole, as a magnitude or as a magnitude and the type letter it admits (b/h/i/j/e/f
 * always; `g` on a null only, basics/datatypes.md §Guid), or refused.  A clock word is its reader's. */
static int lit_word(const char *s, size_t n, q_tok_el *out) {
    int letter;
    const lit_ctx *c = lit_clock_reader(s, n, &letter);
    if (c) {
        if (!lit_clock(s, n - letter, c, out)) return 0;
        out->letter = letter ? s[n - 1] : 0;
        return 1;
    }
    if (lit_magnitude(s, n, out)) return 1;
    if (n < 2 || !lit_magnitude(s, n - 1, out) || !lit_letter_ok(s[n - 1], out)) return 0;
    out->letter = s[n - 1];
    return 1;
}

/* A number-like word is character classes only: an optional sign, then digits, letters, `.` and `:` to the first
 * other byte.  After an `e` the next byte is an exponent's: `-` joins the word, `+` and `.` join it before a digit,
 * and `:` ends it (q 5: -4!"1e-y" is one token and `1e:2` parses, q-lint refusals.cases:873, :691; q 4.1: `1e+c`
 * is 1e+c and `1e.h` is 1e then .h, q_ls q_oracle.q:4445, :4849). */
int q_tok_word(const char *src, int p) {
    for (int q = p + (src[p] == '-');; q++) {
        char c = src[q], prev = q > p ? src[q - 1] : 0;
        int joins = prev == 'e' ? c == '-' || ((c == '+' || c == '.') && tok_digit(src[q + 1])) : c == '.' || c == ':';
        if (!isalnum((unsigned char)c) && !joins) return q;
    }
}

int q_tok_magnitude(const char *src, int *p, q_tok_el *out) {
    int w = q_tok_word(src, *p);
    out->at = *p;
    if (!lit_word(src + *p, (size_t)(w - *p), out)) return 0;
    *p = w - (out->letter != 0);
    return 1;
}

void q_tok_type_letter(const char *src, int *p, char *letter, const q_tok_el *last) {
    if (lit_letter_ok(src[*p], last)) *letter = src[(*p)++];
}

/* The text a refused literal names (`'0Wd`, `'10f`, `'18.cs`, `'3i5`, `'-0N`): kdb reads a numeric token's last
 * letter as its type and signals the magnitude (SO 51200197, 57623039; owner kdb transcript 2026-11-07).  So: the word,
 * less a final type letter when that letter ends the literal (`ends`); a byte has no suffix (q 5: '0N:x). */
static int lit_bad_len(const char *src, int at, int ends) {
    int w = q_tok_word(src, at);
    int8_t t = ends && w > at ? q_type_of_char(src[w - 1]) : 0;
    return w - at - (t && t != RAY_BYTE_ONLY);
}

/* ---- byte literals (q type 4, char x): a word whose second byte is `x` after a digit, which reads only as `0x` and
 * hex digits to its end (q 4.1: `1xc` and `1 2xc` are refused where `12xc` and `0Xc` are chars, q_ls
 * q_oracle.q:3873-3880, :3917).  Doc pins (CLEAN ROOM, qdocs/): basics/datatypes.md row 4 (`0x00`); ref/sv.md `0x0 sv …`
 * (single digit = atom); ref/read1.md `0#0x` (bare `0x` = EMPTY byte vector); ref/sv.md `0x0102010201` (multi-digit).
 * Derived (no doc pin): an odd digit count left-pads one zero nibble (generalizes the pinned `0x0` -> 0x00);
 * uppercase hex digits are accepted (display is always lowercase); any other byte in the word (`0xzz`, `0x0az`,
 * `0x1.5`) refuses it.  Bytes have NO null / infinity / type letter (datatypes.md blank columns). */
static int tok_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
int q_tok_byte_lit_starts(const char *src, int p) {
    return tok_digit(src[p]) && src[p + 1] == 'x';
}
static ray_t *lit_byte(const char *src, int *p, int w, int *bad) {
    int d0 = *p + 2, nd = w - d0;                 /* past "0x" */
    int ok = src[*p] == '0';
    for (int q = d0; ok && q < w; q++) ok = tok_hexval(src[q]) >= 0;
    if (!ok) {                                    /* 1x / 0xzz / 0x0az / 0x1.5 */
        *bad = w - *p;
        return NULL;
    }
    int nb = (nd + 1) / 2, odd = nd & 1;
    ray_t *v = nb == 1 ? NULL : ray_vec_new(RAY_BYTE_ONLY, nb);   /* nb==0: empty byte vec */
    if (v && RAY_IS_ERR(v)) return v;
    uint8_t one, *bytes = v ? ray_data(v) : &one;
    for (int k = 0; k < nb; k++) {
        int i = d0 + 2 * k - odd;                 /* an odd count left-pads one nibble */
        bytes[k] = (uint8_t)((i < d0 ? 0 : tok_hexval(src[i]) << 4) | tok_hexval(src[i + 1]));
    }
    *p = w;
    if (!v) return ray_u8(one);
    v->len = nb;
    return v;
}

/* the strand's magnitudes, grown on the heap: a literal has no size cap */
typedef struct { q_tok_el *e; int n, cap; } lit_els;

static q_tok_el *lit_push(lit_els *b) {
    if (b->n == b->cap) {
        int cap = b->cap ? b->cap * 2 : 16;
        q_tok_el *e = realloc(b->e, (size_t)cap * sizeof *e);
        if (!e) return NULL;
        b->e = e; b->cap = cap;
    }
    return &b->e[b->n++];
}

/* Booleans: a run of 0/1 digits of any length and the `b` (it never goes through the integer parser). */
static ray_t *lit_bool(const char *src, int *p, int w, int *bad) {
    int nb = w - 1 - *p;
    if (!nb || (int)strspn(src + *p, "01") < nb) {
        *bad = w - *p;   /* q 5: '2b, '0Nb (q-lint refusals.cases:861, :955, :1082) */
        return NULL;
    }
    ray_t *v = nb == 1 ? ray_bool(src[*p] == '1') : ray_vec_new(RAY_BOOL, nb);
    if (nb > 1 && v && !RAY_IS_ERR(v))
        for (int k = 0; k < nb; k++) ((uint8_t *)ray_data(v))[v->len++] = (uint8_t)(src[*p + k] - '0');
    *p = w;
    return v;
}

static const lit_ctx *lit_ctx_of_type(int8_t t) {
    for (size_t k = 0; k < sizeof LIT_CTX / sizeof *LIT_CTX; k++)
        if (LIT_CTX[k].type == t) return &LIT_CTX[k];
    return NULL;
}

/* A clock word (no D stamp), and the types whose reader reads one. */
static int lit_is_clock(const q_tok_el *e) {
    return !e->sep && (e->kind == Q_TOK_EL_MINUTE || e->kind == Q_TOK_EL_SECOND || e->kind == Q_TOK_EL_TIME ||
                       e->kind == Q_TOK_EL_TIMESPAN);
}
static int lit_clocks(int8_t t) { return t == RAY_MINUTE || t == RAY_SECOND || t == RAY_TIME || t == RAY_TIMESPAN; }

/* The type an item names without a letter: a temporal's own; a fraction, 0n or 0w a float; else a long, or 0 for 0N. */
static int8_t lit_el_type(const q_tok_el *e) {
    const lit_ctx *c = e->kind == Q_TOK_EL_MONTH ? NULL : lit_ctx_of_kind(e->kind);
    return c ? c->type : e->forces_float ? RAY_F64 : e->kind == Q_TOK_EL_NULL ? 0 : RAY_I64;
}

/* THE strand law (q_ls vectors.rs:1-31, every pair and triple of literal forms run through q 4.1's parse): the last
 * item decides the type, by its letter alone, else the last item that is no untyped null by its own type, widened —
 * a long to a float beside any float, a clock to the finest clock beside it, or to a timespan beside a stamp's time of
 * day or a timespan's fraction.  An earlier clock word is typed by its length, its letter counted as text.  A signed
 * date types nothing: 0, no reader (q 5: '-2000.01.01 for it alone or before 0N, while `-2000.01.01 2000.01.02` and
 * `-2000.01.01 0Wn` read, q-lint refusals.cases:1104-1120; q 4.1 likewise, q_ls q_oracle.q:3835). */
static int8_t lit_strand_type(const q_tok_el *e, int m) {
    int d = m - 1;
    if (e[d].letter) return q_type_of_char(e[d].letter);
    while (d > 0 && e[d].kind == Q_TOK_EL_NULL && !e[d].neg) d--;
    if (e[d].kind == Q_TOK_EL_DATE && e[d].neg) return 0;
    int8_t t = lit_el_type(&e[d]);
    for (int i = 0; i < m; i++) {
        if (!t || t == RAY_I64) t = lit_el_type(&e[i]) == RAY_F64 && !(e[i].neg && e[i].kind == Q_TOK_EL_NULL) ? RAY_F64 : t;
        else if (lit_is_clock(&e[d]) && e[i].clocked) return RAY_TIMESPAN;
        else if (lit_is_clock(&e[d]) && lit_is_clock(&e[i]) && lit_ctx_of_kind(e[i].kind)->unit < lit_ctx_of_type(t)->unit)
            t = lit_el_type(&e[i]);
    }
    return t ? t : RAY_I64;
}

/* Is item e read by the reader of type t (q_ls vectors.rs `fits`)?  An untyped null fits every vector, an infinity
 * every one but a guid's; a letter only the last item, or a clock word whose text a clock reader reads.  A signed 0n
 * and an exponent are read only as floats (q 5: '-0n for `-0n 1`, q-lint refusals.cases:818), a clock ending in `:`
 * only as a clock, and a date only by the readers of dates and stamps.  The month reader reads a date's day as the
 * month, so takes one only up to the 12th. */
static int lit_fits(int8_t t, const q_tok_el *e, int last) {
    int clock = lit_is_clock(e), floats = t == RAY_F32 || t == RAY_F64;
    int8_t own = lit_el_type(e);
    int64_t day = 0;
    if (e->letter && !last) return clock && lit_clocks(t);
    if (e->kind == Q_TOK_EL_NULL) return !e->neg || (!e->letter && floats);
    if (lit_el_special(e)) return t != RAY_GUID;
    if (e->narrow) return clock ? lit_clocks(t) : floats;
    if (e->kind == Q_TOK_EL_DT && !e->clocked && t != RAY_MONTH && t != RAY_DATE && t != RAY_DATETIME) return 0;
    switch (t) {
    case RAY_I16: return e->kind == Q_TOK_EL_INT && e->i >= -INT16_MAX && e->i <= INT16_MAX;
    case RAY_I32: return e->kind == Q_TOK_EL_INT && e->i >= -INT32_MAX && e->i <= INT32_MAX;
    case RAY_I64: return e->kind == Q_TOK_EL_INT;
    case RAY_F32: case RAY_F64: return own == RAY_I64 || own == RAY_F64;
    case RAY_TIMESTAMP: case RAY_TIMESPAN: return 1;
    case RAY_MONTH:
        return e->kind == Q_TOK_EL_MONTH || ((e->kind == Q_TOK_EL_DATE || (e->kind == Q_TOK_EL_DT && !e->clocked)) &&
                                             (lit_day_month(e, &day), day <= 12));
    case RAY_DATE: case RAY_DATETIME:
        return e->kind == Q_TOK_EL_DATE || e->kind == Q_TOK_EL_TS || e->kind == Q_TOK_EL_DT;
    case RAY_MINUTE: case RAY_SECOND: return clock || e->kind == Q_TOK_EL_INT;
    case RAY_TIME: return clock || own == RAY_I64 || own == RAY_F64;
    default: return 0;
    }
}

/* The value of m words of type t, each read by t's reader (lit_fits), or NULL with *badi the int that mixes an hour
 * count with a raw one.  q prints one trailing suffix for the whole vector (basics/datatypes.md:254-259). */
static ray_t *lit_build(int8_t t, const q_tok_el *buf, int m, int *badi) {
    const lit_ctx *c = lit_ctx_of_type(t);
    ray_t *v = NULL;

    /* Guid: the null is guid's ONLY literal (basics/datatypes.md §Guid), so a multi-0N run builds an all-null guid
     * vector by the same strand-suffix rule as `1 2h` (derived). */
    if (t == RAY_GUID) {
        if (m == 1) return ray_typed_null(-RAY_GUID);
        v = ray_vec_new(RAY_GUID, m);
        if (v && !RAY_IS_ERR(v)) {
            v->len = m;
            memset(ray_data(v), 0, (size_t)m * ray_type_sizes[RAY_GUID]);
        }
        return v;
    }

    if (c) {
        int hours = -1;
        for (int i = 0; i < m; i++) {
            if (buf[i].kind != Q_TOK_EL_INT) continue;
            if (hours >= 0 && hours != lit_hours(c, &buf[i])) { *badi = i; return NULL; }   /* `12 100 13t` */
            hours = lit_hours(c, &buf[i]);
        }
        return lit_temporal(c, hours > 0, buf, m);
    }
    if (t == RAY_F32 || t == RAY_F64) {
        if (m > 1) return lit_vec(t, NULL, 0, buf, m);
        return t == RAY_F32 ? ray_f32((float)lit_float(&buf[0])) : ray_f64(lit_float(&buf[0]));
    }

    /* Integer context: h=i16, i=i32, j/none=i64.  Without HAS_NULLS a reduction cannot tell 0Ni/0Nh from data. */
    if (m > 1) return lit_vec(t, NULL, 0, buf, m);
    int64_t x = lit_int(&buf[0], ray_type_sizes[t]);
    return t == RAY_I16 ? ray_i16((int16_t)x) : t == RAY_I32 ? ray_i32((int32_t)x) : ray_i64(x);
}

/* The `c` reader reads each word's TEXT, the run's own letter aside: one character is that character, any other
 * text the char null, so the run keeps its item count (q 5: `1 2c` is "12", `1 2147483648 1c` "1 1", `1h 2c` " 2",
 * q-lint refusals.cases:850; `0Nc` is the blank, qstudio-private KdbTypeTest.testSpecialNulls). */
static char lit_char(const char *src, int at, int letter) { return q_tok_word(src, at) - at - letter == 1 ? src[at] : ' '; }
static ray_t *lit_chars(const char *src, const lit_els *b) {
    ray_t *v = b->n == 1 ? ray_char((uint8_t)lit_char(src, b->e[0].at, 1)) : ray_vec_new(RAY_CHARV, b->n);
    for (int i = 0; b->n > 1 && v && !RAY_IS_ERR(v) && i < b->n; i++)
        ((char *)ray_data(v))[v->len++] = lit_char(src, b->e[i].at, i == b->n - 1);
    return v ? v : q_err(QE_OOM);
}

/* A byte or a boolean word is its own noun, never an item of a number vector (`1 0x0a`; q 5: `1 2 101b` is 1 2
 * applied to 101b, q-lint refusals.cases:907). */
static int lit_alone(const char *src, int at, int w) { return q_tok_byte_lit_starts(src, at) || src[w - 1] == 'b'; }

int q_tok_word_starts(const char *src, int p) {
    int q = p + (src[p] == '-');
    return tok_digit(src[q + (src[q] == '.')]) && !(q > p && q_tok_byte_lit_starts(src, q));
}

/* The manifest's glyph wins: `0:` is a verb, never a vector item. */
static int lit_glyph_starts(const char *src, int p) {
    const q_op_t *verb = src[p] ? q_ops_find(src + p, 2) : NULL;
    return verb && verb->lex == QLEX_GLYPH;
}

/* The word at e->at, read by the clock reader `clock` if it is a clock word and there is one, else by its own; only
 * the last word's letter is a letter to a clock reader (q 4.1: `12:44:53t 5u` reads, `12:30u 12:44:53` does not, as
 * the second reader refuses `12:30u`; q_ls q_oracle.q). */
static int lit_strand_word(const char *src, q_tok_el *e, int last, const lit_ctx *clock) {
    int letter, n = q_tok_word(src, e->at) - e->at;
    if (!clock || !lit_clock_reader(src + e->at, (size_t)n, &letter)) return lit_word(src + e->at, (size_t)n, e);
    letter &= last;
    if (!lit_clock(src + e->at, (size_t)(n - letter), clock, e)) return 0;
    e->letter = letter ? src[e->at + n - 1] : 0;
    return 1;
}

/* The words of one literal, a blank gap between each, typed by lit_strand_type and each read by that type's reader,
 * or all read as text under the last one's `c`.  A word ending in `:` starts no later item (q 4.1: `1 12:44:53:` is
 * 1 applied to 12:44:53:, q_ls q_oracle.q). */
ray_t* q_tok_literal(const char *src, int *p, int *bad) {
    int at = *p, w = q_tok_word(src, at), badi = -1, letter;
    if (q_tok_byte_lit_starts(src, at)) return lit_byte(src, p, w, bad);
    if (lit_alone(src, at, w)) return lit_bool(src, p, w, bad);
    lit_els els = { 0 };
    for (;;) {
        q_tok_el *e = lit_push(&els);
        if (!e) { free(els.e); return q_err(QE_OOM); }
        e->at = at;
        *p = w;
        at = lit_strand_gap(src, w);
        if (at == w || !q_tok_word_starts(src, at) || lit_glyph_starts(src, at)) break;
        if (lit_alone(src, at, w = q_tok_word(src, at)) || src[w - 1] == ':') break;
    }
    for (int i = 0; i < els.n; i++) {
        size_t n = (size_t)(q_tok_word(src, els.e[i].at) - els.e[i].at);
        lit_word(src + els.e[i].at, n, &els.e[i]);
        if (i < els.n - 1 && lit_clock_reader(src + els.e[i].at, n, &letter)) els.e[i].kind = lit_clock_len(n)->kind;
    }
    int8_t t = lit_strand_type(els.e, els.n);
    const lit_ctx *clock = lit_clocks(t) ? lit_ctx_of_type(t) : NULL;
    for (int i = 0; i < els.n && badi < 0; i++)
        if (!lit_strand_word(src, &els.e[i], i == els.n - 1, clock) || !lit_fits(t, &els.e[i], i == els.n - 1)) badi = i;
    ray_t *v = src[*p - 1] == 'c' ? lit_chars(src, &els) : badi < 0 ? lit_build(t, els.e, els.n, &badi) : NULL;
    if (!v) {
        *p = els.e[badi].at;
        *bad = lit_bad_len(src, *p, badi == els.n - 1);
    }
    free(els.e);
    return v;
}

/* ===== 2. `$` Tok whole-string scanners ===== */

/* `\z` date order: 0 = mm/dd/yyyy, 1 = dd/mm/yyyy (syscmds.md#z-date-parsing).
 * Homed here because q_tok_date is the ONE date-spelling reader; `\z` and -z call in. */
static int g_date_order;
void q_tok_date_order_set(int v) { g_date_order = v ? 1 : 0; }
int q_tok_date_order(void) { return g_date_order; }

/* yyyy<sep>mm<sep>dd over one of `.-/`, each of month and day minw..2 digits wide */
static int tok_date_ymd(const char* p, size_t len, size_t minw, int64_t* y, int64_t* m, int64_t* d) {
    if (len < 6 + 2 * minw || !tok_all_digits(p, 4) || (p[4] != '.' && p[4] != '-' && p[4] != '/')) return 0;
    size_t mn = tok_dig_run_n(p, len, 5), dn = tok_dig_run_n(p, len, 6 + mn);
    if (mn < minw || mn > 2 || p[5 + mn] != p[4] || dn < minw || dn > 2 || 6 + mn + dn != len) return 0;
    ray_parse_i64(p, 4, y);
    ray_parse_i64(p + 5, mn, m);
    ray_parse_i64(p + 6 + mn, dn, d);
    return 1;
}

/* "D"$ date-string scan (ref/tok.md date formats).  Supported subset:
 * yyyymmdd (8 digits, the doc's [yy]yymmdd with an unambiguous 4-digit year)
 * and yyyy.mm.dd / yyyy-mm-dd / yyyy/mm/dd (the doc's separator variants;
 * "D"$"2000-12-12" is letter-pinned).  Two-digit years and MMM month names
 * are deferred.  Returns 1 and fills y/m/d on a shape match; civil validity
 * is the caller's q_calendar_date_valid check.
 * Year-first is unconditional; the slash day-order forms take their field order
 * from `\z`.  Slash ONLY - syscmds.md spells the two orders mm/dd/yyyy and
 * dd/mm/yyyy, so a dash or dot day-order form stays deferred like a 2-digit year. */
int q_tok_date(const char* p, size_t len,
                       int64_t* y, int64_t* m, int64_t* d) {
    if (len == 8) {
        for (int i = 0; i < 8; i++)
            if (p[i] < '0' || p[i] > '9') return 0;
        *y = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
        *m = (p[4]-'0')*10 + (p[5]-'0');
        *d = (p[6]-'0')*10 + (p[7]-'0');
        return 1;
    }
    if (len == 10 && tok_date_ymd(p, len, 2, y, m, d)) return 1;
    if (len == 10 && p[2] == '/' && p[5] == '/') {
        for (int i = 0; i < 10; i++) {
            if (i == 2 || i == 5) continue;
            if (p[i] < '0' || p[i] > '9') return 0;
        }
        int64_t a = (p[0]-'0')*10 + (p[1]-'0'), b = (p[3]-'0')*10 + (p[4]-'0');
        *y = (p[6]-'0')*1000 + (p[7]-'0')*100 + (p[8]-'0')*10 + (p[9]-'0');
        *m = g_date_order ? b : a;
        *d = g_date_order ? a : b;
        return 1;
    }
    return 0;
}

/* Parse a CANONICAL 36-char UUID (8-4-4-4-12, hyphens at 8/13/18/23, hex
 * elsewhere, case-insensitive) into out[16].  Returns 1 on success, 0 on any
 * shape/char mismatch.  kdb "G"$ ALSO accepts IPv4/IPv6 address forms
 * (tok.md #ip-address) — those fall through to tok_ip_guid below. */
int q_tok_uuid(const char* p, size_t len, uint8_t out[16]) {
    if (len != 36) return 0;
    int bi = 0;
    for (size_t i = 0; i < 36; ) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (p[i] != '-') return 0;
            i++;
            continue;
        }
        int h = tok_hexval(p[i]);
        int l = tok_hexval(p[i + 1]);
        if (h < 0 || l < 0) return 0;
        out[bi++] = (uint8_t)((h << 4) | l);
        i += 2;
    }
    return bi == 16;
}

/* Parse p[0..len) as a dotted-quad IPv4 (four decimal octets 0..255, three
 * dots, nothing else).  Returns 1 + oct[0..3], 0 on any shape/range mismatch. */
static int tok_ipv4_octets(const char* p, size_t len, uint8_t oct[4]) {
    size_t i = 0;
    for (int n = 0; n < 4; n++) {
        if (i >= len || p[i] < '0' || p[i] > '9') return 0;
        int v = 0, dig = 0;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            v = v * 10 + (p[i] - '0'); i++;
            if (++dig > 3 || v > 255) return 0;
        }
        oct[n] = (uint8_t)v;
        if (n < 3) { if (i >= len || p[i] != '.') return 0; i++; }
    }
    return i == len;
}

/* IPv4 dotted-quad -> big-endian 32-bit ("I"$"192.168.1.34" -> -1062731486i,
 * tok.md #ipv4-address-as-int).  Returns 1 + *out, 0 on mismatch. */
int q_tok_ipv4(const char* p, size_t len, uint32_t* out) {
    uint8_t o[4];
    if (!tok_ipv4_octets(p, len, o)) return 0;
    *out = ((uint32_t)o[0] << 24) | ((uint32_t)o[1] << 16) |
           ((uint32_t)o[2] << 8) | (uint32_t)o[3];
    return 1;
}

/* IPv6 text -> 16 bytes (tok.md #ipv6-address-as-guid).  Handles the full
 * 8-group form, `::` zero-compression (at most one), and a trailing dotted-quad
 * (v4-mapped, e.g. "::FFFF:192.0.2.1").  Returns 1 + out, 0 on any mismatch. */
static int tok_ipv6(const char* p, size_t len, uint8_t out[16]) {
    if (len == 0) return 0;
    uint8_t head[16], tail[16];
    int hn = 0, tn = 0, seen_gap = 0;
    uint8_t* cur = head; int* cn = &hn;
    size_t i = 0;
    if (len >= 2 && p[0] == ':' && p[1] == ':') { seen_gap = 1; cur = tail; cn = &tn; i = 2; }
    else if (p[0] == ':') return 0;
    while (i < len) {
        size_t start = i;
        while (i < len && tok_hexval(p[i]) >= 0) i++;
        if (i < len && p[i] == '.') {                 /* trailing dotted-quad */
            uint8_t o4[4];
            if (!tok_ipv4_octets(p + start, len - start, o4) || *cn + 4 > 16) return 0;
            memcpy(cur + *cn, o4, 4); *cn += 4;
            i = len; break;
        }
        size_t glen = i - start;
        if (glen == 0 || glen > 4 || *cn + 2 > 16) return 0;
        uint16_t g = 0;
        for (size_t k = start; k < i; k++) g = (uint16_t)((g << 4) | tok_hexval(p[k]));
        cur[(*cn)++] = (uint8_t)(g >> 8);
        cur[(*cn)++] = (uint8_t)(g & 0xff);
        if (i == len) break;
        if (p[i] != ':') return 0;
        i++;
        if (i < len && p[i] == ':') {                 /* the "::" gap */
            if (seen_gap) return 0;
            seen_gap = 1; cur = tail; cn = &tn; i++;
        } else if (i == len) return 0;                /* trailing single colon */
    }
    if (seen_gap) {
        if (hn + tn >= 16) return 0;              /* `::` must compress >=1 group */
        memset(out, 0, 16);
        memcpy(out, head, (size_t)hn);
        memcpy(out + 16 - tn, tail, (size_t)tn);
    } else {
        if (hn != 16) return 0;
        memcpy(out, head, 16);
    }
    return 1;
}

/* "G"$ IP-address forms -> 16-byte guid: a bare dotted-quad maps to ::ffff:v4
 * ("192.0.2.1" -> 00000000-0000-0000-0000-ffffc0000201), else IPv6.  Returns
 * 1 + out, 0 on mismatch (caller yields 0Ng). */
static int tok_ip_guid(const char* p, size_t len, uint8_t out[16]) {
    uint8_t o4[4];
    if (tok_ipv4_octets(p, len, o4)) {
        memset(out, 0, 16);
        out[10] = 0xff; out[11] = 0xff;
        out[12] = o4[0]; out[13] = o4[1]; out[14] = o4[2]; out[15] = o4[3];
        return 1;
    }
    return tok_ipv6(p, len, out);
}

/* Packed digits HHMM[SS[f…]], at most nine fraction digits but for t (tok.md: "T"$"123456789" is 12:34:56.789,
 * "N"$"123456123987654" 0D12:34:56.123987654), and for "U"$ a bare hour of one or two digits (qYaml's zone offset). */
static int tok_packed(int8_t type, const char* p, size_t len, int64_t* v) {
    if (type == RAY_MINUTE && len && len <= 2 && tok_all_digits(p, len)) return *v = tok_int(p, 0, len) * 60, 1;
    if (len < 4 || len == 5 || !tok_all_digits(p, len) || (len > 15 && type != RAY_TIME)) return 0;
    int64_t m = tok_int(p, 2, 4), s = len > 4 ? tok_int(p, 4, 6) : 0, ps = tok_per_sec(type);
    int64_t secs = tok_int(p, 0, 2) * 3600 + m * 60 + s, ns = len > 6 ? tok_frac_ns(p, 6, len < 15 ? len - 6 : 9) : 0;
    if (m >= 60 || s >= 60) return 0;
    *v = type == RAY_MINUTE ? secs / 60 : secs * ps + ns / (1000000000 / ps);
    return 1;
}

/* "U"$ "V"$ "T"$ and a day-less "N"$: the clock reader, or the packed digits. */
static int tok_duration(int8_t type, const char* p, size_t len, int64_t* v) {
    return memchr(p, ':', len) ? tok_clock_value(type, p, len, v) : tok_packed(type, p, len, v);
}

/* "N"$ timespan scan: an optional `<days>D` prefix (1D02:03:04.005006007) then the duration; days*86400e9 + tod via
 * the checked compose home.  Bare clock = 0 days (tok.md:200).  Unsigned: the sign is the caller's (Tok's entry, the
 * loader's cell).  Returns 1 + *ns else 0. */
int q_tok_timespan_ns(const char* p, size_t len, int64_t* ns) {
    size_t i = tok_dig_run_n(p, len, 0);
    if (i > 0 && i < len && p[i] == 'D') {
        int64_t days = 0, tod;
        for (size_t k = 0; k < i; k++)                /* checked: a long run must not UB-overflow */
            if (__builtin_mul_overflow(days, (int64_t)10, &days) ||
                __builtin_add_overflow(days, (int64_t)(p[k] - '0'), &days))
                return 0;
        if (!tok_duration(RAY_TIMESPAN, p + i + 1, len - i - 1, &tod)) return 0;
        return q_calendar_ts_compose_checked(days, tod, ns);
    }
    return tok_duration(RAY_TIMESPAN, p, len, ns);
}

/* tod scan for "P"$ -> ns of day: the shared clock grammar with a two-digit
 * hour, the seconds required and 1..9 fraction digits (colon form only; the
 * packed date form is split off by the caller).  Returns 1/0. */
int q_tok_tod_ns(const char* p, size_t len, int64_t* ns) {
    tok_clock c;
    return tok_clock_scan(p, len, 0, &c) == len && c.ok && c.hd == 2 && c.fields == 3 && tok_clock_frac9(&c) &&
           tok_clock_ns(c.secs, c.frac, ns);
}

/* "P"$ timestamp-string scan (ref/tok.md Â§Timestamps).  Subset:
 *   - Unix seconds, 9..11 digits [+ . fraction] (doc-pinned:
 *     "P"$"10129708800" -> 2290.12.31D00:00:00.000000000,
 *     "P"$"10129708800.123456789" -> ...D00:00:00.123456789);
 *   - date part (q_tok_date separator forms or packed yyyymmdd) + one of
 *     "DT- " + colon tod (pins: "PZ"$\:"20191122-11:11:11.123");
 *   - date-only -> midnight (derived).
 * MMM months / 2-digit years / timezone forms deferred.  Returns 1 + payload
 * ns on success; 0 -> caller yields 0Np (tok.md out-of-domain contract —
 * CHECKED compose, never the cast path's saturating +-0Wp). */
int q_tok_ts(const char* p, size_t len, int64_t* out) {
    /* unix-seconds: 9..11 digits, optionally . + 1..9 fraction digits */
    size_t dot = len;
    for (size_t i = 0; i < len; i++) if (p[i] == '.') { dot = i; break; }
    if (dot >= 9 && dot <= 11 && tok_all_digits(p, dot) &&
        (dot == len || (len > dot + 1 && len <= dot + 10 &&
                        tok_all_digits(p + dot + 1, len - dot - 1)))) {
        int64_t secs = 0;
        for (size_t i = 0; i < dot; i++) secs = secs * 10 + (p[i] - '0');
        secs -= 946684800LL;                  /* unix epoch -> 2000.01.01 */
        int64_t ns;
        if (__builtin_mul_overflow(secs, 1000000000LL, &ns)) return 0;
        if (__builtin_add_overflow(ns, tok_frac_ns(p, dot + 1, dot == len ? 0 : len - dot - 1), &ns)) return 0;
        *out = ns;
        return 1;
    }
    /* date [sep tod] */
    size_t dl = 0;
    if (len >= 10 && (p[4] == '.' || p[4] == '-' || p[4] == '/')) dl = 10;
    else if (len >= 8 && tok_all_digits(p, 8)) dl = 8;
    if (dl == 0 || len < dl) return 0;
    int64_t y, mo, d;
    if (!q_tok_date(p, dl, &y, &mo, &d) || !q_calendar_date_valid(y, mo, d)) return 0;
    int64_t tod = 0;
    if (len > dl) {
        char sep = p[dl];
        if (!(sep == 'D' || sep == 'T' || sep == '-' || sep == ' ')) return 0;
        if (!q_tok_tod_ns(p + dl + 1, len - dl - 1, &tod)) return 0;
    }
    return q_calendar_ts_compose_checked(q_calendar_days_from_civil(y, mo, d), tod, out);
}

/* "M"$str -> month payload (ref/tok.md designator table: month | -13 M).
 * Subset: "yyyy.mm" / "yyyy-mm" / "yyyy/mm" / packed yyyymm; the civil month
 * must be 01..12 and the year in the date domain [1,9999]. */
int q_tok_month(const char* p, size_t len, int64_t* months) {
    int64_t y = 0, mo = 0;
    int ok = 0;
    if (len == 7 && tok_all_digits(p, 4) &&
        (p[4] == '.' || p[4] == '-' || p[4] == '/') &&
        tok_all_digits(p + 5, 2)) {
        y  = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
        mo = (p[5]-'0')*10 + (p[6]-'0');
        ok = 1;
    } else if (len == 6 && tok_all_digits(p, 6)) {   /* packed yyyymm */
        y  = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
        mo = (p[4]-'0')*10 + (p[5]-'0');
        ok = 1;
    }
    if (!ok || mo < 1 || mo > 12 || y < 1 || y > 9999) return 0;
    *months = (y - 2000) * 12 + (mo - 1);
    return 1;
}

int q_tok_inf_sign(const char* p, size_t len, char w) {
    int neg = len && p[0] == '-';
    return len == 2u + (size_t)neg && p[neg] == '0' && p[neg + 1] == w ? 1 - 2 * neg : 0;
}

/* Tok-only (qYaml's kx run): the loaders' cell grammar keeps a bare D as text (csvKdbTest near-miss). */
static int tok_ts_bare_d(const char* p, size_t len, int64_t* ns) {
    int64_t y, mo, d;
    if (len && p[len - 1] == 'D' && q_tok_date(p, len - 1, &y, &mo, &d)) len--;
    return q_tok_ts(p, len, ns);
}

static ray_t* tok_value(int8_t tag, const char* p, size_t len) {
    switch (tag) {
    case RAY_SYM:
        return ray_sym(ray_sym_intern(len ? p : "", len));
    case RAY_BOOL:   /* truthy set pinned by ref/tok.md: "txyTXY1" */
        return ray_bool(len == 1 && strchr("1TtXxYy", p[0]) != NULL);
    case RAY_F64: case RAY_F32: {
        double v = 0;
        size_t used = len ? ray_parse_f64(p, len, &v) : 0;
        if (used != len || len == 0) return ray_typed_null((int8_t)-tag);
        return tag == RAY_F64 ? ray_f64(v) : ray_f32((float)v);
    }
    case RAY_I64: case RAY_I32: case RAY_I16: {
        uint32_t ip;                          /* "I"$ dotted-quad -> IPv4 int */
        if (tag == RAY_I32 && q_tok_ipv4(p, len, &ip)) return ray_i32((int32_t)ip);
        int64_t v = 0;
        size_t used = len ? ray_parse_i64(p, len, &v) : 0;
        if (used != len || len == 0) return ray_typed_null((int8_t)-tag);
        /* Out-of-domain bounds are ±INT*_MAX, NOT INT*_MIN: the exact minimum
         * IS the null sentinel (0N/0Ni/0Nh) and must never round-trip as an
         * accepted value. */
        if (tag == RAY_I64)
            return (v == INT64_MIN)
                 ? ray_typed_null(-RAY_I64) : ray_i64(v);
        if (tag == RAY_I32)
            return (v > INT32_MAX || v < -INT32_MAX)
                 ? ray_typed_null(-RAY_I32) : ray_i32((int32_t)v);
        return (v > INT16_MAX || v < -INT16_MAX)
             ? ray_typed_null(-RAY_I16) : ray_i16((int16_t)v);
    }
    case RAY_DATE: {
        /* invalid civil date included (tok.md pins "D"$"2147483648" -> 0Nd) */
        int64_t y, mo, d;
        /* Tok alone takes an unpadded month or day (SO 53120280); the loaders' sniff keeps q_tok_date's written form */
        if ((!q_tok_date(p, len, &y, &mo, &d) && !tok_date_ymd(p, len, 1, &y, &mo, &d)) ||
            !q_calendar_date_valid(y, mo, d))
            return ray_typed_null(-RAY_DATE);
        return ray_date(q_calendar_days_from_civil(y, mo, d));
    }
    case RAY_MONTH: {
        int64_t mo;
        if (!q_tok_month(p, len, &mo))
            return ray_typed_null(-RAY_MONTH);
        return ray_month(mo);
    }
    case RAY_TIMESTAMP: {
        int64_t ns;
        if (!tok_ts_bare_d(p, len, &ns))
            return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(ns);
    }
    case RAY_DATETIME: {
        /* tok.md:222-227 pins "PZ"$\: over ONE input: Z shares P's accepted
         * shapes at ms display precision — reuse tok_ts_bare_d (the single P
         * parser) and convert ns -> fractional days. */
        int64_t ns;
        if (!tok_ts_bare_d(p, len, &ns))
            return ray_typed_null(-RAY_DATETIME);
        return ray_datetime((double)ns / 86400000000000.0);
    }
    case RAY_BYTE_ONLY: {
        /* "X"$ reads HEX ("X"$"42" -> 0x42, ref/tok.md).  Unparseable or
         * > 0xff -> 0x00 (derived): byte HAS no null (basics/datatypes.md),
         * so its zero value stands in for the typed null. */
        uint64_t v = 0;
        size_t i = 0;
        for (; i < len; i++) {
            char c = p[i];
            int d = (c >= '0' && c <= '9') ? c - '0'
                  : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                  : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) break;
            v = (v << 4) | (uint64_t)d;
            if (v > 0xff) break;
        }
        if (len == 0 || i != len || v > 0xff) return ray_u8(0);
        return ray_u8((uint8_t)v);
    }
    case RAY_CHARV:
        /* `"C"$` is the char column of `0:` (ref/file-text.md:369 `C char`),
         * one char per field.  The pad strip above already ran, so an all-blank
         * field lands on the char null — which IS `" "`. */
        return len ? ray_char((uint8_t)p[0]) : ray_typed_null(-RAY_CHARV);
    case RAY_GUID: {
        /* Canonical 36-char UUID, else an IPv4/IPv6 address (tok.md #ip-address);
         * base ray_cast_fn "GUID" ERRORS on bad input, so parse here. */
        uint8_t bytes[16];
        size_t br = len == 38 && p[0] == '{' && p[37] == '}';   /* kdb+ 3.6 2018.02.07: the Microsoft {} form */
        if (!q_tok_uuid(p + br, len - 2 * br, bytes) && !tok_ip_guid(p, len, bytes))
            return ray_typed_null(-RAY_GUID);
        return ray_guid(bytes);
    }
    case RAY_MINUTE: case RAY_SECOND: case RAY_TIME: {
        int64_t v;
        return tok_duration(tag, p, len, &v) ? make_typed_int((int8_t)-tag, v) : ray_typed_null((int8_t)-tag);
    }
    case RAY_TIMESPAN: {
        int64_t ns, days;
        int bare_days = len > 1 && p[len - 1] == 'D' && tok_all_digits(p, len - 1);
        if (bare_days ? ray_parse_i64(p, len - 1, &days) != len - 1 || !q_calendar_ts_compose_checked(days, 0, &ns)
                      : !q_tok_timespan_ns(p, len, &ns))
            return ray_typed_null(-RAY_TIMESPAN);
        return ray_timespan(ns);
    }
    default:
        return q_err(QE_NYI);
    }
}

/* ===== 3. the Tok entry — contract in q_tok.h, stated once ===== */
ray_t* q_tok(int8_t tag, const char* p, size_t len) {
    while (len && *p == ' ') { p++; len--; }
    while (len && p[len - 1] == ' ') len--;
    int64_t inf;
    int inf_sign = q_tok_inf_sign(p, len, tag == RAY_DATETIME ? 'w' : 'W');
    if (inf_sign && tag == RAY_DATETIME) return ray_datetime(inf_sign * INFINITY);
    if (inf_sign && ray_type_inf(tag, inf_sign > 0, &inf)) return make_typed_int((int8_t)-tag, inf);
    /* a duration reads one leading sign over any unsigned form (the loader's csv_timespan_cell does the same) */
    int dur = tag == RAY_TIMESPAN || tag == RAY_TIME || tag == RAY_MINUTE || tag == RAY_SECOND;
    if (!dur || !len || (p[0] != '-' && p[0] != '+')) return tok_value(tag, p, len);
    ray_t* r = tok_value(tag, p + 1, len - 1);
    if (p[0] == '+' || RAY_IS_ERR(r) || RAY_ATOM_IS_NULL(r)) return r;
    int64_t v = q_type_as_i64(r);
    ray_release(r);
    return make_typed_int((int8_t)-tag, -v);
}
