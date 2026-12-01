/ pkg.q - package loading: .pkg.loadq[`:dirlist] loads every .q file under the directories, then runs each namespace's init*
/ The public functions are .pkg.loadq[`:dirlist] and the portable directory helpers .pkg.mkdir and .pkg.rmtree, plain q
/ so a suite runs on kx q, where .fs.rmtree is absent.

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
/ cmd.exe expands %NAME% even inside quotes, so such a path cannot be passed literally
i.sh:{[s] $[not .pkg.i.win[]; "'",ssr[s;"'";"'\\''"],"'"; "%" in s; '`domain; "\"",ssr[s;"/";"\\"],"\""]};
i.dirForm:{[s] s:$[.pkg.i.win[]; lower ssr[s;"\\";"/"]; s]; s,$["/"=last s; ""; "/"]};

/ make a directory and any missing parents; an existing directory is no error, an existing file is 'domain
/ @param p (string, symbol or file symbol) the directory
/ @return p
mkdir:{[p]
    s:.pkg.i.text p;
    if[-11h=type key hsym `$s; '`domain];
    a:.pkg.i.sh s;
    system $[.pkg.i.win[]; "if not exist ",a," mkdir ",a; "mkdir -p ",a];
    p};

/ delete a directory and everything in it; a link inside it is removed, never followed. A root, the working
/ directory, any directory above it, a last component of . or .., and a file are 'domain; a missing path is 'io
/ @param p (string, symbol or file symbol) the directory
/ @return p
rmtree:{[p]
    s:.pkg.i.text p;
    while[(1<count s) and "/"=last s; s:-1_s];
    if[(s~"") or (s~enlist "/") or (2=count s) and ":"=s 1; '`domain];
    if[any (last "/" vs s)~/:(enlist ".";".."); '`domain];
    k:type key hsym `$s;
    if[-11h=k; '`domain];
    if[11h<>k; '`io];
    a:.pkg.i.sh s;
    / physical, as rm resolves it: a logical cd takes link/.. back through the link, so link/../x would pass
    t:.pkg.i.dirForm first system $[.pkg.i.win[]; "pushd ",a," && cd"; "(CDPATH= cd -P ",a," && pwd -P)"];
    if[t~(count t)#.pkg.i.dirForm system "cd"; '`domain];
    system $[.pkg.i.win[]; "rmdir /s /q ",a; "rm -rf ",a];
    p};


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
i.bin:{[b] $[any "/\\" in b; .pkg.i.abs b; any {-11h=type key hsym `$x} each (b;b,".exe"); .pkg.i.abs b; b]};

/ Run a project's qunit tests: load its q/ and test/ files, then run in a wiped scratch directory, so files the
/ tests write never land in the project; known values are read from test/expected under the root.
/   r:.pkg.qunit[`root`exclude!(`:qlib;"kafka,remote,massive,ai")]; exit .pkg.process r
/ @param opts (dict) root, include, exclude (as for .qunit.runTests), scratch
/ @return the .qunit.runTests table
qunit:{[opts] o:.pkg.qunitDefaults,opts; .pkg.bin:.pkg.i.bin first .z.X;
    .pkg.loadProject o`root;
    .pkg.loadQFilesIn enlist hsym `$(.pkg.i.trim .pkg.i.text o`root),"/test";
    s:.pkg.i.text o`scratch; if[11h=type key hsym `$s; .pkg.rmtree s]; .pkg.mkdir s;
    system "cd ",s;
    .qunit.expectedPath:.pkg.getPath `:test/expected;
    system "c 2000 2000";
    .qunit.runTests `include`exclude#o};

/ What a run is worth to its caller, the place a run's results are handled once it ends.
/ @param r (table) as returned by .pkg.qunit
/ @return the count of tests that neither passed, failed as known, nor were skipped: an exit code
process:{[r] sum not r[`status] in `pass`kfail`skip};
