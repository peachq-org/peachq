/* io/q_csv.c — the incremental CSV core: `.csv.c.read` / `.csv.c.info`, the C floor under `.csv`.
 *
 * The core is bytes-in -> complete typed rows out + remainder carry: a feed appends to the carry, rows end
 * at an unquoted '\n' (RFC-4180 — a quoted field keeps its newlines, and may straddle any number of feeds),
 * and the incomplete tail waits for the next feed.  Nothing here assumes it knows the file size or can seek,
 * so a decompressor could feed the same core; today's two drivers are chunked resource-seam reads and an
 * in-memory payload sliced at that same chunk size (THE SOURCE LAW, at csv_run).  The decoder names no
 * transport: it asks the seam whether repeated ranged pulls are cheap.
 *
 * Types FREEZE after the sniff sample (field parsers + the promote lattice + the sym-cardinality rule adapted
 * from src/io/csv.c): a later cell that fails its frozen type signals 'csv — never a silent null, never a
 * mid-load re-promotion.  Anything structurally malformed — ragged row, unterminated quote, bytes between a
 * closing quote and the delimiter — is 'csv too, under the DEFAULTS.  THE TOLERANCE LAW (csv PR-3): the
 * DuckDB-named levers ignore_errors / null_padding / strict_mode=0b / store_rejects govern whether the load
 * SURVIVES a bad row, NEVER whether it is counted — every bad row (skipped, padded or salvaged) leaves one
 * reject record (line, column, class, raw text; csv_reject_note is the ONE construction home) and bumps the
 * summary's `rejected` unconditionally.  Duplicate header names dedupe DuckDB-style (a, b, a_1), never an
 * abort and never a silent merge.  An option key is NEVER silently ignored: unknown or not-yet-implemented
 * -> 'option. */
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* q_insert_wrap (the by-name row-append), q_list_collapse via q_prim */
#include "qlang/base/q_calendar.h" /* the ONE civil-calendar home: date validity + day/ts composition */
#include "qlang/base/q_err.h"
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value/_is_fn/_rank — the lambda-target seam */
#include "qlang/io/q_csv.h"
#include "qlang/io/q_loader.h"  /* the shared target seam: oracle + sink + the xcol rename */
#include "qlang/io/q_io.h"      /* the resource-read seam: paths + the slice read */
#include "qlang/parse/q_tok.h"  /* the Tok scanners — THE spelling owners the sniffer delegates to */
#include "qlang/q_env.h"        /* q_env_bind_native — the .csv.c.* bindings */
#include "qlang/q_prim.h"       /* ct_t + the q_csv_* cell-parser seam defined here */
#include "core/numparse.h"      /* ray_parse_i64/f64 */
#include "lang/env.h"           /* ray_fn_vary */
#include "lang/eval.h"          /* RAY_FN_NONE, ray_at_fn */
#include "lang/cal.h"           /* ts_to_datetime — the z cell */
#include "ops/hash.h"           /* ray_hash_bytes — the cardinality sample */
#include "table/sym.h"          /* ray_sym_intern_runtime / ray_sym_str */
#include "core/pardbg.h"
#include "core/runner.h"
#include <rayforce.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CSV_DEF_SAMPLE 20480          /* sniff rows (header included) */
#define CSV_DEF_BUFFER (1 << 20)      /* read-chunk bytes */
#define CSV_CARD_CAP   100            /* distinct-sample cap per column */
#define CSV_PAR_MIN    (16 * RAY_MORSEL_ELEMS)  /* measured at -s 8: from two runner tasks of rows the split pays */

/* reject classes, DuckDB's reject_errors error_type vocabulary folded to syms */
#define CSV_RJ_CAST     "cast"
#define CSV_RJ_TOOFEW   "toofewcolumns"
#define CSV_RJ_TOOMANY  "toomanycolumns"
#define CSV_RJ_UNQUOTED "unquotedvalue"
#define CSV_RJ_UNTERM   "unterminatedquote"
#define CSV_RJ_PADDED   "padded"      /* a null_padding row: salvaged INTO the data, still audited */

typedef struct q_csv_card {
    uint32_t h[CSV_CARD_CAP];
    uint16_t l[CSV_CARD_CAP];
    uint16_t distinct;
    uint32_t non_null;
} card_t;

typedef struct { const char* p; size_t n; char* dyn; int quoted; } csv_fld;
typedef struct { const char* p; size_t n; int64_t line; } csv_row;

static ray_t* csv_typed_empty(char c);

typedef struct csv_st {
    char     delim;
    int      delim_explicit;
    char     quote, esc, cmt;     /* the dialect options (csv PR-4): explicit only, NEVER sniffed;
                                   * esc defaults to the quote char (RFC doubling); cmt 0 = disabled */
    int      quote_off;           /* quote="" — quotes are ordinary bytes */
    int      no_delim;            /* THE NARROWED FALLBACK: a one-column-shaped file loads whole lines */
    int      row_cut;             /* csv_field hit an unquoted comment char: the row ends here */
    int      scan_ct;             /* carry scan is inside a comment tail — opaque until the newline */
    q_csv_fmt_t fmt;              /* dateformat / timestampformat options; empty = the default.
                                   * Set, the format REPLACES the writer's-forms grammar. */
    int      header;              /* -1 = sniff, else forced 0/1 */
    int64_t  skip_left;           /* records still to drop off the front */
    int      compression;         /* Q_LOADER_AUTO / _GZIP / _NONE */
    int      info_only;
    int      frozen;
    int64_t  sample, bufsz;
    char*    carry;
    size_t   clen, ccap, scan;    /* carry always starts at the current row start */
    ray_t*   sniff;               /* pre-freeze complete rows, as charv copies */
    int64_t  ncols;
    int64_t* names;               /* every column's sym id */
    char*    ctypes;              /* every column's type char; ' ' = skipped */
    int64_t* kidx;                /* col -> kept index, -1 skipped */
    int64_t* knames;
    char*    kchars;
    int64_t  nkept;
    ray_sym_batch_t** symbols;    /* per kept column, optional */
    ray_t**  acc;                 /* per kept column: RAY_LIST of parsed atoms, rows not yet in parts */
    ray_t**  parts;               /* per kept column: the batch's earlier rows as columns in row order (NULL = none) */
    csv_row* rows;                /* frozen-phase rows bounded but not yet parsed */
    int64_t  nrows, rcap;
    int64_t  pend, rows_total, batches;
    q_loader_sink sink;           /* the target: schema oracle + batch sink */
    ray_t*   types_arg;           /* borrowed */
    ray_t*   xcol;                /* the xcol option, retained; NULL = no rename */
    int64_t* fnames;              /* the FILE's names, kept only under a rename: types keys on them */
    int64_t* ign;                 /* CSV columns the subsetting rider dropped */
    int64_t  nign;
    ray_t*   f_hdr;               /* freeze transients */
    ct_t*    f_ct;
    card_t*  f_card;
    int      ignore_err, null_pad, lenient, store_rej;   /* the tolerance levers; lenient = strict_mode 0b */
    int64_t  rej_name;            /* rejects_table sym; 0 = the reject_errors default */
    int64_t  line_cur;            /* 1-based physical line of the row in hand */
    int64_t  row_line;            /* the line the NEXT emitted row starts on */
    int64_t* sniff_lines;         /* per sniff row: its physical line */
    int      scan_fs;             /* carry scan: byte at `scan` sits at a field start */
    size_t   scan_probe;          /* quote-region probe resume point (keeps the scan O(n)) */
    csv_fld* fields;              /* the split of the row in hand */
    int64_t  nfields, fcap;
    ray_t**  rowvals;             /* per kept column: the row's staged atom (commit is all-or-nothing) */
    ray_t*   rj[4];               /* reject accumulators: line/column/error/csvLine */
    int64_t  rej_total, rej_flushed;
    const char* rej_class;        /* set at the failure site; non-NULL = the fault is rejectable */
    const char* salv_class;       /* lenient: the row's first quote salvage, recorded on commit */
} csv_st;

/* ---- sniffing (adapted from src/io/csv.c detect_type / promote_csv_type) --- */

/* the DEFAULT null is the EMPTY field only — DuckDB's default; richer
 * vocabularies (NA/NULL/…) arrive later behind the nullstr option */
static int csv_null_tok(const char* f, size_t n) {
    (void)f;
    return n == 0;
}

/* ---- temporal cell parsers — the writer's text forms define the grammar (owner
 * 2026-08-22).  Shape gates live here; SPELLING validity and payload delegate to
 * the ONE Tok home (q_tok.c), so a form never grows a second parser.  The same
 * helpers serve the sniffer and the frozen parsers: a cell can never detect as a
 * type its parser refuses ------------------------------------------------------ */

/* q_tok's date/ts/month/clock scanners cover the payloads; csv owns only what
 * the writer adds on top: the duration SIGN (the scanners are unsigned), the month `m`
 * suffix, the float 0w/-0w specials, and the trailing tz offset. */

/* true/false in any case (the `B` domain is case-insensitive; DuckDB agrees):
 * 1/0 truth value, or -1 = not a written bool */
static int csv_bool_tok(const char* f, size_t n) {
    static const char* const w[2] = { "false", "true" };
    for (int v = 0; v < 2; v++) {
        size_t wn = 5 - (size_t)v;
        if (n != wn) continue;
        size_t i = 0;
        while (i < wn && (f[i] | 0x20) == w[v][i]) i++;
        if (i == wn) return v;
    }
    return -1;
}

/* Day-order aa-bb-yyyy: field order is `\z`'s DECLARATION (0 month-first, 1 day-first,
 * syscmds.md#z-date-parsing), which is why the SNIFF may claim it (owner 2026-08-27) — a global
 * `\z` declares the order, so reading it is not a guess.  Tok owns the doc-spelled SLASH pair;
 * the loader adds only the dash files actually carry.  Dotted day-order, 2-digit years and
 * single-digit fields stay text: the shape must be unambiguous before the order question arises. */
static int csv_dayorder_date(const char* f, size_t n, int64_t* y, int64_t* m, int64_t* d) {
    if (n != 10 || f[2] != '-' || f[5] != '-') return 0;
    for (size_t i = 0; i < 10; i++) {
        if (i == 2 || i == 5) continue;
        if ((unsigned)(f[i] - '0') > 9) return 0;
    }
    int64_t a = (f[0] - '0') * 10 + f[1] - '0', b = (f[3] - '0') * 10 + f[4] - '0';
    *y = (f[6] - '0') * 1000 + (f[7] - '0') * 100 + (f[8] - '0') * 10 + f[9] - '0';
    *m = q_tok_date_order() ? b : a;
    *d = q_tok_date_order() ? a : b;
    return 1;
}

static int csv_date_cell(const char* f, size_t n, int32_t* out) {
    int64_t y, m, d;
    if (!q_tok_date(f, n, &y, &m, &d) && !csv_dayorder_date(f, n, &y, &m, &d)) return 0;
    if (!q_calendar_date_valid(y, m, d)) return 0;
    *out = (int32_t)q_calendar_days_from_civil(y, m, d);
    return 1;
}

/* One timestamp cell: Tok's year-first grammar first, else a day-order head composed with the
 * writer's seconds clock (HH:MM:SS[.f], < 24h) over Tok's own separator set — the same date home
 * reads the head, so whatever order `\z` declares holds for timestamps too. */
static int csv_ts_cell(const char* f, size_t n, int64_t* out) {
    if (q_tok_ts(f, n, out)) return 1;
    int32_t dd;
    if (n < 19 || !csv_date_cell(f, 10, &dd)) return 0;
    if (!(f[10] == 'D' || f[10] == 'T' || f[10] == ' ' || f[10] == '-')) return 0;
    const char* t = f + 11;
    if (t[2] != ':' || t[5] != ':') return 0;
    int64_t ns;
    if (!q_tok_tod_ns(t, n - 11, &ns) || ns >= 86400000000000LL) return 0;
    return q_calendar_ts_compose_checked(dd, ns, out);
}

static int csv_month_cell(const char* f, size_t n, int64_t* months) {
    if (n && f[n - 1] == 'm') n--;                 /* the writer's suffix; Tok owns the payload */
    return q_tok_month(f, n, months);
}

/* Z | ±HH[[:]MM] at the head -> the bytes it consumed, 0 = no offset there.  The ONE tz-offset home,
 * shape and all, and it is reached only through %z: kdb parses no timezone, so the default grammar
 * never types an offset cell (owner 2026-08-23) */
static size_t csv_tz_ns(const char* f, size_t n, int64_t* out) {
    if (!n) return 0;
    if (f[0] == 'Z' || f[0] == 'z') { *out = 0; return 1; }
    int sign = f[0] == '+' ? 1 : f[0] == '-' ? -1 : 0;
    if (!sign || n < 3 || (unsigned)(f[1] - '0') > 9 || (unsigned)(f[2] - '0') > 9) return 0;
    int hh = (f[1] - '0') * 10 + (f[2] - '0');
    int mm = 0;
    size_t i = 3;
    int colon = i < n && f[i] == ':';
    if (colon) i++;
    if (i + 1 < n && (unsigned)(f[i] - '0') <= 9 && (unsigned)(f[i + 1] - '0') <= 9) {
        mm = (f[i] - '0') * 10 + (f[i + 1] - '0');
        i += 2;
    } else if (colon) return 0;                    /* a colon promises minutes */
    if (hh > 23 || mm > 59) return 0;
    *out = (int64_t)sign * ((int64_t)hh * 3600 + (int64_t)mm * 60) * 1000000000LL;
    return i;
}

