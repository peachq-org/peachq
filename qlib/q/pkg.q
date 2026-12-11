/ pkg.q - package loading: .pkg.loadq[`:dirlist] loads every .q file under the directories, then runs each namespace's init*

system "d .pkg";

/ Question should errors be thrown or logged while loading

lg:{-1 string[.z.t],$[type[x]=98h; "\r\n"; "  "],$[type[x] in 10 -10h; x; .Q.s x]; x};

/ Given a list of directories search full depth and load all .q/.k files in those directories
/ @param dirList (Symbol List) - Paths ot load
loadQFilesIn:{ [dirList]
    getFiles:{raze {{` sv x} each x,/:key x} each x};
    qFiles:{x where x like "*.[kq]"} getFiles dirList;
    {-1 "Loading ",s:string x; @[system;"l ",s;{-1 "Failed to load ",x," Error:",y; 'y}[s;]]} each qFiles;
    qFiles };

loadq:{ [dirList]
    .pkg.loadQFilesIn dirList;
    / find all namespaces
    nsList:`$".",/:string (key `) except `q`Q`h`j`o;
    .pkg.i.init each raze findFuncs[;"init*";0b] each nsList; };


/ find functions with a certain name pattern within the selected namespace
/ @param logEmpty (boolean) If set to true write to log that no funcs found otherwise stay silent
findFuncs:{ [ns; pattern; logEmpty]
        fl:{x where x like y}[system "f ",string ns; pattern];
        if[logEmpty or 0<count fl; lg string[ns]," ",pattern," found: `","`" sv string fl];
        $[ns~`.; fl; `${"." sv x} each string ns,/:fl]};


/ attempt to run 0-arg function or throw an error
i.init:{ [func]
    lg "Running func:",string func;
    @[value func;::;{'lg "setUpError",x}]};

i.win:{[] "w"=first string .z.o};

i.text:{[p] s:$[10h=abs type p; (),p; string p]; s:$[":"=first s; 1_s; s]; s:$[.pkg.i.win[]; ssr[s;"\\";"/"]; s];
    $["-"=first s; "./",s; s]};

/ A q project is a root holding q/ (code), test/ (tests and the files beside them) and files/ (other data,
/ files/large for data that may be absent). .pkg.root is the absolute root, set only by setRoot.
i.abs:{[s] $[("/"=first s) or (.pkg.i.win[]) and ":"=s 1; s; (.pkg.i.text system "cd"),"/",s]};
i.trim:{[s] while[(1<count s) and "/"=last s; s:-1_s]; $[s like "*/."; -2_s; s]};

/ @param dir (string, symbol or file symbol) the project root, absolute or relative to the working directory
/ @return the root as a file symbol
setRoot:{[dir] .pkg.root:hsym `$.pkg.i.trim .pkg.i.abs .pkg.i.text dir};

/ @param p (string, symbol or file symbol) a path relative to the project root, e.g. `:test/fixtures/csv/a.csv
/ @return the absolute file symbol
getPath:{[p] if[not `root in key `.pkg; '"root: no project root, call .pkg.setRoot or .pkg.loadProject first"];
    hsym `$(1_string .pkg.root),"/",.pkg.i.text p};

/ Set the root and load path.q, fs.q and pkg.q from its q/ directory, as named relative to the working directory;
/ a failing file fails the call.
/ @param dir (string, symbol or file symbol) the project root
/ @return the files loaded
loadProject:{[dir] .pkg.setRoot dir; d:(.pkg.i.trim .pkg.i.text dir),"/q/";
    {system "l ",x; x} each d,/:("path.q";"fs.q";"pkg.q")};

qunitDefaults:`root`include`exclude`scratch!(`:.;"";"";`:build/qunit);

