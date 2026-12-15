/* q_dollar — the single C home for the q `$` verb: one generic entry matching
 * the q public API plus typed specializations for reuse (the q_bang pattern).
 *
 * Reuse mandate (THE q-layer conversion entry points): q-semantics work that
 * needs a conversion MUST call q_dollar_cast with a rayfall type tag rather
 * than growing its own conversion — the only sanctioned exception is a
 * profiled hot path with a specialized SIMD/vectorized kernel (base arith.c's
 * as_i64/as_f64 atom coercions are that carve-out).  Which tag a MIXED-TYPE
 * pair should land on is a separate law, q_type_common (q_type.h). */
#ifndef Q_DOLLAR_H
#define Q_DOLLAR_H

#include <rayforce.h>
#include <stdint.h>
#include <math.h>

/* The `$` verb.  Borrowed operands; returns an OWNED value or error. */
ray_t* q_dollar(ray_t* x, ray_t* y);

/* Resolve a q cast/Tok designator value to a rayfall type tag.  Accepts a sym
 * name (`long`float`int`short`boolean`real`symbol...), a single-char string
 * ("j" "f" "i" "h" "b" "e" "s"; upper-case = Tok), or a short atom holding the
 * kdb type number (positive = cast, negative = Tok per ref/tok.md — the
 * rayfall tags already equal the kdb numbers).  The null symbol ` is Tok "S".
 * *is_tok is set to 1 for Tok (string-parse) designators.  *is_identity (may be
 * NULL) is set to 1 for the `0h`/`"*"` Identity designators (cast.md:40).
 * Returns 0 (RAY_LIST — never a valid target) for unknown/identity/deferred. */
int8_t q_cast_designator(ray_t* t, int* is_tok, int* is_identity);

/* a symbol `$` reads as a cast target or a temporal component (`year`mm`dd`hh`uu`ss`week), never an enum domain */
int q_dollar_names_field(ray_t* t);

/* THE one place a float becomes an integer of tag's width (tag a positive
 * integer or int-backed temporal tag): half away from zero
 * ("j"$-2.5 is -3, IsItQ on q 5.0.20260723; ref/div.md:24), and past tag's
 * range, ±inf included, its ±0W (`long$0w is 0W, ref/cast.md; qcheck
 * t/review.q:3 needs "j"$1e300 -> 0W).  Not for a NaN.  Inline: compute
 * lanes read it per element, and with tag constant a 32-bit target converts as
 * an int32, which x86-64-v2 vectorises. */
static inline int64_t q_dollar_float_lane(int8_t tag, double v) {
    int64_t w = 0;
    ray_type_inf(tag, true, &w);
    double r = round(v);
    return r >= (double)w ? w : r <= -(double)w ? -w : w <= INT32_MAX ? (int32_t)r : (int64_t)r;
}

/* Convert x to the tag type with q semantics: a boxed list distributes per
 * element (collapsed); a float reaches an integer or int-backed temporal
 * through q_dollar_float_lane; symbol target is identity on syms and refuses a string (Tok is q_dollar_tok); "c"$
 * packs an int list into one string; an empty general list becomes the typed
 * empty.  Typed vectors are cast WHOLE.  Returns owned; 'type when x has no conversion to tag. */
ray_t* q_dollar_cast(int8_t tag, ray_t* x);

/* Parse string(s) to the tag type (kdb Tok, ref/tok.md).  Leading/trailing
 * blanks are trimmed; unparseable or out-of-range parses yield the TYPED NULL
 * (never an error).  Recursion stops at strings, not atoms: boxed lists and
 * string columns distribute; a non-string leaf is a 'type error.  Owned. */
ray_t* q_dollar_tok(int8_t tag, ray_t* x);

/* q `w$s` pad (ref/pad.md): left-justify s in |w| spaces (w<0 right-justifies),
 * truncating longer strings.  Strings are the units: lists, dicts and string
 * columns distribute; a non-string leaf is a 'type error.  Returns owned. */
ray_t* q_dollar_pad(int64_t w, ray_t* x);

/* Enumerate `x$y` (sym lhs naming a domain list) — 'nyi: no enum domains. */
ray_t* q_dollar_enum(ray_t* x, ray_t* y);

/* `$` as matrix multiply / dot product: both operands f64 vectors or
 * rectangular lists of f64 vectors (delegates to the `mmu` keyword's home). */
ray_t* q_dollar_mmu(ray_t* x, ray_t* y);

#endif /* Q_DOLLAR_H */
