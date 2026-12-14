/* q_io — THE byte core: what a path is, a file's size, its bytes, and how
 * bytes are written.  One clamp law, one mkdir law, one kxzip home.  Every read
 * reaches its transport — the filesystem, an s3:// object, an https:// resource —
 * through one choke point of three operations: size, ranged read and list.
 * Schemes name transports; containers are DETECTED: a path component named
 * `.zip`, `.tar`, `.tar.gz` or `.tgz` that is a FILE is an archive walked into,
 * one that is a directory a folder.  An archive is read over the same three
 * operations, so it works over every transport, and inside another archive. */
#ifndef Q_IO_H
#define Q_IO_H

#include <rayforce.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>   /* ssize_t */
#include <fcntl.h>

/* No descriptor this engine opens is inherited by a `system` or `\q` child (kx 2010.09.08, 3.5 release notes): every
 * raw open in io/ and net/ carries O_CLOEXEC, and every stdio open comes through q_io_fopen. */
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT   /* msvcrt's spelling */
#endif
FILE* q_io_fopen(const char* path, const char* mode);

/* Sym-or-string -> OWNED RAY_STR path; a SYM must carry the file symbol's ':'
 * (stripped), a string may.  NULL otherwise: 'type, or fall through.  A string
 * is taken as a RAW PATH, so a verb whose q surface is a file SYMBOL (hdel,
 * get, set) tests -RAY_SYM itself before asking. */
ray_t* q_io_file_path(ray_t* x);
/* A module's path: how many bytes of its file f[0..n), the `.q` or a folder module's `/init.q` dropped.  `::rest`
 * is rest under the path of the module being loaded (ref/dotq.md#rp-resolve-path), `.`/`..` folded by spelling;
 * outside a module the prefix is simply removed.  OWNED RAY_STR, NULL when p opens with no `::`. */
size_t q_io_module_stem(const char* f, size_t n);
ray_t* q_io_module_path(const char* p, size_t n);
/* The module file `use` is loading (a sym, 0 = none): set, the previous answered.  _loading_path is _module_path
 * with a plain script standing in when no module loads: where a dotted `use` name counts from. */
int64_t q_io_module(int64_t file);
ray_t* q_io_loading_path(const char* p, size_t n);
/* A PATH operand: the file symbol with or without its colon, or a text path.  Only for verbs whose domain
 * has no NAME form (read0/read1/0:/1:/hcount) — the get/set/`load`/`save` verbs keep q_io_file_path, where
 * the colon is what tells a file from a global (ref/get.md). */
ray_t* q_io_path_operand(ray_t* x);

/* the absolute '/'-separated spelling of an EXISTING path into abs[cap]: canonical on POSIX (realpath — symlinks
 * resolved), lexical on Windows (_fullpath resolves no junction); 0 when it will not resolve or fit */
int q_io_abs_path(const char* path, char* abs, size_t cap);
/* as q_io_abs_path, for n bytes of a path that need not exist (lexical: joined to the cwd); 0 when it will not fit */
int q_io_abs_spelling(const char* path, size_t n, char* abs, size_t cap);
/* is this spelling a relative path that never steps up — lexically under the current directory? */
int q_io_path_inside(const char* path, size_t n);
/* THE restricted path rule (basics/cmdline.md:380, ref/eval.md:61), the one predicate every local file door asks: NULL
 * when no restriction stands or the canonical path is the current directory or below it, else an owned 'access naming
 * the path.  _lend admits paths below `root` (rn bytes) too when it is spelled inside the current directory, on this
 * thread, until it is lent NULL. */
ray_t* q_io_guard(const char* path, size_t n);
void   q_io_guard_lend(const char* root, size_t rn);
/* the rule for a write: blocked mode (-b on a remote handle, reval) refuses every one, else q_io_guard
 * (ref/eval.md:61, basics/cmdline.md:63) */
ray_t* q_io_guard_write(const char* path, size_t n);
/* hdel, a tree delete and hopen of a file or fifo are refused outright under restricted or blocked mode, and on every
 * handle, the console's included, in a process started -u 1 or -b (basics/cmdline.md:64-65,381-384; owner Q2) */
int    q_io_locked(void);

/* How big the file IS as a long, 'io when it is not there: a kxzip container
 * answers with its ORIGINAL file's length (ref/hcount.md), one that will not
 * decode with its own; an archive member its uncompressed size. */
ray_t* q_io_file_size(ray_t* pathstr);

/* `key` of a path: the sorted names in the directory (an s3:// prefix), () when
 * nothing is there, NULL when it names a file (an archive member included). */
ray_t* q_io_list(ray_t* pathstr);

