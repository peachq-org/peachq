/ @ignore
/ Score .qcmd console transcripts: each file is replayed in a fresh peachq worker exactly as `q f.qcmd` replays it,
/ the replay lands under an out directory at the file's own relative path, and each replayed row is scored against the
/ transcript's by the row rule of tools/qcmd/run.sh.  The worker is launched with the setting flags this session was
/ started with (.z.X), not with settings changed since, and in this session's \classic mode.
/ .qcmd.e is never defined here: it is the whole-file load hook every .qcmd load looks up, set with .qcmd.set_load_hook.
/ @eg exit .qcmd.run `$"test/q/ipc"
/ @eg .qcmd.check[`tx.qcmd;`out`n!(`:replays;4)]

.qcmd.i.EMPTY:([] file:`symbol$(); line:`long$(); prompt:(); want:(); got:(); why:());

/ Set .qcmd.e, the function every .qcmd load hands the file's lines to in place of the built-in replay.
.qcmd.set_load_hook:{[f] .qcmd.e::f;};

/ Absolute against the working directory and lexically normal; a leading "/" or a drive ("c:/") is already absolute.
/ Symlinks are not resolved.
.qcmd.i.abspath:{[path]
  path:.path.string path;
  drive:{[path] (":/"~path 1 2) and (first path) in .Q.a,.Q.A};
  if[not ("/"=first path) or drive path; path:(system "cd"),"/",path];
  root:$[drive path; 2#path; ""];
  parts:"/" vs (count root)_path;
  parts:parts where not (0=count each parts) or parts~\:1#".";
  root,"/","/" sv {[kept;part] $[part~".."; -1_kept; kept,enlist part]}/[();parts]};

.qcmd.i.opts:{[opts]
  opts:(`out`n`setup!(::;10;::)),$[99h=type opts; opts; ()!()];
  if[not (type opts`n) in -5 -6 -7h; '`type];
  if[not ((::)~opts`setup) or (type opts`setup) within 100 112h; '`type];
  if[1>opts`n; '`domain];
  opts};

/ Replay and score every transcript under a path.
/ @param path (any) a .qcmd file, or a directory whose *.qcmd files at every depth are scored (*.win.qcmd excluded)
/ @param opts (dict) `out the replay directory (by default a temporary one, deleted after scoring), `n the workers
/ run at once (10), `setup a function each worker runs on its directory's path, from inside it, before the replay;
/ it runs in that fresh worker, so it can use only what it is given and what a fresh peachq has
/ @return (table) file line prompt want got why, one row per transcript row, line its prompt's 1-based line in the
/ file; why is "" for a pass, else output, prompt, no error, error, worker died or missing row
.qcmd.check:{[path;opts]
  / A source inside out is skipped: its replay target would be the source itself, deleted before the replay appends.
  plan:{[path;out]
    join:{[dir;rel] .path.string .path.join (dir;rel)};
    rel:.fs.walk[path;"*.qcmd"];
    rel:rel where not rel like "*.win.qcmd";
    src:$[.fs.isdir path; join[path] each rel; (count rel)#enlist .path.string path];
    absolute:.qcmd.i.abspath each src;
    keep:where not .str.startswith[absolute; out,"/"];
    ([] file:`$src keep; src:absolute keep; out:join[out] each rel keep; k:til count keep)};
  batch:{[setup;jobs]
    / Answers (worker;pid).  The worker appends, so a stale replay goes first; it replays in a directory of its own,
    / at the root context whatever a QINIT file left, as a fresh `q f.qcmd` does.
    / No local may share a .pq.conns[] column name: `where spec=alias` would compare two columns.
    start:{[setup;job]
      target:.path.path job`out;
      @[hdel;target;::];
      mode:$[system "classic"; (); ("-eval-before";"\\classic 0")];   / after QINIT, which -classic 0 is not
      launch:`argv`stdout`stderr!((.qcmd.i.flags .z.X),mode;target;target);
      worker:@[.pq.hopen_qspawn[`$"qcmdrun",string job`k];launch;{[err] `}];
      if[null worker; :(worker;0Ni)];
      conn:exec handle:first handle, pid:first pid from .pq.conns[] where spec=worker;
      replay:{[dir;setup;file] system "d ."; system "cd ",dir; setup dir; system "l ",file};
      @[neg conn`handle;(replay;job`dir;setup;job`src);::];
      (worker;conn`pid)};
    / A sync call on a dead worker's alias launches a fresh one, so a changed .z.i is a death too.
    finish:{[started]
      worker:first started;
      if[null worker; :1b];
      alive:@[{[worker;pid] pid~worker ".z.i"}[worker];last started;{[err] 0b}];
      @[hclose;worker;::];
      not alive};
    score:{[file;src;out;died]
      lines:{[file] @[read0;.path.path file;()] except\: "\r"};
      rows:{[lines;prose]
        at:where 0<.pq.i.qcmd_prompt each lines;
        blocks:1_'at _ lines;
        if[prose; blocks:{x where not x like "/[ \t]*"} each blocks];
        (lines at; {.str.strip "\n" sv x} each blocks; 1+at)};
      verdict:{[want_prompt;want;got_prompt;got]
        if[not want_prompt~got_prompt; :($[count got; got_prompt,"\n",got; got_prompt]; "prompt")];
        if[not "'"=first want; :(got; $[want~got; ""; "output"])];
        errs:{x where x like "'*"} "\n" vs got;
        if[0=count errs; :(got; "no error")];
        class:.str.rstrip first "\n" vs want;
        (first errs; $[any class~/:(1#"'";"'error"); ""; class~first errs; ""; "error"])};
      want:rows[lines src;1b];
      got:rows[lines out;0b];
      n:count want 0;
      if[0=n; :.qcmd.i.EMPTY];
      lost:(count got 0)_til n;
      res:verdict'[want 0;want 1;got[0] til n;got[1] til n];
      res:@[res;lost;:;(count lost)#enlist (""; $[died; "worker died"; "missing row"])];
      ([] file:n#file; line:want 2; prompt:want 0; want:want 1; got:res[;0]; why:res[;1])};
    jobs[`dir]:{.fs.mkdtemp[]} each jobs`k;
    started:start[setup] each jobs;
    died:finish each started;
    {@[.fs.rmtree;x;::]} each jobs`dir;
    raze score'[jobs`file;jobs`src;jobs`out;died]};
  opts:.qcmd.i.opts opts;
  own:(::)~opts`out;
  out:.qcmd.i.abspath $[own; .fs.mkdtemp[]; opts`out];
  score_all:{[plan;batch;path;out;n] jobs:plan[path;out]; .qcmd.i.EMPTY,$[count jobs; raze batch each n cut jobs; ()]};
  results:.[score_all;(plan;batch opts`setup;path;out;opts`n);::];
  if[own; @[.fs.rmtree;out;::]];
  if[10h=type results; 'results];
  results};

/ Replay and score like .qcmd.check, print each failing row and a pass count per file, and answer the exit code:
/ 0 when every row passes, 1 when any fails or there were none.
/ @param input (any) a path, or (path;opts) as .qcmd.check takes them
/ @eg exit .qcmd.run `$"test/q/ipc"
.qcmd.run:{[input]
  show_row:{[row]
    pad:ssr[;"\n";"\n        "];
    -1 string[row`file],":",string[row`line],": ",row`why;
    -1 "  ",row`prompt;
    -1 "  want: ",pad row`want;
    -1 "  got:  ",pad row`got;
    };
  args:$[0h=type input; input; (input;::)];
  opts:.qcmd.i.opts last args;
  results:.qcmd.check[first args;opts];
  ok:0=count each results`why;
  show_row each results where not ok;
  files:group results`file;
  {[file;ok] -1 string[file],": ",string[sum ok],"/",string count ok}'[key files;ok value files];
  if[not (::)~opts`out; -1 "replays: ",.qcmd.i.abspath opts`out];
  $[(0=count results) or not all ok; 1; 0]};

/ ---------------------------------------- the peachq test corpus ----------------------------------------

/ The setting flags in argv, each with its parameters: the options a `\` command also sets, and -q.
/ Arities are Q_OPTS' (src/qlang/q_dotz.c), so the parameters of an option left out are never read as flags.
.qcmd.i.flags:{[argv]
  arity:(`$("-b";"-c";"-C";"-e";"-E";"-g";"-l";"-L";"-m";"-o";"-p";"-P";"-q";"-r";"-s";"-S";"-t";"-T";"-u";"-U";"-w";
    "-W";"-z";"--port";"-eval";"-eval-before";"-duckdb";"-conn"))!0 2 2 1 1 1 0 0 1 1 1 1 0 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1;
  kept:`$("-c";"-C";"-e";"-g";"-o";"-P";"-q";"-s";"-S";"-t";"-T";"-W";"-z");
  i:1; out:();
  while[i<count argv;
    n:1+0^arity a:`$argv i;
    if[a in kept; out,:argv i+til n];
    i+:n];
  out};

