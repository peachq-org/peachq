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

static int tok_dig_run(const char *s, int p) { return (int)tok_dig_run_n(s, SIZE_MAX, (size_t)p); }

static int tok_all_digits(const char *p, size_t len) { return len && tok_dig_run_n(p, len, 0) == len; }

static int tok_name_byte(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

/* THE clock grammar: code literals and every `$` Tok clock read it here, and each caller adds only its policy.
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

static int64_t tok_clock_ns(const tok_clock *c) { return c->secs * 1000000000LL + c->frac; }

/* 1..9 fraction digits when there is a fraction at all. */
static int tok_clock_frac9(const tok_clock *c) { return !(c->dot && !c->fd) && c->fd <= 9; }

/* The clock after a date-or-day separator — ONE policy for the p (`dateD…`), z (`dateT…`) and n (`intD…`) literals,
 * which differ only in what precedes the separator and in payload resolution:
 *     [HH[:MM[:SS[:f]]]][.f{1,9}]
 * Every field defaults to zero, the bare separator included; the fraction is always the sub-second part, wherever it
 * appears (`0D08:30.5` is 08:30:00.5); HH is uncapped and normalises into the payload (`D99` is four days and three
 * hours), so no arm caps the hour.  The hour is 1 or 2 digits bare but EXACTLY 2 when a colon follows — `D8:30` dies.
 * Nothing derives that: it is a tokenizer disambiguation rule, implemented as observed (owner transcript 2026-09-10);
 * do not "fix" it.  Returns 1 with *e past the clock, 0 on a malformed clock (3+ hour digits, a colon not
 * followed by two digits, a field out of range, a dot after clock digits that brings no fraction digit, 10+ of them).
 * The byte after the clock is caller policy: a timestamp hands it to the literal builder (a type letter), a timespan
 * yields to a name byte (`1D45x` stays a juxtaposition) unless it is a type letter it takes, and a dot after a BARE separator is not a clock byte at all
 * (`0D.x` is a dotted name; the p/z arms die on it). */
static int tok_clock_tail(const char *src, int *e, tok_clock *c) {
    size_t q = tok_clock_scan(src, SIZE_MAX, (size_t)*e, c);
    if (!c->ok || c->hd > 2 || (c->fields > 1 && c->hd != 2) || (c->fields && c->fields < 3 && !c->dot && src[q] == ':') ||
        !tok_clock_frac9(c))
        return 0;
    *e = (int)q;
    return 1;
}

static int lit_temporal_letter(char c, const q_tok_el *last);

/* ===== 1. literal magnitudes (the code parser's temporal arm) ===== */
int q_tok_temporal(const char* src, int* p, q_tok_el* out) {
    /* Date literal magnitude: yyyy.mm.dd (every published spelling is zero-padded), next byte neither digit nor dot.
     * A three-digit day reads as its number in the D form only (`2000.01.010D` is day 10: owner kdb transcript
     * 2026-11-07, TorQ's dataaccess testdata; a bare `2000.01.010` errs, owner ruling 2026-11-08).  Checked BEFORE the float peek, which would otherwise eat `2000.01` and strand `.01`;
     * exactly ONE dot stays a float (kdb's bare `2000.01` IS the float — a month needs the `m` suffix).  A glued sign
     * negates the day count (kdb `-2012.01.01` is 1988.01.01).  An invalid civil date (2000.13.01, 2000.02.30,
     * 0000.01.01) dies rather than falling back to the float strand. */
    {
        int q = *p;
        int neg = (src[q] == '-');
        if (neg) q++;
        int dd = 0, z = 0;
        if (tok_dig_run(src, q) == 4 && src[q + 4] == '.' &&
            tok_dig_run(src, q + 5) == 2 && src[q + 7] == '.' &&
            (dd = tok_dig_run(src, q + 8)) >= 2 && dd <= 3 && src[z = q + 8 + dd] != '.') {
            int64_t y = (src[q]     - '0') * 1000 + (src[q + 1] - '0') * 100
                      + (src[q + 2] - '0') * 10   + (src[q + 3] - '0');
            int64_t mo = (src[q + 5] - '0') * 10 + (src[q + 6] - '0');
            int64_t d = 0;
            for (int k = q + 8; k < z; k++) d = d * 10 + (src[k] - '0');
            if ((dd == 3 && src[z] != 'D') || !q_calendar_date_valid(y, mo, d)) return -1;
            if (src[z] == 'D') {
                /* Timestamp literal: dateDclock (datatypes.md row 12; cast.md pins the full 2015.10.28D03:55:58 and
                 * the 9-digit fraction, wp/iot-mqtt/index.md:753 passes the truncated `2021.03.05D0`).  A malformed
                 * clock dies rather than half-matching a date and stranding the tail (the invalid-civil-date rule). */
                int end = z + 1;
                tok_clock c;
                if (!tok_clock_tail(src, &end, &c) || src[end] == '.') return -1;
                out->kind = Q_TOK_EL_TS;
                out->i = q_calendar_ts_compose(q_calendar_days_from_civil(y, mo, d), tok_clock_ns(&c));
                if (neg) out->i = -out->i;
                out->clocked = c.fields || c.fd;
                *p = end;
                return 1;
            }
            if (src[z] == 'T') {
                /* Datetime literal: dateTclock (datatypes.md row 15; cast.md:172 pins the full 2017.08.23T23:50:12,
                 * tok.md:227 the .123 form).  The same clock as the D arm — an hour >= 24 rolls into the next day
                 * (owner 2026-09-10) — on a MILLISECOND carrier: 1..3 fraction digits, and a fraction on a truncated
                 * clock (`T12.5`) dies because its reading is ambiguous at ms resolution — the one sanctioned exception
                 * to the shared grammar (owner 2026-09-10), not an oversight.  Payload = f64 days since 2000.01.01. */
                int end = z + 1;
                tok_clock c;
                if (tok_clock_tail(src, &end, &c) && src[end] == 'p') {
                    /* the p letter makes a T-spelt stamp a timestamp at full precision (qstudio-private
                     * KdbHelperTest.testP, kdb 3.x: 2023.02.10T15:36:36.576232p) */
                    out->kind = Q_TOK_EL_TS;
                    out->i = q_calendar_ts_compose(q_calendar_days_from_civil(y, mo, d), tok_clock_ns(&c));
                    if (neg) out->i = -out->i;
                    out->clocked = c.fields || c.fd;
                    *p = end;
                    return 1;
                }
                end = z + 1;
                if (!tok_clock_tail(src, &end, &c) || src[end] == '.' || c.fd > 3 || (c.fd && c.fields < 3))
                    return -1;
                out->kind = Q_TOK_EL_DT;
                out->f = (double)q_calendar_days_from_civil(y, mo, d) + (double)(tok_clock_ns(&c) / 1000000) / 86400000.0;
                if (neg) out->f = -out->f;   /* glued sign negates the payload (kdb date-literal rule; derived for T) */
                out->clocked = c.fields || c.fd;
                *p = end;
                return 1;
            }
            out->kind = Q_TOK_EL_DATE;
            out->i = q_calendar_days_from_civil(y, mo, d);
            if (neg) out->i = -out->i;
            *p = z;
            return 1;
        }
    }

    /* Month-SHAPED magnitude: yyyy.mm, terminator neither digit nor dot nor an exponent continuation.  UNLIKE date,
     * the shape IS a valid float spelling (kdb bare `2000.01` is the float; only the `m` letter makes it a month), so
     * this arm cannot commit: it records BOTH the month payload (.i = months since 2000.01) and the float twin (.f,
     * forces_float=1) — the `m` context reads .i, every other reverts to the float via lit_float.  A glued sign
     * negates the payload.  An invalid civil month (2000.13 / 2000.00) or year 0000 stays a float — EXCEPT
     * 2000.13m, which can only be a malformed month literal and dies like the date arm's invalid-civil rule. */
    {
        int q = *p;
        int neg = (src[q] == '-');
        if (neg) q++;
        if (tok_dig_run(src, q) == 4 && src[q + 4] == '.' &&
            tok_dig_run(src, q + 5) == 2 &&
            src[q + 7] != '.' &&
            !((src[q + 7] == 'e' || src[q + 7] == 'E') &&
              (src[q + 8] == '+' || src[q + 8] == '-' ||
               (src[q + 8] >= '0' && src[q + 8] <= '9')))) {
            int64_t y  = (src[q]     - '0') * 1000 + (src[q + 1] - '0') * 100
                       + (src[q + 2] - '0') * 10   + (src[q + 3] - '0');
            int64_t mo = (src[q + 5] - '0') * 10 + (src[q + 6] - '0');
            int valid = (y >= 1 && mo >= 1 && mo <= 12);
            if (!valid && src[q + 7] == 'm') return -1;
            if (valid) {
                double fv; size_t u = ray_parse_f64(src + *p, (size_t)(q + 7 - *p), &fv);
                if (u == (size_t)(q + 7 - *p)) {   /* float twin spans yyyy.mm */
                    out->kind = Q_TOK_EL_MONTH;
                    out->i = (y - 2000) * 12 + (mo - 1);
                    if (neg) out->i = -out->i;
                    out->f = fv;
                    out->forces_float = 1;
                    *p = q + 7;
                    return 1;
                }
            }
        }
    }

    /* The bare clocks (basics/syntax.md:89-90), checked before the float peek for the same reason as date: a
     * two-digit hour and at least HH:MM, typed by what follows the minutes.  HH:MM is the minute and HH:MM:SS the
     * second; a sub-second part (`.f` or the fourth field) of 1..3 digits is the time, padded to ms (`.1`->100), and
     * of 4..9 the bare-clock timespan (the pinned spelling is the 9-digit 12:00:00.000000000, datatypes.md:134).  Any
     * other shape is no match; a field >= 60 dies rather than fall to the float strand; a glued sign negates. */
    {
        int q = *p;
        int neg = (src[q] == '-');
        if (neg) q++;
        tok_clock c;
        size_t e = tok_clock_scan(src, SIZE_MAX, (size_t)q, &c);
        int whole = c.hd == 2 && !c.dot && !c.fd && src[e] != ':';
        int hms = c.hd == 2 && c.fields == 3;
        q_tok_el_kind k = Q_TOK_EL_INT;
        int64_t v = 0;
        if (whole && c.fields == 2) { k = Q_TOK_EL_MINUTE; v = c.secs / 60; }
        else if (whole && c.fields == 3) { k = Q_TOK_EL_SECOND; v = c.secs; }
        else if (hms && c.fd >= 1 && c.fd <= 3) { k = Q_TOK_EL_TIME; v = c.secs * 1000 + c.frac / 1000000; }
        else if (hms && c.fd >= 4 && c.fd <= 9) { k = Q_TOK_EL_TIMESPAN; v = tok_clock_ns(&c); }
        if (k != Q_TOK_EL_INT) {
            if (!c.ok) return -1;
            out->kind = k;
            out->i = neg ? -v : v;
            *p = (int)e;
            return 1;
        }
    }

    /* Timespan D-form: digits 'D' clock (interfaces usage 0D00:05 / 0D00:00:10; `0D0` is the one-digit spelling,
     * learn/brief-introduction.md:38 `n?0D0`; the bare `1D` day count is derived).  The clock is the shared tail; what
     * is arm policy is the byte after it: a name byte means this was a name after all — `1D45x`, `1D4x`, `1D123` and
     * `0Dabc` stay `int` + name juxtapositions (the no-churn rule) — unless it is a lone type letter the timespan
     * takes (`0D12:00n`, `0D01:30:00t`: the bare clock's #594 rules), and a bare `0D` also yields to '.' or ':' (`0D.x`
     * is a dotted name).  Hour overflow normalises through the ns count (`123D45` -> 124D21:…).  The date arm ran
     * first, so `2000.01.01D…` never reaches here. */
    {
        int q = *p;
        int neg = (src[q] == '-');
        if (neg) q++;
        int dd = tok_dig_run(src, q);
        if (dd >= 1 && src[q + dd] == 'D' && tok_dig_run(src, q + dd + 1) <= 2) {
            int e = q + dd + 1;
            tok_clock c;
            if (!tok_clock_tail(src, &e, &c)) return -1;
            int bare = !c.fields && !c.fd;
            q_tok_el ts = { .kind = Q_TOK_EL_TIMESPAN };
            int letter = lit_temporal_letter(src[e], &ts) && !tok_name_byte(src[e + 1]);
            if ((letter || !tok_name_byte(src[e])) && !(bare && (src[e] == '.' || src[e] == ':'))) {
                int64_t days = 0;
                for (int k = 0; k < dd; k++) days = days * 10 + (src[q + k] - '0');
                out->kind = Q_TOK_EL_TIMESPAN;
                out->i = days * 86400000000000LL + tok_clock_ns(&c);
                if (neg) out->i = -out->i;
                *p = e;
                return 1;
            }
        }
    }
    return 0;
}

/* ---- whole-literal construction: a space-separated run of magnitudes plus at most one trailing type letter
 * (qlang.g4).  The magnitudes scan uniformly, the letter fixes the type (none => long, or float if any magnitude was
 * fractional); nulls and integer infinities are Specials that widen to the chosen type's sentinel.  Every TEMPORAL
 * type builds identically — admit the element kinds, atom-or-vector over one payload width — so the eight are ONE
 * table walked by one builder (eight hand-copied arms until 2026-07-30).  Doc pins: basics/datatypes.md rows 12-19. */

static int lit_ws(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

int q_tok_strand_gap(const char *src, int p) {
    for (int at_line = 0;; p++) {
        if (src[p] == '\n') at_line = 1;
        else if (src[p] == '/' && at_line) {
            while (src[p + 1] && src[p + 1] != '\n') p++;
            at_line = 0;
        } else if (!lit_ws(src[p])) return p;
    }
}

/* q Specials: 0N/0n (null), 0W/0w (+inf), -0W/-0w (-inf).  The case picks the type only without a type letter: lowercase
 * floats the literal (`0w 1 2`), while `0wp` is `0Wp` (Dkmajc).  Returns bytes consumed. */
static int lit_special(const char *s, int p, q_tok_el *out) {
    int neg = (s[p] == '-');
    int q = p + (neg ? 1 : 0);
    if (s[q] != '0') return 0;
    char k = s[q + 1];
    if (k != 'N' && k != 'W' && k != 'n' && k != 'w') return 0;
    int is_null = (k == 'N' || k == 'n');
    if (neg && k == 'N') return 0;            /* -0N is not a literal; -0n is 0n (owner ruling 2026-11-08) */
    out->forces_float = (k == 'n' || k == 'w');
    out->i = 0; out->f = 0.0;
    out->kind = is_null ? Q_TOK_EL_NULL : (neg ? Q_TOK_EL_NINF : Q_TOK_EL_PINF);
    return (q + 2) - p;
}

/* Scan one magnitude at src[*p]: 1 on success, 0 on no match, -1 on a
 * malformed temporal shape (an invalid civil date never falls back to a float). */
int q_tok_magnitude(const char *src, int *p, q_tok_el *out) {
    out->forces_float = out->clocked = 0;
    out->at = *p;
    int used = lit_special(src, *p, out);
    if (used) { *p += used; return 1; }

    int tm = q_tok_temporal(src, p, out);
    if (tm) return tm;

    /* Float vs int: a float magnitude contains '.' or an exponent among its own bytes (before the next space / letter). */
    int q = *p;
    if (src[q] == '-') q++;
    int is_float = 0, saw_digit = 0;
    int r = q;
    for (;; r++) {
        char c = src[r];
        if (c >= '0' && c <= '9') { saw_digit = 1; continue; }
        if (c == '.') { is_float = 1; continue; }
        if ((c == 'e' || c == 'E') && saw_digit &&
            (src[r + 1] == '+' || src[r + 1] == '-' ||
             (src[r + 1] >= '0' && src[r + 1] <= '9'))) {
            is_float = 1;
            r += src[r + 1] == '+' || src[r + 1] == '-';
            continue;
        }
        break;
    }
    if (!saw_digit) return 0;

    size_t rem = (size_t)(r - *p);   /* the magnitude's own extent: a whole-source strlen is quadratic in a strand */
    if (is_float) {
        double v; size_t u = ray_parse_f64(src + *p, rem, &v);
        if (u == 0) return 0;
        *p += (int)u; out->kind = Q_TOK_EL_FLOAT; out->f = v; out->forces_float = 1;
        return 1;
    }
    int64_t v; size_t u = ray_parse_i64(src + *p, rem, &v);
    if (u == 0) return 0;
    *p += (int)u; out->kind = Q_TOK_EL_INT; out->i = v;
    out->f = copysign((double)v, src[out->at] == '-' ? -1.0 : 1.0);   /* `-0e` is negative zero (Dtxdfk) */
    return 1;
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
 * Q_TOK_EL_DT keeps its f64 day count there too.  ±inf are LIVE values, never nulls (live-infinity model 2026-07-28). */
static double lit_float(const q_tok_el *e) {
    if (e->kind == Q_TOK_EL_NULL) return NULL_F64;
    if (e->kind == Q_TOK_EL_PINF) return INFINITY;
    if (e->kind == Q_TOK_EL_NINF) return -INFINITY;
    if (e->kind == Q_TOK_EL_FLOAT || e->kind == Q_TOK_EL_MONTH ||
        e->kind == Q_TOK_EL_DT || e->kind == Q_TOK_EL_INT) return e->f;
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

/* Finest first on each axis: an unsuffixed strand takes the first context one of its elements names, so a mixed
 * strand promotes to its finest kind (`12:00 12:00:01` is seconds, owner kdb transcript 2026-11-07). */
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

/* An element belongs to context c iff it is c's own shape, a Special, or, under a suffix, a plain int; a fraction
 * belongs only as c's own shape.  A SUFFIXED literal DECLARES its type and converts a magnitude of the
 * same quantity — a calendar point or an amount of time, never one relabelled as the other (`"t"$2000.01.02` is
 * 00:00:00.001): a POINT takes only a finer point, since dropping precision moves the instant (`2000.01.01T06:00:00d`,
 * owner ruling 2026-09-04), while an AMOUNT takes any other amount, coarser included, because kdb is inconsistent
 * there and `$` rescales all four freely (`"u"$00:00:10` is 00:00, owner ruling 2026-09-04).  A point written with
 * a CLOCK also takes p z n t u v (owner ruling 2026-10-27); the bare `2000.01.01Dz` wrote none.  An UNSUFFIXED strand
 * only INFERS its type, the finest its elements name, so every element is a coarser-or-equal kind on the same axis. */
static int lit_el_ok(const q_tok_el *e, const lit_ctx *c, int suffixed) {
    if (e->forces_float && !lit_el_special(e) && e->kind != c->kind) return 0;
    if (e->kind == Q_TOK_EL_INT) return suffixed;   /* `12:00 5` errs, `12:00 5u` reads 5u (owner ruling 2026-11-08) */
    if (e->kind == c->kind || lit_el_special(e)) return 1;
    if (suffixed && e->clocked) return c->kind == Q_TOK_EL_TS || c->kind == Q_TOK_EL_DT || !c->point;
    const lit_ctx *s = lit_ctx_of_kind(e->kind);
    return s && !RAY_IS_TEMPORALF(s->type) && s->unit && c->unit && s->point == c->point &&
           ((suffixed && !s->point) || s->unit % c->unit == 0);
}

/* The date->timestamp arm keeps the saturating compose (a bare multiply overflows int64 for far dates); a clocked
 * point takes what `$` gives; every other conversion is the unit ratio — a 2-digit clock times 1e9 ns stays far
 * inside int64 — floored, since narrowing truncates toward -inf (cast.md:168: `"u"$-00:00:10` is -00:01). */
static int64_t lit_payload(const lit_ctx *c, const q_tok_el *e, int hours) {
    if (hours && e->kind == Q_TOK_EL_INT) return e->i * (LIT_HOUR_NS / c->unit);
    if (c->kind == Q_TOK_EL_TS && e->kind == Q_TOK_EL_DATE)
        return q_calendar_ts_compose(e->i, 0);      /* days -> ns */
    if (e->clocked && e->kind != c->kind) {         /* a point, else the time of day */
        if (e->kind == Q_TOK_EL_TS) return ts_ns_in_day(e->i) / c->unit;
        if (c->kind == Q_TOK_EL_TS) return datetime_to_ns(e->f);
        int64_t day, tod;
        datetime_to_day_ns(e->f, &day, &tod);
        return tod / c->unit;
    }
    const lit_ctx *s = lit_ctx_of_kind(e->kind);
    if (!s || s == c) return lit_int(e, ray_type_sizes[c->type]);
    int64_t v = e->i * s->unit;
    return v / c->unit - (v % c->unit < 0);
}

static double lit_days(const q_tok_el *e) { return e->kind == Q_TOK_EL_TS ? ts_to_datetime(e->i) : lit_float(e); }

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
        if (type == RAY_DATETIME) ((double *)d)[i] = lit_days(e);
        else if (type == RAY_F64) ((double *)d)[i] = lit_float(e);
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
        return buf[0].kind != Q_TOK_EL_NULL && buf[0].kind != Q_TOK_EL_INT ? ray_datetime(lit_days(&buf[0]))
                                                                          : ray_typed_null(-RAY_DATETIME);
    return buf[0].kind == Q_TOK_EL_NULL ? ray_typed_null((int8_t)-c->type) : c->atom(lit_payload(c, &buf[0], hours));
}

/* A TEMPORAL letter asks a narrower question than lit_el_ok — only p/u/v/t, or an hour count (lit_hours), let a plain
 * int CARRY the letter — so
 * `3d` / `3m` / `3z` keep parsing as `3` juxtaposed with the name (no parse-display churn) while `0p` / `1t` / `4n` /
 * `13:30 20:00t` are literals. */
static int lit_temporal_letter(char c, const q_tok_el *last) {
    for (size_t k = 0; c && k < sizeof LIT_CTX / sizeof *LIT_CTX; k++)
        if (c == q_type_char(LIT_CTX[k].type))
            return last->kind == Q_TOK_EL_INT ? LIT_CTX[k].int_ok || lit_hours(&LIT_CTX[k], last)
                                              : lit_el_ok(last, &LIT_CTX[k], 1);
    return 0;
}

/* Read an optional trailing type letter at src[*p].  b/h/i/j/e/f are always available.  `g` (guid) and `c` (char)
 * are null-only — guid has no infinity and no other literal (basics/datatypes.md §Guid). */
void q_tok_type_letter(const char *src, int *p, char *letter, const q_tok_el *last) {
    char c = src[*p];
    if (c && (strchr("bhijef", c) || ((c == 'g' || c == 'c') && last->kind == Q_TOK_EL_NULL) ||
              lit_temporal_letter(c, last)))
        *letter = src[(*p)++];
}

/* The text a malformed literal names (`'0Wd`, `'10f`, `'18.cs`): kdb reads a numeric token's last letter as its type
 * and signals the bad magnitude (SO 51200197, 57623039; owner kdb transcript 2026-11-07).  So: the element's run of
 * token bytes, less its final letter when that letter ends the literal (`ends`). */
static int lit_bad_len(const char *src, int at, int ends) {
    int q = at + (src[at] == '-');
    while (isalnum((unsigned char)src[q]) || src[q] == '.' || src[q] == ':') q++;
    return q - at - (ends && q > at && isalpha((unsigned char)src[q - 1]));
}

/* ---- byte literals (q type 4, char x): glued `0x` consumes the maximal hex-digit run.  Doc pins (CLEAN ROOM,
 * qdocs/): basics/datatypes.md row 4 (`0x00`); ref/sv.md `0x0 sv …` (single digit = atom); ref/read1.md `0#0x`
 * (bare `0x` = EMPTY byte vector); ref/sv.md `0x0102010201` (multi-digit = vector).  Derived (no doc pin): an odd
 * digit count left-pads one zero nibble (generalizes the pinned `0x0` -> 0x00); uppercase hex digits are accepted
 * (display is always lowercase); a run terminated by a letter / '_' / '.' (`0xzz`, `0x0az`, `0x1.5`) is a malformed
 * constant.  Bytes have NO null / infinity / type letter (datatypes.md blank columns). */
static int lit_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}
static int lit_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}
int q_tok_byte_lit_starts(const char *src, int p) {
    return src[p] == '0' && src[p + 1] == 'x';
}
static ray_t *lit_byte(const char *src, int *p, int *bad) {
    int q = *p + 2;                               /* past "0x" */
    int d0 = q;
    while (lit_hex_digit(src[q])) q++;
    int nd = q - d0;
    char t = src[q];                              /* run terminator */
    if ((t >= 'a' && t <= 'z') || (t >= 'A' && t <= 'Z') || t == '_' || t == '.') {   /* 0xzz / 0x0az / 0x1.5 */
        *bad = lit_bad_len(src, *p, 0);
        return NULL;
    }
    int nb = (nd + 1) / 2, odd = nd & 1;
    ray_t *v = nb == 1 ? NULL : ray_vec_new(RAY_BYTE_ONLY, nb);   /* nb==0: empty byte vec */
    if (v && RAY_IS_ERR(v)) return v;
    uint8_t one, *bytes = v ? ray_data(v) : &one;
    for (int k = 0; k < nb; k++) {
        int i = d0 + 2 * k - odd;                 /* an odd count left-pads one nibble */
        bytes[k] = (uint8_t)((i < d0 ? 0 : lit_hex_val(src[i]) << 4) | lit_hex_val(src[i + 1]));
    }
    *p = q;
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

/* Booleans: every magnitude a 0/1 digit run, flattened (`1 01b` is 101b).  -1 = built; else the bad element. */
static int lit_bool(const char *src, const q_tok_el *buf, int m, ray_t **out) {
    int64_t nb = 0;
    for (int i = 0; i < m; i++) {
        int dr = tok_dig_run(src, buf[i].at);
        if (dr != lit_bad_len(src, buf[i].at, i == m - 1) || (int)strspn(src + buf[i].at, "01") < dr) return i;
        nb += dr;
    }
    ray_t *v = nb == 1 ? ray_bool(src[buf[0].at] == '1') : ray_vec_new(RAY_BOOL, nb);
    if (nb > 1 && v && !RAY_IS_ERR(v))
        for (int i = 0; i < m; i++)
            for (int k = 0, dr = tok_dig_run(src, buf[i].at); k < dr; k++)
                ((uint8_t *)ray_data(v))[v->len++] = (uint8_t)(src[buf[i].at + k] - '0');
    *out = v;
    return -1;
}

/* The value of m scanned magnitudes under `letter`, or NULL with *badi the element that does not fit. */
static ray_t *lit_build(const char *src, const q_tok_el *buf, int m, char letter, int *badi) {
    ray_t *v = NULL;
    if (letter == 'b') { *badi = lit_bool(src, buf, m, &v); return v; }

    /* Guid: the null is guid's ONLY literal (basics/datatypes.md §Guid), so every element must be 0N; a multi-0N
     * run builds an all-null guid vector by the same strand-suffix rule as `1 2h` (derived).  `0Nc` is the char null,
     * a blank — qstudio-private KdbTypeTest.testSpecialNulls (kdb 3.x). */
    if (letter == 'g' || letter == 'c') {
        for (int i = 0; i < m; i++)
            if (buf[i].kind != Q_TOK_EL_NULL) { *badi = i; return NULL; }
        if (m == 1) return letter == 'g' ? ray_typed_null(-RAY_GUID) : ray_char(' ');
        v = ray_vec_new(letter == 'g' ? RAY_GUID : RAY_CHARV, m);
        if (v && !RAY_IS_ERR(v)) {
            v->len = m;
            memset(ray_data(v), letter == 'g' ? 0 : ' ', (size_t)m * ray_type_sizes[v->type]);
        }
        return v;
    }

    /* A temporal letter NAMES its context (`13:30v` would otherwise reach the minute row first and drop the `v`);
     * only a strand without one (`13:30:00h` is the time) infers it from a bare magnitude, on the second pass. */
    for (int suffixed = 1; suffixed >= 0; suffixed--)
    for (size_t k = 0; k < sizeof LIT_CTX / sizeof *LIT_CTX; k++) {
        const lit_ctx *c = &LIT_CTX[k];
        int hit = (letter == q_type_char(c->type));
        for (int i = 0; !suffixed && i < m && !hit; i++)
            if (c->bare && buf[i].kind == c->kind) hit = 1;
        if (!hit) continue;
        int hours = -1;
        for (int i = 0; i < m; i++) {
            if (!lit_el_ok(&buf[i], c, suffixed)) { *badi = i; return NULL; }
            if (buf[i].kind != Q_TOK_EL_INT) continue;
            if (hours >= 0 && hours != lit_hours(c, &buf[i])) { *badi = i; return NULL; }   /* `12 100 13t` */
            hours = lit_hours(c, &buf[i]);
        }
        return lit_temporal(c, hours > 0, buf, m);
    }

    /* The letter decides; only a letter-free literal is floated by a fraction or a lowercase special. */
    int is_float = (letter == 'e' || letter == 'f');
    for (int i = 0; i < m && !letter; i++)
        if (buf[i].forces_float) is_float = 1;
    if (is_float) {
        if (m > 1) return lit_vec(letter == 'e' ? RAY_F32 : RAY_F64, NULL, 0, buf, m);
        return letter == 'e' ? ray_f32((float)lit_float(&buf[0])) : ray_f64(lit_float(&buf[0]));
    }

    /* Integer context: h=i16, i=i32, j/none=i64.  Without HAS_NULLS a reduction cannot tell 0Ni/0Nh from data. */
    for (int i = 0; i < m; i++)
        if (buf[i].forces_float && !lit_el_special(&buf[i])) { *badi = i; return NULL; }
    int8_t type = letter == 'h' ? RAY_I16 : letter == 'i' ? RAY_I32 : RAY_I64;
    if (m > 1) return lit_vec(type, NULL, 0, buf, m);
    int64_t x = lit_int(&buf[0], ray_type_sizes[type]);
    return type == RAY_I16 ? ray_i16((int16_t)x) : type == RAY_I32 ? ray_i32((int32_t)x) : ray_i64(x);
}

ray_t* q_tok_literal(const char *src, int *p, int *bad) {
    if (q_tok_byte_lit_starts(src, *p)) return lit_byte(src, p, bad);
    lit_els els = { 0 };
    char letter = 0;
    int badi = -1, ends = 1;
    q_tok_el *e = lit_push(&els);
    if (!e) return q_err(QE_OOM);
    /* A glued 0/1 run ending in 'b' never goes through the integer parser: `00000000000000000000b` is 20 digits,
     * one past what an int64 holds, and it is a boolean vector of any length. */
    int nb1 = (int)strspn(src + *p, "01"), glued = nb1 && src[*p + nb1] == 'b';
    if (glued) {
        *e = (q_tok_el){ .kind = Q_TOK_EL_INT, .at = *p };
        *p += nb1 + 1;
        letter = 'b';
    } else if (q_tok_magnitude(src, p, e) != 1) {
        badi = 0;
    } else {
        q_tok_type_letter(src, p, &letter, e);
    }
    while (badi < 0 && !glued) {
        int sp = *p;
        sp = q_tok_strand_gap(src, sp);
        if (sp == *p) break;                     /* no space => run ended */
        if (q_tok_byte_lit_starts(src, sp)) break;   /* byte literal: own noun */
        const q_op_t *verb = src[sp] ? q_ops_find(src + sp, 2) : NULL;
        if (verb && verb->lex == QLEX_GLYPH) break;   /* `0:` is a verb, never a strand digit */
        q_tok_el el; int q = sp;
        int got = q_tok_magnitude(src, &q, &el);
        if (!got) break;                         /* not another magnitude */
        /* q prints one trailing suffix for the whole vector (basics/datatypes.md:254-259): `1 2h`, never `1h 2h`
         * (owner ruling 2026-07-30), and a special is no exception — `0N 0W 09:30u` (owner ruling 2026-09-23) — so
         * the element that carries a letter mid-literal is the malformed one, letter and all (`'0Wd`). */
        if (letter) { badi = els.n - 1; ends = 0; break; }
        if (!(e = lit_push(&els))) { free(els.e); return q_err(QE_OOM); }
        *e = el;
        if (got < 0) { badi = els.n - 1; break; }
        *p = q;
        q_tok_type_letter(src, p, &letter, e);
    }
    /* a fraction glued to a name byte is one malformed token (`18.csv` is '18.cs); an int's stays a juxtaposition */
    if (badi < 0 && els.e[els.n - 1].kind == Q_TOK_EL_FLOAT && isalpha((unsigned char)src[*p])) badi = els.n - 1;
    ray_t *v = badi < 0 ? lit_build(src, els.e, els.n, letter, &badi) : NULL;
    if (!v) {
        *p = els.e[badi].at;
        *bad = lit_bad_len(src, *p, ends && badi == els.n - 1);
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

static int tok_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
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

/* "T"$ time-string scan (ref/tok.md).  Two forms, both -> i32 ms of day:
 *   - PACKED digits HHMMSSmmm (doc-pinned): "T"$"123456789" -> 12:34:56.789,
 *     "T"$"123456123987654" -> 12:34:56.123 (>=6 digits: HH MM SS then up to 3
 *     fractional; extra fractional digits ignored), or exactly HHMM.
 *   - COLON: the shared clock grammar (derived — the natural literal
 *     spelling) from hh:mm up, and only after the seconds a fraction, a bare
 *     dot or any number of digits, of which only the first 3 (millis) are
 *     used.  The hour field is UNCAPPED
 *     (derived: time is a duration and q's own display writes 596:31:23.647 for
 *     0Wt) — past the i32 ms domain is out-of-domain.
 * hh:mm and hhmm read as U/V/N read them (KxSystems/ml nlp/tests/nlptest.t:82).
 * mm/ss must be < 60, else out-of-domain.  Returns 1 and fills *ms on success,
 * 0 on any shape/range mismatch (caller -> typed null 0Nt). */
int q_tok_time(const char* p, size_t len, int32_t* ms) {
    if (memchr(p, ':', len)) {
        tok_clock c;
        int64_t total;
        if (tok_clock_scan(p, len, 0, &c) != len || !c.ok || c.fields < 2 || (c.dot && c.fields < 3) ||
            __builtin_mul_overflow(c.secs, (int64_t)1000, &total) ||
            __builtin_add_overflow(total, c.frac / 1000000, &total) || total > INT32_MAX) return 0;
        *ms = (int32_t)total;
        return 1;
    }
    /* packed HHMM[SS[mmm]]: first 4 = HHMM, then SS, then up to 3 = millis */
    if ((len == 4 || len >= 6) && tok_all_digits(p, len)) {
        int64_t h  = (p[0] - '0') * 10 + (p[1] - '0');
        int64_t mi = (p[2] - '0') * 10 + (p[3] - '0');
        int64_t s  = len == 4 ? 0 : (p[4] - '0') * 10 + (p[5] - '0');
        int64_t frac = len == 4 ? 0 : tok_frac_ns(p, 6, len < 9 ? len - 6 : 3) / 1000000;
        if (mi >= 60 || s >= 60) return 0;
        *ms = (int32_t)(h * 3600000 + mi * 60000 + s * 1000 + frac);
        return 1;
    }
    return 0;
}

/* Clock scan for the duration Toks "U"$/"V"$/"N"$ -> (seconds, fractional ns).
 * Two forms (the q_tok_time scheme generalised):
 *   - PACKED digits HHMMSS + up to 9 fractional digits right-padded
 *     (doc-pinned for "N": tok.md:200 "N"$"123456123987654" ->
 *     0D12:34:56.123987654); >=4 digits HHMM accepted with SS=0 (derived).
 *   - COLON: the shared clock grammar (derived — the literal spellings) from
 *     H…H:MM up, with 1..9 fraction digits only after the seconds; the hour field is
 *     UNCAPPED, derived from q's own duration display writing 35791394:07 for
 *     0Wu, whose ns exceeds i64 — hence the split return: each caller composes
 *     in ITS unit and applies its payload domain.
 * mm/ss must be < 60.  Returns 1 and fills secs + frac_ns, else 0 (-> null). */
int q_tok_clock(const char* p, size_t len, int64_t* secs, int64_t* frac_ns) {
    if (memchr(p, ':', len)) {
        tok_clock c;
        if (tok_clock_scan(p, len, 0, &c) != len || !c.ok || c.fields < 2 || (c.dot && c.fields < 3) ||
            !tok_clock_frac9(&c)) return 0;
        *secs = c.secs;
        *frac_ns = c.frac;
        return 1;
    }
    if (len < 4 || !tok_all_digits(p, len) || len == 5) return 0;
    int64_t h  = (p[0] - '0') * 10 + (p[1] - '0');
    int64_t mi = (p[2] - '0') * 10 + (p[3] - '0');
    int64_t s = 0, frac = 0;
    if (len >= 6) {
        s = (p[4] - '0') * 10 + (p[5] - '0');
        size_t fd = len - 6;
        if (fd > 9) return 0;
        frac = tok_frac_ns(p, 6, fd);
    }
    if (mi >= 60 || s >= 60) return 0;
    *secs = h * 3600 + mi * 60 + s;
    *frac_ns = frac;
    return 1;
}

int q_tok_clock_ns(const char* p, size_t len, int64_t* ns) {
    int64_t secs, frac;
    return q_tok_clock(p, len, &secs, &frac) &&
           !__builtin_mul_overflow(secs, 1000000000LL, ns) &&
           !__builtin_add_overflow(*ns, frac, ns);
}

/* "N"$ timespan scan: an optional `<days>D` prefix (1D02:03:04.005006007)
 * then the q_tok_clock_ns clock/packed form; days*86400e9 + tod via the
 * checked compose home.  Bare clock = 0 days (tok.md:200).  Unsigned: the
 * sign is the caller's (Tok's entry, the loader's cell).  Returns 1 + *ns else 0. */
int q_tok_timespan_ns(const char* p, size_t len, int64_t* ns) {
    size_t i = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9') i++;
    if (i > 0 && i < len && p[i] == 'D') {
        int64_t days = 0, tod;
        for (size_t k = 0; k < i; k++)                /* checked: a long run must not UB-overflow */
            if (__builtin_mul_overflow(days, (int64_t)10, &days) ||
                __builtin_add_overflow(days, (int64_t)(p[k] - '0'), &days))
                return 0;
        if (!q_tok_clock_ns(p + i + 1, len - i - 1, &tod)) return 0;
        return q_calendar_ts_compose_checked(days, tod, ns);
    }
    return q_tok_clock_ns(p, len, ns);
}

/* tod scan for "P"$ -> ns of day: the shared clock grammar with a two-digit
 * hour, the seconds required and 1..9 fraction digits (colon form only; the
 * packed date form is split off by the caller).  Returns 1/0. */
static int tok_tod_ns(const char* p, size_t len, int64_t* ns) {
    tok_clock c;
    if (tok_clock_scan(p, len, 0, &c) != len || !c.ok || c.hd != 2 || c.fields != 3 || !tok_clock_frac9(&c))
        return 0;
    *ns = tok_clock_ns(&c);
    return 1;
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
        if (!tok_tod_ns(p + dl + 1, len - dl - 1, &tod)) return 0;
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
    case RAY_TIME: {
        int32_t ms;
        if (!q_tok_time(p, len, &ms))
            return ray_typed_null(-RAY_TIME);
        return ray_time(ms);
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
    case RAY_MINUTE: {
        /* FLOOR to the containing minute (ref/tok.md:61 "U"$"12:13:14" ->
         * 12:13; cast.md:168-170 truncation rule); past the i32 payload
         * domain -> null (the tok.md out-of-domain contract).  A bare 1-2 digit hour is qYaml's zone offset. */
        tok_clock c;
        if (len && len <= 2 && tok_clock_scan(p, len, 0, &c) == len && c.hd == (int)len) return ray_minute(c.secs / 60);
        int64_t secs, frac;
        if (!q_tok_clock(p, len, &secs, &frac) || secs / 60 > INT32_MAX)
            return ray_typed_null(-RAY_MINUTE);
        return ray_minute(secs / 60);
    }
    case RAY_SECOND: {
        int64_t secs, frac;
        if (!q_tok_clock(p, len, &secs, &frac) || secs > INT32_MAX)
            return ray_typed_null(-RAY_SECOND);
        return ray_second(secs);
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