/* read0/read1/`0:`'s `(file;offset[;length])`.  NULL with *path OWNED and
 * *want -1 for the length-less form; else *path is released and an owned
 * 'type/'domain comes back.  `clamp` takes an out-of-range offset/length as a
 * request for what IS there — `0:` where the read verbs signal 'domain. */
ray_t* q_io_file_triple(ray_t* fsym, ray_t* offv, ray_t* wantv, int clamp,
                        ray_t** path, int64_t* off, int64_t* want);

/* OWNED RAY_BYTE_ONLY of `want` bytes from `off` (want < 0 = to EOF, both
 * clamped: a short read is not an error).  A kxzip container is resolved away
 * and `off` addresses the plaintext (ref/read1.md § Compression); *zipped,
 * when asked, says whether one was. */
ray_t* q_io_read_slice(ray_t* pathstr, int64_t off, int64_t want, int* zipped);

/* THE range/EOF law, defined once for every transport: an offset past EOF reads nothing, a length past EOF is a short read,
 * want < 0 is to EOF.  *off is clamped in place; the return is what to take. */
int64_t q_io_clamp(int64_t size, int64_t* off, int64_t want);

/* THE resource-read seam beneath read0/read1: an `http(s)://` path reads over
 * HTTP, a scheme DuckDB's httpfs speaks (gcs:// hf:// …) through
 * `.duckdb.i.read1` by name (restricted → 'access; the whole object, sliced here),
 * anything else through the byte reader (an archive member and an s3:// object included),
 * under q_io_read_slice's contract unchanged.
 * q_io_resource_chunkable is what a DECODER asks instead of naming a transport
 * — 0 means repeated ranged pulls are not cheap, so fetch once and slice.  Both
 * take a q_io_file_path result (no leading ':'). */
ray_t* q_io_resource_read(ray_t* pathstr, int64_t off, int64_t want);
int q_io_resource_chunkable(ray_t* pathstr);

/* Does this `:…` resource decode to a table by its recognised final suffix (a
 * text format's under a `.gz`)?  NULL = no, and the caller falls back to q's own
 * object load; else an OWNED table, or an owned error for a resource claimed and
 * not decodable.  An archive is read as its one entry: several are 'type naming
 * them. */
ray_t* q_io_resource_table(ray_t* fsym);

/* A select whose source is a `.parquet` resource (q_io_parquet_named) belongs to the parquet door, which runs what it
 * can inside DuckDB: `args` are the select's own and, last, a dict of what its names mean to the caller.
 * NULL = the door left the select to q, which then reads the resource whole (q_io_resource_table). */
int    q_io_parquet_named(ray_t* fsym);
ray_t* q_io_parquet_select(ray_t** args, int64_t n);
/* The columns (meta 0) or the meta (meta 1) of a `.parquet` resource, from the view its door keeps and with no row read.
 * NULL = not a `.parquet` resource: the caller decodes its table (q_io_resource_table). */
ray_t* q_io_parquet_shape(ray_t* fsym, int meta);

/* Does the name end `.gz` — the table doors' compression='auto' (DuckDB's)? */
int q_io_gz_named(ray_t* pathstr);

/* ---- forward streams ---- */

/* Bytes handed over in order: an archive member as it inflates, a gzip file's text, a range of a file.  `next`
 * gives up to `want` bytes from `pos` into out (*got 0 only at the end, never a short read before it); `seekable`
 * says a forward skip is free, else skipping reads.  Every error is owned; after one the stream is only closed. */
typedef struct q_io_stream q_io_stream_t;
struct q_io_stream {
    ray_t*  (*next)(q_io_stream_t* s, uint8_t* out, size_t want, size_t* got);
    void    (*free)(q_io_stream_t* s);
    int     seekable;
    int64_t pos;
};

/* OWNED bytes [off, off+want) (want < 0 = to the end), from where the stream stands forward: an offset behind
 * it is 'domain.  A short read is the end. */
ray_t* q_io_stream_slice(q_io_stream_t* s, int64_t off, int64_t want);
void   q_io_stream_close(q_io_stream_t* s);

/* The stored bytes [base, base+limit) of a path, read in ranges (limit < 0 = to the end); NULL on OOM. */
q_io_stream_t* q_io_range_stream(ray_t* pathstr, int64_t base, int64_t limit);
/* The first `limit` bytes of `inner`, which it now owns; NULL on OOM (inner closed). */
q_io_stream_t* q_io_window_stream(q_io_stream_t* inner, int64_t limit);
/* `inner`'s gzip members inflated back to back (RFC 1952: a concatenation is ONE file), owning inner.  A member
 * that will not inflate or check, or input ending inside one, is 'corrupt. */
ray_t* q_io_gunzip_stream(q_io_stream_t* inner, q_io_stream_t** out);

/* An archive's own bytes as stored, wherever it lives (inside another archive included). */
ray_t* q_io_stored_size(ray_t* pathstr);
ray_t* q_io_stored_read(ray_t* pathstr, int64_t off, int64_t want);