/* A clock class's type: CT_MINUTE..CT_TIMESPAN run in RAY order. */
static int8_t csv_clock_type(ct_t t) {
    static const int8_t type[] = { RAY_MINUTE, RAY_SECOND, RAY_TIME, RAY_TIMESPAN };
    return type[t - CT_MINUTE];
}

/* The writer's clock text: a sign, digits and its separators, only digits after a `.` — the clock readers take more
 * (`12:30:45.123456789x`, `1D01:02x03`), and detection keeps such a cell text. */
static int csv_clock_text(const char* f, size_t n) {
    int frac = 0;
    for (size_t i = 0; i < n; i++) {
        if (f[i] == '.' && !frac) frac = 1;
        else if ((unsigned)(f[i] - '0') > 9 && (frac || !f[i] || !strchr(i ? ":D" : ":D-", f[i]))) return 0;
    }
    return 1;
}

/* One clock cell -> its lattice class + (value in the class's unit, sign).  The COLON GRID
 * and the fraction width are the class law (the writer's forms: h…h:mm minute,
 * h…h:mm:ss second, .f{1,3} time, .f{4,9} the literal grammar's bare-clock
 * timespan — the hour field is >= 2 digits, matching the duration display); the
 * value is the class's own clock reader's (q_tok_clock).  A leading '-'
 * is the writer's duration sign.  A value past its class's payload domain is
 * not that written form.  CT_STR = not a clock cell. */
static ct_t csv_clock_class(const char* f, size_t n, int64_t* v, int* neg) {
    *neg = n && f[0] == '-';
    if (*neg) { f++; n--; }
    size_t k = 0;
    while (k < n && (unsigned)(f[k] - '0') <= 9) k++;
    if (k < 2 || k >= n || f[k] != ':' || !csv_clock_text(f, n)) return CT_STR;
    ct_t t;
    if (n == k + 3) t = CT_MINUTE;
    else if (n == k + 6 && f[k + 3] == ':') t = CT_SECOND;
    else if (n > k + 7 && f[k + 3] == ':' && f[k + 6] == '.') t = n <= k + 10 ? CT_TIME : CT_TIMESPAN;
    else return CT_STR;
    if (!q_tok_clock(csv_clock_type(t), f, n, v) || (t != CT_TIMESPAN && *v > INT32_MAX)) return CT_STR;
    return t;
}

/* The LOADER 'p' grammar over Tok's (S8, owner 2026-08-27): a ZERO-offset tail —
 * Z | z | +00:00 — strips, because the digits already ARE the UTC instant, and
 * minute resolution (date sep hh:mm) composes.  A non-zero offset is an
 * instruction to SHIFT and stays a miss (never a silent shift); so do -00:00
 * (RFC 3339 §4.3: offset UNKNOWN, not UTC) and compact/basic ISO.  Tok is NOT
 * widened: "P"$"…Z" stays 0Np (R9).  Reached only from the cell parser, so the
 * SNIFF never claims these forms — they parse under an explicit or frozen 'p'. */
static int csv_p_cell(const char* f, size_t n, int64_t* out) {
    if (n && (f[n - 1] == 'Z' || f[n - 1] == 'z')) n--;
    else if (n >= 6 && !memcmp(f + n - 6, "+00:00", 6)) n -= 6;
    if (csv_ts_cell(f, n, out)) return 1;
    if (n != 16 || !(f[4] == '.' || f[4] == '-' || f[4] == '/')) return 0;
    if (!(f[10] == 'D' || f[10] == 'T' || f[10] == ' ' || f[10] == '-')) return 0;
    int64_t y, mo, d;
    if (!q_tok_date(f, 10, &y, &mo, &d) || !q_calendar_date_valid(y, mo, d)) return 0;
    if ((unsigned)(f[11] - '0') > 9 || (unsigned)(f[12] - '0') > 9 || f[13] != ':' ||
        (unsigned)(f[14] - '0') > 9 || (unsigned)(f[15] - '0') > 9) return 0;
    int64_t hh = (f[11] - '0') * 10 + f[12] - '0', mm = (f[14] - '0') * 10 + f[15] - '0';
    if (hh > 23 || mm > 59) return 0;
    return q_calendar_ts_compose_checked(q_calendar_days_from_civil(y, mo, d),
                                         (hh * 3600 + mm * 60) * 1000000000LL, out);
}

static int csv_hex_pair(const char* f, size_t n, uint8_t* out) {
    if (n != 2) return 0;
    unsigned v = 0;
    for (size_t i = 0; i < 2; i++) {
        char c = f[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : ((c | 0x20) >= 'a' && (c | 0x20) <= 'f') ? (c | 0x20) - 'a' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | (unsigned)d;
    }
    *out = (uint8_t)v;
    return 1;
}

/* THE WRITER'S FORM IS THE WHOLE GRAMMAR (owner 2026-08-27).  q prints a byte as
 * `0x` + exactly two hex digits and `.j.j` writes that, so that is what a cell may
 * be.  LONGER stays text: `0xFF0000` is a byte VECTOR, which one cell cannot hold.
 * BARE hex SNIFFS as text — `0a` is far likelier an identifier, the same call CSV
 * already makes on `007` — so the `0x` prefix is what makes this unambiguous; only a
 * DECLARED x also reads bare hex, the form `string` writes.
 * The loader and the cast diverge here and stay diverged: `"X"$"0x0a"` is 0x00,
 * because Tok reads BARE hex and the prefix makes it consume an invalid pair.
 * Tok is not widened (R9); the loader reads the form q WRITES. */
static int csv_byte_cell(const char* f, size_t n, uint8_t* out) {
    return n == 4 && f[0] == '0' && (f[1] | 0x20) == 'x' && csv_hex_pair(f + 2, 2, out);
}

/* the D-separated (or, under a frozen 'n', any Tok-accepted clock) timespan */
static int csv_timespan_cell(const char* f, size_t n, int64_t* ns) {
    int neg = n && f[0] == '-';
    if (neg) { f++; n--; }
    if (!q_tok_timespan_ns(f, n, ns)) return 0;
    if (neg) *ns = -*ns;
    return 1;
}

/* ---- the dateformat/timestampformat options (DuckDB strptime vocabulary, the
 * implemented subset): %Y %y %m %d %H %M %S %f %z %% plus literal bytes.  A format
 * REPLACES the writer's-forms grammar for its type; validation at option time
 * refuses unknown specifiers and a dateless format ('option — never silent).
 * %z is DuckDB's own semantics: apply the row's own numeric offset, store UTC.
 * Zone NAMES (%Z) need tz data we do not ship, so they stay unknown --- */

/* ok = 1; want_time lets a dateformat refuse clock specifiers.  Public: the JSON
 * reader validates the same two options against the same subset (one cell home). */
int q_csv_fmt_valid(const char* s, size_t n, int want_time) {
    int y = 0, mo = 0, d = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '%') continue;
        if (++i >= n) return 0;
        switch (s[i]) {
            case 'Y': case 'y': y = 1; break;
            case 'm': mo = 1; break;
            case 'd': d = 1; break;
            case 'H': case 'M': case 'S': case 'f': case 'z':
                if (!want_time) return 0;
                break;
            case '%': break;
            default: return 0;
        }
    }
    return y && mo && d;
}

/* one whole cell under the format -> (days, ns-of-day); 0 = not this format */
static int csv_fmt_cell(const char* fmt, const char* f, size_t n, int64_t* days, int64_t* ns) {
    const char* p = f;
    const char* end = f + n;
    int64_t v[8] = { 0 };
    enum { FY, FM, FD, FH, FMIN, FS, FF, FZ };
    for (size_t i = 0; fmt[i]; i++) {
        if (fmt[i] != '%') {
            if (p >= end || *p != fmt[i]) return 0;
            p++;
            continue;
        }
        char c = fmt[++i];
        if (c == '%') {
            if (p >= end || *p != '%') return 0;
            p++;
            continue;
        }
        if (c == 'z') {
            size_t nz = csv_tz_ns(p, (size_t)(end - p), &v[FZ]);
            if (!nz) return 0;
            p += nz;
            continue;
        }
        /* %Y is exactly 4 digits: greedy 1-4 would let "1112020" under %d%m%Y
         * end as year 20 - a silently wrong century instead of a refusal */
        int lo = c == 'Y' ? 4 : c == 'y' ? 2 : 1, hi = c == 'Y' ? 4 : c == 'f' ? 9 : 2;
        int k = 0;
        int64_t x = 0;
        while (k < hi && p < end && (unsigned)(*p - '0') <= 9) { x = x * 10 + (*p - '0'); p++; k++; }
        if (k < lo) return 0;
        switch (c) {
            case 'Y': v[FY] = x; break;
            case 'y': v[FY] = x <= 68 ? 2000 + x : 1900 + x; break;   /* the POSIX two-digit pivot */
            case 'm': v[FM] = x; break;
            case 'd': v[FD] = x; break;
            case 'H': v[FH] = x; break;
            case 'M': v[FMIN] = x; break;
            case 'S': v[FS] = x; break;
            case 'f': while (k++ < 9) x *= 10; v[FF] = x; break;
            default: return 0;
        }
    }
    if (p != end) return 0;
    if (!q_calendar_date_valid(v[FY], v[FM], v[FD])) return 0;
    if (v[FH] > 23 || v[FMIN] > 59 || v[FS] > 59) return 0;
    *days = q_calendar_days_from_civil(v[FY], v[FM], v[FD]);
    *ns = ((v[FH] * 3600 + v[FMIN] * 60 + v[FS]) * 1000000000LL) + v[FF] - v[FZ];
    /* an offset is under a day, so the shift crosses at most one midnight either way */
    if (*ns < 0) { *ns += 86400000000000LL; (*days)--; }
    else if (*ns >= 86400000000000LL) { *ns -= 86400000000000LL; (*days)++; }
    return 1;
}

/* the writer's float specials: q prints ±inf as 0w/-0w, which ray_parse_f64
 * (inf/nan only) does not read */
static int csv_f64_special(const char* f, size_t n, double* v) {
    int neg = n && f[0] == '-';
    if (neg) { f++; n--; }
    if (n != 2 || f[0] != '0' || f[1] != 'w') return 0;
    *v = neg ? -INFINITY : INFINITY;
    return 1;
}

