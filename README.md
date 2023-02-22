
# peachq

A source-available **implementation of the q programming language** ([BSL 1.1](#license)),
built on **rayforce** - a pure C17, zero-dependency columnar engine by Anton
Kundenko ([credits below](#credits-standing-on-rayforce)).

It aims for close behavioural compatibility with q, measured the only way that
means anything: q-observable behaviour - `parse` display, type shorts, error
text, and console formatting.

[Website](https://peachq.org) ·
[Try online](https://peachq.org/repl) ·
[Download](https://peachq.org/download) ·
[Compatibility](https://peachq.org/compatibility) ·
[Roadmap](https://peachq.org/roadmap)


> [!IMPORTANT]
> PeachQ is useful but still early. It is not yet a drop-in replacement for
> production kdb+/q systems. Check the compatibility dashboard and known
> limitations before evaluating it for a workload.


## A session

Real output from `./q`:

```q
q)kt:([s:`ibm`msft] px:187.5 402.1)     / keyed table literal
q)kt[`msft]
px| 402.1
q)select avg px by s from ([]s:`a`b`a`b;px:1.5 2.5 3.5 4.5)
s| px
-| ---
a| 2.5
b| 3.5
q)2024.01.15D10:30:00 + 0D01:15:00      / timestamp + timespan
2024.01.15D11:45:00.000000000
q){x*x} each til 5                       / lambdas, adverbs
0 1 4 9 16
q)count each group `ibm`msft`ibm
ibm | 2
msft| 1
q)(+/)1 2 3 4                            / derived verbs are first-class values
10
q)parse "2+3"                            / kdb-identical parse display
(+;2;3)
q)"D"$"2024.01.15"
2024.01.15
q)-8!42                                  / kdb wire serialization
0x0100000011000000f92a00000000000000
q)meta ([]a:1 2;b:`x`y)
c| t f a
-| -----
a| j
b| s
```

## Download & run

Prebuilt `q` binaries are on the [latest release](https://github.com/peachq-org/peachq/releases/latest). Linux ships
for `x86_64` and `arm64`, in three flavours; Windows and macOS in two:

| | `peachq-<platform>.*` (standard) | `peachq-linux-<arch>-glibc.tar.gz` | `peachq-<platform>-duckdb.*` (with DuckDB) |
|---|---|---|---|
| Contents | `q` alone | `q` alone | `q` + the DuckDB library beside it + the `httpfs`, `aws` and `ducklake` extensions + librdkafka + Zstandard |
| Use it for | q, IPC, CSV/JSON, the kdb on-disk format | the above plus `2:` C extensions, FFI and `https://` | all of that plus `s)` SQL, Parquet, `s3://` reads and Kafka — offline, nothing to install |
| Linux binary | static musl: any distro, any CPU of its arch — but no `2:`, FFI or TLS | glibc-dynamic: glibc ≥ 2.28 (RHEL/Rocky 8+, Debian 10+, Ubuntu 20.04+) | glibc-dynamic, as `-glibc`; older or musl systems use the standard build |

Windows and macOS ship the same `q` in both archives; only Linux differs, because a static binary cannot load a
shared library — there, a library load answers `'static-dlopen` and points at the `-glibc` download. The
`-duckdb` archive works with no network: the bundled extensions are pinned to the bundled
DuckDB version and `q` points DuckDB at its own `extensions/` directory, so `LOAD httpfs`, `LOAD aws`, `LOAD ducklake` and an
`s3://` URL never reach for the internet to fetch code (your data still does). Beside `q` is librdkafka 2.12.1 for
`.kafka`, Confluent's prebuilt build (on Windows with the DLLs it needs beside it): it has no GSSAPI (Kerberos), so a
Kerberos user names their own librdkafka with `PEACHQ_KAFKA_LIB`. On macOS, clear the quarantine on
the whole unpacked directory (`xattr -dr com.apple.quarantine .`), not just `q`.

File compression algorithm 5 loads Zstandard on first use. Dynamic builds look beside `q` first and then use the system
loader for `libzstd.so.1` (Linux), `libzstd.1.dylib` (macOS) or `zstd.dll` (Windows system directory). The `-duckdb` archives include it.
For other dynamic builds place libzstd 1.4 or newer beside `q` or on the loader's search path and restart `q`.
Static Linux and WebAssembly builds omit Zstandard. Other compression algorithms and file statistics work without it.
Appending preserves the requested codec, so appending to an algorithm-5 file requires Zstandard even if every
existing block is stored uncompressed.

**Linux** (static, runs on any distro; `arm64` in place of `x86_64` on ARM):

```bash
curl -fsSL https://github.com/peachq-org/peachq/releases/latest/download/peachq-linux-x86_64.tar.gz | tar xz
./q
```

**Linux, loading C extensions** (`2:`, FFI, `https://`):

```bash
curl -fsSL https://github.com/peachq-org/peachq/releases/latest/download/peachq-linux-x86_64-glibc.tar.gz | tar xz
./q
```

**macOS** (Apple Silicon):

```bash
curl -fsSL -o peachq.tar.gz https://github.com/peachq-org/peachq/releases/latest/download/peachq-macos-arm64.tar.gz
tar xzf peachq.tar.gz
xattr -d com.apple.quarantine ./q   # clear the macOS Gatekeeper quarantine
./q
```

**Windows**: download `peachq-windows-x86_64.zip` from the [latest release](https://github.com/peachq-org/peachq/releases/latest), extract it, and run `q.exe`.

**With DuckDB** (any platform): download the `-duckdb` archive instead and unpack it whole — `q` finds
`libduckdb.so` / `libduckdb.dylib` / `duckdb.dll` and `extensions/` beside itself:

```bash
curl -fsSL https://github.com/peachq-org/peachq/releases/latest/download/peachq-linux-x86_64-duckdb.tar.gz | tar xz
./q
q)\l pq
q)s)SELECT version()
q)select from `:s3://my-bucket/trades.parquet    / after .duckdb.secret[...] or the AWS credential chain
```

## Build from source

```bash
make            # optimized build: ./q
make debug      # unoptimized + sanitizers
./q             # q REPL;  printf '2+3\n' | ./q  for piped mode
./q -p 5000     # kdb-wire server - point qStudio or a kdb client at it
```

## What works today

- **Datatypes:** all q atom/vector types including the full temporal family
  (date, time, timestamp, timespan, month, minute, second, datetime), byte, guid.
  Type tags are kdb's numbers; `type` and `meta` report kdb's chars.
- **Core language:** verbs and adverbs (`/ \ ' \: /:`), lambdas `{x+y}`,
  projections, composition, derived verbs as first-class 104h values, dicts,
  tables, keyed tables (literal, `!`/`0!`, `xkey`, row lookup, upsert).
- **qSQL:** `select` (where / by / aggregates) and functional `?`/`!` core;
  `exec`/`update`/`delete` partial.
- **IPC:** speaks the kdb wire - `-8!`/`-9!`, `./q -p PORT` server,
  `hopen`/`hclose` client; qStudio connects and runs queries.
- **Platforms:** Linux, macOS, Windows; browser via WebAssembly.

## How it's built

1. **No q interpreter.** The parser reads q and builds engine `ray_t` trees
   directly with registry function values embedded at verb heads. One lowering
   pass turns q-only shapes into pure array applications; the engine's
   evaluator/DAG does all execution.
2. **One manifest for all verbs.** Every q verb is a single row in the op
   manifest - lexer and runtime registry both derive from it.
3. **q datatypes are native.** Types the engine lacked (the temporal family,
   byte, guid) were added to its own type system, and its type tags ARE kdb's
   type numbers.

## Credits: standing on rayforce

peachq exists because of **rayforce** and one person in particular:
**Anton Kundenko**. Anton built the columnar engine at
the heart of this project - the dataframe core, the vector kernels, the DAG
evaluator - and it is genuinely a work of art. Fast, lean, zero-dependency C that
makes q's whole model *possible*. peachq is a q language layer riding on top of
that engine; the hard, beautiful part underneath is his.

Huge thanks to Anton, and to the rest of the rayforce crew - Serhii Savchuk,
Hetoku, and everyone whose commits shaped the engine. The bulk of this codebase
is theirs, and the commit history preserves every one of them verbatim
(`git shortlog -sne`).

The q layer on top - parser, q datatypes, lowering pass, registry, formatter,
and kdb-wire IPC - was written by Ryan Hamilton. Full attribution: [AUTHORS](AUTHORS).

## Contributing

This repo is a **read-only release mirror** of a private development repo, so
pull requests here can't be merged - but bug reports and ideas are very welcome
via [Issues](../../issues). See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

peachq is source-available under the [Business Source License 1.1](LICENSE).
Anyone may copy, modify and redistribute it and use it for development,
testing, evaluation and anything else that is not production. Individuals may
also use it in production for their own personal purposes. Production use by
or for a company or other organisation needs a commercial license from
TimeStored Ltd: https://peachq.org/license. Each version becomes MIT two
years after its release. Parts derived from rayforce remain MIT; see NOTICE.

Portions Apache-2.0 and MIT - see [NOTICE](NOTICE) and [AUTHORS](AUTHORS).

## Trademarks

*q* and *kdb+* are trademarks of KX Systems, Inc. peachq is an independent,
community project and is **not** affiliated with, endorsed by, or sponsored by
KX Systems. Any references to kdb+/q describe interoperability and behavioural
compatibility only.
