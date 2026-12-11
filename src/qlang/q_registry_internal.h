// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_registry_internal.h — INTERNAL shared surface of the q_registry.c split
 * (2026-07-14).  These symbols were file-local statics in the monolith; they
 * are exported ONLY so the sibling .c files of the split can keep calling
 * them.  NOT public API — do not include outside src/qlang.
 *
 * Two blocks:
 *   1. REGISTRY ENTRYPOINTS — wrapper bodies living in q_wrap_*.c, referenced
 *      ONLY as manifest build recipes: the Q_OPS[] rows (q_ops.c) carry these
 *      function pointers in their QR_FN* recipes, and q_registry.c's generic
 *      build_wrapper binds them into immutable fn-values (or init/teardown-
 *      managed singletons).  Do not re-staticize (that would move the bodies
 *      back into the monolith); new wrapper => declare it here, define it in
 *      the domain file, point a QR_FN* manifest row at it.
 *   2. SHARED HELPERS — called from sibling files beyond the registry
 *      builders (the defining file typically calls them too); each line
 *      names the consumers.  This block IS the split's lateral-dependency
 *      map: a new cross-file caller means updating the "used by" note (and
 *      asking whether the helper is homed in the right domain file). */
#ifndef Q_REGISTRY_INTERNAL_H
#define Q_REGISTRY_INTERNAL_H
#include "qlang/q_registry.h"
#include "qlang/q_ops.h"
#include "qlang/base/q_type.h"   /* the type + null axes home — re-exported to ops/ */
#include "qlang/q_prim.h"      /* the value primitives — re-exported to ops/ */

/* ===== 1. REGISTRY ENTRYPOINTS — q_registry.c builders only ============= */

/* ---- defined in ops/q_agg.c ---- */
ray_t* q_sums_wrap(ray_t* x);
ray_t* q_prds_wrap(ray_t* x);
ray_t* q_maxs_wrap(ray_t* x);
ray_t* q_mins_wrap(ray_t* x);
ray_t* q_avgs_wrap(ray_t* x);
ray_t* q_first_wrap(ray_t* x);
ray_t* q_last_wrap(ray_t* x);
ray_t* q_prd_wrap(ray_t* x);
ray_t* q_wavg_wrap(ray_t* x, ray_t* y);
ray_t* q_msum_wrap(ray_t* n, ray_t* x);
ray_t* q_mmax_wrap(ray_t* n, ray_t* x);
ray_t* q_mmin_wrap(ray_t* n, ray_t* x);
ray_t* q_mcount_wrap(ray_t* n, ray_t* x);
ray_t* q_mdev_wrap(ray_t* n, ray_t* x);
ray_t* q_ema_wrap(ray_t* a, ray_t* x);
ray_t* q_sum_wrap(ray_t* x);
ray_t* q_avg_wrap(ray_t* x);
/* the aggregate value f of each run of the vector x (lens: i64 run lengths) -> the owned per-run answers, a LIST of
 * atoms or the typed vector they collapse to; NULL where f has no run kernel for x, and the caller applies f run by
 * run */
ray_t* q_agg_runs(ray_t* f, ray_t* x, ray_t* lens);
ray_t* q_max_wrap(ray_t* x);
ray_t* q_min_wrap(ray_t* x);
ray_t* q_sqrt_wrap(ray_t* x);
ray_t* q_agg_mid(ray_t* x);                                   /* used by: builtins (.Q.c.mid, q.q's med) */
ray_t* q_all_wrap(ray_t* x);
ray_t* q_any_wrap(ray_t* x);

/* ---- defined in ops/q_math.c (float-matrix verbs) ---- */
ray_t* q_mmu_wrap(ray_t* x, ray_t* y);                        /* matrix multiply / dot product — used by: math, dollar */
ray_t* q_inv_wrap(ray_t* x);                                  /* matrix inverse (LU, partial pivoting) */
ray_t* q_lsq_wrap(ray_t* x, ray_t* y);                        /* least squares (normal equations, Cholesky) */
enum { QMMU_BAD = -1, QMMU_RAGGED = -2 };                     /* RAGGED is mmu-shaped: mmu owns its 'length */
int q_mmu_class(ray_t* v, int64_t* first);                    /* 0 vec, 1 matrix, else QMMU_*; *first = count(-first) — used by: dollar */
int q_math_numeric_matrix(ray_t* v);                           /* a list of numeric vectors, float or not — used by: bang */

