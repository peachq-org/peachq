/ dotq.q - peachq's embedded q bootstrap: the ".Q" utility namespace, authored from the
/ PUBLISHED qdocs (qdocs/, CC BY 4.0). A REAL .q file, embedded via build-time codegen
/ (tools/gen-bootstrap.sh -> src/qlang/dotq_gen.h) and loaded at the tail of q_runtime_create.
/ Loaded through the script seam (q_ctx_run_src): full kdb script syntax, though most definitions stay one-liners.

/ ---- C-backed members: each delegates to its raw `.Q.c.*` primitive (bound in C before this loads; `.Q.c.*` is internal/unstable) ----
.Q.id:.Q.c.id;
.Q.ty:.Q.c.ty;
.Q.qt:.Q.c.qt;
/ wp/permissions .h.jx, kdb-common util.q:118-120 (a modified .Q.s): x's console lines within (rows;cols), from row j
.Q.S:{[b;j;x].Q.c.S[b;$[(j>0)&type[x]within 0 99;j _ x;x]]};
/ kdb-q-ext-vscode src/format/console.ts:66-84 (a port of q's .Q.s2): uncut, a simple vector's elements as cells;
/ an atom answers the cell it gets as an element (owner 2026-11-09)
.Q.s2:{$[type[x]within 1 19;.Q.c.cells x;neg[type x]within 1 19;first .Q.c.cells enlist x;.Q.S[0W 0W;0]x]};
.Q.s:.Q.c.s;
.Q.w:{`used`heap`peak`wmax`mmap`mphy`syms`symw!(system"w"),system"w 0"};
.Q.gc:.Q.c.gc;
.Q.trp:.Q.c.trp;
.Q.trpd:.Q.c.trpd;
.Q.sbt:.Q.c.sbt;
.Q.bt:.Q.c.bt;
.Q.Ll:.Q.c.Ll;
.Q.btx:.Q.c.btx;
/ kb/profiler.md: true for a file name that holds system and built-in functions - peachq's embedded library members
.Q.fqk:{x like "qlib/*"};
/ .Q.btoa/.Q.sha1: the bang is the single C home (`-32!`/`-33!`); delegate here so a user rebind never touches the bang.
.Q.btoa:-32!;
.Q.atob:.Q.c.atob;
.Q.sha1:-33!;
/ .Q.host/.Q.addr: ref/dotq.md - the bang is the single C home (`-12!`/`-13!`, q.k spells them exactly so).
.Q.host:-12!;
.Q.addr:-13!;
.Q.ops:.Q.c.ops;
/ .Q.res: kdb lists its keywords sorted (ref/dotq.md#res-keywords).
.Q.res:{x iasc x}.Q.c.res;
.Q.hg:.Q.c.hg;
.Q.hp:.Q.c.hp;
.Q.hmb:.Q.c.hmb;
.Q.hap:.Q.c.hap;
.Q.ld:{r:.Q.c.ld "\n" sv x;r[;iasc r 0]};
/ .Q.gz/.Q.ts: the bang is the single C home (`-35!`/`-34!`, the q.k spellings); .Q.ts packs Apply's two args.
.Q.gz:-35!;
.Q.ts:{-34!(x;y)};

/ ---- Enumeration (ref/dotq.md en/ens; KX 2025.01.17 enxs): `?` grows the domain and enumerates, as f (only `$`) would
/ but for a null the domain file lacks: that one is the null position (owner 2026-11-15).  A column of sym vectors is
/ enumerated item by item since V3.4 (kb/splayed-tables.md:206-213).
.Q.enxs:{[f;d;t;n]
  if[not f~($);'"nyi"];
  if[not 98h=type t;'"type"];
  c:where {$[11h=type x;1b;0h<>type x;0b;(0<count x)and all 11h=type each x]} each flip t;
  h:$[d~(::);n;` sv d,n];
  @[t;c;:;1_{[h;x] $[0h=type x;(0,sums -1_count each x)_h?raze x;h?x]}[h] each (enlist`symbol$()),t c]};
.Q.en:{[d;t] .Q.enxs[$;d;t;`sym]};
.Q.ens:{[d;t;n] .Q.enxs[$;d;t;n]};

/ ---- Constants (ref/dotq.md) ----
.Q.b6:"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
.Q.A:"ABCDEFGHIJKLMNOPQRSTUVWXYZ";
.Q.a:"abcdefghijklmnopqrstuvwxyz";
.Q.an:"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789";
.Q.n:"0123456789";
.Q.nA:"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
/ .Q.k (version number) / .Q.K (version date): .Q.k follows .z.K (the kdb+ compatibility level, 5.0); .Q.K is our build date.
.Q.k:.z.K;
.Q.K:.z.k;
/ .Q.M: chunk size for .Q.dsftg (load-process-save); defaults to long infinity.
.Q.M:0W;
/ .Q.t: type letters indexed by datatype number.
.Q.t:" bg xhijefcspmdznuvts";

/ ---- Encoders (ref/dotq.md): pure-q against .Q.b6 (base-64, width 10) / .Q.nA (base-36, width 12) ----
.Q.x10:{raze {1#x _ .Q.b6} each (10#64) vs x};
.Q.j10:{64 sv {[c] first where {x~1#y _ .Q.b6}[c;] each til count .Q.b6} each {[s;i]1#i _ s}[x;] each til count x};
.Q.x12:{raze {1#x _ .Q.nA} each (12#36) vs x};
.Q.j12:{36 sv {[c] first where {x~1#y _ .Q.nA}[c;] each til count .Q.nA} each {[s;i]1#i _ s}[x;] each til count x};

/ ---- Command-line / environment (ref/dotq.md) ----
.Q.x:();
/ .Q.opt: argv -> dict; flags start "-", value = ALWAYS the list of tokens up to the next flag
/ (never collapsed to a bare string at count 1 - `first each .Q.opt .z.x` is the documented idiom). Sets .Q.x.
.Q.opt:{[a] a:$[10h=type a;enlist a;a]; .Q.x:(); $[count a;{[a] i:where {"-"~first x} each a; e:(1_i),count a; .Q.x:$[count i;(first i)#a;a]; k:`$1_'a i; j:til count i; k!{[a;i;e;j] (1+i j)_(e j)#a}[a;i;e;]each j}[a];()!()]};
/ .Q.def: defaults + tok-typed coercion over .Q.opt output (typed null on absent value / bad coerce); a repeated flag's
/ last value wins (IsItQ 24_runtime.q:8).
.Q.def:{[d;o] o:reverse[key o]!reverse value o; key[d]!{[d;o;k] $[k in key o;$[count o k;(type d k)$first o k;first 0#d k];d k]}[d;o;]each key d};

/ ---- Precision format (ref/dotq.md) ----
/ .Q.f[x;y]: y to x decimals as a string: y*10^x rounded half-up below dotq.md's 1e17 bound, where the point stays at
/ 0 places (.Q.f[0;3.14159] is "3.", IsItQ 20_format.q:3); -27! past the bound.
.Q.f:{[x;y] y:"f"$y; s:abs[y]*10 xexp x; if[(x<0)|null[s]|s>=1e17;:-27!(x;y)]; n:string r+.5<=s-r:floor s;
  n:((0|1+x-count n)#"0"),n; ($[y<0;"-";""]),(neg[x]_n),".",neg[x]#n};
/ .Q.fmt[x;y;z]: z as a string of LENGTH x, formatted to y decimal places (left-padded via `$`).
.Q.fmt:{[x;y;z] neg[x]$.Q.f[y;z]};

/ ---- Value / table-dict (ref/dotq.md) ----
/ .Q.v: filepath -> splayed table (unsupported in-memory); other symbol -> global named x; else -> x.
.Q.v:{$[-11h=type x;value x;x]};
/ .Q.V: `flip x` keeps same-named columns' values apart; a mapped splay's flip is `cols!`:dir/` (ref/flip-splayed.md).
.Q.V:{$[98h<>type x;flip x;0b~.Q.qp x;c!x c:cols x;flip x]};

/ ---- General-purpose utils (ref/dotq.md) ----
.Q.dd:{` sv x,`$string y};
/ .Q.addmonths: x(date) + y months; a day offset past the shorter target month spills forward.
.Q.addmonths:{[x;y] (`date$(`month$x)+y)+x-`date$`month$x};
/ .Q.fu: eval unary f on the DISTINCT items of y then reindex to full length (atom y -> f y).
.Q.fu:{[f;y] $[0>type y;f y;{[f;y;u]f[u]u?y}[f;y]distinct y]};
/ .Q.fc: f y, cut into one chunk per secondary thread for peach (ref/dotq.md §fc).
.Q.fc:{[x;y] n:abs"j"$system"s"; $[(n<2)|n>count y;x y;raze x peach(n;0N)#y]};
/ .Q.ft: apply f to a keyed table's simple (0!) form, re-key by the key COUNT, so a rename keeps the key (ref/dotq.md §ft).
.Q.ft:{[f;t] n:count keys t; $[n;n!f 0!t;f t]};
/ .Q.ff: append y's missing columns to table x as count[x] typed nulls (via column dicts).
.Q.ff:{[x;y] dx:.Q.V x; dy:.Q.V y; nc:key[dy] except key dx; flip dx,nc!{[n;v](type v)$n#0N}[count x]each dy nc};
/ .Q.s1: single-line string repr, a thin wrapper over the `-3!` internal fn.
.Q.s1:{-3!x};
/ .Q.fk: the table a column is a foreign key into, ` for any other column (ref/dotq.md#fk-foreign-key).
.Q.fk:{[x] first fkeys flip enlist[`c]!enlist x};

/ ---- Partitioned and segmented databases (kb/partition.md, database/segment.md, ref/dotq.md) ----
/ Before a database is loaded the surface is a well-typed EMPTY date-partitioned one (`type .Q.pv` -> 14h), not a
/ 'name error.
.Q.ind:{[x;y] x y};
/ .Q.par: a partition's expected place, the segment of d's par.txt picked round robin by the partition value (a relative row
/ taken from d), else d (kdbx ref/dotq.md#par; kdbx segment.md:50-57 holds 2026.04.10 in ../s1, .11 in ../s2, .12 in ../s1).
.Q.par:{[d;p;t]
  s:$[()~key f:.Q.dd[d;`par.txt];();{x where 0<count each x}read0 f];
  seg:$[count s;s("j"$p)mod count s;""];
  .Q.dd[.Q.dd[$[not count seg;d;(d~`:.)|.Q.i.absolute seg;hsym`$seg;.Q.dd[d;`$seg]];p];t]};
.Q.pf:`date;
.Q.PV:0#0Nd;
.Q.pv:0#0Nd;
.Q.P:();
.Q.D:();
.Q.PD:0#`;
.Q.pd:0#`;
.Q.pt:0#`;
.Q.pn:()!();
.Q.vp:()!();
.Q.vt:()!();
.Q.u:1b;
.Q.i.home:"";
/ wj (m 0) or wj1 (m 1) over prepared tables, for aggregates the engine kernel does not answer: each t row's window is
/ the q rows of its key with time in [lo;hi], wj adding the prevailing row (ref/wj.md); each (f;c0;..) is f . c0..cn @ it.
.Q.i.wj:{[m;k;w;t;q;a]
  tm:q last k; d:group flip q -1_k; g:({x iasc y x}[;tm] each value d),enlist 0#0; p:key[d]?flip t -1_k;
  ix:{[m;i;s;lo;hi] b:$[m;s binr lo;0|s bin lo]; i b+til 0|1+(s bin hi)-b}[m]'[g p;tm[g]p;w 0;w 1];
  t,'flip(last each 1_a)!{[q;ix;x]{[f;c;i]f . c@\:i}[first x;q 1_x]each ix}[q;ix]each 1_a};
/ xasc/xdesc of a name h by keys k (s the in-memory sort, g its grade, a the first key's attribute). A splay (asc.md
/ "Sorting data on disk") never loads whole: grading one key at a time from the LAST is the stable table grade; then
/ each column file is gathered alone. Any other name is got, sorted and set back - `:dat/t names a dir without its slash.
.Q.i.xsort:{[s;g;a;k;h]
  p:string h; d:$["/"=last p;`$-1_p;h];
  if[$[":"<>first p;1b;-11h<>type key .Q.dd[d;`.d]]; $[("/"=last p)|":"<>first p;h;11h=type key h;`$p,"/";h] set s[k;get h]; :h];
  k:$[0h>type k;1#k;k]; if[not all k in cs:get .Q.dd[d;`.d];'domain];
  if[count k; i:{[g;d;i;c] i g (get .Q.dd[d;c]) i}[g;d]/[g get .Q.dd[d;last k];1_reverse k];
    {[d;f;a;i;c] .Q.dd[d;c] set $[c=f;a;::] (get .Q.dd[d;c]) i}[d;first k;a;i] each cs];
  h};
.Q.i.absolute:{[path]("/"=first path)|":"=path 1};
/ .Q.qp: a table's flip names where it lives - a plain symbol for a partitioned table, a directory for a splayed one.
.Q.qp:{$[98h<>type x;0;-11h<>type v:value flip x;0;not":"=first string v]};
/ .Q.nct: one row per column (table name n, column c, type number t; 0 for a nested or mixed column), read from meta
/ so a splayed or partitioned table answers without reading data. Null ` lists every root table, leaving out one
/ whose meta fails.
.Q.nct:{[x]
  describe:{[n;v] m:0!meta v; ([] n:(count m)#n; c:m`c; t:"h"$0^(.Q.t!til count .Q.t)m`t)};
  if[not null x; :describe[x;x]];
  ([] n:`symbol$(); c:`symbol$(); t:`short$()),raze {[describe;n] @[describe n;value[`.]n;()]}[describe] each tables`.};
/ The partitions of segments: their type letter (" " for none), the names and sorted values in each segment, and the
/ segment and value of every partition in partition order. An entry's type is the letter of the date, month or long
/ its name spells, " " for any other name and for a file (kb/partition.md:11).
.Q.i.partitions:{[segments]
  part_type:{[segment;name]
    letter:first("DMJ"where{[name;letter]name~string letter$name}[name;]each"DMJ")," ";
    $[null letter;letter;0>type key .Q.dd[segment;`$name];" ";letter]};
  found:{[part_type;segment]
    names:string key segment;
    (names;part_type[segment;]each names)}[part_type;]each segments;
  letter:first("DMJ"inter raze found[;1])," ";
  stray:any raze{[found](found[1]=" ")&not"$"=last each found 0}each found;
  if[null letter;:`letter`dirs`parts`stray!(letter;0#`;();stray)];
  names:{[letter;found]found[0]where letter=found 1}[letter;]each found;
  values:{[letter;names]{x iasc x}letter$names}[letter;]each names;
  order:iasc raze values;
  `letter`names`values`dirs`parts`stray!(letter;names;values;(raze(count each values)#'segments)order;(raze values)order;stray)};
.Q.i.tabled:{[dir;name]
  s:string name;
  (first[s]in .Q.a,.Q.A)&(all s in .Q.an)&(not name in .Q.res,key`.q)&`.d in key .Q.dd[dir;name]};
/ The partitions of the database in the current directory: the partition directories of each segment (par.txt's rows,
/ else the root itself), of which keep names the values to mount (:: is every one). 0b where there are none. It
/ forgets what .Q.bv built (ref/dotq.md .Q.bv: "After loading/re-loading ... invoke .Q.bv[]") and what .Q.cn counted.
.Q.i.parts:{[keep]
  .Q.vp:()!();
  .Q.vt:()!();
  .Q.i.home:"";
  segmented:`par.txt in key`:.;
  segments:$[segmented;hsym`$read0`:par.txt;enlist`:.];
  found:.Q.i.partitions segments;
  / a segment holds partitions alone; anything else in one is an error (kdbx segment.md:62)
  if[segmented&found`stray;'"part"];
  if[null found`letter;:0b];
  if[not keep~(::);
    found[`values]:{[keep;held]held where held in keep}[keep;]each found`values;
    found[`dirs`parts]:found[`dirs`parts]@\:where found[`parts]in keep];
  if[not count found`parts;:0b];
  .Q.pf:(`date`month,$[all 4=count each raze found`names;`year;`int])"DMJ"?found`letter;
  .Q.PV:.Q.pv:found`parts;
  .Q.PD:.Q.pd:found`dirs;
  .Q.u:count[.Q.PV]=count distinct .Q.PV;
  .Q.P:$[segmented;segments;()];
  .Q.D:$[segmented;found`values;()];
  .Q.pn:.Q.pt!count[.Q.pt]#enlist();
  1b};
/ `\l` of a database root, the current directory (basics/syscmds.md:441): its partitions and the tables of the most
/ recent one. It answers what the mount binds - the partition field!its values, then each table!its columns - and
/ reads names and that partition's .d files alone.
.Q.i.mount:{[]
  if[not .Q.i.parts[::];:(::)];
  latest:.Q.dd[last .Q.PD;last .Q.PV];
  dirs:key latest;
  .Q.pt:(`symbol$()),dirs where .Q.i.tabled[latest;]each dirs;
  .Q.pn:.Q.pt!count[.Q.pt]#enlist();
  (.Q.pf,.Q.pt)!enlist[.Q.PV],{[dir;name]get .Q.dd[.Q.dd[dir;name];`.d]}[latest;]each .Q.pt};
/ Back to directory dir from the database mounted in the current one, which .Q.i.home keeps for .Q.li; the partition
/ directories are made absolute, so the mount no longer depends on the current directory.
.Q.i.leave:{[dir]
  home:system "cd";
  absolute:{[root;path]$[.Q.i.absolute 1_string path;path;.Q.dd[root;`$1_string path]]}[hsym`$home;];
  .Q.PD:.Q.pd:absolute each .Q.pd;
  .Q.vt:(absolute each key .Q.vt)!value .Q.vt;
  .Q.i.home:home;
  system "cd ",dir;};
/ .Q.l: \l of a directory (ref/dotq.md#l-load).
.Q.l:{[x] system "l ",1_string hsym x};
/ .Q.li: mounts the partitions of the list that are on disk beside those already mounted; the tables stay as they
/ were (ref/dotq.md#li-load-partitions).
.Q.li:{[partitions]
  dir:system "cd";
  away:0<count home:.Q.i.home;
  if[away;system "cd ",home];
  if[.Q.i.parts .Q.PV,partitions;.Q.pf set .Q.pv];
  if[away;.Q.i.leave dir];};
/ .Q.view: every partitioned query restricted to the partitions of x, through the lowercase .Q.pv/.Q.pd and the
/ partition field's global; .Q.pn is cleared, and .Q.view[] restores the whole database (kdbx partition.md:265-304).
.Q.view:{[x]
  keep:$[x~(::);til count .Q.PV;where .Q.PV in x];
  if[not count keep;'"invalid partition filter"];
  .Q.pv:.Q.PV keep;
  .Q.pd:.Q.PD keep;
  .Q.pn:.Q.pt!count[.Q.pt]#enlist();
  .Q.pf set .Q.pv;};
/ .Q.lo: .Q.l that returns to the caller's directory unless cd, and runs the database's scripts only if scripts
/ (ref/dotq.md#lo-load-without).
.Q.lo:{[database;cd;scripts]
  dir:system "cd";
  path:1_string hsym database;
  $[scripts;system "l ",path;[system "cd ",path;system "l ."]];
  if[not cd;.Q.i.leave dir];};
/ The partition values as a table of the partition column: what a query's partition constraints are answered over.
.Q.i.values:{[] flip(1#.Q.pf)!enlist .Q.pv};
/ Partition i of partitioned table `name: its columns c, mapped from that partition's directory with at most n rows
/ read, or the empty schema of .Q.vp where .Q.vt (segment!table!partitions it lacks) says it is missing.
.Q.i.part:{[name;c;n;i]
  if[99h=type lacks:.Q.vt .Q.pd i;if[.Q.pv[i]in lacks name;:c#.Q.vp name]];
  .Q.c.part[.Q.dd[.Q.dd[.Q.pd i;.Q.pv i];name];c;n]};
/ Partition i of `name with its partition column first: columns c (the field not among them), at most n rows.
.Q.i.dated:{[name;c;n;i]
  t:.Q.i.part[name;c;n;i];
  if[n<count t;t:n#t];
  flip(.Q.pf,c)!enlist[count[t]#.Q.pv i],t c};
/ The row count of each partition idx of `name, read from its column c.
.Q.i.counts:{[name;c;idx]{[name;c;i]count .Q.i.part[name;c;0W;i]}[name;c;]each idx};
/ The table a query over partitioned table `name reads: columns c of the partitions idx (:: is every one), the
/ partition column first, razed in partition order; :: for a name the database does not hold. A link column into a
/ partitioned table indexes its own partition of the target (kb/linking-columns.md:240-246), so each row's positions
/ move by the rows of the target's earlier partitions (the walk reads the target razed whole) and one outside its
/ own partition is null; only the target partitions up to the last one read are counted.
.Q.i.table:{[name;c;idx]
  if[not name in .Q.pt;:(::)];
  c:c except .Q.pf;
  if[idx~(::);idx:til count .Q.pv];
  if[not count idx;:@[0#.Q.i.dated[name;c;0W;-1+count .Q.pv];.Q.pf;`s#]];
  parts:.Q.i.dated[name;c;0W;]each idx;
  t:raze parts;
  / the partition column is s#, read in partition order (owner ruling 2026-12-09)
  if[idx~asc idx;t:@[t;.Q.pf;`s#]];
  linked:c where{[col]$[20h=type col;(key col)in .Q.pt;0b]}each t c;
  rebase:{[rows;idx;col]
    target:key col;
    counts:.Q.i.counts[target;1#key flip get target;til 1+max idx];
    sizes:raze rows#'counts idx;
    local:`long$col;
    local:?[(local<0)|local>=sizes;0N;local];
    target!local+raze rows#'(0,sums counts)idx}[count each parts;idx;];
  @[t;linked;rebase]};
/ Each row's number within its partition (basics/qsql.md:250-252), for the partitions idx (:: is every one) .Q.i.table
/ razes: counted per partition, as one date may be a partition of several segments (database/segment.md:121).
.Q.i.rows:{[name;idx]
  if[idx~(::);idx:til count .Q.pv];
  (0#0),raze til each .Q.i.counts[name;1#key flip get name;idx]};
/ The most recent partition of `name alone: what meta describes, its links left as they lie.
.Q.i.latest:{[name;c] $[name in .Q.pt;.Q.i.dated[name;c except .Q.pf;0W;-1+count .Q.pv];::]};
/ At most n rows of the first partition of `name: what the console shows; :: when they cannot be read, so the display
/ falls back to the reference (ref/dotq.md, the .Q.bv example).
.Q.i.earliest:{[name;c;n] $[(name in .Q.pt)&0<count .Q.pv;@[.Q.i.dated[name;c except .Q.pf;n];0;::];::]};
/ .Q.cn: the row count of each partition of a partitioned table, cached in .Q.pn: the first count fills every entry
/ still null, so an append is not counted until a reload or a null written there (loading-db.md:306-317).
.Q.cn:{[t]
  if[not 1b~.Q.qp t;:count t];
  n:.Q.pn name:value flip t;
  if[count[.Q.pv]<>count n;n:count[.Q.pv]#0N];
  if[not count miss:where null n;:n];
  n[miss]:.Q.i.counts[name;1#key flip t;miss];
  / a secondary thread may not write a global (ref/dotq.md#pn-partition-counts): it counts, and caches nothing
  .[{.Q.pn[x]:y};(name;n);::];
  n};
/ count of a partitioned table: the sum of its cached partition counts
.Q.i.count:{[t] sum .Q.cn t};
/ ref/dotq.md .Q.bv: each mounted table missing from some partition gets its empty schema, the partition field first,
/ from the last partition holding it, or the first for .Q.bv[`], in .Q.vp; .Q.vt is segment!table!the partitions
/ lacking it
.Q.bv:{[from]
  dirs:.Q.dd'[.Q.pd;.Q.pv];
  held:{[dirs;name]where .Q.i.tabled[;name]each dirs}[dirs;]each .Q.pt;
  gaps:where count[dirs]>count each held;
  schema:{[pick;dirs;name;held]
    dir:.Q.dd[dirs pick held;name];
    t:0#.Q.c.part[dir;get .Q.dd[dir;`.d];0W];
    flip(.Q.pf,cols t)!enlist[0#.Q.pv],value flip t}[$[from~(::);last;first];dirs;;];
  .Q.vp:.Q.pt[gaps]!schema'[.Q.pt gaps;held gaps];
  segs:distinct .Q.pd;
  .Q.vt:segs!{[held;idx].Q.pt!{[idx;h].Q.pv idx except h}[idx]each held}[held]each{where .Q.pd=x}each segs;};
/ ref/dotq.md:328-342: per partition, () or the partition it filled; a table a partition lacks is written there as
/ an empty splay of the most recent partition holding it. A name already present, table or not, is never written.
.Q.chk:{[db]
  text:{$[(1<count x)&"/"=last x;-1_x;x]}1_string db;
  text:$["./"~2#text;2_text;text];
  root:hsym`$$[.Q.i.absolute text;text;text~(),".";raze system"cd";(raze system"cd"),"/",text];
  rows:$[`par.txt in key root;{x where 0<count each x}read0 .Q.dd[root;`par.txt];()];
  resolve:{[root;row]$[.Q.i.absolute row;hsym`$row;.Q.dd[root;`$row]]}[root;];
  segments:$[count rows;resolve each rows;enlist root];
  found:.Q.i.partitions segments;
  dirs:.Q.dd'[found`dirs;found`parts];
  entries:key each dirs;
  held:{[dir;names]names where .Q.i.tabled[dir;]each names}'[dirs;entries];
  names:distinct raze held;
  template:{[dirs;held;name]last dirs where name in/:held}[dirs;held;]each names;
  fill:{[names;template;dir;entries]
    missing:names except entries;
    {[dir;source;name]
      .Q.dd[dir;`$string[name],"/"]set 0#get .Q.dd[source;`$string[name],"/"]}[dir;;]'[template names?missing;missing];
    $[count missing;enlist dir;()]}[names;template;;];
  fill'[dirs;entries]};
/ .Q.bvi/.Q.MAP: nullary no-ops yielding `()` - kdb's generic null is neither `type`-able nor `~`-able here (PLAN.md defect).
.Q.bvi:{[] ()};
.Q.MAP:{[] ()};
/ ref/dotq.md:452-540: enumerated before the sort (its .Q.dpfts mysym is arrival order), as kb/loading-from-large-files.md
/ sketches; a field of :: saves unsorted with no attribute; a table without a symbol column writes no sym file
.Q.i.save_partition:{[dir;part;field;name;domain]
  table:value name;
  sorted:not field~(::);
  if[98h<>type table;'"type"];
  if[sorted;if[not field in cols table;'field]];
  / unsetting `s marks the list where it stands (ref/set-attribute.md), so a sorted column is copied first
  table:@[table;cols table;{$[`s~attr x;`#x til count x;`#x]}];
  if[any 11h=type each flip table;table:.Q.ens[dir;table;domain]];
  mappable:{[column]
    if[type[column]|not count column;:1b];
    types:type each column;
    (0h<>first types)&all types=first types};
  if[not all mappable each flip table;'"unmappable"];
  if[sorted;table:@[field xcols field xasc table;field;`p#]];
  .Q.par[dir;part;`$string[name],"/"]set table;
  name};
.Q.dpfts:{[d;p;f;t;s] .Q.i.save_partition[d;p;f;t;s]};
.Q.dpft:{[d;p;f;t] .Q.i.save_partition[d;p;f;t;`sym]};
.Q.dpts:{[d;p;t;s] .Q.i.save_partition[d;p;::;t;s]};
.Q.dpt:{[d;p;t] .Q.i.save_partition[d;p;::;t;`sym]};
/ ref/dotq.md:1155-1175
.Q.hdpf:{[port;dir;part;field]
  names:tables`.;
  .Q.dpft[dir;part;field;]each names;
  @[`.;names;0#];
  handle:hopen port;
  handle"\\l .";
  hclose handle;};

/ ---- File / pipe streaming (ref/dotq.md #fs-file-streaming/#fps-pipe-streaming; ref/read1.md ranged form) ----
/ .Q.fsn: loop file y in z-byte lumps of complete "\n" records - the partial tail record carries into the
/ next lump (no record split, no byte lost; a record longer than z grows the carry until its "\n" arrives),
/ apply unary x to each lump's record list, return hcount y. An unterminated final tail is still delivered.
/ A lump is cut into lines by ` vs, as read0 cuts a file: LF or CRLF, the delimiter removed (ref/read0.md, ref/vs.md).
/ An archive member cannot seek, so it streams through .Q.fpn's forward loop.
.Q.fsn:{[x;y;z] if[z<=0;'`domain]; n:hcount y; if[.Q.c.member y; .Q.fpn[x;y;z]; :n]; o:0; c:""; while[count b:read1(y;o;z); o+:count b; c,:"c"$b; i:last where c="\n"; if[not null i; x ` vs (i+1)#c; c:(i+1)_c]]; if[count tail:` vs c; x tail]; n};
/ .Q.fs/.Q.fps are DOCUMENTED as projections `.Q.fsn[;;131000]`, but currying a projection one arg
/ at a time rank-errors here (the doc's own `.Q.fs[f]`:file shape; PLAN.md defect) - lambda until then.
.Q.fs:{[x;y] .Q.fsn[x;y;131000]};
/ .Q.fpn: the same lump/carry loop over a fifo path - read1(h;z) blocks for data, empty read = writer
/ closed = done; an archive member opens as itself.  The handle is closed however the loop ends.
.Q.fpn:{[x;y;z] if[z<=0;'`domain]; h:hopen $[.Q.c.member y; y; `$":fifo://",1_string y];
  .[{[x;h;z] c:""; b:read1(h;z); while[count b; c,:"c"$b; i:last where c="\n"; if[not null i; x ` vs (i+1)#c; c:(i+1)_c]; b:read1(h;z)]; if[count tail:` vs c; x tail]};
    (x;h;z); {[h;e] hclose h; 'e}h]; hclose h;};
.Q.fps:{[x;y] .Q.fpn[x;y;131000]};

/ ---- Modules (ref/dotm.md, ref/dotq.md#msp-module-search-path, #rp-resolve-path, ref/dotz.md#zm-module-namespace) ----
.Q.m.SP:{x where 0<count each x}($[.z.o like "w*";";";":"] vs getenv`QPATH),{$[count x;x,y;""]}'[getenv `QHOME`HOME;("/mod";"/.kx/mod")];
.Q.rp:{[path] $[10h=type path;.Q.c.rp path;(s:string path) like ":::*";`$":",.Q.c.rp 1_s;path]};
/ a.b is a/b.q, a/b/init.q or the platform's library a/b.li64.so under a search path (KxSystems/module-template
/ docs/install.md); a name with leading dots starts at the loading module, each dot after the first one level up
/ (KxSystems/datagen devops/test.q `...devops, KxSystems/logging log.q `..printf)
.Q.i.modlib:".",.Q.c.plat[],$[.z.o like "w*";".dll";".so"];
.Q.i.modroot:{[up] .Q.c.beside "::",raze(up-1)#enlist "../"};
.Q.i.modfiles:{[name]
  s:string name; up:(s=".")?0b;
  roots:$[up;enlist .Q.i.modroot up;.Q.m.SP];
  files:raze {$[count x;x,"/";x]}'[roots],/:\:("/" sv "." vs up _ s),/:(".q";"/init.q";.Q.i.modlib);
  files where {x~key x} each `$":",/:files};
.Q.i.modfile:{[name] if[not count files:.Q.i.modfiles name;'string name]; first files};
/ a name the search path does not hold falls back only to the standard library it names here, its .i and .c names
/ kept back: matching the last segment would hand a KX module one of ours with another API
.Q.m.lib:`kx.os`os!`os`os;
.Q.i.lib:{[name] if[not name in key .Q.m.lib;'string name]; e:get ` sv `,.Q.m.lib name; (key[e] except ``i`c)#e};
/ kdbx-modules di/k4unit/init.q: the folder moduletest reads a module's test.csv from
.Q.m.mp:{[name] .Q.c.mp .Q.i.modfile name};
/ a.b lives in `.m.a.0b (kdbx-modules di/timer/test.csv, kdb-q-ext-vscode scoping.json); a dotted name counts from
/ the namespace of the module that is loading, and outside one from its folder, so two scripts' ..foo stay apart
.Q.i.modns:{[name]
  s:string name; up:(s=".")?0b; d:string system "d";
  / a folder is one segment, the digest of its path: a path is too long and too free to be a name
  inside:$[up&d like ".m.*";(1-up)_"." vs 3_d;up;enlist "s",raze string 4#md5 .Q.i.abspath .Q.i.modroot up;()];
  segs:inside,"." vs up _ s;
  `$".m.","." sv @[segs;((count inside)_til count segs) except 0;"0",]};
/ a path as one spelling of its file: absolute, with . and .. folded away
.Q.i.abspath:{[path]
  p:ssr[;"\\";"/"] $[(path like "/*") or path like "?:*";path;(system "cd"),"/",path];
  $[p like "?:*";"";"/"],"/" sv {$[y~"..";-1_x;(y~"") or y~enlist ".";x;x,enlist y]}/[();"/" vs p]};
.Q.i.mods:(`symbol$())!`symbol$();
.Q.i.export:{[ns] $[`export in key ns;get .Q.dd[ns;`export];(::)]};
/ what a failed load left in ns goes before a retry; the modules loaded anywhere below it stay
.Q.i.clear:{[ns] below:(1+count string ns)_/:k where (k:string key .Q.i.mods) like string[ns],".*";
  if[count left:(1_key ns) except `$first each "." vs/:below;![ns;();0b;left]];};
/ a q file loads into the current namespace; a library's kexport[] is its export (module-template clib/example.c)
.Q.i.load:{[file] $[file like "*.q";system "l ",file;`export set ((`$":",file) 2: (`kexport;1))[]];};
/ a module loads once into its namespace, its unqualified globals its own, and answers its export
.Q.i.use:{[name]
  if[-11h<>type name;'`type];
  if[(ns:.Q.i.modns name) in key .Q.i.mods;:.Q.i.export ns];
  if[not count files:.Q.i.modfiles name;:.Q.i.lib name];
  file:first files;
  d:system "d"; system "d ",string ns; outer:.Q.c.module `$file;
  .Q.i.clear ns;
  .Q.i.mods[ns]:`$file;
  r:@[{.Q.i.load x;1b};file;::];
  .Q.c.module outer; system "d ",string d;
  if[not r~1b;.Q.i.mods _:ns;'r];
  .Q.i.export ns};
/ a.b:c is c as module a.b's library provides it, (name;args) handing it args: kprovide[c;1_(name;args)] runs in
/ the module's namespace and leaves c's export below it (KxSystems/fusionx fusion.c kprovide, blas/t.q:1; a guess)
.Q.i.provide:{[x]
  if[-11h<>type name:$[0h=type x;first x;x];'`type];
  e:.Q.i.use base:`$first s:":" vs string name;
  if[1=count s;:e];
  if[(sub:.Q.dd[ns:.Q.i.modns base;`$last s]) in key .Q.i.mods;:.Q.i.export sub];
  d:system "d"; system "d ",string ns;
  r:.[{((hsym .Q.i.mods x) 2: (`kprovide;2))[y;z];1b};(ns;`$last s;1_(),x);::];
  system "d ",string d;
  if[not r~1b;'r];
  .Q.i.mods[sub]:.Q.i.mods ns;
  .Q.i.export sub};
