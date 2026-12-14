/* q_type — THE q-side type-axis home: lane accessors and predicates the q layer
 * needs beyond the base's (as_i64/as_f64/is_numeric_or_temporal and the arith
 * result-type lattice stay in lang/internal.h, unfrozen since #677), the
 * tag<->char map, and the mixed-pair result-type matrix. */
#ifndef QLANG_Q_TYPE_H
#define QLANG_Q_TYPE_H

#include <rayforce.h>
#include <stdint.h>

/* The q-facing spelling of the base as_i64, which owns every integer lane the
 * int-backed temporals included; it exists so a qlang caller reads an atom's
 * payload without pulling in lang/internal.h. DATETIME is f64-backed — read it
 * via as_f64, never here. Nulls are the caller's to test before the read. */
int64_t q_type_as_i64(ray_t* x);

/* Bool atom — the lane predicate, so bool's b->i promotion is a named lane
 * test, not an inline type probe in a verb wrapper. */
int q_type_is_bool(ray_t* x);

/* Numeric-family lane predicates over a raw TAG (vector or atom): "is this the
 * float family" / "is this any numeric family". Tag-shaped rather than value-
 * shaped because their callers compare two operands' families (`in`'s mixed-
 * family rule, `^` fill's result-type lattice) before touching a payload. */
int q_type_is_float_tag(int8_t t);
int q_type_is_num_tag(int8_t t);

/* The one pair a typed lane takes across a type difference: int and long, either way.  An insert casts the
 * payload column across it (owner ruling 2026-09-13) and Find reaches across it (owner ruling 2026-09-15) — the
 * same pair, one owner.  Vector or atom tags. */
int q_type_widens(int8_t a, int8_t b);

/* Vector tag -> kdb type name ("long"/"symbol"/...) or NULL (list/physical
 * STR); total over the value band. */
const char* q_type_qname(int8_t t);

/* THE single tag -> type-char map (ref/dotq.md `.Q.ty`, `meta`'s `t` column).
 * Absolute or negative tag; 0 for tags with no char.  Lowercase = the element
 * char; `.Q.ty` uppercases it for an atom or a list led by a vector. */
char q_type_char(int8_t tag);

/* The reverse map: lowercase type char -> vector tag, 0 for no such char
 * (typed-parameter signatures; the caller applies the case rule). */
int8_t q_type_of_char(char c);

/* The reverse of q_type_qname: kdb type name (len bytes, unterminated) -> vector tag, 0 for no such name. */
int8_t q_type_of_qname(const char* nm, size_t len);

/* THE q result-type law for a mixed-type pair — what TYPE the result carries
 * (`d&j` -> d), per the "Domain and range" matrix in ref/lesser.md.  Takes
 * VECTOR-form tags; 0 = the pair has no result type (the guid and symbol rows),
 * which every caller must reject.  O(1); q_type_init must have run. */
int8_t q_type_common(int8_t a, int8_t b);

/* A monadic verb's published "domain and range" row read at one tag: `row` is the page's 18 range letters in the
 * domain order b g x h i j e f c s p m d z n u v t.  Answers the range letter, '.' where the page refuses the type,
 * 0 for a tag off that axis (a list, a dict). */
char q_type_row(const char* row, int8_t tag);

/* The tag `a` is cast to before it compares with `b`, 0 = as it stands (basics/comparison.md:78-87,132). */
int8_t q_type_cmp_as(int8_t a, int8_t b);

/* Every comparison refuses m vs z/n/u/v/t and d vs n/u/v/t, either order (basics/comparison.md:78-87). */
int q_type_cmp_refuses(int8_t a, int8_t b);

/* The type of x-x for two items of vector tag t (ref/subtract.md's diagonal): the ints up to int and an absolute
 * date or month count in int, a timestamp in timespan, a datetime in float, the rest in themselves; 0 = no
 * difference (guid, char, symbol). */
int8_t q_type_diff(int8_t t);

/* Bakes the published matrix into its tag-indexed form.  Idempotent, depends on
 * nothing but compile-time constants; called from q_registry_init so it is done
 * before any verb can run. */
void q_type_init(void);

/* Int-index width in bytes for tag t (8/4/2/1), 0 = not an int index. */
int q_type_int_index_width(int8_t t);

/* The empty typed vector of tag (sym vectors need their width ctor). */
ray_t* q_type_empty(int8_t tag);

/* The ELEMENT tag of a value — an atom's own tag, a vector's negated one;
 * 0 for every other shape, which has no single element type to name. */
int8_t q_type_elem_tag(ray_t* x);

/* Strict int/float lane admission (cast-or-fail; typed nulls pass as
 * sentinels): 1 + *out on success, 0 on refusal. */
int q_type_strict_i64(ray_t* x, int64_t* out);
int q_type_strict_f64(ray_t* x, double* out);

/* The count slot (take, drop, til, roll): the strict set plus a bool atom (0/1). */
int q_type_count_i64(ray_t* x, int64_t* out);

