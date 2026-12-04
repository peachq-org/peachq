/* q_parse — parse one line of q source into a rayforce ray_t AST.
 *
 * Ported from kparser (Apache-2.0): the recursive-descent scanner/parser
 * control flow is kept; the value layer emits ray_t instead of K structs.
 */
#ifndef Q_PARSE_H
#define Q_PARSE_H

#include <rayforce.h>
#include <stddef.h>
#include <stdint.h>

/* Parse q source into a ray_t AST tree.
 *
 * Returns a ray_t owned by the caller (release with ray_release), or a
 * RAY_ERROR on malformed input.  A statement sequence of one collapses to
 * that single expression; two or more become a (`;; ...) list.
 *
 * Requires an initialised rayforce runtime (symbol interning). */
ray_t* q_parse(const char* src);
ray_t* q_parse_at(const char* src, ray_t** pos);   /* + the statement's OWNED caret table (node; offset) i64 pairs */
/* q_parse_at for a statement the view seam reads: a leading `name::e` stays a name even when name is reserved */
ray_t* q_parse_statement(const char* src, ray_t** pos);

/* Everything a parse reads besides its text, OWNED: (\classic; the registry sealed; the live `.q`).  Two parses of one
 * text agree under states that match (~); a namespace someone holds never changes, so the held `.q` stays as it was. */
ray_t* q_parse_state(void);

/* `(.X.e; "text")` application tree (`q` -> `value`) — the language-handler
 * dispatch q_parse applies to a `<letter>)` prefix, shared with the char-atom
 * apply arm (`"g" "4"`). */
ray_t* q_parse_lang_tree(char letter, const char* p, int64_t n);

/* Test probe (test/q_qsql_normalize.c): scan `src` as a bare clause phrase in
 * scan-context `ctx`, normalized to the `verb` slot shape.  Not on any runtime
 * path.  Returns OWNED. */
ray_t* q_qsql_normalize_probe(const char* src, int ctx, int verb);

/* True iff the statement's RESULT is an assignment's — the q console prints
 * nothing for `a:5` (a sequence checks its own LAST statement; a nested `;[…]` block is never silent).
 * Consulted by the REPL/qdoc/remote-eval before printing. */
int q_parse_is_assign(const ray_t* ast);

/* Fill the top-level `;`-headed statement list's C-NULL slots (empty
 * statements) with empty general lists, IN PLACE: kdb `parse ";"` is
 * (;;();()).  ONLY for trees handed out as DATA (the q `parse` builtin and
 * its TSV harness) — the eval path keeps the raw C-NULL slots, which encode
 * "no-op statement, no output".  No-op on any other tree shape. */
void q_ast_fill_empty_stmts(ray_t* ast);

/* THE assignment-target classifier both parser and evaluator ask; PATTERN is kdb 4.1's (basics/pattern.md). */
typedef enum { Q_TARGET_NONE, Q_TARGET_NAME, Q_TARGET_INDEX, Q_TARGET_PATTERN } q_assign_target_t;
q_assign_target_t q_parse_assign_target(const ray_t* lhs);

/* THE assignment-head classifier, on a node's head VALUE: `:` assigns, identity `::` assigns the global, and a unary
 * primitive below kdb code 20 (`+:` … `.:`) assigns through its glyph, whose dyadic value and row it hands back
 * (borrowed; either out may be NULL); `<>:` `<=:` `>=:`, which have no unary value, keep their marked symbol.
 * The control words `if` `do` `while` stay symbols and are no head here. */
typedef enum { Q_HEAD_NONE, Q_HEAD_ASSIGN, Q_HEAD_GLOBAL, Q_HEAD_THROUGH } q_assign_head_t;
struct q_op;
q_assign_head_t q_parse_assign_head(const ray_t* h, ray_t** op, const struct q_op** row);

/* True iff h is the statement-sequence HEAD — the char ";" (-10h), not a
 * symbol.  THE one test; q_eval's head dispatch and the parser both ask it. */
int q_parse_is_seq_head(const ray_t* h);

/* `-4!x`: src[0..n) (NUL-terminated at n) cut at the scanner's token boundaries into a list of char vectors;
 * the blanks and comments between them are tokens too, so the pieces raze back to the input. */
ray_t* q_parse_tokens(const char* src, int64_t n);

/* The scanner's view of one statement's text as it grows a line at a time: whether it ends inside a string or text
 * literal.  Start zeroed and feed each piece (n bytes, not NUL-terminated) once, so the cost stays linear.  The first
 * piece takes the text intake: a `\` command or a non-q `<letter>)` is opaque and never open.  A scan error leaves the
 * statement's own parse to report. */
typedef struct { int in_string, in_literal /* the open fence length */, opaque, fed; } q_parse_open_t;
void q_parse_open_feed(q_parse_open_t *st, const char *piece, size_t n);

/* q_parse_at's intake of src[0..n): the bytes of its `<letter>)` prefixes; *opaque: the rest is a `\` or not q. */
size_t q_parse_intake(const char *src, size_t n, int *opaque);

#endif /* Q_PARSE_H */
