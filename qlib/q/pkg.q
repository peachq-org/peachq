/ pkg.q - package loading: .pkg.loadq[`:dirlist] loads every .q file under the directories, then runs each namespace's init*
/ Nothing here reaches .fs until .pkg.qunit has loaded the project's q/, so on kx q that q/ must hold fs.q and path.q.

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

/ Set the root and load every file in its q/ directory, as named relative to the working directory; a failing
/ file fails the call.
/ @param dir (string, symbol or file symbol) the project root
/ @return the files loaded
loadProject:{[dir] .pkg.setRoot dir; d:hsym `$(.pkg.i.trim .pkg.i.text dir),"/q";
    $[11h=type key d; .pkg.loadQFilesIn enlist d; `$()]};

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
    .pkg.loadQFilesIn enlist hsym `$(.pkg.i.trim .pkg.i.text o`root),"/test";
    s:.pkg.i.text o`scratch; if[.fs.isdir s; .fs.rmtree s]; .fs.makedirs s;
    system "cd ",s;
    .qunit.expectedPath:.pkg.getPath `:test/expected;
    system "c 2000 2000";
    .qunit.runTests `include`exclude#o};

/ What a run is worth to its caller, the place a run's results are handled once it ends.
/ @param r (table) as returned by .pkg.qunit
/ @return the count of tests that neither passed, failed as known, nor were skipped: an exit code
process:{[r] sum not r[`status] in `pass`kfail`skip};