/* Throwing gate for terminal sites: NULL on success, else the bare 'type. */
ray_t* q_type_i64_or_err(ray_t* x, int64_t* out, const char* what);

/* Int atom/vector facts (I64/I32/I16) and their reads. */
int q_type_is_int_atom(ray_t* x);
int q_type_is_int_vec(ray_t* x);
int64_t q_type_ivec_get(ray_t* v, int64_t i);
int64_t q_type_iatom_val(ray_t* x);

/* True iff x is a table — the row-collection shape the row-wise verbs ask for. */
int q_type_is_table(ray_t* x);

/* True iff y is a keyed table: a RAY_DICT whose keys AND values are tables. */
int q_type_is_keyed(ray_t* y);

/* A plain key!value dict (a dict that is NOT a keyed table). */
int q_type_is_plain_dict(ray_t* x);

/* A general list led by a dict: the rows a table stores for a table-valued column (it collapses back to that table
 * only when the dicts share keys — q_list_collapse decides). */
int q_type_is_row_list(ray_t* x);

/* any dictionary, keyed table included (entries-axis laws) */
int q_type_is_dict(ray_t* x);

/* column the dense group core (agg_group_keys) can read as an int64/str key */
int q_type_is_dense_group_col(ray_t* c);

/* The physical STR atom lane (string-C3): rank-wise a char LIST, not a scalar. */
int q_type_is_str_atom(ray_t* x);

/* a q-visible CHAR atom (-10h).  Where a verb's doc says "a string", this is
 * the shape to refuse: q does not promote an atom to a 1-item list. */
int q_type_is_char_atom(ray_t* x);

/* a SYMBOL atom (-11h) — the twin of q_type_is_str_atom */
int q_type_is_sym_atom(ray_t* x);

/* The rank axis (q_index_is_nested / q_index_any_nested_item) lives at the
 * element-read home, ops/q_index.h — both probes read items through
 * q_index_elem_at. */

/* THE iteration domain — what pairs one-for-one with a value's ITEMS.  A table
 * joins the collections here ("the items of a table are its rows", ref/count.md);
 * the INDEX law, reading a table as an axis pair, keeps its own is_coll. */
int q_type_is_iter(ray_t* v);

/* the generic empty list `()`: no items, so no item type to infer from */
int q_type_is_empty_list(ray_t* x);

/* q treats the null symbol ` AS null (base sym-0 is the empty symbol); the
 * element form is ray_vec_is_null with that same reading restored for RAY_SYM. */
int q_type_is_null_sym(ray_t* x);
int q_type_vec_is_null(ray_t* x, int64_t i);

/* kx's projection HOLE — an elided argument: 101h, payload 0xff on the wire (the identity `(::)` is 0x00), `::`
 * in display.  A second ARENA singleton on the null tag, so retain/release are no-ops and only its address tells. */
extern ray_t q_hole_obj;
#define Q_HOLE_OBJ   (&q_hole_obj)
#define Q_IS_HOLE(p) ((p) == Q_HOLE_OBJ)
/* either null-tag singleton: 101h, `::` in a list, nothing at the console and "" from .Q.s (owner 2026-09-30) */
#define Q_IS_GENERIC_NULL(p) (RAY_IS_NULL(p) || Q_IS_HOLE(p))

/* Is this atom its type's ±infinity (0W / -0W / ±0w)?  RAY_ATOM_IS_NULL's twin
 * at the far end of the lane; 0 for the types the docs pin no infinity for. */
int q_type_is_inf(ray_t* x);

/* THE coordinate mark — the shared reading of the 16 aux bytes a table/dict block zero-inits: a KIND byte at aux[0]
 * and the coordinate sym the block was flipped from at aux[8..15].  It is what separates a POINTER from data of the
 * same shape (`!` builds `cols!`:dir/` as ordinary data), so recognition is never a shape test: io/q_splay.c marks a
 * mapped RAY_TABLE, io/q_provider.c a provider RAY_DICT, and the kinds are distinct so one reading serves both. */
enum { Q_COORD_SPLAY = 1, Q_COORD_SPLAY_UNRESOLVED = 2, Q_COORD_PROVIDER = 3, Q_COORD_SPLAY_DEFERRED = 4 };
void    q_type_coord_mark(ray_t* x, uint8_t kind, int64_t sym);
uint8_t q_type_coord_kind(ray_t* x);
int64_t q_type_coord_sym(ray_t* x);


/* SPECULATIVE (stage A4): the mapped-list mark (mem/heap.h RAY_LIST_MAPMARK).  _mark stamps an owned, freshly read
 * general list with its column's kdb type (77, or 77+t) and passes it through, errors untouched; _type answers that
 * type, or 0 for a list that is not the block the reader made. */
#define Q_TYPE_ANYMAP 77   /* the mark's value for an anymap; 77+t is a nested column of t vectors; 0 is never stored */
ray_t* q_type_mapped_mark(ray_t* x, uint8_t ktype);
uint8_t q_type_mapped_type(ray_t* x);

#endif /* QLANG_Q_TYPE_H */
