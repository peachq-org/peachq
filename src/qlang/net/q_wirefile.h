/* q_wirefile — the kdb wire grammar as it is spelled ON DISK, beside q_wire.c
 * which speaks the same grammar over a socket.  Shape A is byte-for-byte the
 * -9! payload behind a two-byte header, so it routes through q_wire_read_obj:
 * one grammar, two transports.  The "kxzipped" container is NOT here — it wraps
 * bytes, not values, so io/q_io.h resolves it away before this file sees any.
 * Layout, provenance and the clean-room position: docs/2026-07-27-kdb-ondisk-format.md. */
#ifndef Q_WIREFILE_H
#define Q_WIREFILE_H

#include <rayforce.h>
#include <stddef.h>
#include <stdint.h>

/* `get `:file` — read a kdb+ data file.  NULL when x is not a `:path symbol
 * atom, so the caller falls through.  Else an owned value or a RAY_ERROR:
 *   'io absent/unreadable/a directory opened as a file; 'type not a kdb+ data
 *   file or a folder without .d (ref/get.md); 'corrupt recognised magic with
 *   inconsistent lengths; 'nyi a layout a later stage reads. */
ray_t* q_wirefile_read(ray_t* x);

/* `` `:file set y `` / `` `:dir/ set t `` — write a kdb+ data file.  NULL when
 * x is not a `:path symbol atom, so the caller falls through.  Else the owned
 * `:path handle (kdb returns nam) or a RAY_ERROR.  A flat write is shape B for
 * fixed-width simple vectors, shape A otherwise — kdb's own choice, and what
 * makes it byte-identical to a file kdb wrote.  A trailing slash splays: per-
 * column flat files, sym columns AUTO-ENUMERATED against `dom` (NULL = the
 * table dir's parent, `.Q.en`'s geography; naming it is the peachq 2-item-`set`
 * API extension), nested char via the `#` companion, `.d` written last.
 * `.z.zd` (or the explicit zip triple, lbs >= 0) compresses data files; the
 * domain file NEVER compresses (KX's own concurrency retreat, kb page). */
ray_t* q_wirefile_write(ray_t* x, ray_t* y);
ray_t* q_wirefile_write_zip(ray_t* x, ray_t* y, int lbs, int alg, int lvl);

/* The flat-append kernel behind ALL THREE append doors (`:f upsert y,
 * .[`:f;();,;y], file-handle apply): in-place on a plain shape-B vector file,
 * a plain 64-bit enum column and a plain shape-A general list (the log-file record append),
 * read-`,`-rewrite otherwise (container state preserved), write-if-absent.
 * q_wirefile_append takes the file symbol and returns it (or an error), a directory handle going to the
 * splay append (q_wirefile_splay_append); the _path form borrows a file handle fd and a RAY_STR path and answers NULL on success. */
ray_t* q_wirefile_append(ray_t* x, ray_t* y);
ray_t* q_wirefile_append_path(ray_t* pathstr, ray_t* y, int fd);
ray_t* q_wirefile_write_splay(ray_t* dirsym, ray_t* domsym, ray_t* y,
                              int lbs, int alg, int lvl);
/* `(dir;dic) set t` (ref/get.md:200-205): each column under dic's triple for its name, else the null symbol's, else `.z.zd`. */
ray_t* q_wirefile_write_splay_dic(ray_t* dirsym, ray_t* dic, ray_t* y);

/* Rows y appended to the splayed table in directory x (with or without its slash) under the row law `law`
 * (ops/q_table.h Q_ROWS_INSERT / Q_ROWS_JOIN), all or none: every column is checked before anything is written, and
 * a failure part-way puts back what was written, as far as the file system lets it.  `s#` stays while the column is
 * still sorted; no other letter is proven true after it, so each is dropped.  A missing or empty directory is written
 * as `set` writes it when `create` (upsert, ref/upsert.md:32), else 'io (insert: kdb sets first, owner 2026-11-15).
 * NULL on success with *before the old row count and *added the rows written; else an owned error. */