/* 'domain naming the archive and the member it does not hold. */
ray_t* q_io_no_member(ray_t* arch, const char* m, size_t mn);

/* Is the path an archive member, whose bytes only come forward?  hopen streams one and .Q.fs loops over it. */
int q_io_is_member(ray_t* pathstr);
/* .Q.c.member: q_io_is_member of a path operand, as a boolean. */
ray_t* q_io_member_fn(ray_t* x);
/* A member's bytes forward, from the start; *s NULL when the path is no archive member. */
ray_t* q_io_member_stream(ray_t* pathstr, q_io_stream_t** s);

/* The table doors' bytes: the resource's bytes forward, its gzip members inflated when `gzip`. */
ray_t* q_io_resource_stream(ray_t* pathstr, int gzip, q_io_stream_t** s);

/* Is x the file-symbol shape (a nonempty `:…` sym atom)?  The ONE home for
 * the name-vs-path spelling — `set`'s env half asks it too. */
int q_io_is_fsym(ray_t* x);

/* Does file symbol x name a local directory: a trailing slash, or a directory there now?  A `:pq:` coordinate never does. */
int q_io_names_dir(ray_t* x);

/* The directory file symbol x names as a path, its slash on and the n bytes of `leaf` after it: owned, or NULL. */
ray_t* q_io_dir_path(ray_t* x, const char* leaf, size_t n);

/* The handle sym of the folder the n bytes of handle text sp name, its trailing slash on, or -1. */
int64_t q_io_slashed(const char* sp, size_t n);

/* `@[x;`;:;y]`: y set to the folder file symbol x names, its slash on once (dbmaint.q add1table's `` ` sv x,` ``);
 * x, or the error. */
ray_t* q_io_set_dir(ray_t* x, ray_t* y);

/* `set`'s file half — every path-shaped target (q_env.c's q_setg_wrap keeps
 * only name-vs-path).  Owns the on-disk-format classification: flat file,
 * the 4-item compression form, the (dir;sympath) domain overload; a
 * trailing-slash dir routes inside the writer.  Owned result. */
ray_t* q_io_set(ray_t* x, ray_t* y);

/* Create `path`'s missing parent directories — both file-creating doors promise
 * them (ref/file-text.md Save Text, ref/hopen.md).  q_io_write_all writes n
 * bytes over that law: NULL on success, else an owned 'access/'io. */
void q_io_mkdir_parents(const char* path, size_t n);
ray_t* q_io_write_all(ray_t* pathstr, const void* bytes, size_t n);

/* bind .fs.c.rmtree, the native `.fs` wraps as .fs.rmtree (`.pq.load_natives`fs) */
void q_io_fs_register(void);

/* THE fwrite: n bytes through a bounded stack buffer, so a mapped-on-touch source (a compressed splay region)
 * faults in the memcpy and the syscall never meets an unmapped page.  0, or -1 on a short write. */
int q_io_fwrite(FILE* fp, const void* bytes, size_t n);

/* A malloc'd name beside `path` that no other writer, process or thread, stages under (TorQ runs three wdbs on one
 * splay), for a replace-by-rename; NULL on OOM. */
char* q_io_stage_name(const char* path);

/* `path` cut (or grown) to len bytes in place: NULL, or an owned 'io. */
ray_t* q_io_truncate(const char* path, int64_t len);
/* Truncate without releasing an append lock. Returns 0 or -1 with errno set. */
int q_io_truncate_fd(int fd, int64_t len);

/* THE descriptor write: all n bytes, retrying short writes and EINTR (a fifo or a large payload takes fewer bytes
 * than asked without erroring).  0, or -1 on an error. */
int q_io_write_fd(int fd, const void* bytes, size_t n);

/* THE blocking forward read (a fifo): one read(2), retrying EINTR until Ctrl+C (and, the evaluator's on POSIX, a
 * deadline).  Bytes read, 0 at EOF, or -1 with
 * errno EINTR for 'stop and anything else for 'io. */
ssize_t q_io_read_fd(int fd, void* buf, size_t n);

/* `path` opened read+append (created if requested) and write-locked, waiting: -1, or the ONE descriptor to read, write and close. */
int q_io_open_locked(const char* path, int create);

#define Q_IO_ZIP_MAGIC_LEN 8
int q_io_zip_magic(const uint8_t* buf, size_t n);

/* A kxzip container held whole in memory: NULL = none (buf IS the plaintext),
 * else owned plaintext bytes, or 'corrupt/'nyi.  q_io_zip_stats is `-21!x` —
 * an owned five-key dict, EMPTY when the file carries no container. */
ray_t* q_io_unzip(const uint8_t* buf, size_t len);
ray_t* q_io_zip_stats(ray_t* x);

