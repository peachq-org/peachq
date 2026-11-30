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