ct_t q_csv_detect(const q_csv_fmt_t* fmt, const char* f, size_t n) {
    if (csv_null_tok(f, n)) return CT_UNKNOWN;
    /* typed cells tolerate surrounding blanks (" 567" is a written long); a blanks-only cell reaching here
     * was QUOTED (csv_fld_text empties an unquoted one) or a JSON string, so its blanks are content: text */
    while (n && f[0] == ' ') { f++; n--; }
    while (n && f[n - 1] == ' ') n--;
    if (n == 0) return CT_STR;
    if (fmt->datefmt[0] || fmt->tsfmt[0]) {          /* an explicit format outranks every default claim */
        int64_t dd, nn;
        if (fmt->datefmt[0] && csv_fmt_cell(fmt->datefmt, f, n, &dd, &nn)) return CT_DATE;
        if (fmt->tsfmt[0] && csv_fmt_cell(fmt->tsfmt, f, n, &dd, &nn)) return CT_TS;
    }
    if (q_tok_inf_sign(f, n, 'W')) return CT_INF;
    if (f[n - 1] == 'm' && q_tok_inf_sign(f, n - 1, 'W')) return CT_MONTH;   /* the month writer keeps its letter */
    if (n == 3 && ((f[0] == 'n' || f[0] == 'N') ? ((f[1] == 'a' || f[1] == 'A') && (f[2] == 'n' || f[2] == 'N'))
                                                : ((f[0] == 'i' || f[0] == 'I') && (f[1] == 'n' || f[1] == 'N') &&
                                                   (f[2] == 'f' || f[2] == 'F'))))
        return CT_F64;
    if (n == 4 && (f[0] == '+' || f[0] == '-') &&
        (f[1] == 'i' || f[1] == 'I') && (f[2] == 'n' || f[2] == 'N') && (f[3] == 'f' || f[3] == 'F'))
        return CT_F64;
    if (csv_bool_tok(f, n) >= 0) return CT_BOOL;
    const char* p = f;
    const char* end = f + n;
    if (*p == '-' || *p == '+') p++;
    int has_dot = 0, has_e = 0, has_digit = 0, exp_digit = 0;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c >= '0' && c <= '9') {
            if (has_e) exp_digit = 1; else has_digit = 1;
            p++;
            continue;
        }
        if (c == '.' && !has_dot && !has_e) { has_dot = 1; p++; continue; }
        if ((c == 'e' || c == 'E') && !has_e && has_digit) {
            has_e = 1; p++;
            if (p < end && (*p == '-' || *p == '+')) p++;
            continue;
        }
        break;
    }
    if (p == end && has_digit && (!has_e || exp_digit)) {
        if (has_dot || has_e) return CT_F64;
        const char* d0 = (*f == '-' || *f == '+') ? f + 1 : f;
        if (*d0 == '0' && p - d0 > 1) return CT_STR;   /* 007 is an identifier, not a number (DuckDB agrees) */
        int64_t iv;
        size_t u = ray_parse_i64(f, n, &iv);
        if (u != n) return CT_F64;                 /* past the long domain it reads as float, like "F"$ */
        /* R8: a digit run landing EXACTLY on 0W/-0W/0N would read as q's infinity or
         * null — a silently wrong meaning — so in the sample it demotes to text */
        return (iv == INT64_MAX || iv == -INT64_MAX || iv == INT64_MIN) ? CT_STR : CT_I64;
    }
    double fv;
    if (csv_f64_special(f, n, &fv)) return CT_F64;
    /* GUID and BYTE sit AHEAD of the temporal shapes on purpose.  The two cannot
     * shadow each other — the date-shaped head gate below wants a SEPARATOR at
     * index 4, or at 2 AND 5 for the day-order pair, and a canonical uuid carries
     * hex digits at all three (its first dash is at 8), so the shapes are disjoint
     * by construction — but ordering them first keeps that independence from
     * resting on the gate's exact spelling.  The IPv4/IPv6 forms `"G"$` also
     * accepts stay Tok's: the loader grammar is the form q WRITES. */
    {
        uint8_t g[16];
        if (q_tok_uuid(f, n, g)) return CT_GUID;
        if (csv_byte_cell(f, n, g)) return CT_BYTE;
    }
    /* the temporal shapes go through the SAME parsers the frozen phase uses:
     * whatever this function types, q_csv_cell_atom must accept — a near-miss must
     * sniff as text.  The numeric scan above already claimed every bare digit
     * run, so packed dates / unix-seconds stay longs (the never-guess law). */
    if (n >= 10 && ((f[4] == '.' || f[4] == '-' || f[4] == '/') ||
                    ((f[2] == '/' || f[2] == '-') && f[5] == f[2]))) {
        int32_t d;
        int64_t v;
        if (n == 10 && csv_date_cell(f, n, &d))
            return fmt->datefmt[0] ? CT_STR : CT_DATE;   /* an explicit dateformat OWNS the date shapes */
        if (!fmt->tsfmt[0] && csv_ts_cell(f, n, &v)) return CT_TS;
        return CT_STR;                             /* a date-shaped head with a bad tail */
    }
    if (n >= 7 && f[n - 1] == 'm') {
        int64_t mo;
        if (csv_month_cell(f, n, &mo)) return CT_MONTH;
    }
    {
        int64_t v;
        int neg;
        ct_t ct = csv_clock_class(f, n, &v, &neg);
        if (ct != CT_STR) return ct;
    }
    {   /* routing gate: only the D form reaches timespan from detect — bare
         * clocks classify through the lattice above, never through the 'n' cell */
        size_t i = f[0] == '-' ? 1 : 0;
        size_t d0 = i;
        while (i < n && (unsigned)(f[i] - '0') <= 9) i++;
        int64_t v;
        if (i > d0 && i < n && f[i] == 'D' && csv_clock_text(f, n) && csv_timespan_cell(f, n, &v))
            return CT_TIMESPAN;
    }
    return CT_STR;
}

ct_t q_csv_promote(ct_t cur, ct_t obs) {
    if (cur == CT_UNKNOWN) return obs;
    if (obs == CT_UNKNOWN || cur == obs) return cur;
    if (cur == CT_INF || obs == CT_INF) {
        ct_t o = cur == CT_INF ? obs : cur;
        return o >= CT_DATE && o <= CT_TIMESPAN ? o : CT_STR;
    }
    if (cur == CT_STR || obs == CT_STR) return CT_STR;
    if ((cur == CT_DATE && obs == CT_TS) || (cur == CT_TS && obs == CT_DATE)) return CT_TS;
    if (cur <= CT_F64 && obs <= CT_F64) return cur > obs ? cur : obs;
    if (cur >= CT_MINUTE && cur <= CT_TIMESPAN && obs >= CT_MINUTE && obs <= CT_TIMESPAN)
        return cur > obs ? cur : obs;              /* the duration lattice: widest form wins */
    return CT_STR;
}

static void csv_card_note(card_t* c, const char* f, size_t n) {
    if (n == 0) return;
    uint32_t h = (uint32_t)ray_hash_bytes(f, n);
    uint16_t l = n > UINT16_MAX ? UINT16_MAX : (uint16_t)n;
    for (uint16_t i = 0; i < c->distinct; i++)
        if (c->h[i] == h && c->l[i] == l) { c->non_null++; return; }
    if (c->distinct < CSV_CARD_CAP) {
        c->h[c->distinct] = h;
        c->l[c->distinct] = l;
        c->distinct++;
    }
    c->non_null++;
}

char q_csv_resolve(ct_t t) {
    switch (t) {
        case CT_BOOL:     return 'b';
        case CT_I64:      return 'j';
        case CT_F64:      return 'f';
        case CT_DATE:     return 'd';
        case CT_MONTH:    return 'm';
        case CT_TS:       return 'p';
        case CT_MINUTE:   return 'u';
        case CT_SECOND:   return 'v';
        case CT_TIME:     return 't';
        case CT_TIMESPAN: return 'n';
        case CT_GUID:     return 'g';
        case CT_BYTE:     return 'x';
        default:          return '*';              /* text, and nothing-observed */
    }
}

/* Sniffed text is ALWAYS a string column: type-as-cardinality made same-shaped files
 * sniff different schemas and default-interned into the global sym table.  Sym-ness
 * is a schema decision, so the cardinality sample survives only as ADVICE — the
 * .csv.info lane answers 's' where the quarry's 64/80% rule suggests one, and the
 * read lane never syms on its own.  Which is why it stays private: a second reader
 * of the shared cell parser wants the type, never the schema advice. */
static char csv_resolve_advised(ct_t t, const card_t* c) {
    char base = q_csv_resolve(t);
    if (base != '*') return base;
    if (t != CT_STR) return 's';                   /* nothing observed */
    return (c->non_null >= 64 && (uint32_t)c->distinct * 100u >= c->non_null * 80u) ? '*' : 's';
}

/* ---- the frozen-type cell parser ------------------------------------------- */

/* one written digit run under an integer char; lim is that WIDTH's 0W.  R8 is a
 * per-width rule: a run landing on 0N/+-0W would read as a q sentinel, so it is
 * the frozen-type miss, never a silent infinity.  0 = not this cell's value. */
static int csv_int_cell(const char* f, size_t n, int64_t lim, int64_t* out) {
    size_t u = ray_parse_i64(f, n, out);
    if (!u || u != n) return 0;
    return *out <= lim - 1 && *out >= -(lim - 1);
}

/* the ns instant under the char that asked for it: p is the native payload, z the
 * kdb-legacy fractional days, converted as Tok converts it (tok.md:222-227) */
static ray_t* csv_instant_atom(char c, int64_t ns) {
    return c == 'p' ? ray_timestamp(ns) : ray_datetime(ts_to_datetime(ns));
}

/* one cell -> an OWNED atom under its FROZEN type char, or 'csv.  The clock
 * columns accept their own class and every NARROWER one (the promote lattice
 * widened to the frozen char during the sample); a WIDER cell after the sample
 * is the frozen-type-miss law — 'csv, never a truncation. */
static ray_t* csv_cell_atom(const q_csv_fmt_t* fmt, char c, const char* f, size_t n, ray_sym_batch_t* batch) {
    if (c == 's') {
        int64_t id = ray_sym_batch_intern(batch, f, n);
        return id < 0 ? NULL : ray_sym(id);
    }
    if (c == '*') return ray_charv(f, (int64_t)n);
    if (csv_null_tok(f, n)) {
        if (c == 'b') return ray_bool(0);          /* q booleans have no null — "B"$"" is 0b */
        if (c == 'x') return ray_u8(0);            /* nor bytes — "X"$"" is 0x00 */
        return ray_typed_null((int8_t)-q_type_of_char(c));
    }
    /* a char cell is byte-literal - a blank IS its content, so the trim must not reach it - and
     * EXACTLY one byte: a longer cell would be a char VECTOR, which one cell cannot hold (the byte
     * arm's narrowness rule).  Nothing pairs with it: detect never claims char, so `c` is reachable
     * only from an explicit types, and a text column is what `*` is for. */
    if (c == 'c') return n == 1 ? ray_char((uint8_t)f[0]) : q_err(QE_CSV);
    while (n && f[0] == ' ') { f++; n--; }         /* the same blank tolerance the sniffer applies */
    while (n && f[n - 1] == ' ') n--;
    if (n == 0) return q_err(QE_CSV);              /* quoted blanks are content, which no number or instant reads */
    /* the writer's temporal infinity (`string 0Wd` is "0W", owner 2026-11-21) under a temporal type; the sniff's CT_INF
     * leaves a column of nothing else text.  Tok owns the spelling; a month keeps its `m`. */
    size_t ni = c == 'm' && f[n - 1] == 'm' ? n - 1 : n;
    if (c && strchr("dmpntuvz", c) && q_tok_inf_sign(f, ni, c == 'z' ? 'w' : 'W')) return q_tok((int8_t)q_type_of_char(c), f, ni);
    switch (c) {
        case 'b': {
            int v = csv_bool_tok(f, n);
            if (v < 0 && n == 1 && (f[0] == '0' || f[0] == '1')) v = f[0] == '1';
            return v < 0 ? q_err(QE_CSV) : ray_bool(v);
        }
        case 'h': case 'i': case 'j': {
            int64_t v, lim = c == 'h' ? INT16_MAX : c == 'i' ? INT32_MAX : INT64_MAX;
            if (!csv_int_cell(f, n, lim, &v)) return q_err(QE_CSV);
            return c == 'h' ? ray_i16((int16_t)v) : c == 'i' ? ray_i32((int32_t)v) : ray_i64(v);
        }
        case 'e': case 'f': {
            double v;
            if (!csv_f64_special(f, n, &v)) {
                size_t u = ray_parse_f64(f, n, &v);
                if (!u || u != n) return q_err(QE_CSV);
                if (v != v) return ray_typed_null(c == 'e' ? -RAY_F32 : -RAY_F64);
            }
            return c == 'e' ? ray_f32((float)v) : ray_f64(v);
        }
        case 'd': {
            if (fmt->datefmt[0]) {
                int64_t dd, nn;
                if (!csv_fmt_cell(fmt->datefmt, f, n, &dd, &nn)) return q_err(QE_CSV);
                return ray_date((int32_t)dd);
            }
            int32_t d;
            if (!csv_date_cell(f, n, &d)) return q_err(QE_CSV);
            return ray_date(d);
        }
        case 'm': {
            int64_t mo;
            if (!csv_month_cell(f, n, &mo)) return q_err(QE_CSV);
            return ray_month(mo);
        }
        case 'u': case 'v': case 't': {
            static const int64_t ms[] = { 60000, 1000, 1 };   /* a minute, second and time in ms */
            int64_t v;
            int neg;
            ct_t got = csv_clock_class(f, n, &v, &neg);
            ct_t cap = c == 'u' ? CT_MINUTE : c == 'v' ? CT_SECOND : CT_TIME;
            if (got == CT_STR || got > cap) return q_err(QE_CSV);   /* a WIDER class is the miss law */
            v = v * ms[got - CT_MINUTE] / ms[cap - CT_MINUTE];
            if (neg) v = -v;
            /* a narrower-class value the PROMOTED char's i32 payload cannot
             * hold (a wide minute under 't') is the miss law too */
            if (v > INT32_MAX || v < -INT32_MAX) return q_err(QE_CSV);
            if (c == 'u') return ray_minute(v);
            if (c == 'v') return ray_second(v);
            return ray_time(v);                    /* RAY_TIME is ms since midnight */
        }
        case 'n': {
            int64_t ns;
            if (!csv_timespan_cell(f, n, &ns)) return q_err(QE_CSV);
            return ray_timespan(ns);
        }
        case 'g': {
            uint8_t b[16];
            if (!q_tok_uuid(f, n, b)) return q_err(QE_CSV);
            return ray_guid(b);
        }
        case 'x': {
            uint8_t b;
            if (!csv_byte_cell(f, n, &b) && !csv_hex_pair(f, n, &b)) return q_err(QE_CSV);
            return ray_u8(b);
        }
        /* z is p's cell: the legacy datetime is SPELLED like a timestamp, and a DECLARED type beats
         * the sniffed one - the sniffer still types a T-separated token p, as it should */
        case 'p': case 'z': {
            int64_t v;
            if (fmt->tsfmt[0] || fmt->datefmt[0]) {  /* a format date under 'p' reads as its midnight */
                int64_t dd, nn;
                if (fmt->tsfmt[0] && csv_fmt_cell(fmt->tsfmt, f, n, &dd, &nn))
                    return csv_instant_atom(c, dd * 86400000000000LL + nn);
                if (fmt->datefmt[0] && csv_fmt_cell(fmt->datefmt, f, n, &dd, &nn))
                    return csv_instant_atom(c, dd * 86400000000000LL);
                if (fmt->tsfmt[0]) return q_err(QE_CSV);
            }
            if (!csv_p_cell(f, n, &v)) return q_err(QE_CSV);
            return csv_instant_atom(c, v);
        }
        default: return q_err(QE_CSV);
    }
}