/* ---- defined in ops/q_null.c ---- */
ray_t* q_null_wrap(ray_t* x);

/* ---- defined in io/q_io_filetext.c, io/q_io_filebinary.c, io/q_kapi.c ---- */
ray_t* q_io_filetext_wrap(ray_t* x, ray_t* y);
ray_t* q_io_filebinary_wrap(ray_t* x, ray_t* y);
ray_t* q_dl_wrap(ray_t* x, ray_t* y);                         /* `2:` Dynamic Load */
ray_t* q_dl1_wrap(ray_t* x);                                  /* `2::` */

/* ---- defined in ops/q_sys.c ---- */
ray_t* q_setenv_wrap(ray_t* x, ray_t* y);
ray_t* q_getenv_wrap(ray_t* x);
ray_t* q_exit_wrap(ray_t* x);

/* ---- defined in ops/q_str.c ---- */
ray_t* q_like_wrap(ray_t* x, ray_t* pattern);
ray_t* q_ss_wrap(ray_t* s, ray_t* p);

/* ---- defined in ops/q_join.c ---- */
ray_t* q_lj_wrap(ray_t* x, ray_t* y);
ray_t* q_ljf_wrap(ray_t* x, ray_t* y);
ray_t* q_ij_wrap(ray_t* x, ray_t* y);
ray_t* q_ijf_wrap(ray_t* x, ray_t* y);
ray_t* q_pj_wrap(ray_t* x, ray_t* y);
ray_t* q_uj_wrap(ray_t* x, ray_t* y);
ray_t* q_ujf_wrap(ray_t* x, ray_t* y);
ray_t* q_asof_wrap(ray_t* t, ray_t* d);

/* ---- defined in ops/q_takedrop.c ---- */
ray_t* q_drop_wrap(ray_t* n, ray_t* list);                    /* also shared: index (splice) */
ray_t* q_cut_wrap(ray_t* n, ray_t* x);
ray_t* q_rotate_wrap(ray_t* n, ray_t* x);

/* ---- defined in ops/q_sort.c ---- */
ray_t* q_iasc_wrap(ray_t* x);
ray_t* q_idesc_wrap(ray_t* x);
ray_t* q_xbar_wrap(ray_t* bucket, ray_t* col);

/* ---- defined in ops/q_list.c ---- */
ray_t* q_xprev_wrap(ray_t* nx, ray_t* x);
ray_t* q_fills_wrap(ray_t* x);
ray_t* q_where_wrap(ray_t* x);

/* ---- defined in ops/q_rand.c ---- */
ray_t* q_roll_wrap(ray_t* x, ray_t* y);

/* ---- defined in ops/q_search.c ---- */
ray_t* q_within_wrap(ray_t* x, ray_t* y);
ray_t* q_in_wrap(ray_t* x, ray_t* y);
/* May needle y reach the typed domain x under Find's type law (ref/find.md:42)?  The one gate `?`, `in` and
 * `except` share; x a typed vector or atom other than STR, y any value (a general list is admitted item by item). */
int q_search_admits(ray_t* x, ray_t* y);
ray_t* q_bin_wrap(ray_t* x, ray_t* y);
/* Table bin on aj's grouped search: per row of the probe columns pc (one vector per column of table x, in x's
 * order, each of its column's type) the row of x bin answers, binr's under fwd, -1 for none.  Owned I64 vector or
 * owned error. */
ray_t* q_join_asof_rows(ray_t* x, ray_t* const* pc, int fwd);
ray_t* q_binr_wrap(ray_t* x, ray_t* y);

/* ---- defined in ops/q_time.c ---- */
ray_t* q_ltime_wrap(ray_t* x);
ray_t* q_gtime_wrap(ray_t* x);

/* ---- defined in ops/q_math.c ---- */
ray_t* q_sin_wrap(ray_t* x);
ray_t* q_cos_wrap(ray_t* x);
ray_t* q_tan_wrap(ray_t* x);
ray_t* q_asin_wrap(ray_t* x);
ray_t* q_acos_wrap(ray_t* x);
ray_t* q_atan_wrap(ray_t* x);
ray_t* q_floor_wrap(ray_t* x);
ray_t* q_signum_wrap(ray_t* x);
ray_t* q_ceiling_wrap(ray_t* x);
ray_t* q_xexp_wrap(ray_t* x, ray_t* y);
ray_t* q_div_wrap(ray_t* x, ray_t* y);
ray_t* q_mod_wrap(ray_t* x, ray_t* y);
double q_math_round_mod(double x, double y);
ray_t* q_xlog_wrap(ray_t* x, ray_t* y);
ray_t* q_eq_wrap(ray_t* a, ray_t* b);
ray_t* q_ne_wrap(ray_t* a, ray_t* b);
ray_t* q_neg_wrap(ray_t* x);
ray_t* q_abs_wrap(ray_t* x);
ray_t* q_not_wrap(ray_t* x);
ray_t* q_reciprocal_wrap(ray_t* x);

