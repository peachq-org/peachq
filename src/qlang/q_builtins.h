// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#ifndef Q_BUILTINS_H
#define Q_BUILTINS_H
#include <rayforce.h>
/* Register q's own builtins into the current rayforce env (call once, after
 * the runtime is created).  Starts with `parse`; grows into q's verb table. */
void q_builtins_register(void);

/* q `string x` — cast-to-string (sym bare, atoms via the base formatter,
 * vectors/lists map element-wise).  Exposed as THE q cell formatter so
 * 0: Prepare Text renders cells through the same single home. */
ray_t* q_string_fn(ray_t* x);

/* q `parse` / `md5` / `.Q.btoa` verb implementations — exported so the q_bang.c
 * internal-fn aliases (`-5!`->parse, `-15!`->md5, `-32!`->.Q.btoa) route to the
 * SAME STABLE C single home the keyword is bound to, rather than the mutable env
 * value (so a user `parse:{…}` rebind cannot break `-5!`; kdb keeps `-N!` as the
 * primitive underneath the keyword). */
ray_t* q_parse_builtin_fn(ray_t* x);
ray_t* q_tokens_fn(ray_t* x);   /* `-4!` */
ray_t* q_md5_fn(ray_t* x);
ray_t* q_dotq_btoa_fn(ray_t* x);
ray_t* q_dotq_atob_fn(ray_t* x);
ray_t* q_dotq_gz_fn(ray_t** args, int64_t argc);

/* `-14!` quote escape: one CSV cell through 0:'s Save-Text quote rule
 * (ops/q_io_filetext.c; file-text.md embrace-on-delimiter/newline, '"' doubled). */
ray_t* q_io_filetext_csv_quote(ray_t* x);

/* The string-verb bodies (ops/q_str.c): env-bound by q_builtins_register. */
ray_t* q_upper_fn(ray_t* x);
ray_t* q_lower_fn(ray_t* x);
ray_t* q_trim_fn(ray_t* x);
ray_t* q_ltrim_fn(ray_t* x);
ray_t* q_rtrim_fn(ray_t* x);

/* q `.Q.sha1` — SHA-1 digest of a string/byte vector as a 20-byte bytestream.
 * Exported so the `-33!` bang alias routes to this same stable C single home
 * (kdb keeps `-33!` as the SHA-1 primitive; `.Q.sha1` is the utility twin). */
ray_t* q_dotq_sha1_fn(ray_t* x);

/* q `count x` as a VALUE (the verb's body): provider carriers answer through the
 * provider, lazy values stay lazy.  The int64 accessor is q_count (q_count.h). */
ray_t* q_count_fn(ray_t* x);

/* Type letter of one value as `.Q.ty`/`meta` see it — the type-fact kernel
 * kept here; ops/q_dotq.c and ops/q_table.c consume it. */
char q_ty_char(ray_t* x);

/* The .Q introspection surface (ops/q_dotq.c): bound by q_builtins_register. */
ray_t* q_dotq_ty_fn(ray_t* x);
ray_t* q_dotq_qt_fn(ray_t* x);
ray_t* q_dotq_s_fn(ray_t* x);
ray_t* q_dotq_S_fn(ray_t** args, int64_t nargs);
ray_t* q_dotq_cells_fn(ray_t* x);
ray_t* q_dotq_ops_fn(ray_t** args, int64_t nargs);
ray_t* q_dotq_zblocks_fn(ray_t** args, int64_t nargs);
ray_t* q_dotq_asks_fn(ray_t** args, int64_t nargs);
ray_t* q_dotq_rp_fn(ray_t* x);
ray_t* q_dotq_mp_fn(ray_t* x);
ray_t* q_dotq_beside_fn(ray_t* x);
ray_t* q_dotq_module_fn(ray_t* x);
ray_t* q_dotq_plat_fn(ray_t** args, int64_t nargs);
ray_t* q_dotq_gc_fn(ray_t** args, int64_t nargs);

/* Is x a FUNCTION value — the 100h-112h band?  `\f`/`\v` partition a namespace
 * on it.  Lives beside the `type` verb: classifying a function carrier is the
 * apply module's answer, so this cannot sit on the type axis in base/. */
int q_type_is_fn(ray_t* x);

/* The q type NUMBER itself (the `type` verb's answer): >= 100 for function
 * values, the raw tag otherwise.  The ordering law keys functions on it. */
int8_t q_builtins_type_num(ray_t* x);
#endif /* Q_BUILTINS_H */