ray_t* q_csv_cell_atom(const q_csv_fmt_t* fmt, char c, const char* f, size_t n) {
    return csv_cell_atom(fmt, c, f, n, NULL);
}

/* ---- one row -> fields ----------------------------------------------------- */

/* THE ONE quote-region walk for whole-row memory (csv_field and the dialect counter; the carry scan keeps
 * its own suspension machine over the same law).  *pp at the opening quote; on success *pp lands on the
 * follower (delimiter / comment char / row end), content bounds in s/e, esc_seen when un-escaping is due.
 * 0 = the region cannot parse and *cls says which fault.  delim is an int so -1 means "none" (the
 * one-column fallback) without colliding with any byte.  esc != quote: the escape consumes its follower,
 * whatever it is; a close is any unescaped quote.  esc == quote: the RFC twin law. */
static int csv_region_scan(const csv_st* st, int delim, const char** pp, const char* end,
                           const char** s, const char** e, int* esc_seen, const char** cls) {
    const char* p = *pp + 1;
    *s = p;
    *esc_seen = 0;
    char qc = st->quote, ec = st->esc;
    while (p < end) {
        if (ec != qc && *p == ec) {
            *esc_seen = 1;
            p += p + 1 < end ? 2 : 1;              /* a trailing bare esc leaves the region open */
            continue;
        }
        if (*p != qc) { p++; continue; }
        if (ec == qc && p + 1 < end && p[1] == qc) { *esc_seen = 1; p += 2; continue; }
        break;
    }
    if (p >= end) { *cls = CSV_RJ_UNTERM; return 0; }
    *e = p;
    p++;
    if (p < end && (unsigned char)*p != delim && !(st->cmt && *p == st->cmt)) {
        *cls = CSV_RJ_UNQUOTED;
        return 0;
    }
    *pp = p;
    return 1;
}

/* One field at *pp.  Quoted fields un-escape into a malloc'd *dyn; bytes between a closing quote and the
 * delimiter, and a quote inside an unquoted field, are 'csv — st->rej_class carries which fault.  THE
 * LENIENT-QUOTE LAW (strict_mode 0b): a field whose quotes cannot parse is read as LITERAL bytes to the
 * next delimiter, opening quote included, and st->salv_class notes the salvage (the carry scan applied the
 * same law, so the row bounds already agree).  An unquoted comment char sets st->row_cut: the row ends
 * here, the tail unread.  *ate says a delimiter was consumed, so a trailing one yields the empty final
 * field. */
static ray_t* csv_field(csv_st* st, const char** pp, const char* end,
                        const char** out, size_t* outn, char** dyn, int* quoted, int* ate) {
    const char* p = *pp;
    int delim = st->no_delim ? -1 : (unsigned char)st->delim;
    *ate = 0;
    *quoted = 0;
    if (!st->quote_off && p < end && *p == st->quote) {
        const char* q0 = p;
        const char *s, *e, *cls;
        int esc_seen;
        if (!csv_region_scan(st, delim, &p, end, &s, &e, &esc_seen, &cls)) {
            if (!st->lenient) { st->rej_class = cls; return q_err(QE_CSV); }
            if (!st->salv_class) st->salv_class = cls;
            p = q0;
            goto literal;
        }
        *quoted = 1;
        if (esc_seen) {
            size_t raw = (size_t)(e - s);
            char* d = (char*)malloc(raw ? raw : 1);
            if (!d) return q_err(QE_WSFULL);
            *dyn = d;
            size_t o = 0;
            for (const char* q = s; q < e; q++) {
                if (*q == st->esc && q + 1 < e) q++;   /* the escape drops; its follower is literal */
                d[o++] = *q;
            }
            *out = d;
            *outn = o;
        } else {
            *out = s;
            *outn = (size_t)(e - s);
        }
    } else {
literal:;
        const char* s = p;
        while (p < end && (unsigned char)*p != delim && !(st->cmt && *p == st->cmt)) {
            if (!st->quote_off && *p == st->quote && p > s) {   /* mid-field: the carry scan counted it too */
                if (!st->lenient) { st->rej_class = CSV_RJ_UNQUOTED; return q_err(QE_CSV); }
                if (!st->salv_class) st->salv_class = CSV_RJ_UNQUOTED;
            }
            p++;
        }
        *out = s;
        *outn = (size_t)(p - s);
    }
    if (p < end) {
        if (st->cmt && *p == st->cmt) st->row_cut = 1;
        else { p++; *ate = 1; }
    }
    *pp = p;
    return NULL;
}

static void csv_fields_free(csv_st* st) {
    for (int64_t i = 0; i < st->nfields; i++) {
        free(st->fields[i].dyn);
        st->fields[i].dyn = NULL;
    }
    st->nfields = 0;
}

/* a field's cell text: an unquoted field sheds its surrounding blanks (padding, so blanks-only is the empty
 * cell); a quoted one is byte-exact */
static void csv_fld_text(const csv_st* st, const csv_fld* f, const char** p, size_t* n) {
    const char* s = f->p;
    size_t l = f->n;
    char tab = st->no_delim || st->delim != '\t' ? '\t' : ' ';
    if (!f->quoted) {
        while (l && (s[0] == ' ' || s[0] == tab)) { s++; l--; }
        while (l && (s[l - 1] == ' ' || s[l - 1] == tab)) l--;
    }
    *p = s;
    *n = l;
}

/* split one row into st->fields — the ONE field walk every phase (header, detect,
 * parse) consumes, so count is known before anything is committed */
static ray_t* csv_row_split(csv_st* st, const char* p, size_t n, int64_t* cnt) {
    const char* end = p + n;
    st->nfields = 0;
    st->row_cut = 0;
    for (;;) {
        if (st->nfields == st->fcap) {
            int64_t cap = st->fcap ? st->fcap * 2 : 16;
            csv_fld* nf = (csv_fld*)realloc(st->fields, (size_t)cap * sizeof(csv_fld));
            if (!nf) return q_err(QE_WSFULL);
            st->fields = nf;
            st->fcap = cap;
        }
        csv_fld* f = &st->fields[st->nfields];
        f->dyn = NULL;
        int ate = 0;
        ray_t* bad = csv_field(st, &p, end, &f->p, &f->n, &f->dyn, &f->quoted, &ate);
        if (bad) { csv_fields_free(st); return bad; }
        st->nfields++;
        if (!ate) break;
    }
    *cnt = st->nfields;
    return NULL;
}

/* ---- the reject channel: ONE construction home ------------------------------ */

/* the audit row a bad csv row leaves behind: line / column / class / raw text.
 * col 0 = a row-level fault (the null sym). */
static ray_t* csv_reject_note(csv_st* st, int64_t line, int64_t col, const char* cls,
                              const char* p, size_t n) {
    for (int i = 0; i < 4; i++)
        if (!st->rj[i]) {
            st->rj[i] = ray_list_new(8);
            if (RAY_IS_ERR(st->rj[i])) {
                ray_t* e = st->rj[i];
                st->rj[i] = NULL;
                return e;
            }
        }
    ray_t* vs[4] = { ray_i64(line), ray_sym(col ? col : ray_sym_intern_runtime("", 0)),
                     ray_sym(ray_sym_intern_runtime(cls, strlen(cls))), ray_charv(p, (int64_t)n) };
    ray_t* bad = NULL;
    for (int i = 0; i < 4; i++) {
        if (!vs[i] || RAY_IS_ERR(vs[i])) {
            if (!bad) bad = vs[i] ? vs[i] : q_err(QE_OOM);
            else ray_error_free(vs[i]);               /* a SECOND failure is still an owned value */
            continue;
        }
        if (!bad) {
            st->rj[i] = ray_list_append(st->rj[i], vs[i]);
            if (RAY_IS_ERR(st->rj[i])) {
                bad = st->rj[i];
                st->rj[i] = NULL;
            }
        }
        ray_release(vs[i]);
    }
    if (bad) return bad;
    st->rej_total++;
    return NULL;
}

/* the reject records from index `from` on, as an OWNED table (empty = the schema) */
static ray_t* csv_rejects_tbl(csv_st* st, int64_t from) {
    static const char* const cn[4] = { "line", "column", "error", "csvLine" };
    static const char ct[4] = { 'j', 's', 's', '*' };
    ray_t* tbl = ray_table_new(4);
    if (RAY_IS_ERR(tbl)) return tbl;
    for (int c = 0; c < 4; c++) {
        ray_t* col;
        if (!st->rj[c] || q_count(st->rj[c]) <= from) col = csv_typed_empty(ct[c]);
        else {
            int64_t n = q_count(st->rj[c]);
            ray_t** it = (ray_t**)ray_data(st->rj[c]);
            ray_t* l = ray_list_new(n - from);
            for (int64_t i = from; i < n && !RAY_IS_ERR(l); i++) l = ray_list_append(l, it[i]);
            col = RAY_IS_ERR(l) ? l : q_list_collapse(l);
            if (!RAY_IS_ERR(l)) ray_release(l);
        }
        if (!col || RAY_IS_ERR(col)) {
            ray_release(tbl);
            return col ? col : q_err(QE_OOM);
        }
        tbl = ray_table_add_col(tbl, ray_sym_intern_runtime(cn[c], strlen(cn[c])), col);
        ray_release(col);
        if (RAY_IS_ERR(tbl)) return tbl;
    }
    return tbl;
}

/* ---- the frozen-phase row parser ------------------------------------------- */

/* One row, all-or-nothing: cells stage into rowvals and commit together, so a
 * rejected row leaves no partial column behind.  A fault whose rej_class is set
 * (structural or cast) becomes a reject record under a continue-mode option
 * (ignore_errors / store_rejects); anything else propagates.  A padded or
 * quote-salvaged row commits AND leaves its audit record. */
static ray_t* csv_parse_row(csv_st* st, const char* p, size_t n) {
    int64_t cnt = 0, badcol = 0;
    st->rej_class = NULL;
    st->salv_class = NULL;
    ray_t* bad = csv_row_split(st, p, n, &cnt);
    if (!bad && cnt != st->ncols && !(cnt < st->ncols && st->null_pad)) {
        st->rej_class = cnt > st->ncols ? CSV_RJ_TOOMANY : CSV_RJ_TOOFEW;
        bad = q_err(QE_CSV);
    }
    if (!bad) {
        for (int64_t j = 0; j < st->ncols && !bad; j++) {
            int64_t k = st->kidx[j];
            if (k < 0) continue;
            const char* fp = "";
            size_t fn = 0;
            if (j < cnt && st->kchars[k] == 'c') fp = st->fields[j].p, fn = st->fields[j].n;   /* byte-literal */
            else if (j < cnt) csv_fld_text(st, &st->fields[j], &fp, &fn);   /* else the pad: the empty-field null */
            ray_t* a = csv_cell_atom(&st->fmt, st->kchars[k], fp, fn, st->symbols ? st->symbols[k] : NULL);
            if (!a) bad = q_err(QE_OOM);
            else if (RAY_IS_ERR(a)) {
                st->rej_class = CSV_RJ_CAST;
                badcol = st->knames[k];
                bad = a;
            } else st->rowvals[k] = a;
        }
    }
    if (!bad && (cnt < st->ncols || st->salv_class))
        bad = csv_reject_note(st, st->line_cur, 0, cnt < st->ncols ? CSV_RJ_PADDED : st->salv_class, p, n);
    if (!bad) {
        for (int64_t k = 0; k < st->nkept && !bad; k++) {
            st->acc[k] = ray_list_append(st->acc[k], st->rowvals[k]);
            ray_release(st->rowvals[k]);
            st->rowvals[k] = NULL;
            if (RAY_IS_ERR(st->acc[k])) {
                bad = st->acc[k];
                st->acc[k] = NULL;
            }
        }
        if (!bad) {
            st->rows_total++;
            st->pend++;
        }
    }
    csv_fields_free(st);
    for (int64_t k = 0; k < st->nkept; k++)
        if (st->rowvals[k]) {
            ray_release(st->rowvals[k]);
            st->rowvals[k] = NULL;
        }
    if (bad && st->rej_class && (st->ignore_err || st->store_rej)) {
        ray_error_free(bad);
        return csv_reject_note(st, st->line_cur, badcol, st->rej_class, p, n);
    }
    return bad;
}

/* ---- the frozen-phase rows: bounded serially, parsed in tasks ------------------ */

static ray_t* csv_row_push(csv_st* st, const char* p, size_t n) {
    if (st->nrows == st->rcap) {
        int64_t cap = st->rcap ? st->rcap * 2 : 1024;
        csv_row* nr = (csv_row*)realloc(st->rows, (size_t)cap * sizeof(csv_row));
        if (!nr) return q_err(QE_WSFULL);
        st->rows = nr;
        st->rcap = cap;
    }
    st->rows[st->nrows++] = (csv_row){p, n, st->line_cur};
    return NULL;
}