/* ---- defined in ops/q_table.c ---- */
ray_t* q_keys_wrap(ray_t* x);
ray_t* q_fkeys_wrap(ray_t* x);
ray_t* q_xkey_wrap(ray_t* x, ray_t* y);
ray_t* q_group_wrap(ray_t* x);
ray_t* q_ungroup_wrap(ray_t* x);

/* ---- defined in ops/q_insert.c ---- */
ray_t* q_insert_wrap(ray_t* x, ray_t* y);
ray_t* q_upsert_wrap(ray_t* x, ray_t* y);

/* ---- defined in ops/q_setops.c ---- */
ray_t* q_distinct_wrap(ray_t* x);
/* distinct's uniques of a list x, uncollapsed, with gid[count x] each item's unique: `group`'s keys (group.md:10) */
ray_t* q_setops_uniques(ray_t* x, int64_t* gid);
ray_t* q_union_wrap(ray_t* x, ray_t* y);
ray_t* q_inter_wrap(ray_t* x, ray_t* y);
ray_t* q_except_wrap(ray_t* x, ray_t* y);
ray_t* q_cross_wrap(ray_t* x, ray_t* y);

/* ---- defined in q_env.c (the name-facing pair) ---- */
ray_t* q_key_wrap(ray_t* x);

/* ===== 2. SHARED HELPERS — the lateral-dependency map =================== */

/* ---- defined in q_registry.c ---- */
int64_t q_name_dedup(int64_t sym_id, const int64_t* previous, int64_t n_previous);/* used by: funsql, parse */
ray_t* q_registry_lookup_name(const char* s, size_t n, q_valence_t valence);/* used by: builtins, fmt, parse, agg */
bool q_registry_provenance(const ray_t* value, q_provenance_t* out);/* used by: fmt, join */

/* ---- defined in ops/q_agg.c ---- */
double q_velem_f(ray_t* x, int64_t i, int* isnull);           /* used by: list */
int q_vec_is_float(ray_t* x);                                 /* used by: list */
int q_vec_is_num(ray_t* x);                                   /* used by: list */

/* ---- defined in q_handles.c ---- */
ray_t* q_hopen_wrap(ray_t* x);                                /* used by: apply, registry */
ray_t* q_hclose_wrap(ray_t* x);                               /* used by: apply, registry */
ray_t* q_hopen_grade_wrap(ray_t* x);                         /* `<:`: hopen, or iasc of a list naming no connection */
ray_t* q_hclose_grade_wrap(ray_t* x);                        /* `>:`: hclose an atom, else idesc */

/* ---- defined in io/q_io.c (the byte core itself is io/q_io.h) ---- */
ray_t* q_hsym_wrap(ray_t* x);                                 /* used by: bang, registry */
ray_t* q_read0_wrap(ray_t* x);                                /* used by: builtins, registry */
ray_t* q_read1_wrap(ray_t* x);                                /* used by: builtins, registry */
ray_t* q_hdel_wrap(ray_t* x);                                 /* used by: builtins, registry */

/* ---- defined in ops/q_str.c ---- */
ray_t* q_ssr_wrap(ray_t** args, int64_t n);                   /* used by: builtins, registry */
/* q_str_split_lines: declared in q_prim.h (the load path reads a file as lines too) */

/* ---- defined in ops/q_vs_sv.c ---- */
ray_t* q_vs_wrap(ray_t* x, ray_t* y);
ray_t* q_sv_wrap(ray_t* x, ray_t* y);

/* ---- defined in ops/q_join.c ---- */
ray_t* qj_table_gather_idx(ray_t* t, const int64_t* idx, int64_t n);/* used by: table, list */
ray_t* q_join_table_upsert(ray_t* x, ray_t* y, int exclusive);/* THE value row-append home; used by: insert (upsert spelling).
                                                                 exclusive = the caller holds x's ONLY ref (a parked name) */