/ The q binary as an absolute path, so a test that starts a child q still finds it after qunit changes directory.
/ A bare name is looked up as the OS's shell does: on Windows in the cwd and then PATH, as b or b.exe (`q` started as
/ q.exe is q.exe); elsewhere in PATH only, where an empty entry is the cwd.  A name found nowhere stays bare.
i.bin:{[b] if[any "/\\" in b; :.pkg.i.abs b];
    w:.pkg.i.win[];
    d:.pkg.i.text each (w#enlist system "cd"),{$[count x; x; enlist "."]} each $[w; ";"; ":"] vs getenv `PATH;
    c:raze {[n;d] (d,"/"),/:n}[$[w; (b;b,".exe"); enlist b]] each d;
    $[any e:{-11h=type key hsym `$x} each c; .pkg.i.abs first c where e; b]};

/ Run a project's qunit tests: load its q/ and test/ files, then run in a wiped scratch directory, so files the
/ tests write never land in the project; known values are read from test/expected under the root.
/   q -eval 'r:.pkg.qunit[`root`exclude!(`:qlib;"kafka,remote,massive,ai,large,aoc,capi")]; exit .pkg.process r'
/ @param opts (dict) root, include, exclude (as for .qunit.runTests), scratch
/ @return the .qunit.runTests table
qunit:{[opts] o:.pkg.qunitDefaults,opts; .pkg.bin:.pkg.i.bin first .z.X;
    .pkg.loadProject o`root;
    system "l ",(.pkg.i.trim .pkg.i.text o`root),"/q/qunit.q";
    d:hsym `$(.pkg.i.trim .pkg.i.text o`root),"/test";
    tf:{x where x like "*.[kq]"} {` sv x,y}[d] each key d;
    / a file that fails to load is reported and becomes an error row, so the rest still run
    bad:tf where 0<count each e:{@[{system "l ",1_string x; ""}; x; {[f;e] -1 "Failed to load ",(1_string f)," Error:",e; e}[x]]} each tf;
    s:.pkg.i.text o`scratch; if[.fs.isdir s; .fs.rmtree s]; .fs.makedirs s;
    system "cd ",s;
    .qunit.expectedPath:.pkg.getPath `:test/expected;
    system "c 2000 2000";
    r:.qunit.runTests `include`exclude#o;
    if[0=count bad; :r];
    r:r uj ([] status:(count bad)#`error; name:bad; msg:"load: ",/:e where 0<count each e);
    / runTests printed its verdict before the load failures were rows, so the last word counts them
    -1 "failed to load: "," " sv 1_'string bad;
    -1 .qunit.verdict r;
    r};

/ What a run is worth to its caller, the place a run's results are handled once it ends.
/ @param r (table) as returned by .pkg.qunit
/ @return the count of tests that neither passed, failed as known, nor were skipped: an exit code
process:{[r] sum not r[`status] in `pass`kfail`skip};

/ Child q processes, plain q over kx's `\q`: .pkg.start runs a script in a child of this q, .pkg.stop ends it.
/ The budgets, in milliseconds, for test children (measured 2026-12-11, slowest ordinary child: port 124ms, answer
/ 51ms, on Windows).  waitMs: a child writing its port, a failed one exiting, its files coming free on Windows.
/ startMs: a child loading its script and answering hopen, longer than hopen's own 5s.  A namespace whose children
/ need more sets them in its beforeNamespace and puts them back in its afterNamespace.
waitMs:2000;
startMs:10000;

/ The child's bootstrap, written into its temp dir by start: a file under q/ would run in every project load.  It
/ writes its port before loading the script, so the parent's hopen waits, up to startMs, until it serves; the last line
/ marks the port file whole, as plain q has no rename.  The script's .z.po/.z.pc are wrapped once it has loaded:
/ the first connection is the parent's, and only its close ends the child, so a server's clients come and go.
i.boot:("{[dir;script;cwd;idle] f:{hsym `$x,\"/\",y}[dir];";
    " h:system \"cd\"; system \"cd \",dir; system \"1 out.txt\"; system \"2 err.txt\"; system \"cd \",h;";
    " if[0=system \"p\"; system \"p 0W\"];";
    " f[\"port.txt\"] 0: (string system \"p\"; string .z.i; \"ready\");";
    " if[count cwd; system \"cd \",cwd];";
    " if[count script; @[system; \"l \",script; {-2 \"'\",x; exit 1}]];";
    " if[idle; system \"t \",string idle; .z.ts:{[f;d;t] if[0=count .z.W; n:$[\"w\"=first string .z.o; \"NUL\"; \"/dev/null\"];";
    "   system \"1 \",n; system \"2 \",n; @[hdel; ; ::] each (f each (\"out.txt\";\"err.txt\";\"port.txt\";\"boot.q\")),hsym `$d; exit 0]}[f;dir]];";
    " g:{@[value; x; {[e] {[h]}}]};";
    " .z.po:{[po;pc;p] .z.po:po; .z.pc:{[pc;p;h] if[h=p; exit 0]; pc h}[pc;p]; po p}[g`.z.po; g`.z.pc];}");

/ the children started and not yet stopped; a reload of this file keeps them
i.handles:@[get; `.pkg.i.handles; {[e] ([handle:`int$()] port:`long$(); pid:`int$(); dir:`symbol$(); out:`symbol$();
    err:`symbol$())}];

/ Apply f to args until it answers 1b or a non-empty list, for up to waitMs; an error counts as not yet.  A busy loop:
/ plain q sleeps only through a shell command, and a child is ready or gone within milliseconds.
i.waitFor:{[f;args] t:.z.p+"n"$1e6*.pkg.waitMs;
    while[not {$[-1h=type x; x; 0<count x]} r:.[f; args; ()]; if[t<.z.p; '"pkg: no answer in ",string[.pkg.waitMs],"ms"]];
    r};

i.file:{[dir;name] hsym `$(1_string dir),"/",name};