/* A task's private parse state: everything csv_parse_row writes, over the loader's shared, read-only rest. */
static void csv_part_free(csv_st* c) {
    csv_fields_free(c);
    free(c->fields);
    for (int64_t k = 0; k < c->nkept; k++) {
        if (c->acc && c->acc[k]) ray_release(c->acc[k]);
        if (c->rowvals && c->rowvals[k]) ray_release(c->rowvals[k]);
        if (c->symbols) ray_sym_batch_free(c->symbols[k]);
    }
    free(c->acc);
    free(c->rowvals);
    free(c->symbols);
    for (int i = 0; i < 4; i++) if (c->rj[i]) ray_release(c->rj[i]);
    memset(c, 0, sizeof *c);
}

typedef struct {
    csv_st* st;
    csv_st* part;   /* per task */
    ray_t** err;    /* per task: the first row fault that stops the load */
} csv_job;

static void csv_rows_task(void* ctx, uint32_t task, int64_t start, int64_t end) {
    csv_job* j = ctx;
    csv_st* c = &j->part[task];
    ray_error_free(j->err[task]);
    csv_part_free(c);
    *c = *j->st;
    c->parts = NULL;
    c->fields = NULL;
    c->nfields = c->fcap = 0;
    memset(c->rj, 0, sizeof c->rj);
    c->rej_total = c->rows_total = c->pend = 0;
    c->acc = (ray_t**)calloc((size_t)c->nkept, sizeof(ray_t*));
    c->rowvals = (ray_t**)calloc((size_t)c->nkept, sizeof(ray_t*));
    c->symbols = calloc((size_t)c->nkept, sizeof *c->symbols);
    ray_t* bad = c->acc && c->rowvals && c->symbols ? NULL : q_err(QE_WSFULL);
    for (int64_t k = 0; k < c->nkept && !bad; k++) {
        if (c->kchars[k] == 's') c->symbols[k] = ray_sym_batch_new((uint64_t)(end - start));
        c->acc[k] = ray_list_new(end - start);
        if (RAY_IS_ERR(c->acc[k])) { bad = c->acc[k]; c->acc[k] = NULL; }
    }
    for (int64_t i = start; i < end && !bad; i++) {
        c->line_cur = j->st->rows[i].line;
        bad = csv_parse_row(c, j->st->rows[i].p, j->st->rows[i].n);
    }
    for (int64_t k = 0; k < c->nkept && !bad; k++) {
        ray_t* col = q_count(c->acc[k]) ? q_list_collapse(c->acc[k]) : NULL;
        if (col && RAY_IS_ERR(col)) bad = col;
        else { ray_release(c->acc[k]); c->acc[k] = col; }
    }
    j->err[task] = bad;
}

/* y borrowed onto the list *px, made on first use. */
static ray_t* csv_grow(ray_t** px, ray_t* y) {
    if (!y) return NULL;
    if (!*px) *px = ray_list_new(8);
    if (!RAY_IS_ERR(*px)) *px = ray_list_append(*px, y);
    if (!RAY_IS_ERR(*px)) return NULL;
    ray_t* e = *px;
    *px = NULL;
    return e;
}

/* The serial rows' atoms, collapsed, onto the parts, so task columns that follow keep row order. */
static ray_t* csv_acc_fold(csv_st* st) {
    ray_t* bad = NULL;
    for (int64_t k = 0; k < st->nkept && !bad; k++) {
        if (!q_count(st->acc[k])) continue;
        ray_t* col = q_list_collapse(st->acc[k]);
        if (!col || RAY_IS_ERR(col)) return col ? col : q_err(QE_OOM);
        bad = csv_grow(&st->parts[k], col);
        ray_release(col);
        if (bad) break;
        ray_release(st->acc[k]);
        st->acc[k] = ray_list_new(64);
        if (RAY_IS_ERR(st->acc[k])) bad = st->acc[k], st->acc[k] = NULL;
    }
    return bad;
}

/* The pending rows parsed as a serial load would parse them: one task parses onto the batch's atoms; more parse in
 * tasks whose columns join the parts in row order, their rejects onto the record, stopping at the first that faulted. */
static ray_t* csv_rows_run(csv_st* st) {
    if (!st->nrows) return NULL;
    ray_run_plan_t plan = ray_run_plan(st->nrows, ray_pardbg_min(CSV_PAR_MIN));
    ray_t* bad = NULL;
    if (plan.tasks == 1) {
        int64_t live_line = st->line_cur;
        for (int64_t i = 0; i < st->nrows && !bad; i++) {
            st->line_cur = st->rows[i].line;
            bad = csv_parse_row(st, st->rows[i].p, st->rows[i].n);
        }
        st->line_cur = live_line;
        st->nrows = 0;
        return bad;
    }
    csv_job j = {st, calloc(plan.tasks, sizeof(csv_st)), calloc(plan.tasks, sizeof(ray_t*))};
    bad = j.part && j.err ? csv_acc_fold(st) : q_err(QE_WSFULL);
    if (!bad) ray_run(&plan, csv_rows_task, &j);
    for (uint32_t t = 0; t < plan.tasks && !bad; t++) {
        csv_st* c = &j.part[t];
        for (int i = 0; i < 4 && !bad && c->rj[i]; i++) {
            if (!st->rj[i]) ray_retain(st->rj[i] = c->rj[i]);
            else for (int64_t r = 0; r < q_count(c->rj[i]) && !RAY_IS_ERR(st->rj[i]); r++)
                st->rj[i] = ray_list_append(st->rj[i], ((ray_t**)ray_data(c->rj[i]))[r]);
            if (RAY_IS_ERR(st->rj[i])) bad = st->rj[i], st->rj[i] = NULL;
        }
        st->rej_total += c->rej_total;
        for (int64_t k = 0; k < st->nkept && !bad && !j.err[t]; k++) bad = csv_grow(&st->parts[k], c->acc[k]);
        st->rows_total += c->rows_total;
        st->pend += c->pend;
        if (!bad && j.err[t]) bad = j.err[t], j.err[t] = NULL;
    }
    for (uint32_t t = 0; j.part && j.err && t < plan.tasks; t++) {
        csv_part_free(&j.part[t]);
        ray_error_free(j.err[t]);
    }
    free(j.part);
    free(j.err);
    st->nrows = 0;
    return bad;
}

/* ---- freeze: header + types from the sniff sample -------------------------- */

/* one sniff row into the type/cardinality sample.  Under a tolerance lever a row
 * the parse phase will pad keeps its cells' evidence, and a row it will REJECT is
 * skipped whole — a skipped row's cells must not poison the frozen types. */
static ray_t* csv_row_detect(csv_st* st, const char* p, size_t n) {
    int64_t cnt = 0;
    st->rej_class = NULL;
    st->salv_class = NULL;
    ray_t* bad = csv_row_split(st, p, n, &cnt);
    int tol = st->ignore_err || st->store_rej;
    if (bad) {
        if (!(st->rej_class && tol)) return bad;
        ray_error_free(bad);
        return NULL;
    }
    if (cnt != st->ncols && !(cnt < st->ncols && st->null_pad)) {
        csv_fields_free(st);
        return tol ? NULL : q_err(QE_CSV);
    }
    for (int64_t j = 0; j < (cnt < st->ncols ? cnt : st->ncols); j++) {
        const char* fp;
        size_t fn;
        csv_fld_text(st, &st->fields[j], &fp, &fn);
        st->f_ct[j] = q_csv_promote(st->f_ct[j], q_csv_detect(&st->fmt, fp, fn));
        csv_card_note(&st->f_card[j], fp, fn);
    }
    csv_fields_free(st);
    return NULL;
}

/* the loader cell grammar's chars + 's' / '*' / ' ', upper case (the `0:` spelling) folded down; 0 = unknown */
static char csv_type_canon(char c) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return strchr("bgxhijefcspmdznuvt* ", c) && c ? c : 0;   /* all 18 basic types (basics/datatypes.md) */
}

/* merge the user's types argument onto the sniffed chars */
static ray_t* csv_types_apply(csv_st* st) {
    ray_t* ty = st->types_arg;
    if (!ty) return NULL;
    const char* tp;
    int64_t tn;
    if (q_str_text_bytes(ty, &tp, &tn)) {
        if (tn != st->ncols) return q_err(QE_LENGTH);
        for (int64_t j = 0; j < tn; j++) {
            char c = csv_type_canon(tp[j]);
            if (!c) return q_err(QE_TYPE);
            st->ctypes[j] = c;
        }
        return NULL;
    }
    /* dict: column sym -> type char */
    ray_t* ks = ray_dict_keys(ty);
    ray_t* vs = ray_dict_vals(ty);
    int64_t n = ks ? q_count(ks) : 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* ia = ray_i64(i);
        ray_t* k = ray_at_fn(ks, ia);
        ray_t* v = ray_at_fn(vs, ia);
        ray_release(ia);
        ray_t* bad = NULL;
        if (!k || !v || RAY_IS_ERR(k) || RAY_IS_ERR(v)) bad = q_err(QE_OOM);
        else if (k->type != -RAY_SYM || v->type != -RAY_CHARV) bad = q_err(QE_TYPE);
        else {
            char c = csv_type_canon((char)v->u8);
            if (!c) bad = q_err(QE_TYPE);
            else {
                const int64_t* look = st->fnames ? st->fnames : st->names;
                int64_t j = 0;
                while (j < st->ncols && look[j] != k->i64) j++;
                if (j == st->ncols) bad = q_err(QE_DOMAIN);
                else st->ctypes[j] = c;
            }
        }
        if (k && !RAY_IS_ERR(k)) ray_release(k);
        if (v && !RAY_IS_ERR(v)) ray_release(v);
        if (bad) return bad;
    }
    return NULL;
}

/* field count of one row under a candidate delimiter; -1 = malformed under it
 * (csv_field's grammar via the shared region walk; an unquoted comment char ends the count) */
static int64_t csv_dialect_cols(const csv_st* st, const char* p, size_t n, int delim) {
    const char* end = p + n;
    int64_t col = 0;
    for (;;) {
        col++;
        if (!st->quote_off && p < end && *p == st->quote) {
            const char *s, *e, *cls;
            int es;
            if (!csv_region_scan(st, delim, &p, end, &s, &e, &es, &cls)) return -1;
        } else
            while (p < end && (unsigned char)*p != delim) {
                if (st->cmt && *p == st->cmt) return col;
                if (!st->quote_off && *p == st->quote) return -1;
                p++;
            }
        if (p >= end || (st->cmt && *p == st->cmt)) return col;
        p++;
    }
}

/* THE DELIMITER-SNIFF LAW (structure-only, DuckDB-style consistency): a
 * candidate from , ; \t | QUALIFIES only if every one of the first
 * CSV_DIALECT_ROWS sample rows parses to the SAME field count, above one
 * column, none malformed; the qualifying candidate with the most columns wins,
 * a tie keeping candidate order (comma first); none qualifying either falls
 * back to one column (below) or keeps comma.
 * Data statistics play no part, and an explicit delim option means no sniff.
 * Under a ragged-row lever (ignore_errors / null_padding / store_rejects) the
 * uniformity clause relaxes to the MODAL count — the lever's whole point is
 * rows off the common width, which must not defeat the delimiter (oracle-
 * verified: DuckDB picks ';' on "a;b/1;2/3" under either lever); malformed
 * rows still disqualify.
 * THE NARROWED FALLBACK (csv PR-4): when no candidate qualifies, the file loads
 * as ONE column — but only when it is one-column-SHAPED: for every candidate a
 * strict majority of sample rows have field count 1 and none is malformed.  A
 * merely POLLUTED candidate (modal width above one — a comma file with a stray
 * junk line) keeps the strict refusal, and bad quotes stay strict_mode's
 * business, so the strict law's loudness survives the fallback. */