ray_t* q_raze_wrap(ray_t* x);
ray_t* q_join_wrap(ray_t* x, ray_t* y);                       /* also shared: index (splice, dict insert), setops (cross, union) */
ray_t* q_join_gen_item(ray_t* x, int64_t i);                      /* used by: setops */
int64_t q_join_gen_len(ray_t* x);                                 /* used by: setops */

/* ---- defined in ops/q_attr.c ---- */
ray_t* q_attr_wrap(ray_t* x);                                 /* used by: bang, registry */
ray_t* q_attr_set_dispatch(ray_t* n, ray_t* vec);               /* used by: takedrop (`#`'s set-attribute arm) */
bool   q_attr_set_admits(ray_t* x, ray_t* y);                   /* `#`'s classifier: is x#y the set-attribute form? */
ray_t* q_attr_stamp_sorted(ray_t* x);                         /* used by: builtins (.Q.c.sorted) */
ray_t* q_attr_stamp_parted(ray_t* x);                         /* used by: builtins (.Q.c.parted) */
ray_t* q_sort_asc_values(ray_t* x);                           /* used by: builtins (.Q.c.asc) */
ray_t* q_sort_desc_values(ray_t* x);                          /* used by: builtins (.Q.c.desc) */
bool   q_sort_non_descending(ray_t* x, int64_t from, int64_t n); /* used by: attr — items x[from..from+n) under the ordering law */
int    q_sort_cmp(ray_t* a, ray_t* b);                         /* used by: search — THE ordering law, -1/0/1 */
ray_t* q_attr_append_keep(char lx, int64_t nx, ray_t* idx, ray_t* r); /* used by: join, table, index; x's letter + length +
                                                                 OWNED detached block (or NULL); CONSUMES idx and r */
ray_t* q_attr_index_clone(ray_t* x);                          /* used by: join, table — the copy path's owned block for the law */
char   q_attr_write_hold(ray_t* x, int64_t row, ray_t** held);   /* used by: index — exclusive x, before a write */
ray_t* q_attr_write_keep(char l, ray_t* held, ray_t* x, int64_t row); /* used by: index — after it; CONSUMES both */
ray_t* q_attr_regroup(ray_t* x);                              /* used by: index — g rebuilt after a bulk write */
/* q_attr_letter / q_attr_set_letter: declared in q_registry.h — used by: fmt, tests */

/* ---- defined in ops/q_takedrop.c ---- */
ray_t* q_take_wrap(ray_t* n, ray_t* list);                    /* used by: ops, registry, index */

/* ---- defined in ops/q_list.c ---- */
ray_t* q_list_collapse(ray_t* l);                             /* also declared in q_registry.h (env-safe public reach) — used by: eval, builtins, fmt, json, wire, agg, dollar, io, join, list, math, table, index */
/* q_typed_empty_like: declared in q_registry.h (env-safe reach) — used by: index, apply */
ray_t* q_til_wrap(ray_t* x);                                  /* used by: registry, table */
ray_t* q_fill_wrap(ray_t* x, ray_t* y);                       /* used by: registry, agg, join */

/* ---- defined in ops/q_math.c ---- */
ray_t* q_min2_wrap(ray_t* a, ray_t* b);                       /* used by: ops, registry */
ray_t* q_max2_wrap(ray_t* a, ray_t* b);                       /* used by: ops, registry */
/* q_match_rec / q_match_wrap: declared in q_prim.h (env-safe reach) */

/* ---- defined in ops/q_table.c ---- */
ray_t* q_flip_wrap(ray_t* x);                                 /* used by: registry, list, math */
ray_t* q_table_to_dict(ray_t* x);                             /* used by: index, search, funsql */
ray_t* q_table_flatten(ray_t* y);                             /* used by: bang, join */
ray_t* q_table_dict_vals(ray_t* d, int* owned);               /* used by: list */

/* ---- defined in q_env.c ---- */
ray_t* q_setg_wrap(ray_t* x, ray_t* y);                       /* used by: dotz, lower, registry */

/* Verb bodies must not touch the environment — name resolution/binding is
 * the evaluator's (and bootstrap's) domain.  Legitimate owners and the
 * grandfathered ops/ offenders define Q_OPS_ENV_GRANDFATHER (dated one-line
 * reason at the define) before including this header.  The env/eval headers
 * are pre-included so their declarations precede the poison. */
#ifndef Q_OPS_ENV_GRANDFATHER
#include "lang/env.h"
#include "lang/eval.h"
#pragma GCC poison ray_env_get ray_env_set ray_env_bind ray_env_bind_flat ray_env_resolve
#endif

#endif