/* ---- container block access + write (PR #393 stage-1 dissection note) ---- */

typedef struct {
    int64_t  uncompressed;
    int64_t  block_size;
    int64_t  num_blocks;
    int64_t  payload;      /* compressed bytes, magic excluded */
    int32_t  algorithm;    /* the tail's REQUESTED codec; algs[k] is what block k holds */
    int32_t  level;
    int64_t* ends;         /* cumulative compressed END of each block; malloc'd, algs rides the same block */
    int32_t* algs;
    size_t   maxblock;     /* the largest compressed block, 16-aligned: where the inflate arena sits in a scratch */
    int      gzip;         /* some block is gzip, so a scratch carries that arena */
    int      eager;        /* some block needs a decoder unsafe in the splay fault handler */
} q_io_zipmap_t;

/* Parse a container's tail header + block boundaries into *zm (free the
 * ends with q_io_zipmap_free).  NULL on success; 'type when the file is no
 * container; 'corrupt/'nyi otherwise. */
ray_t* q_io_zip_open(ray_t* pathstr, q_io_zipmap_t* zm);
void   q_io_zipmap_free(q_io_zipmap_t* zm);

/* Inflate block k into dst.  The stream must terminate exactly at its recorded
 * end and yield exactly the block's plain size — anything else is 'corrupt. */
ray_t* q_io_zip_block(ray_t* pathstr, const q_io_zipmap_t* zm, int64_t k,
                      uint8_t* dst, size_t cap);

/* Portable positional read: pread, or ReadFile at an overlapped offset on Windows (errno set on failure). */
ssize_t q_io_pread(int fd, void* buf, size_t n, int64_t off);

/* All n bytes at off, retrying short reads and EINTR: 0, or -1 at an error or end of file before n. */
int q_io_pread_all(int fd, void* buf, size_t n, int64_t off);

/* A local regular file the restricted-mode rule allows, opened for reading without waiting on a fifo: the fd with
 * *size, or -1 with *err owned. */
int q_io_open_local(ray_t* pathstr, int64_t* size, ray_t** err);

/* The same block through an open fd (pread) into the caller's scratch.  The scratch MUST be q_io_zipmap_maxblock
 * bytes: room for the largest compressed block and, where a block is gzip, for zlib's inflate state after it — so
 * the splay fault handler can read without allocating.  Containers marked eager must stay outside the handler.
 * 0, -1 'corrupt, -2 'io. */
size_t q_io_zipmap_maxblock(const q_io_zipmap_t* zm);
int    q_io_zip_block_fd(int fd, const q_io_zipmap_t* zm, int64_t k,
                         uint8_t* scratch, uint8_t* dst, size_t cap);

/* A container's plaintext read through an open fd, the last block kept.  open: NULL, 'type when the file is no
 * container, else as q_io_zip_open; close is safe on a zeroed or failed one.  pread: up to n bytes at off — the
 * count, short only at the end — or -1 'corrupt, -2 'io. */
typedef struct q_io_zipfd {
    q_io_zipmap_t zm;
    uint8_t*      scratch;
    uint8_t*      blk;
    int64_t       blk_k;
} q_io_zipfd_t;
ray_t*  q_io_zipfd_open(q_io_zipfd_t* r, ray_t* pathstr);
/* Whole local image with known magic and stored size. Close even on failure. A short exact read is corrupt. */
ray_t*  q_io_zipfd_image(q_io_zipfd_t* r, int fd, size_t size);
ray_t*  q_io_zipfd_read_all(q_io_zipfd_t* r, int fd, uint8_t* dst, size_t n, int64_t off);
void    q_io_zipfd_close(q_io_zipfd_t* r);
int64_t q_io_zipfd_pread(q_io_zipfd_t* r, int fd, uint8_t* dst, size_t n, int64_t off);

/* A known read/write codec, including optional ones.  Excludes stored blocks. */
int q_io_zip_supported(int alg);

/* NULL when q_io_zip_write takes (lbs;alg;lvl), else 'nyi, 'domain or a library load error. */
ray_t* q_io_zip_refuse(int lbs, int alg, int lvl);

/* Write `img` as a container of 2^lbs blocks: a compressed IPC message (alg 1), zlib (2), raw Snappy (3), raw
 * lz4hc (4) or Zstandard (5) each; others 'nyi.  Store unprofitable blocks (alg 0).  NULL or an owned error. */
ray_t* q_io_zip_write(ray_t* pathstr, const uint8_t* img, size_t n,
                      int lbs, int alg, int lvl);

/* A q long saturated to an int, so a (lbs;alg;lvl) cell past the int range is refused or clamped as itself. */
int q_io_zip_param(int64_t v);

#endif /* Q_IO_H */