#define CSV_DIALECT_ROWS 128
static void csv_delim_sniff(csv_st* st) {
    static const char cand[] = { ',', ';', '\t', '|' };
    int64_t m = q_count(st->sniff);
    if (m > CSV_DIALECT_ROWS) m = CSV_DIALECT_ROWS;
    ray_t** rows = (ray_t**)ray_data(st->sniff);
    int tol = st->ignore_err || st->store_rej || st->null_pad;
    int64_t best_cols = 0;
    int onecol = 1;
    for (int64_t i = 0; i < m && onecol; i++)      /* NUL-laden rows are binary, not one-column text */
        if (memchr(ray_data(rows[i]), 0, (size_t) q_count(rows[i]))) onecol = 0;
    for (size_t c = 0; c < sizeof cand; c++) {
        if ((st->cmt && cand[c] == st->cmt) || (!st->quote_off && cand[c] == st->quote)) continue;
        int64_t k[CSV_DIALECT_ROWS], ones = 0, cols = 0;
        int malformed = 0, ragged = 0;
        for (int64_t i = 0; i < m; i++) {
            k[i] = csv_dialect_cols(st, (const char*)ray_data(rows[i]),
                                    (size_t) q_count(rows[i]),
                                    (unsigned char)cand[c]);
            malformed |= k[i] < 0;
            ones += k[i] == 1;
            ragged |= i && k[i] != k[0];
        }
        if (malformed || ones * 2 <= m) onecol = 0;
        if (malformed) continue;
        if (!tol) {
            if (ragged || k[0] < 2) continue;
            cols = k[0];
        } else
            for (int64_t i = 0; i < m; i++) {      /* modal count; a frequency tie takes the wider */
                int64_t f = 0;
                for (int64_t j = 0; j < m; j++) f += k[j] == k[i];
                int64_t bf = 0;
                for (int64_t j = 0; j < m; j++) bf += k[j] == cols;
                if (f > bf || (f == bf && k[i] > cols)) cols = k[i];
            }
        if (cols < 2) continue;                    /* a one-column mode is no delimiter evidence */
        if (cols > best_cols) {
            best_cols = cols;
            st->delim = cand[c];
        }
    }
    /* the fallback is a DEFAULTS-side law: a ragged-row lever declares the data delimited, and duck
     * agrees (a,b/1/2/3 under ignore_errors keeps comma and skips the short rows — oracle-verified) */
    if (!tol && !best_cols && onecol) st->no_delim = 1;
}

static ray_t* csv_freeze(csv_st* st) {
    int64_t m = st->sniff ? q_count(st->sniff) : 0;
    if (m == 0) return q_err(QE_CSV);
    ray_t** rows = (ray_t**)ray_data(st->sniff);
    if (!st->delim_explicit) csv_delim_sniff(st);
    st->f_hdr = ray_list_new(8);
    if (RAY_IS_ERR(st->f_hdr)) {
        ray_t* e = st->f_hdr;
        st->f_hdr = NULL;
        return e;
    }
    int64_t nc = 0;
    st->rej_class = NULL;
    st->salv_class = NULL;
    ray_t* bad = csv_row_split(st, (const char*)ray_data(rows[0]),
                               (size_t) q_count(rows[0]), &nc);
    if (bad) return bad;                           /* row 0 must parse: no schema, no tolerance */
    const char* hdr_salv = st->salv_class;         /* a salvaged HEADER is audited too (row 0 as
                                                    * data records itself through the replay) */
    for (int64_t j = 0; j < nc; j++) {
        const char* fp;
        size_t fn;
        csv_fld_text(st, &st->fields[j], &fp, &fn);
        ray_t* c = ray_charv(fp, (int64_t)fn);
        if (!RAY_IS_ERR(c)) {
            st->f_hdr = ray_list_append(st->f_hdr, c);
            ray_release(c);
        }
        if (RAY_IS_ERR(c) || RAY_IS_ERR(st->f_hdr)) {
            ray_t* e = RAY_IS_ERR(c) ? c : st->f_hdr;
            if (!RAY_IS_ERR(c)) st->f_hdr = NULL;
            csv_fields_free(st);
            return e;
        }
    }
    csv_fields_free(st);
    st->ncols = nc;
    st->names = (int64_t*)malloc((size_t)nc * sizeof(int64_t));
    st->ctypes = (char*)malloc((size_t)nc);
    st->f_ct = (ct_t*)calloc((size_t)nc, sizeof(ct_t));
    st->f_card = (card_t*)calloc((size_t)nc, sizeof(card_t));
    st->kidx = (int64_t*)malloc((size_t)nc * sizeof(int64_t));
    st->knames = (int64_t*)malloc((size_t)nc * sizeof(int64_t));
    st->kchars = (char*)malloc((size_t)nc);
    if (!st->names || !st->ctypes || !st->f_ct || !st->f_card || !st->kidx || !st->knames || !st->kchars)
        return q_err(QE_WSFULL);
    ray_t** hf = (ray_t**)ray_data(st->f_hdr);
    for (int64_t i = 1; i < m; i++) {              /* sniff the sure data rows; row 0 is judged below */
        bad = csv_row_detect(st, (const char*)ray_data(rows[i]),
                             (size_t) q_count(rows[i]));
        if (bad) return bad;
    }
    int header = st->header;
    if (header < 0) {
        /* all row-0 cells textual = header — an EMPTY cell counts as textual (a
         * header may carry blank names; DuckDB agrees); so is ONE textual cell
         * over a column the data sniffed numeric/temporal (a year-pivot header
         * like "id,2024,2025") or left ALL-EMPTY (a name over nothing but nulls,
         * DuckDB's rule) — demotions the data alone would never produce */
        int all_str = 1, demote = 0;
        for (int64_t j = 0; j < nc; j++) {
            ct_t d0 = q_csv_detect(&st->fmt, (const char*)ray_data(hf[j]),
                                   (size_t) q_count(hf[j]));
            if (d0 != CT_STR && d0 != CT_UNKNOWN) all_str = 0;
            else if (d0 == CT_STR && st->f_ct[j] != CT_STR && (st->f_ct[j] != CT_UNKNOWN || m > 1))
                demote = 1;
        }
        header = all_str || demote;
    }
    if (!header) {                                 /* row 0 is data after all: fold it into the sniff */
        bad = csv_row_detect(st, (const char*)ray_data(rows[0]),
                             (size_t) q_count(rows[0]));
        if (bad) return bad;
    } else if (hdr_salv) {
        bad = csv_reject_note(st, st->sniff_lines[0], 0, hdr_salv,
                              (const char*)ray_data(rows[0]),
                              (size_t) q_count(rows[0]));
        if (bad) return bad;
    }
    for (int64_t j = 0; j < nc; j++) {
        const char* hp = (const char*)ray_data(hf[j]);
        int64_t hl = header ? q_count(hf[j]) : 0;
        while (hl && (hp[0] == ' ' || hp[0] == '\t')) { hp++; hl--; }   /* names trim, like DuckDB */
        while (hl && (hp[hl - 1] == ' ' || hp[hl - 1] == '\t')) hl--;
        if (hl > 0) st->names[j] = ray_sym_intern_runtime(hp, (size_t)hl);
        else {                                     /* headerless (or a blank header cell): x, x1, x2… */
            char b[24];
            int bl = j ? snprintf(b, sizeof b, "x%lld", (long long)j) : (b[0] = 'x', 1);
            st->names[j] = ray_sym_intern_runtime(b, (size_t)bl);
        }
    }
    for (int64_t j = 0; j < nc; j++) {             /* duplicate header names dedupe DuckDB-style:
                                                    * the later twin takes _1, _2… (first free) */
        int64_t dup = 0;
        for (int64_t i = 0; i < j; i++) dup |= st->names[i] == st->names[j];
        if (!dup) continue;
        ray_t* s = ray_sym_str(st->names[j]);      /* borrowed */
        size_t bl = ray_str_len(s);
        char* b = (char*)malloc(bl + 24);
        if (!b) return q_err(QE_WSFULL);
        memcpy(b, ray_str_ptr(s), bl);
        for (int suf = 1;; suf++) {
            int sl = snprintf(b + bl, 24, "_%d", suf);
            int64_t cand = ray_sym_intern_runtime(b, bl + (size_t)sl);
            int64_t i = 0;
            while (i < j && st->names[i] != cand) i++;
            if (i == j) { st->names[j] = cand; break; }
        }
        free(b);
    }
    /* THE RENAME, BEFORE any target reconciliation — otherwise a column is dropped for not
     * matching the target under the very name about to be changed.  The file's own names are
     * kept for the types dict, which keys on them whatever the rename does.  `.csv.info`
     * describes the FILE, so it reports unrenamed names and stays feedable as types. */
    if (st->xcol && !st->info_only) {
        st->fnames = (int64_t*)malloc((size_t)nc * sizeof(int64_t));
        if (!st->fnames) return q_err(QE_WSFULL);
        memcpy(st->fnames, st->names, (size_t)nc * sizeof(int64_t));
        bad = q_loader_rename(st->xcol, st->names, nc);
        if (bad) return bad;
    }
    int64_t first = header ? 1 : 0;
    for (int64_t j = 0; j < nc; j++)
        st->ctypes[j] = st->info_only ? csv_resolve_advised(st->f_ct[j], &st->f_card[j])
                                      : q_csv_resolve(st->f_ct[j]);
    if (st->sink.has_schema) {
        /* the target's schema outranks the sniff: by NAME with a header (a CSV column
         * the target lacks is projected to ' ' — the subsetting rider), positionally
         * and projection-free without one — position MEANS the target column, so the
         * batch takes its name too and the name-matching insert seam still lands it */
        for (int64_t j = 0; j < nc; j++) {
            int64_t k = q_loader_sink_find(&st->sink, st->names[j]);
            if (header) st->ctypes[j] = k >= 0 ? st->sink.chars[k] : ' ';
            else if (j < st->sink.n) {
                st->ctypes[j] = st->sink.chars[j];
                st->names[j] = st->sink.names[j];
            }
        }
    }
    bad = csv_types_apply(st);
    if (bad) return bad;
    if (st->sink.has_schema && st->types_arg) {
        /* explicit types must AGREE with the target where both speak: any change
         * types_apply made to a target-mapped column is a conflict — 'mismatch
         * EARLY, before a single cell parses.  An explicit ' ' drop passes: the
         * missing column is then the insert seam's own contract to refuse. */
        for (int64_t j = 0; j < nc; j++) {
            int64_t k = header ? q_loader_sink_find(&st->sink, st->names[j]) : (j < st->sink.n ? j : -1);
            if (k >= 0 && st->ctypes[j] != ' ' && st->ctypes[j] != st->sink.chars[k])
                return q_err(QE_MISMATCH);
        }
    }
    if (st->sink.has_schema && header) {           /* the rider's report: what never landed */
        st->ign = (int64_t*)malloc((size_t)nc * sizeof(int64_t));
        if (!st->ign) return q_err(QE_WSFULL);
        for (int64_t j = 0; j < nc; j++)
            if (st->ctypes[j] == ' ' && q_loader_sink_find(&st->sink, st->names[j]) < 0)
                st->ign[st->nign++] = st->names[j];
    }
    st->nkept = 0;
    for (int64_t j = 0; j < nc; j++) {
        if (st->ctypes[j] == ' ') { st->kidx[j] = -1; continue; }
        st->kidx[j] = st->nkept;
        st->knames[st->nkept] = st->names[j];
        st->kchars[st->nkept] = st->ctypes[j];
        st->nkept++;
    }
    if (st->nkept == 0) return q_err(QE_DOMAIN);   /* a schema of nothing but skips */
    st->acc = (ray_t**)calloc((size_t)st->nkept, sizeof(ray_t*));
    st->parts = (ray_t**)calloc((size_t)st->nkept, sizeof(ray_t*));
    st->rowvals = (ray_t**)calloc((size_t)st->nkept, sizeof(ray_t*));
    if (!st->acc || !st->parts || !st->rowvals) return q_err(QE_WSFULL);
    if (!st->info_only) st->symbols = calloc((size_t)st->nkept, sizeof *st->symbols);
    for (int64_t k = 0; k < st->nkept; k++) {
        /* Reaching the sniff limit gives no upper bound on rows still to come. */
        if (st->symbols && st->kchars[k] == 's')
            st->symbols[k] = ray_sym_batch_new(m >= st->sample && m < CSV_DEF_SAMPLE ? 0 : m);
        st->acc[k] = ray_list_new(64);
        if (RAY_IS_ERR(st->acc[k])) {
            ray_t* e = st->acc[k];
            st->acc[k] = NULL;
            return e;
        }
    }
    st->frozen = 1;
    if (!st->info_only) {
        int64_t live_line = st->line_cur;          /* the replay borrows the counter */
        for (int64_t i = first; i < m && !bad; i++) {
            st->line_cur = st->sniff_lines[i];
            bad = csv_row_push(st, (const char*)ray_data(rows[i]), (size_t)q_count(rows[i]));
        }
        st->line_cur = live_line;
        if (!bad) bad = csv_rows_run(st);
        if (bad) return bad;
    }
    ray_release(st->sniff);
    st->sniff = NULL;
    ray_release(st->f_hdr);
    st->f_hdr = NULL;
    free(st->f_ct);
    st->f_ct = NULL;
    free(st->f_card);
    st->f_card = NULL;
    free(st->sniff_lines);
    st->sniff_lines = NULL;
    return NULL;
}

/* ---- the carry: bytes in, complete rows out -------------------------------- */

static ray_t* csv_line(csv_st* st, const char* p, size_t n) {
    if (st->cmt && n && p[0] == st->cmt) return NULL;   /* a FIRST-byte comment line: requested dialect,
                                                         * skipped whole — never counted, never rejected */
    if (st->skip_left) { st->skip_left--; return NULL; }   /* the placement IS the law: blanks count
                                                            * toward skip, comments do not */
    if (n == 0) return NULL;                       /* empty lines are skipped */
    if (st->frozen) return st->info_only ? NULL : csv_row_push(st, p, n);
    if (!st->sniff) {
        st->sniff = ray_list_new(64);
        if (RAY_IS_ERR(st->sniff)) {
            ray_t* e = st->sniff;
            st->sniff = NULL;
            return e;
        }
    }
    ray_t* r = ray_charv(p, (int64_t)n);
    if (RAY_IS_ERR(r)) return r;
    st->sniff = ray_list_append(st->sniff, r);
    ray_release(r);
    if (RAY_IS_ERR(st->sniff)) {
        ray_t* e = st->sniff;
        st->sniff = NULL;
        return e;
    }
    int64_t m = q_count(st->sniff);
    int64_t* nl = (int64_t*)realloc(st->sniff_lines, (size_t)m * sizeof(int64_t));
    if (!nl) return q_err(QE_WSFULL);
    st->sniff_lines = nl;
    nl[m - 1] = st->line_cur;                      /* the replay rejects with real line numbers */
    return m >= st->sample ? csv_freeze(st) : NULL;
}

