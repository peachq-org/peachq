/* q_table — the table family's own seam.  The public table surface (verbs,
 * q_table_flatten/row_at/at/map_cols) is declared in q_registry.h and
 * q_registry_internal.h; what follows is the shared machinery the family's
 * three files (q_table.c, q_insert.c, q_setops.c) build their verbs from.
 *
 * Container knowledge lives in the apply module's family lifts and here — a
 * verb body below the seam never re-derives row identity or column assembly. */
#ifndef QLANG_OPS_Q_TABLE_H
#define QLANG_OPS_Q_TABLE_H

#include "rayforce.h"

/* THE grouping home: first-occurrence row grouping over the FIRST ncmp
 * columns.  Fills gid[nrows] with each row's group id and rep[ngroups] with
 * each group's first row; returns the group count, -1 on failure.
 * Dense-hashed through agg_group_keys when every compared column qualifies,
 * the key columns' self-Find otherwise — `group`, `xgroup` and row dedup share it. */
int64_t q_table_row_groups(ray_t* t, int64_t ncmp, int64_t* gid, int64_t* rep);

/* The distinct keys of an attributed vector read off its index (set-attribute.md:128-130): typed as v, in
 * first-occurrence order, exactly the scan's bytes; *rows (owned) is each key's first row, for `group`.  NULL
 * when v carries no key set the fronts will vouch for — the caller keeps the scan.  Borrows v. */
ray_t* q_attr_index_keys(ray_t* v, ray_t** rows);

/* Per-column boxed accumulators into a table named by the sym ids `names`, each
 * run through `collapse` (borrows, owned result — q_list_collapse's contract).
 * CONSUMES every accs[c] — an entry that IS an error propagates as the result —
 * so a caller never unwinds by hand. */
ray_t* q_table_cols_from_accs(const int64_t* names, ray_t** accs, int64_t nc, ray_t* (*collapse)(ray_t*));

/* n copies of `a` as a column (broadcast): an atom run collapses, a dict is one ITEM per copy, never a row. */
ray_t* q_table_bcast_col(ray_t* a, int64_t n);

/* Whether v is ONE item of column col, the per-column rule a record probe and a positional row are read under
 * (ref/find.md:106, ref/join.md:192): 1 an item (an atom, a dict for a table column, a value no deeper than a
 * general column's items), 0 a run, -1 undecided (an empty general column has no item rank). */
int q_table_is_cell(ray_t* col, ray_t* v);

/* Column index of name id in t, or -1. */
int64_t q_table_col_index(ray_t* t, int64_t nm);

/* Resolve a table operand that may be BY NAME (-RAY_SYM naming a global):
 * returns the borrowed target and sets *sym_out to the name id, or -1 for
 * by-value.  NULL => not a table. */
ray_t* q_table_operand(ray_t* y, int64_t* sym_out);
/* The result r (consumed) of a verb over that operand: by value r itself, by name r written back through the
 * handle and the name y answered.  An error r passes through and writes nothing. */
ray_t* q_table_operand_set(ray_t* y, int64_t sym, ray_t* r);

/* THE payload shape law: normalize an insert/upsert/Join payload y against a
 * FLAT target schema into an owned plain table of new rows.  Two laws only:
 * insert (ref/insert.md) is column-major on a square list and refuses absent
 * columns; Join — and upsert/`,:`/.[x;();,;y], its spellings — is row-major
 * under the ref/join.md:192 implicit-enlist rank rule and null-fills absent
 * columns. */
enum { Q_ROWS_INSERT, Q_ROWS_JOIN };
ray_t* q_table_rows_normalize(ray_t* flat, ray_t* y, int law);

/* THE column strictness law (insert's, ref/insert.md:85; owner ruling 2026-09-13 int<->long): the normalized
 * rows re-made with each column cast to the target's — an enum column coerces the payload into its domain — or
 * 'type, before any write.  A 0-row payload passes.  Owned. */
ray_t* q_table_rows_typed(ray_t* flat, ray_t* rows);

/* Append normalized rows to a FLAT table: per-column base concat behind the
 * q-level guards (0-row untyped columns adopt the payload's types).  `strict`
 * is the row law of insert, upsert, `,:` and keyed Join (q_table_rows_typed);
 * 0 is plain `,` on an unkeyed table, where a column whose types differ is
 * joined as lists (ref/join.md:33 — a mixed column).  `exclusive` is the
 * caller's word that it holds the only reference to `flat` (it parked the
 * name's binding, the q_env_take pattern): the columns may then grow in place,
 * and the result is `flat` itself, retained.  0 = today's copy, whatever the
 * refcounts say. */
ray_t* q_table_append(ray_t* flat, ray_t* rows, int exclusive, int strict);

#endif
