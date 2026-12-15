/* q_tok — THE single string->value scanner home (temporal + guid).  Both
 * text entrances share it: the code parser's literals (q_tok_literal, called
 * from q_parse.c's scan_num_literal) and `$` Tok's
 * whole-string parses (q_dollar_tok).  The two grammars stay DISTINCT — Tok
 * accepts separator/packed forms the literal syntax refuses — but the code
 * lives in one file over one calendar (q_calendar.c) so a format never grows
 * a second copy. */
#ifndef Q_TOK_H
#define Q_TOK_H

#include <stddef.h>
#include <stdint.h>
#include "rayforce.h"   /* ray_t — q_tok() returns a constructed value */

/* The same blank trim for a single Tok and a column of symbol spellings. */
static inline void q_tok_trim(const char** p, size_t* len) {
    while (*len && **p == ' ') { (*p)++; (*len)--; }
    while (*len && (*p)[*len - 1] == ' ') (*len)--;
}

/* THE Tok entry (ref/tok.md): parse string p[0..len) as a value of the tag
 * type.  Owns the whole contract ONCE: leading/trailing blanks trimmed;
 * unparseable / out-of-domain -> typed null, never an error.  Covers every
 * designator letter (numerics, bool, byte-hex, sym, guid, temporals); shape
 * distribution over lists stays with the caller ($: q_dollar_tok). */
ray_t* q_tok(int8_t tag, const char* p, size_t len);

/* One scanned literal magnitude (the parser's element).  Q_TOK_EL_MONTH carries
 * BOTH the month payload (.i) and its float twin (.f): bare `2000.01` is the
 * float, only a trailing `m` reads the payload.  Q_TOK_EL_DT carries its days (.f) and its ns stamp (.i).
 * `sep`: written with a D or T separator; `clocked`: and a colon after it.  `letter`: the word's type letter.
 * `neg`: written with a sign; `narrow`: read only by its own family's reader (an exponent float, a clock ending in `:`). */
typedef enum { Q_TOK_EL_INT, Q_TOK_EL_FLOAT, Q_TOK_EL_NULL, Q_TOK_EL_PINF, Q_TOK_EL_NINF, Q_TOK_EL_DATE, Q_TOK_EL_TIME,
               Q_TOK_EL_TS, Q_TOK_EL_MONTH, Q_TOK_EL_MINUTE, Q_TOK_EL_SECOND, Q_TOK_EL_TIMESPAN,
               Q_TOK_EL_DT } q_tok_el_kind;
typedef struct { q_tok_el_kind kind; int64_t i; double f; int forces_float, sep, clocked, neg, narrow, at /* source offset */; char letter; } q_tok_el;

/* True iff src[p] starts a number-like word: a digit, or a sign or point before one (`-0x0a` starts none: bytes are
 * unsigned).  Whether a sign or point there IS glued to a noun is the scanner's question. */
int q_tok_word_starts(const char* src, int p);

/* The end of the number-like word at src[p]: character classes only, whatever it reads as. */
int q_tok_word(const char* src, int p);

/* The magnitude of the word at src[*p]: 1 with *p past it, at its type letter if it has one; 0 when the word reads as
 * nothing.  Then that letter. */
int q_tok_magnitude(const char* src, int* p, q_tok_el* out);
void q_tok_type_letter(const char* src, int* p, char* letter, const q_tok_el* last);

/* Scan ONE whole literal (atom or strand of any length, type letter included) at src[*p]: the OWNED value, *p past
 * it; or NULL with *p at the refused word and *bad the length of the text the caller signals (`'0Wd`). */
ray_t* q_tok_literal(const char* src, int* p, int* bad);

/* True iff src[p] starts a byte word (a digit then `x`; only "0x…" reads as one).  The scanner's sign-glue
 * and strand rules use it to keep byte literals out of numeric strands
 * (`1 0x0a` is noun-noun juxtaposition, never a vector). */
int q_tok_byte_lit_starts(const char* src, int p);

/* Tok string scanners (ref/tok.md), shared by "D"$/"M"$/"T"$/"U"$/"V"$/"N"$/
 * "P"$/"Z"$/"G"$: each returns 1 and fills its payload on a shape match, 0
 * otherwise (the Tok caller yields the typed null — never an error).
 * Grammars and derivations are documented at each definition. */
int q_tok_date(const char* p, size_t len, int64_t* y, int64_t* m, int64_t* d);
/* `\z` / -z: 0 = mm/dd/yyyy, 1 = dd/mm/yyyy, for the slash day-order forms only */
void q_tok_date_order_set(int v);
int q_tok_date_order(void);
int q_tok_month(const char* p, size_t len, int64_t* months);   /* months since 2000.01 */
/* q's clock reader for a minute, second, time or timespan `type`, the one a clock literal of that type and its `$`
 * cast use: the unsigned text H…H:… -> 1 and its value in the type's unit, before the 32-bit wrap the literal and the
 * cast apply, else 0 */
int q_tok_clock(int8_t type, const char* p, size_t len, int64_t* v);
int q_tok_timespan_ns(const char* p, size_t len, int64_t* ns);
int q_tok_tod_ns(const char* p, size_t len, int64_t* ns);    /* "P"$'s time of day: HH:MM:SS[.f{1,9}] */
int q_tok_ts(const char* p, size_t len, int64_t* out);
int q_tok_uuid(const char* p, size_t len, uint8_t out[16]);
int q_tok_ipv4(const char* p, size_t len, uint32_t* out);   /* dotted-quad -> BE int */
/* "0W"/"-0W" -> +1/-1, else 0: the infinity text (owner ruling 2026-11-21); w = 'w' spells z's float-backed 0w */
int q_tok_inf_sign(const char* p, size_t len, char w);

#endif /* Q_TOK_H */