ray_t* q_wirefile_splay_append(ray_t* x, ray_t* y, int law, int create, int64_t* before, int64_t* added);

/* Amend on a file handle, args as `@`/`.` take them (n 3 or 4): the file read, amended, written back as `set` writes
 * it (a nested splay column as the splay writer does).  `@[`:d/;`c;f]` (with or without the slash) is that amend of
 * the one column file `:d/c` — `.d` included; the other files are untouched.  An error from the amend writes
 * nothing; a write that fails part-way puts the old bytes back as far as the file system lets it.  Answers x, or an
 * owned error. */
ray_t* q_wirefile_amend(ray_t** args, int64_t n, int dot);

/* The domain-append primitive filepath Enum Extend (`:d?y) and the splay writer share: intern
 * symv's symbols into the domain FILE under its lock (append-only, new names only, positions
 * never rewritten; a compressed file refuses a new name).  *positions (may be NULL) receives the
 * owned i64 domain positions of symv's cells.  NULL on success. */
ray_t* q_wirefile_domain_extend(ray_t* dompathstr, ray_t* symv, ray_t** positions);

/* ---- the splay authority's window on the format (io/q_splay.h) ---------- */

/* One column file's HEADER, no payload read.  `tag` is the element tag (0 when
 * only a decode can tell: a kxzip container, a shape-A non-vector); `count` is
 * the row count (-1 unknown; a shape-A general list's int32; an unattributed column's from its length); `mappable` marks a fixed-width uncompressed
 * simple vector, or a 64-bit enum, whose elements start at byte `payload` (16, or 4096 behind a shape-D page). */
typedef struct {
    int8_t  tag;
    uint8_t disk_attr;
    uint8_t nested;
    uint8_t anymap;        /* type 77: slots into `<col>#`; nested is set too, tag is 0 */
    uint8_t is_enum;
    uint8_t zipped;
    uint8_t mappable;
    uint16_t payload;
    int64_t count;
    char    layout;        /* 'B' or 'D', for q_wirefile_parted_adopt */
    uint64_t tail;         /* a mappable file's bytes after its elements: a p# column's index trailer */
    char    domain[256];   /* enum domain name, else "" */
} q_wf_colhdr;

/* v's pending p# index (q_attr_parted_pending) adopted from `tail`, what its file holds after the elements, or the
 * letter dropped when that is no p# trailer.  layout 'B'/'C'/'D' as at the definition; w the width on disk. */
void q_wirefile_parted_adopt(ray_t* v, const uint8_t* tail, size_t len, char layout, uint8_t w);

/* Probe `pathstr` (owned by caller, RAY_STR).  Set exact for splay columns to count a populated zero-count list. NULL on success with *out
 * filled; else an owned error: 'io unreadable, 'type unrecognized magic or
 * tag, 'corrupt inconsistent lengths, 'nyi recognized-but-deferred layouts. */
ray_t* q_wirefile_probe(ray_t* pathstr, q_wf_colhdr* out, int exact);

/* Rows [lo, lo+n) of the column *h describes, read alone; NULL = no row address, read it whole (see the definition). */
ray_t* q_wirefile_read_rows(ray_t* pathstr, const q_wf_colhdr* h, int64_t lo, int64_t n);

/* Does the file (or the kxzip container's plaintext) open with a kdb data header?  Never true of q
 * source text: no UTF-8 byte is fd-ff. */
int q_wirefile_is_data(const char* path);

/* Read ONE column file (nesting/compression resolve away; an enum column
 * reads ENUM-NATIVE as a 20h vector naming its domain — resolution is lazy
 * through the env, 2026-08-22 plan). */
ray_t* q_wirefile_read_column(ray_t* pathstr);

#endif /* Q_WIREFILE_H */
