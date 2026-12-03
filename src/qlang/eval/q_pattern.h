/* q_pattern — THE pattern matcher (basics/pattern.md): names, the null pattern, constants, and list, dictionary,
 * table, operator (`!`, flip) and filter patterns, a type check being the filter whose function names a type, read
 * off the parser's own target trees.  Assignment, the pattern conditional (q_eval.c) and lambda entry
 * (q_eval_apply.c) all match here and commit only a whole match. */
#ifndef Q_PATTERN_H
#define Q_PATTERN_H

#include <rayforce.h>
#include <stdint.h>

/* is every node of this target tree a pattern?  An application (`a b`, `a+b`, `a[0]`) is not. */
int q_pattern_supported(ray_t* pat);

typedef void (*q_pattern_name_fn)(int64_t sym, void* ctx);
void q_pattern_names(ray_t* pat, q_pattern_name_fn visit, void* ctx);

/* every filter's function expression, `f` of `p:f` and `:f`: code the evaluator runs, so its names are scoped */
typedef void (*q_pattern_expr_fn)(ray_t* expr, void* ctx);
void q_pattern_filters(ray_t* pat, q_pattern_expr_fn visit, void* ctx);

/* the name node a signature slot's argument is known by — the pattern itself, or the name its filters wrap — else
 * NULL.  Borrowed. */
ray_t* q_pattern_slot_name(ray_t* pat);

/* Match v against a pattern, appending one (name sym atom; value) pair per name to the general list *binds and
 * writing nothing.  Answers the OWNED matched value — v, with what the filters made of its parts — else the owned
 * 'match / 'length / 'type or filter error.  pat, v borrowed. */
ray_t* q_pattern_collect(ray_t* pat, ray_t* v, ray_t** binds);

#endif /* Q_PATTERN_H */