/ Wait until a child that failed to start has gone: its port refuses.  A child writes nothing into its temp dir as
/ it exits, since stop removes that dir without waiting and a late write would recreate it.
i.ended:{[port] if[not .[.pkg.i.waitFor; ({[p] @[{hclose hopen (hsym `$"::",string x; 100); 0b}; p; 1b]}; enlist port); 0b];
    '"pkg: the child on port ",string[port]," has not exited"]};

/ a Windows child still holds its files a moment after it exits, so the remove is retried
i.rm:{[dir] .pkg.i.waitFor[{.fs.rmtree x; 1b}; enlist dir]};

/ a string as a q string literal
i.lit:{"\"",ssr[ssr[x;"\\";"\\\\"];"\"";"\\\""],"\""};

/ Apply f to x with the environment variables of the dict env set, then put each back.  A variable that was unset
/ comes back set to "", as plain q's getenv cannot tell unset from empty.
i.withEnv:{[env;f;x] k:key env; old:getenv each k;
    r:@[{[k;v;f;x] k setenv' v; f x}[k;value env;f]; x; {[k;old;e] k setenv' old; 'e}[k;old]];
    k setenv' old;
    r};

/ Start a q script in a child of this q, listening on a port the OS picks unless args name one.  Its stdout and
/ stderr go to the out and err files of its temp dir, and it exits when the handle answered here closes.
/ Logs the command line it launches the child with, before it runs.
/   h:.pkg.start[`:server.q; ("-s";"2")]; h "1+1"; .pkg.stop h
/   h:.pkg.start[`:server.q; `args`env!(("-s";"2"); enlist[`TZ]!enlist "UTC")]
/   h:.pkg.start[::; ()]; h (.fooTest.serve; ::)
/   h:.pkg.start[`:/abs/tick.q; `args`cwd!(("sym";"/tmp/log"); "/abs/fixtures")]
/ @param script (string, symbol or file symbol) the script, relative to the working directory or absolute; :: for a
/   bare server, set up by what its handle is sent
/ @param args (string list) the child's .z.x and flags, one string each and none holding a space; or a dict of
/   args, env and cwd: env a dict of environment variable to string, set for the child only; cwd the directory the
/   child changes to before loading the script, relative to this q's working directory or absolute, else this q's;
/   dangerousDontCheckHandle 1b for a child that refuses plain IPC (-E 2): no hopen, the port is answered, and the
/   child takes over .z.ts to exit once it has no connection at a startMs tick
/ @return the handle, a key of .pkg.i.handles: port, pid, the temp dir and the out and err files; with
/   dangerousDontCheckHandle the port, which also keys the child's row
/ @throws start: <error> when the script fails to load, the error the child wrote to its err file; else that the child
/   exited, or did not answer within startMs, with its last 3 stderr and stdout lines and its temp dir, kept
start:{[script;args] o:(`args`env`cwd`dangerousDontCheckHandle!(();()!();"";0b)),$[99h=type args; args; enlist[`args]!enlist args];
    dir:hsym `$.fs.mkdtemp[];
    / `\1` and `\2` take one token, so the boot names its files from inside its dir; cmd expands % even inside quotes
    boot:@[.fs.quote; 1_string .pkg.i.file[dir;"boot.q"];
        {[d;e] .pkg.i.rm d; '"start: the temp dir cannot be named on a command line: ",1_string d}[dir]];
    .pkg.i.file[dir;"boot.q"] 0: (-1_.pkg.i.boot),enlist last[.pkg.i.boot],"[",.pkg.i.lit[1_string dir],";",
        .pkg.i.lit[$[(::)~script; ""; .pkg.i.abs .pkg.i.text script]],";",
        .pkg.i.lit[$[count o`cwd; .pkg.i.abs .pkg.i.text o`cwd; ""]],";",string[o[`dangerousDontCheckHandle]*.pkg.startMs],"];";
    .pkg.lg ".pkg.start: ",c:" " sv (enlist "q"; boot),o`args;
    @[.pkg.i.withEnv[o`env; system]; c; {[d;e] .pkg.i.rm d; 'e}[dir]];
    r:.pkg.i.waitFor[{r:read0 x; $["ready"~last r; r; ()]}; enlist .pkg.i.file[dir;"port.txt"]];
    port:"J"$r 0;
    if[o`dangerousDontCheckHandle;
        `.pkg.i.handles upsert (`int$port; port; "I"$r 1; dir; .pkg.i.file[dir;"out.txt"]; .pkg.i.file[dir;"err.txt"]);
        :`int$port];
    t:.z.p; h:@[hopen; (hsym `$"::",string port; .pkg.startMs); 0Ni];
    if[null h; late:.pkg.startMs<=(`long$.z.p-t)%1e6; if[not late; .pkg.i.ended port];
        o:{read0 .pkg.i.file[x;y]}[dir] each ("err.txt";"out.txt"); e:{x where "'"=first each x} o 0;
        if[count e; .pkg.i.rm dir; '"start: ",1_first e];
        '"start: ",$[late; "the child (pid ",r[1],") did not answer in ",string[.pkg.startMs],"ms"; "the child exited"],
            "; its last stderr, then stdout: ",(" | " sv raze {neg[3&count x]#x} each o),"; its files: ",1_string dir];
    / a row holding this handle is a child whose handle was closed by hand, so it has exited
    if[h in exec handle from .pkg.i.handles; .pkg.i.rm .pkg.i.handles[h;`dir]];
    `.pkg.i.handles upsert (h; port; "I"$r 1; dir; .pkg.i.file[dir;"out.txt"]; .pkg.i.file[dir;"err.txt"]);
    h};

/ Stop a child: send it exit, close its handle and remove its temp dir, without waiting (test tooling).  Closing the
/ handle is what ends a Windows child reliably.  A handle closed by hand and reused by another connection before the
/ stop would be closed too: accepted, as tests do not do that.  Logs one line per child: handle and pid.
/ @param h (int or ::) a handle .pkg.start answered (an unchecked child's port), or :: for every child still running
/ @return the handles stopped
stop:{[h] if[(::)~h; :.pkg.stop each exec handle from .pkg.i.handles];
    if[not h in exec handle from .pkg.i.handles; '"stop: not a child: ",string h];
    c:.pkg.i.handles h;
    .pkg.lg ".pkg.stop: handle ",string[h]," pid ",string c`pid;
    delete from `.pkg.i.handles where handle=h;
    / an unchecked child (keyed by its port) has no handle here: it exits when idle, removing what Windows kept open
    if[h=c`port; @[.fs.rmtree; c`dir; ::]; :h];
    @[{[h;p] neg[h]({if[.z.i=x; exit 0]}; p); neg[h][]}[;c`pid]; h; ::];
    @[hclose; h; ::];
    .pkg.i.rm c`dir;
    h};

/ The child's bootstrap for a (file; function) run: load the project and the file, call the function, exit.
i.runBoot:"{[c] system \"l \",c 0; .pkg.loadProject c 1; system \"l \",c 2; @[value c 3; c 4; {-2 \"'\",x; exit 1}]; exit 0} get hsym `$";

/ Run a child q to completion and wait for it, started by the binary's path: kx's blocking spelling, as a bare q is
/ the background launcher.  Its stdin, stdout, stderr and exit code go through files in a temp dir, removed after.
/   r:.pkg.run[(`:test/fooTest.q;`.fooTest.child); 42; ::]
/   r:.pkg.run[`:s.q; ("-q";"a"); `stdin`env!(enlist "\\\\"; enlist[`TZ]!enlist "UTC")]
/ @param x a (file; function) pair: the file, relative to the project root or absolute, is loaded after the project's
/   path.q, fs.q and pkg.q, the function is called with args, and the child exits 0, or 1 after writing its error to
/   stderr.  Else a script run with args as its command line, for a test
/   whose subject is the file; () or :: is q alone.
/ @param args the function's argument, or else the command line: strings, each one argument as the child gets it
/ @param opts (dict or ::) stdin (string list, else empty) and env (dict of environment variable to string)
/ @return `rc`out`err!(exit code; stdout lines; stderr lines)
run:{[x;args;opts] o:(`stdin`env!(();()!())),$[99h=type opts; opts; ()!()];
    dir:hsym `$.fs.mkdtemp[];
    r:@[.pkg.i.run[x;args;o]; dir; {[d;e] .pkg.i.rm d; 'e}[dir]];
    .pkg.i.rm dir;
    r};

i.run:{[x;args;o;dir] f:.pkg.i.file dir;
    pair:(type[x] in 0 11h) and 2=count x;
    if[pair; s:.pkg.i.text x 0;
        f["call"] set (1_string .pkg.getPath `:q/pkg.q; 1_string .pkg.root;
            $[s~.pkg.i.abs s; s; 1_string .pkg.getPath s]; x 1; args);
        f["boot.q"] 0: enlist .pkg.i.runBoot,.pkg.i.lit 1_string f"call"];
    / a script or a bare q runs the caller's command line as given, as its .z.X is what such a test reads
    cmd:$[pair; (1_string f"boot.q"; "-q"); (x~(::)) or 0=count x; args; (enlist .pkg.i.abs .pkg.i.text x),args];
    .pkg.i.prog[".pkg.run"; enlist[$[`bin in key `.pkg; .pkg.bin; .pkg.i.bin first .z.X]],cmd; o]};

/ Run a program to completion through the shell, the one place a child's exit code is read.  Its stdin, stdout and
/ stderr go through files in a temp dir, removed after; cmd.exe reads %errorlevel% before a line runs, so call reads it.
/ Logs the command line before it runs.
/   r:.pkg.prog[("python3";"-V"); ::]
/ @param words (string list) the program and its arguments, each quoted so the shell reads none of them
/ @param opts (dict or ::) stdin (string list, else empty) and env (dict of environment variable to string)
/ @return `rc`out`err!(exit code; stdout lines; stderr lines)
prog:{[words;opts] .pkg.i.prog[".pkg.prog"; words; opts]};

i.prog:{[name;words;opts] o:(`stdin`env!(();()!())),$[99h=type opts; opts; ()!()];
    d:hsym `$.fs.mkdtemp[]; f:.pkg.i.file d; f["in"] 0: o`stdin; w:.pkg.i.win[];
    c:" " sv (enlist .fs.quote first words),($[w; {"\"",x,"\""}; .fs.quote] each 1_words),
        {x,.fs.quote 1_string y}'[("<";">";"2>"); f each ("in";"out";"err")];
    .pkg.lg name,": ",c;
    rc:last .pkg.i.withEnv[o`env; system] $[w; "call ",c," & call echo %^errorlevel%"; c,"; echo $?"];
    r:`rc`out`err!("J"$trim rc; read0 f"out"; read0 f"err");
    .pkg.i.rm d;
    r};
