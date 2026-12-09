/ The operating system, as KDB-X's os module offers it (code.kx.com/kdb-x/modules/os/os.html); `use`kx.os` and
/ `use`os` answer these names when no module of that name is installed.  A file system call never signals: it answers
/ (`ok;payload) or (`err;`CODE;"message").  os.proc.start runs a program.
/ @eg
/ os:use`kx.os
/ os.mkdir `:a/b/c
/ os.proc.start[("ls";"-a");([stdout:`text])]

.os.i.win:{[] .z.o like "w*"};
.os.i.MSG:`EEXIST`ENOENT!("File exists";"No such file or directory");
.os.i.err:{[code] (`err;code;.os.i.MSG code)};
.os.i.null:{[] $[.os.i.win[]; "NUL"; "/dev/null"]};

/ whether the path names a symbolic link
/ @param path (any) a string or a file symbol
.os.islink:{[path]
    if[.os.i.win[]; :(`ok;0b)];
    (`ok;0<count system "if [ -L ",(.fs.quote 1_string .path.path path)," ]; then echo y; fi")};

/ whether the path names anything, a broken link included
/ @param path (any) a string or a file symbol
.os.pathexists:{[path] (`ok;.fs.exists[path] or last .os.islink path)};

/ make a directory and any missing parents; an existing path is EEXIST
/ @param path (any) a string or a file symbol
.os.mkdir:{[path]
    if[.fs.exists path; :.os.i.err`EEXIST];
    @[{.fs.makedirs x; enlist `ok}; path; {(`err;`EIO;x)}]};

/ the bytes the file takes on disk, its compressed size where it is compressed
/ @param path (any) a string or a file symbol
.os.fsize:{[path]
    if[not .fs.isfile path; :.os.i.err`ENOENT];
    (`ok;$[count z:-21!p:.path.path path; z`compressedLength; hcount p])};

/ up to n bytes of the file from offset o, as stored: a compressed file is not decompressed
/ @param path (any) a string or a file symbol
.os.read:{[path;o;n]
    p:.path.path path;
    n:0|n&last[.os.fsize p]-o;
    if[not count -21!p; :read1 (p;o;n)];
    if[.os.i.win[]; '"os.read: a compressed file's stored bytes need a POSIX shell"];
    hex:system "tail -c +",string[o+1]," ",(.fs.quote 1_string p)," | head -c ",string[n]," | od -An -v -tx1";
    "X"$2 cut raze hex except\: " "};

/ a hard link named link to the file target
/ @param target (any) a string or a file symbol
/ @param link (any) a string or a file symbol
.os.mkhlink:{[target;link]
    if[not .fs.exists target; :.os.i.err`ENOENT];
    if[.fs.exists link; :.os.i.err`EEXIST];
    t:.fs.quote 1_string .path.path target;
    l:.fs.quote 1_string .path.path link;
    @[{system x; enlist `ok}; $[.os.i.win[]; "mklink /H ",l," ",t; "ln -- ",t," ",l]; {(`err;`EIO;x)}]};

/ the environment, a dictionary of variable name to string
.os.env:{[]
    lines:system $[.os.i.win[]; "set"; "env"];
    lines:lines where {(0<i)&count[x]>i:x?"="} each lines;
    at:lines?\:"=";
    (`$at#'lines)!(1+at)_'lines};

/ suspend this process
/ @param t (any) milliseconds as a short, int or long, or a timespan, time or second
.os.sleep:{[t]
    ms:$[(abs type t) in 5 6 7h; t; `long$(`timespan$t)%1000000];
    system $[.os.i.win[]; "powershell -NoProfile -c Start-Sleep -m ",string ms; "sleep ",.Q.f[3;ms%1000]];};

/ a program and its arguments as one command line, each word quoted so the shell reads none of them.  env replaces the
/ environment: a name it holds at another value is set and one it lacks is unset (env -u), so an inherited value
/ passes through as it is; Windows only sets
.os.i.cmdline:{[words;env]
    quote:$[.os.i.win[]; {"\"",x,"\""}; .fs.quote];
    line:" " sv (enlist .fs.quote first words),quote each 1_words;
    if[not count env; :line];
    names:k where not (value env)~'getenv each k:key env;
    vars:{[quote;k;v] quote string[k],"=",v}[quote]'[names;env names];
    if[.os.i.win[]; :raze[{"set ",x,"&& "} each vars],line];
    " " sv ("env";" " sv {"-u ",.fs.quote string x} each key[.os.env[]] except key env),vars,enlist line};

/ the redirections of stdin, stdout and stderr: "" leaves a stream alone, "&n" names a descriptor and ">f" appends
.os.i.redirect:{[io] " " sv {$[count y; x,$["&"=first y; y; ">"=first y; ">",.fs.quote 1_y; .fs.quote y]; ""]}'[("<";">";"2>");io] except enlist ""};

/ a stream's file in dir: a mode leaves it alone (pass), sends it nowhere (discard) or to stdout, else it is a file,
/ and text for stdin is written to it first
.os.i.stream:{[dir;name;mode]
    if[not -11h=type mode; (hsym `$dir,"/",name) 0: $[10h=type mode; enlist mode; mode]; :dir,"/",name];
    $[mode~`pass; ""; mode~`discard; .os.i.null[]; mode~`stdout; "&1"; dir,"/",name]};

/ the program run to its end: its exit code, and what it wrote that was asked for as text or bytes
.os.i.wait:{[words;o;dir]
    io:.os.i.stream[dir]'[("in";"out";"err");o`stdin`stdout`stderr];
    cmd:" " sv (.os.i.cmdline[words;o`env];.os.i.redirect io) except enlist "";
    / system appends its capture redirect, so the exit code goes to a file inside a group.  cmd /c strips a leading
    / quote, and reads %errorlevel% before the line runs, so call reads it again after, into the capture's last line
    out:system $[.os.i.win[]; "call ",cmd," & call echo %^errorlevel%"; "{ ",cmd,"; echo $? >",(.fs.quote dir,"/rc"),"; }"];
    rc:$[.os.i.win[]; last out; first read0 hsym `$dir,"/rc"];
    if[count passed:$[.os.i.win[]; -1_out; out]; -1 passed];
    kept:o[`stdout`stderr] in `text`bin;
    r:enlist[`status]!enlist "I"$trim rc;
    if[any kept; r:r,(`stdout`stderr where kept)!{$[x~`text; read0; read1] hsym `$y}'[o`stdout`stderr where kept;io 1+where kept]];
    r};

/ the program started in the background, a handle for each piped stream: fifos, so not on Windows
.os.i.start:{[words;o;dir]
    if[.os.i.win[]; '"os.proc.start: async needs a fifo, which Windows has not"];
    fifo:(`pipe~o`stdin),o[`stdout`stderr] in `text`bin`pipe;
    io:.os.i.stream[dir]'[("in";"out";"err");@[o`stdin`stdout`stderr;where fifo;:;`file]];
    / a passed stream is this q's own, appended to so that a file it goes to is not cut short
    io:{$[count x; x; y; ">/proc/",string[.z.i],"/fd/",string y; x]}'[io;0 1 2];
    if[any fifo; system "mkfifo "," " sv .fs.quote each io where fifo];
    / a stdin file is opened before the fork, so the temp dir can go before the program reads it
    text:not -11h=type o`stdin;
    open:$[text; "exec 3<",(.fs.quote io 0),"; "; ""];
    pid:"I"$last system open,.os.i.cmdline[words;o`env]," ",.os.i.redirect[@[io;0;:;$[text; "&3"; io 0]]]," & echo $!";
    h:{[f;i] hopen $[i; `$":fifo://",f; hsym `$f]}'[io where fifo;where fifo];
    (`pid,`stdin`stdout`stderr where fifo)!pid,h};

/ run a program: cmd is a command line split at spaces, or the program and its arguments as a list of strings, and
/ no shell reads either.  opts (a dictionary, or ::) holds async (1b answers at once), stdin (`pass, `discard, `pipe
/ when async, or text to send), stdout and stderr (`pass, `discard, `text, `bin; stderr also `stdout) and env (a
/ dictionary of every variable the program sees).  Waiting, it answers `status and the streams asked for; async, `pid
/ and a handle for each piped stream.
/ @param cmd (any) a string or a list of strings
/ @param opts (any) a dictionary or ::
.os.proc.start:{[cmd;opts]
    o:(`async`stdout`stderr`env!(0b;`pass;`pass;()!())),$[99h=type opts; opts; ()!()];
    if[not `stdin in key o; o[`stdin]:$[o`async; ""; `pass]];
    words:$[10h=type cmd; {x where 0<count each x} " " vs cmd; cmd];
    dir:.fs.mkdtemp[];
    r:@[$[o`async; .os.i.start; .os.i.wait][words;o]; dir; {[d;e] .fs.rmtree d; 'e}dir];
    .fs.rmtree dir;
    r};