/* The scan's delimiter predicate: the exact delimiter once it is KNOWN (frozen
 * or explicit); before the sniff resolves it, any candidate counts — a quoted
 * field closing onto ';' or '|' must span its newlines even though the dialect
 * is still comma-default (new_line_string.csv: the close's follower is only
 * meaningful relative to the delimiter, which does not exist yet). */
static int csv_scan_delim(const csv_st* st, char c) {
    if (st->frozen || st->delim_explicit) return !st->no_delim && c == st->delim;
    return c == ',' || c == ';' || c == '\t' || c == '|';
}

/* physical line breaks inside one row's text (a quoted field's newlines) */
static int64_t csv_text_lines(const char* p, size_t n) {
    int64_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (p[i] == '\n' || (p[i] == '\r' && (i + 1 == n || p[i + 1] != '\n'))) k++;
    return k;
}

/* THE ONE carry scan (strict and lenient row bounds are the same law): a
 * field-start quote opens a region that must close onto a delimiter/terminator/
 * EOF; anything else means the quotes cannot parse, so the row bounds read the
 * quote as a literal byte — exactly csv_field's grammar, which then signals
 * (strict) or salvages (lenient) per PHYSICAL row.  A region (or a bare CR) the
 * carry cannot yet resolve suspends the scan until more bytes arrive — the
 * probe resume point keeps that O(n) — and at_eof resolves everything. */
static ray_t* csv_drain(csv_st* st, int at_eof) {
    size_t rs = 0, i = st->scan;
    int fs = st->scan_fs, ct = st->scan_ct;
    ray_t* bad = NULL;
    unsigned char stop[256] = {0};                 /* the bytes the walk acts on; any other only moves fs */
    stop['\n'] = stop['\r'] = 1;
    if (!st->quote_off) stop[(unsigned char)st->quote] = 1;
    if (st->cmt) stop[(unsigned char)st->cmt] = 1;
    while (i < st->clen && !bad) {
        size_t run = i;
        while (i < st->clen && !stop[(unsigned char)st->carry[i]]) i++;
        if (i > run) fs = csv_scan_delim(st, st->carry[i - 1]);
        if (i == st->clen) break;
        char c = st->carry[i];
        if (c == '\n' || c == '\r') {
            if (c == '\r' && i + 1 == st->clen && !at_eof) break;  /* CRLF may straddle the feed */
            st->line_cur = st->row_line;
            bad = csv_line(st, st->carry + rs, i - rs);
            st->row_line += 1 + csv_text_lines(st->carry + rs, i - rs);
            if (c == '\r' && i + 1 < st->clen && st->carry[i + 1] == '\n') i++;
            rs = ++i;
            fs = 1;
            ct = 0;
            continue;
        }
        if (ct) { i++; continue; }                 /* a comment tail binds nothing until its newline */
        if (st->cmt && c == st->cmt) { ct = 1; i++; continue; }
        if (!st->quote_off && c == st->quote && fs) {
            size_t q0 = i;
            size_t p = q0 + 1 > st->scan_probe ? q0 + 1 : st->scan_probe;
            int resolved = 0, ok = 0;
            while (p < st->clen) {
                char b = st->carry[p];
                if (st->esc != st->quote && b == st->esc) {
                    if (p + 1 == st->clen && !at_eof) break;       /* the escape's follower unknown */
                    p += p + 1 < st->clen ? 2 : 1; /* a trailing bare esc at EOF leaves the region open */
                    continue;
                }
                if (b != st->quote) { p++; continue; }
                if (st->esc == st->quote && p + 1 < st->clen && st->carry[p + 1] == st->quote) {
                    p += 2;
                    continue;
                }
                if (p + 1 == st->clen && !at_eof) break;           /* twin or follower unknown */
                resolved = 1;
                /* lenient refuses EOF as a close's follower (oracle: DuckDB bounds
                 * evil_nullpadding at its newlines); strict keeps RFC's EOF close */
                ok = p + 1 == st->clen
                         ? !st->lenient
                         : csv_scan_delim(st, st->carry[p + 1]) ||
                               st->carry[p + 1] == '\n' || st->carry[p + 1] == '\r' ||
                               (st->cmt && st->carry[p + 1] == st->cmt);
                break;
            }
            if (!resolved && !at_eof) {                            /* suspend at the quote */
                st->scan_probe = p;
                i = q0;
                fs = 1;
                break;
            }
            st->scan_probe = 0;
            i = resolved && ok ? p + 1 : q0 + 1;                   /* one field, or literal bytes */
            fs = 0;
            continue;
        }
        fs = 0;
        i++;
    }
    if (!bad) bad = csv_rows_run(st);              /* the rows point into the carry, so they parse before it moves */
    st->nrows = 0;
    st->scan_fs = fs;
    st->scan_ct = ct;
    if (rs) memmove(st->carry, st->carry + rs, st->clen - rs);
    st->clen -= rs;
    st->scan = i - rs;
    st->scan_probe = st->scan_probe > rs ? st->scan_probe - rs : 0;
    return bad;
}

static ray_t* csv_feed(csv_st* st, const char* p, int64_t n) {
    if (st->clen + (size_t)n > st->ccap) {
        size_t cap = st->ccap ? st->ccap : 4096;
        while (cap < st->clen + (size_t)n) cap *= 2;
        char* nb = (char*)realloc(st->carry, cap);
        if (!nb) return q_err(QE_WSFULL);
        st->carry = nb;
        st->ccap = cap;
    }
    memcpy(st->carry + st->clen, p, (size_t)n);
    st->clen += (size_t)n;
    return csv_drain(st, 0);
}

static ray_t* csv_finish(csv_st* st) {
    ray_t* bad = csv_drain(st, 1);
    if (bad) return bad;
    if (st->clen) {                                /* the last row needs no terminator */
        st->line_cur = st->row_line;
        bad = csv_line(st, st->carry, st->clen);
        if (!bad) bad = csv_rows_run(st);
        st->nrows = 0;
        if (bad) return bad;
        st->clen = st->scan = 0;
    }
    return st->frozen ? NULL : csv_freeze(st);
}

/* ---- batches and sinks ----------------------------------------------------- */

static ray_t* csv_typed_empty(char c) {
    /* '*' is the string COLUMN's list container — cell-vs-container is CSV
     * knowledge; everything else is the tag<->char owner's composition */
    return c == '*' ? ray_list_new(1) : q_type_empty(q_type_of_char(c));
}

/* the pending rows as an OWNED table; accumulators reset for the next batch */
static ray_t* csv_flush_tbl(csv_st* st) {
    ray_t* bad = csv_acc_fold(st);
    if (bad) return bad;
    ray_t* tbl = ray_table_new(st->nkept);
    if (RAY_IS_ERR(tbl)) return tbl;
    for (int64_t k = 0; k < st->nkept; k++) {
        ray_t* parts = st->parts[k];
        st->parts[k] = NULL;
        ray_t* one = parts && q_count(parts) == 1 ? ((ray_t**)ray_data(parts))[0] : NULL;
        if (one) ray_retain(one);
        ray_t* col = one ? one : parts ? q_raze_wrap(parts) : csv_typed_empty(st->kchars[k]);
        if (parts) ray_release(parts);
        if (!col || RAY_IS_ERR(col)) {
            ray_release(tbl);
            return col ? col : q_err(QE_OOM);
        }
        tbl = ray_table_add_col(tbl, st->knames[k], col);
        ray_release(col);
        if (RAY_IS_ERR(tbl)) return tbl;
    }
    st->pend = 0;
    st->batches++;
    return tbl;
}

static ray_t* csv_emit(csv_st* st) {
    ray_t* tbl = csv_flush_tbl(st);
    if (RAY_IS_ERR(tbl)) return tbl;
    ray_t* ed = NULL;
    if (st->sink.kind == 2) {
        ed = csv_rejects_tbl(st, st->rej_flushed);          /* THIS batch's records */
        if (!ed || RAY_IS_ERR(ed)) { ray_release(tbl); return ed ? ed : q_err(QE_OOM); }
        st->rej_flushed = st->rej_total;
    }
    ray_t* bad = q_loader_sink_emit(&st->sink, tbl, ed, st->batches - 1, st->rows_total);
    if (ed) ray_release(ed);
    ray_release(tbl);
    return bad;
}

/* ---- options + arguments --------------------------------------------------- */

static int csv_sym_is(int64_t sym, const char* name) {
    ray_t* s = ray_sym_str(sym);                   /* borrowed */
    if (!s) return 0;
    size_t n = ray_str_len(s);
    return n == strlen(name) && !memcmp(ray_str_ptr(s), name, n);
}

/* the dialect-char option shape (quote/escape/comment): a char atom or a 0/1-char string.
 * *out: the byte, or -2 for the empty string.  1 ok, 0 'type, -1 'domain. */
static int csv_char_opt(ray_t* v, int* out) {
    if (v->type == -RAY_CHARV) *out = (unsigned char)v->u8;
    else if (v->type == RAY_CHARV) {
        int64_t l = q_count(v);
        if (l > 1) return -1;
        *out = l ? (unsigned char)*(const char*)ray_data(v) : -2;
    } else return 0;
    return (*out == '\n' || *out == '\r') ? -1 : 1;
}

static ray_t* csv_opts(csv_st* st, ray_t* opts) {
    if (!opts || opts->type == RAY_NULL) return NULL;
    if (opts->type != RAY_DICT) return q_err(QE_TYPE);
    ray_t* ks = ray_dict_keys(opts);
    ray_t* vs = ray_dict_vals(opts);
    int64_t n = ks ? q_count(ks) : 0;
    int q_ch = -1, e_ch = -1, c_ch = -1;           /* dialect chars collect first, commit after the loop
                                                    * — dict key order must not decide the cross-checks */
    for (int64_t i = 0; i < n; i++) {
        ray_t* ia = ray_i64(i);
        ray_t* k = ray_at_fn(ks, ia);
        ray_t* v = ray_at_fn(vs, ia);
        ray_release(ia);
        ray_t* bad = NULL;
        if (!k || !v || RAY_IS_ERR(k) || RAY_IS_ERR(v)) bad = q_err(QE_OOM);
        else if (k->type != -RAY_SYM) bad = q_err(QE_TYPE);
        else if (csv_sym_is(k->i64, "")) {
            /* the empty-sym key is padding, value unread — legalizes the short-dict
             * idiom ``delim!(::;";") without weakening the never-ignored law */
        } else if (csv_sym_is(k->i64, "delim")) {
            if (v->type != -RAY_CHARV) bad = q_err(QE_TYPE);
            else if (v->u8 == '\n' || v->u8 == '\r')
                bad = q_err(QE_DOMAIN);            /* the terminators cannot delimit; the quote/comment
                                                    * collisions are the cross-checks below */
            else { st->delim = (char)v->u8; st->delim_explicit = 1; }
        } else if (csv_sym_is(k->i64, "quote") || csv_sym_is(k->i64, "escape") ||
                   csv_sym_is(k->i64, "comment")) {
            int ch, r = csv_char_opt(v, &ch);
            if (r <= 0) bad = q_err(r ? QE_DOMAIN : QE_TYPE);
            else if (csv_sym_is(k->i64, "quote")) q_ch = ch;
            else if (csv_sym_is(k->i64, "escape")) e_ch = ch;
            else c_ch = ch;
        } else if (csv_sym_is(k->i64, "header")) {
            if (v->type == -RAY_BOOL) st->header = v->u8 != 0;
            else bad = q_err(QE_TYPE);
        } else if (csv_sym_is(k->i64, "dateformat") || csv_sym_is(k->i64, "timestampformat")) {
            int is_ts = csv_sym_is(k->i64, "timestampformat");
            const char* fp;
            int64_t fl;
            if (!q_str_text_bytes(v, &fp, &fl)) bad = q_err(QE_TYPE);
            else {
                if (fl <= 0 || fl >= Q_CSV_FMT_MAX || !q_csv_fmt_valid(fp, (size_t)fl, is_ts))
                    bad = q_err(QE_OPTION);        /* outside the implemented strptime subset */
                else {
                    char* dst = is_ts ? st->fmt.tsfmt : st->fmt.datefmt;
                    memcpy(dst, fp, (size_t)fl);
                    dst[fl] = 0;
                }
            }
        } else if (csv_sym_is(k->i64, "sample_size") || csv_sym_is(k->i64, "buffer_size")) {
            int64_t x;
            if (!q_type_strict_i64(v, &x)) bad = q_err(QE_TYPE);
            else if (x <= 0) bad = q_err(QE_DOMAIN);
            else if (csv_sym_is(k->i64, "sample_size")) st->sample = x;
            else st->bufsz = x;
        } else if (csv_sym_is(k->i64, "skip")) {
            int64_t x;
            if (!q_type_strict_i64(v, &x)) bad = q_err(QE_TYPE);
            else if (x < 0) bad = q_err(QE_DOMAIN);   /* its own arm, not sample_size's: 0 is legal here */
            else st->skip_left = x;
        } else if (csv_sym_is(k->i64, "ignore_errors") || csv_sym_is(k->i64, "null_padding") ||
                   csv_sym_is(k->i64, "strict_mode") || csv_sym_is(k->i64, "store_rejects")) {
            if (v->type != -RAY_BOOL) bad = q_err(QE_TYPE);
            else if (csv_sym_is(k->i64, "ignore_errors")) st->ignore_err = v->u8 != 0;
            else if (csv_sym_is(k->i64, "null_padding")) st->null_pad = v->u8 != 0;
            else if (csv_sym_is(k->i64, "strict_mode")) st->lenient = v->u8 == 0;
            else st->store_rej = v->u8 != 0;
        } else if (csv_sym_is(k->i64, "xcol")) {
            if (v->type != -RAY_SYM && v->type != RAY_SYM && v->type != RAY_DICT) bad = q_err(QE_TYPE);
            else {
                if (st->xcol) ray_release(st->xcol);
                ray_retain(v);
                st->xcol = v;
            }
        } else if (csv_sym_is(k->i64, "compression")) {
            bad = q_loader_compression(v, &st->compression);
        } else if (csv_sym_is(k->i64, "rejects_table")) {
            if (v->type != -RAY_SYM) bad = q_err(QE_TYPE);
            else {
                st->rej_name = v->i64;
                st->store_rej = 1;                 /* naming the table opts in, like DuckDB */
            }
        } else {
            /* nullstr/all_varchar are ratified-but-later; they and
             * unknown keys signal alike — an option is NEVER silently ignored */
            bad = q_err(QE_OPTION);
        }
        if (k && !RAY_IS_ERR(k)) ray_release(k);
        if (v && !RAY_IS_ERR(v)) ray_release(v);
        if (bad) return bad;
    }
    if (q_ch == -2) st->quote_off = 1;
    else if (q_ch >= 0) st->quote = (char)q_ch;
    if (e_ch >= 0) st->esc = (char)e_ch;           /* escape="" reads as the default: the quote itself */
    else st->esc = st->quote;
    if (c_ch >= 0) st->cmt = (char)c_ch;           /* comment="" stays disabled — duck's own default */
    /* one byte cannot serve two grammar roles.  delim collisions only bind an EXPLICIT delim —
     * a sniffed delimiter simply excludes the quote/comment bytes from its candidates */
    if (st->delim_explicit && ((!st->quote_off && st->delim == st->quote) ||
                               (st->cmt && st->cmt == st->delim)))
        return q_err(QE_DOMAIN);
    if (st->cmt && !st->quote_off && st->cmt == st->quote) return q_err(QE_DOMAIN);
    return NULL;
}

