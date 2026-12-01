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
    run each raze findFuncs[;"init*";0b] each nsList; };


/ find functions with a certain name pattern within the selected namespace
/ @param logEmpty (boolean) If set to true write to log that no funcs found otherwise stay silent
findFuncs:{ [ns; pattern; logEmpty]
        fl:{x where x like y}[system "f ",string ns; pattern];
        if[logEmpty or 0<count fl; lg string[ns]," ",pattern," found: `","`" sv string fl];
        $[ns~`.; fl; `${"." sv x} each string ns,/:fl]};


/ attempt to run 0-arg function or throw an error
run:{ [func]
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
/ It names the file that exists: `q` started as q.exe is q.exe.
i.bin:{[b] $[any "/\\" in b; .pkg.i.abs b; any e:{-11h=type key hsym `$x} each c:(b;b,".exe"); .pkg.i.abs first c where e; b]};

/ Run a project's qunit tests: load its q/ and test/ files, then run in a wiped scratch directory, so files the
/ tests write never land in the project; known values are read from test/expected under the root.
/   r:.pkg.qunit[`root`exclude!(`:qlib;"kafka,remote,massive,ai")]; exit .pkg.process r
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
waitMs:10000; / the budget, in milliseconds, for a child to write its port and to be gone once stopped

/ The child's bootstrap, written into its temp dir by start: a file under q/ would run in every project load.  It
/ writes its port before loading the script, so the parent's hopen blocks until the child serves; the last line
/ marks the port file whole, as plain q has no rename.  The script's .z.po/.z.pc/.z.exit are wrapped once it has
/ loaded: the first connection is the parent's, and only its close ends the child, so a server's clients come and go.
i.boot:("{[dir;script] f:{hsym `$x,\"/\",y}[dir];";
    " system \"1 \",1_string f\"out.txt\"; system \"2 \",1_string f\"err.txt\";";
    " .z.exit:{[m;c] m 0: enlist string c}[f\"exited.txt\"];";
    " if[0=system \"p\"; system \"p 0W\"];";
    " f[\"port.txt\"] 0: (string system \"p\"; string .z.i; \"ready\");";
    " @[system; \"l \",script; {-2 \"'\",x; exit 1}];";
    " g:{@[value; x; {[e] {[h]}}]};";
    " .z.exit:{[e;m;c] e c; m 0: enlist string c}[g`.z.exit; f\"exited.txt\"];";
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

i.exited:{[dir] -11h=type key .pkg.i.file[dir;"exited.txt"]};

/ Wait until a child has run its .z.exit.  Only past the budget is its port probed, for a child that died without
/ one: a probe of a live child would show its .z.po and .z.pc a connection of the parent's.
i.ended:{[dir;port] if[not .[.pkg.i.waitFor; (.pkg.i.exited; enlist dir); 0b];
    if[@[{hclose hopen x; 1b}; port; 0b]; '"pkg: the child on port ",string[port]," has not exited"]]};

/ a Windows child still holds its files a moment after it exits, so the remove is retried
i.rm:{[dir] .pkg.i.waitFor[{.fs.rmtree x; 1b}; enlist dir]};

/ Start a q script in a child of this q, listening on a port the OS picks unless args name one.  Its stdout and
/ stderr go to the out and err files of its temp dir, and it exits when the handle answered here closes.
/   h:.pkg.start[`:server.q; ("-s";"2")]; h "1+1"; .pkg.stop h
/ @param script (string, symbol or file symbol) the script, relative to the working directory or absolute
/ @param args (string list) the child's .z.x and flags, one string each and none holding a space
/ @return the handle, a key of .pkg.i.handles: port, pid, the temp dir and the out and err files
/ @throws start: <error> when the script fails to load, the error the child wrote to its err file
start:{[script;args]
    dir:hsym `$.fs.mkdtemp[];
    / `\1` and `\2` take one token, and sh and cmd read the rest even inside quotes
    if[any (1_string dir) in " \"$`\\%"; .pkg.i.rm dir; '"start: the temp dir cannot be named on a command line: ",1_string dir];
    lit:{"\"",ssr[ssr[x;"\\";"\\\\"];"\"";"\\\""],"\""};
    .pkg.i.file[dir;"boot.q"] 0: (-1_.pkg.i.boot),enlist last[.pkg.i.boot],"[",lit[1_string dir],";",
        lit[.pkg.i.abs .pkg.i.text script],"];";
    @[system; " " sv (enlist "q"; 1_string .pkg.i.file[dir;"boot.q"]),args; {[d;e] .pkg.i.rm d; 'e}[dir]];
    r:.pkg.i.waitFor[{r:read0 x; $["ready"~last r; r; ()]}; enlist .pkg.i.file[dir;"port.txt"]];
    port:"J"$r 0;
    h:@[hopen; port; 0Ni];
    if[null h; .pkg.i.ended[dir;port]; e:{x where "'"=first each x} read0 .pkg.i.file[dir;"err.txt"];
        .pkg.i.rm dir; '"start: ",$[count e; 1_first e; "the child exited"]];
    / a row holding this handle is a child whose handle was closed by hand, so it has exited
    if[h in exec handle from .pkg.i.handles; .pkg.i.rm .pkg.i.handles[h;`dir]];
    `.pkg.i.handles upsert (h; port; "I"$r 1; dir; .pkg.i.file[dir;"out.txt"]; .pkg.i.file[dir;"err.txt"]);
    h};

/ Stop a child: close its handle, wait until it has exited and remove its temp dir.  A child whose handle was closed
/ by hand has exited, and its handle number may name another connection by now, so it is not closed again.
/ @param h (int or ::) a handle .pkg.start answered, or :: for every child still running
/ @return the handles stopped
stop:{[h] if[(::)~h; :.pkg.stop each exec handle from .pkg.i.handles];
    if[not h in exec handle from .pkg.i.handles; '"stop: not a child: ",string h];
    c:.pkg.i.handles h;
    delete from `.pkg.i.handles where handle=h;
    if[not .pkg.i.exited c`dir; @[hclose; h; ::]];
    .pkg.i.ended[c`dir; c`port];
    .pkg.i.rm c`dir;
    h};