/ A setup that links, into a worker's directory, each entry now in the working directory (read once, here): q cannot
/ tell a link from what it names, and in the gate's scratch directory every entry is one (tools/qscratch.sh).  q has no
/ verb that makes a link, so each is a shell command.  On Windows a symbolic link needs a privilege: a directory is a
/ junction, and a file a hard link, or a symbolic link where the worker is on another volume.
.qcmd.i.linkset:{[]
  here:system "cd";
  names:string key `:.;
  dirs:.fs.isdir names;
  link:$["w"=first string .z.o;
    {[here;dir;name;isdir] f:{"\"",ssr[x;"/";"\\"],"\""};
      to:f[dir,"/",name]," ",f here,"/",name;
      system $[isdir; "mklink /J ",to; "mklink /H ",to," >NUL 2>&1 || mklink ",to]};
    {[here;dir;name;isdir] f:{"'",ssr[x;"'";"'\\''"],"'"}; system "ln -s ",f[here,"/",name]," ",f dir,"/",name}];
  {[link;here;names;dirs;dir] link[here;dir]'[names;dirs];}[link;here;names;dirs]};

/ .qcmd.check over a corpus run from the gate's scratch directory, each worker seeing its links (tools/qscratch.sh).
/ @param dir (any) as .qcmd.check's path
.qcmd.corpus:{[dir] .qcmd.check[dir;(enlist `setup)!enlist .qcmd.i.linkset[]]};