static void csv_free(csv_st* st) {
    csv_fields_free(st);
    free(st->fields);
    free(st->carry);
    free(st->names);
    free(st->ctypes);
    free(st->kidx);
    free(st->knames);
    free(st->kchars);
    free(st->rows);
    if (st->symbols) {
        for (int64_t k = 0; k < st->nkept; k++) ray_sym_batch_free(st->symbols[k]);
        free(st->symbols);
    }
    free(st->f_ct);
    free(st->f_card);
    free(st->sniff_lines);
    free(st->fnames);
    free(st->ign);
    q_loader_sink_free(&st->sink);
    if (st->xcol) ray_release(st->xcol);
    if (st->sniff) ray_release(st->sniff);
    if (st->f_hdr) ray_release(st->f_hdr);
    for (int i = 0; i < 4; i++)
        if (st->rj[i]) ray_release(st->rj[i]);
    if (st->rowvals) {
        for (int64_t k = 0; k < st->nkept; k++)
            if (st->rowvals[k]) ray_release(st->rowvals[k]);
        free(st->rowvals);
    }
    for (int64_t k = 0; st->parts && k < st->nkept; k++)
        if (st->parts[k]) ray_release(st->parts[k]);
    free(st->parts);
    if (st->acc) {
        for (int64_t k = 0; k < st->nkept; k++)
            if (st->acc[k]) ray_release(st->acc[k]);
        free(st->acc);
    }
}

/* ONE chunk into the core, and the ONE batching law both drivers obey: the BOM rides only the
 * first chunk, and a frozen sink drains what that chunk completed */
static ray_t* csv_pump(csv_st* st, const char* p, int64_t n, int first) {
    int64_t skip = (first && n >= 3 && !memcmp(p, "\xef\xbb\xbf", 3)) ? 3 : 0;
    ray_t* bad = n > skip ? csv_feed(st, p + skip, n - skip) : NULL;
    if (!bad && st->frozen && st->sink.kind && st->pend > 0) bad = csv_emit(st);
    return bad;
}

/* the first chunk is at least the BOM's 3 bytes, so it can never straddle a tiny buffer */
static int64_t csv_want(const csv_st* st, int64_t off) {
    return (off == 0 && st->bufsz < 3) ? 3 : st->bufsz;
}

/* the resource's text in bufsz chunks, from the loader seam's stream — a gzip file's inflated as it goes */
static ray_t* csv_run_res(csv_st* st, ray_t* file) {
    ray_t* path = q_io_file_path(file);
    if (!path) return q_err(QE_TYPE);
    q_io_stream_t* s;
    ray_t* bad = q_loader_open(path, st->compression, &s);
    ray_release(path);
    for (int64_t off = 0; !bad; ) {
        int64_t want = csv_want(st, off);
        ray_t* b = q_io_stream_slice(s, off, want);
        if (RAY_IS_ERR(b)) { bad = b; break; }
        int64_t got = q_count(b);
        bad = csv_pump(st, (const char*)ray_data(b), got, off == 0);
        ray_release(b);
        off += got;
        if (bad || got < want || (st->info_only && st->frozen)) break;
    }
    q_io_stream_close(s);
    return bad;
}

/* the memory driver slices at the SAME bufsz the file driver reads at: `chunks` and the lambda
 * target's `chunk`rows misc are q-observable, so the same bytes must batch the same either way */
static ray_t* csv_run_mem(csv_st* st, const char* p, int64_t n) {
    int64_t off = 0;
    ray_t* bad = NULL;
    for (;;) {
        int64_t want = csv_want(st, off);
        int64_t got = n - off < want ? n - off : want;
        bad = csv_pump(st, p + off, got, off == 0);
        off += got;
        if (bad || got < want || (st->info_only && st->frozen)) break;
    }
    return bad;
}

/* the list-of-lines shape is JOIN-with-newline-then-parse, never one element per record: a quoted
 * field spanning two elements rejoins before the carry ever sees it */
static ray_t* csv_run_lines(csv_st* st, ray_t* x) {
    int64_t n = q_count(x), total = n ? n - 1 : 0;
    ray_t** e = (ray_t**)ray_data(x);
    const char* ep;
    int64_t el;
    for (int64_t i = 0; i < n; i++) {
        if (!q_str_text_bytes(e[i], &ep, &el)) return q_err(QE_TYPE);
        total += el;
    }
    char* buf = (char*)malloc((size_t)total + 1);
    if (!buf) return q_err(QE_OOM);
    int64_t at = 0;
    for (int64_t i = 0; i < n; i++) {
        q_str_text_bytes(e[i], &ep, &el);
        if (i) buf[at++] = '\n';
        memcpy(buf + at, ep, (size_t)el);
        at += el;
    }
    ray_t* bad = csv_run_mem(st, buf, total);
    free(buf);
    return bad;
}

/* THE SOURCE LAW: a symbol is a PATH, text is CONTENT.  No sniffing - the caller's
 * type states which, so `:x.csv can never be read as one line of CSV nor "a,b" as a filename.  A symbol is a
 * RESOURCE, not a file: which transport serves it is the seam's business, never the decoder's. */
static ray_t* csv_run(csv_st* st, ray_t* src) {
    const char* p;
    int64_t n;
    ray_t* bad;
    if (!src) return q_err(QE_TYPE);
    if (src->type == -RAY_SYM) bad = csv_run_res(st, src);
    else if (q_str_text_bytes(src, &p, &n)) bad = csv_run_mem(st, p, n);
    else if (src->type == RAY_LIST) bad = csv_run_lines(st, src);
    else return q_err(QE_TYPE);
    return bad ? bad : csv_finish(st);
}

/* ---- results --------------------------------------------------------------- */

static ray_t* csv_summary(csv_st* st) {
    ray_t* td = q_loader_types_dict(st->knames, st->kchars, st->nkept);
    if (!td || RAY_IS_ERR(td)) return td ? td : q_err(QE_OOM);
    ray_t* iv = q_loader_syms(st->ign, st->nign);
    if (RAY_IS_ERR(iv)) { ray_release(td); return iv; }
    return q_loader_summary(st->rows_total, st->rej_total, st->batches, iv, td);
}

/* ---- the natives ----------------------------------------------------------- */

static void csv_init(csv_st* st) {
    memset(st, 0, sizeof *st);
    st->delim = ',';
    st->quote = st->esc = '"';
    st->header = -1;
    st->sample = CSV_DEF_SAMPLE;
    st->bufsz = CSV_DEF_BUFFER;
    st->scan_fs = 1;                               /* byte 0 of the file IS a field start (codex P1) */
    st->row_line = 1;
}

static ray_t* csv_arg_val(ray_t* x) {
    return (x && x->type != RAY_NULL) ? x : NULL;  /* :: and elided read as default */
}

/* .csv.c.read[file;target;types;opts] */
static ray_t* csv_read_fn(ray_t** args, int64_t n) {
    if (n != 4) return q_err(QE_RANK);
    csv_st st;
    csv_init(&st);
    ray_t* ty = csv_arg_val(args[2]);
    if (ty && ty->type != RAY_CHARV && ty->type != -RAY_CHARV && ty->type != RAY_DICT)
        return q_err(QE_TYPE);
    st.types_arg = ty;
    ray_t* bad = q_loader_sink_open(&st.sink, csv_arg_val(args[1]));
    if (!bad) bad = csv_opts(&st, csv_arg_val(args[3]));
    if (!bad) bad = csv_run(&st, args[0]);
    ray_t* result = NULL;
    if (!bad) {
        if (st.sink.kind == 0) result = csv_flush_tbl(&st);
        else {
            /* flush the tail — a zero-row file still delivers its schema once, and a
             * lambda still receives a trailing all-rejected batch's errData */
            if (st.pend > 0 || st.batches == 0 ||
                (st.sink.kind == 2 && st.rej_total > st.rej_flushed)) bad = csv_emit(&st);
            if (!bad) result = csv_summary(&st);
        }
    }
    if (!bad && result && !RAY_IS_ERR(result) && st.store_rej) {
        /* one load, one audit: the stored table is REPLACED, empty on a clean load;
         * the name lands like any q assignment (q_env_set re-roots through `\d`) */
        ray_t* rt = csv_rejects_tbl(&st, 0);
        if (!rt || RAY_IS_ERR(rt)) bad = rt ? rt : q_err(QE_OOM);
        else {
            int64_t nm = st.rej_name ? st.rej_name : ray_sym_intern_runtime("reject_errors", 13);
            ray_err_t e = q_env_set(nm, rt);
            ray_release(rt);
            if (e) bad = q_env_err(e);
        }
        if (bad) {
            ray_release(result);
            result = NULL;
        }
    }
    csv_free(&st);
    return bad ? bad : result;
}

/* .csv.c.info[file;opts] */
static ray_t* csv_info_fn(ray_t** args, int64_t n) {
    if (n != 2) return q_err(QE_RANK);
    csv_st st;
    csv_init(&st);
    st.info_only = 1;
    ray_t* bad = csv_opts(&st, csv_arg_val(args[1]));
    if (!bad) bad = csv_run(&st, args[0]);
    ray_t* result = bad ? bad : q_loader_types_dict(st.names, st.ctypes, st.ncols);
    csv_free(&st);
    return result;
}

ray_t* q_csv_read_table(ray_t* src, char delim) {
    csv_st st;
    csv_init(&st);
    if (delim) { st.delim = delim; st.delim_explicit = 1; }
    ray_t* bad = csv_run(&st, src);
    ray_t* out = bad ? bad : csv_flush_tbl(&st);
    csv_free(&st);
    return out;
}

static void csv_bind_fn(const char* name, int rank, ray_vary_fn fn) {
    ray_t* f = ray_fn_vary(name, RAY_FN_NONE, fn);
    q_env_bind_native(name, f, rank);
    ray_release(f);
}

void q_csv_register(void) {
    csv_bind_fn(".csv.c.read", 4, csv_read_fn);
    csv_bind_fn(".csv.c.info", 2, csv_info_fn);
}
