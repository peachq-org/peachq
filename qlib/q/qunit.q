/ qunit.q - unit testing for q similar to junit, cunit etc.
/ portable: must run on kx q
/ Tests should be specified in their own file/namespace       <br/>
/ Actual test functions should then be named test* and contain assertions.       <br/>
/ <br/>
/ Tests can either pass/fail/exception. Failure is caused by an assert failing.
/ You have the option of configuring qunit to halt on failed assertions allowing
/ you to step into the code at that point.
/ .
/ @author TimeStored.com
/ @website http://www.timestored.com/kdb-guides/kdb-regression-unit-tests
/ © TimeStored. SPDX-License-Identifier: MIT

/ @TODO mocking projections are broken, add test and fix.

system "d .qunit";

EMPTYAR:`actual`expected`msg!```;
FAIL: "assertionFailed"; / exception thrown on assertion fail

/ Controls where known expected values are loaded from and new results are saved to
expectedPath:`:expected;
actualPath:`:actual;
currentNamespaceBeingTested:`;
currentTestBeingTested:`;

debug:0b; / If true then do not run tests protected, i.e. break on assertion failures etc.
ignoreAllExceptions:0b; / Useful to generate all actual results. i.e. Set 1b, run all tests, copy actual to expected, Set 0b.

failFlag:0b;
r:1; / holder for result of \ts speed timing in runTests
ar:EMPTYAR; / holder for result of last assertion

mocks:{x!x}enlist (::); / dictionary from mock names to their original value etc.
unsetMocks:`$(); / list of variables that are mocked but were unset beforehand

l:("  ";"   "); / stores log entries to allow generating HTML report if required.
lg:{a:string[.z.t],$[type[x]=98h; "\r\n"; "  "],$[type[x] in 10 -10h; x; .Q.s x],"\r\n"; .qunit.l,:enlist a; if[not quiet; 1 a]; x};

quiet:0b;
/ Stop qunit printing while it runs: the log still fills .qunit.l, and runTests still returns its table.
/ @param b boolean 1b to silence, 0b to print as before (the default)
/ @return the previous setting
setQuiet:{[b] p:quiet; quiet::b; p};

/ put back a console size system "c" answered: a null (an auto-fit width) must go back as 0N, which string writes as ""
setConsole:{[c] system "c "," " sv {$[null x; "0N"; string x]} each c};

// Assert that the relation between expected and actual value holds
// @param actual An object representing the actual result value
// @param expected An object representing the expected value
// @param msg Description of this test or related message
// @return actual object
assertThat:{ [actual; relation; expected; msg]
    relationPassed:.[relation; (actual; expected); 0b];
    lg $[relationPassed; "passed"; "FAILED"]," -> ",msg;
    if[not relationPassed;
        lg "expected = ",200 sublist -3!expected;
        lg "actual = ",200 sublist -3!actual;];
    ar::`actual`expected`msg!(actual;expected;msg);
    doCheck[relationPassed;"assertThatFAIL"];
    actual};

// Make the test fail with given message. Useful for placing in 
// code areas that should never be ran or for marking incomplete test code.
fail:{ [msg] 
    failFlag::1b; 
    lg "FAILED -> ",msg;
    ar::`actual`expected`msg!(`fail;`;msg); 
    'fail};

/ If checkPassed is false, set the failFlag and possibly throw an exception.
doCheck:{ [checkPassed; failMsg] 
    failFlag::failFlag or not checkPassed;
    if[failFlag and not .qunit.ignoreAllExceptions;
        'failMsg];};
            
checkTable:{ [actual; expectedTbl]
    if[not .Q.qt expectedTbl; '"Expected must be table"];
    a:actual; e:expectedTbl;
    doCheck[.Q.qt actual; "expected an actual table"];
    doCheck[(asc cols a)~asc cols e; "tables have same columns"];
    doCheck[(count a)~count e; "tables have same number rows"];
    doCheck[(meta a)~meta e; "tables have same meta"];
    doCheck[(keys a)~keys e; "tables have same keys"];
    };

// Assert that actual and expected value are equal
// @param actual An object representing the actual result value
// @param expected An object representing the expected value
// @param msg Description of this test or related message
// @return actual object
assertEquals:{ [actual; expected; msg]
    a:actual; e:expected; / shortcuts
    ar::`actual`expected`msg!(actual;expected;msg);
    if[a~e; :a];
    if[.Q.qt e;
        checkTable[a;e];
        doCheck[all/[a=e]; "assertEquals tables have same data"];
        :a];
    assertThat[a;~;e;msg]};

// assertEquals with no message, for a test whose expression and expected value say it all
eq:{[actual; expected] assertEquals[actual; expected; ""]};
true:{[actual] assertTrue[actual; ""]};
err:{[f; x] assertError[f; x; ""]};
throws:{[f; x; e] assertThrows[f; x; e; ""]};

// Assert that actual and expected values are almost equal i.e. that floating types 8/9h are within a small specified difference.
// @param actual An object representing the actual result value
// @param expected An object representing the expected value
// @param permittedDifferenceInFloats An atom: the permitted absolute difference, i.e. permittedDifferenceInFloats>=abs actual-expected.
//        A pair abs rel: a float passes when abs[actual-expected] <= abs | rel*abs expected
// @return actual object
assertAlmostEquals:{ [actual; expected; permittedDifferenceInFloats]
    a:actual; e:expected;
    ar::`actual`expected`msg!(actual;expected;"");
    if[a~e; :a];
    if[.Q.qt e;
        checkTable[a;e];
        .z.s[flip () xkey a; flip () xkey e; permittedDifferenceInFloats];
        :a];
    / Every branch below either BROADCASTS (a=e, abs a-e) or throws a raw length
    / (flip), so 1f against 1.1 1.2f passes silently unless shape is checked here.
    if[not[(type a)~type e] or not (count a)~count e;
        doCheck[0b; "almost equal actual and expected are the same shape"];
        :a];
    if[99h=type e;
        doCheck[key[a]~key e; "dict keys match"];
        (.z.s[;;permittedDifferenceInFloats].)  each  flip (value a;value e);
        :a];
    if[i.isGeneralList e;
        (.z.s[;;permittedDifferenceInFloats].)  each  flip (a;e);
        :a];
    / List or atoms with types<>0 left
    $[(abs type a) in 8 9h;
        [p:2#permittedDifferenceInFloats,0f;
         / an infinite expected makes the relative bound infinite too, so it must match exactly
         doCheck[all/[?[null a;null e;((abs a-e) <= p[0]|p[1]*abs e) and (a=e) or not 0w=abs e]]; "assertEquals data has big difference"]];
        doCheck[all/[a=e]; "Almost equal exact type match fail"]];
    a};

// Assert that the expectedFilename in the expectedPath contains a variable
// that is equal to actual.
// @param expectedFilename - Symbol - With filename containing binary kdb data with expected result.
// @param msg Written above the rendering in the .txt, so a reviewer reads the value against its caption;
//            capped at 2000 lines of 2000 chars, a final .. line saying anything was cut. Its first line is the log message.
assertKnown:{ [actual; expectedFilename; msg]
    assertEquals[actual; getKnown expectedFilename; saveActual[actual; expectedFilename; msg]] };

// Write actual under actualPath as the binary a later run is compared to, and beside it the .txt a reviewer reads:
// the msg lines, then the rendering under a widened console. Under useKnownMemoryStorage it only sets actualDict.
// @return the log message: the first msg line, as the .txt carries it; the whole msg under useKnownMemoryStorage
saveActual:{ [actual; expectedFilename; msg]
    fn:`$$[":"=first p:string expectedFilename; 1 _ p; p];
    if[.qunit.useKnownMemoryStorage; .Q.dd[`.qunit.actualDict;fn] set actual; :msg];
    .Q.dd[actualPath;currentNamespaceBeingTested,fn] set actual;
    c:system "c"; system "c 2000 2000"; s:render actual; setConsole c;
    ln:$[count msg; "\n" vs msg; ()];
    clipped:(2000<count ln) or any 2000<count each ln;
    ln:(2000 sublist 2000 sublist/: ln),$[clipped; enlist ".."; ()];
    .Q.dd[actualPath;currentNamespaceBeingTested,`$string[fn],".txt"] 0: ln,s;
    $[count ln; ln 0; msg]};

/ a summary renders by section - .Q.s of the dict nests its tables unreadably - so a diff reads "count same, gold moved"
render:{ [actual]
    if[not isSummary actual; :enlist .Q.s actual];
    sec:{-1 _ .Q.s x};
    ("count ",string actual`count; sec actual`cols; "head"; sec actual`head; "tail"; sec actual`tail)};

/ by shape, so a value handed to assertKnown is only ever taken for a summary when it is one
isSummary:{$[99h=type x; (key[x]~`count`cols`head`tail) and @[{`c`t`f`a`hash~cols x`cols}; x; 0b]; 0b]};

knownPrecision:1e-6; / the one number assertAlmostKnown works to: the hash rounds floats to this step, the sample is compared within it
/ half-up to step y, staying float: no long overflow past ~9e12. mod nulls a null or an infinity, so x fills it back
roundTo:{h:x+y%2; x^h-h mod y};
/ a general list, or a mapped one (77h anymap, 78-96h nested of type t-77, 97h nested sym enum), told by type alone
i.isGeneralList:{t:type x; (0h=t) or t within 77 97h};

/ the hash must forgive a float wherever assertAlmostEquals does: inside lists, dicts and nested tables too.  A general
/ list with no item that can hold a float rounds its float atoms in one amend, dropping its attribute as each does
roundDeep:{
    t:type x;
    if[(abs t) in 8 9h; :roundTo[x;knownPrecision]];
    if[i.isGeneralList x;
        u:type each x;
        if[t or any (u in 0 8 9 98 99h) or u within 77 97h; :.z.s each x];
        x:`#x;
        :$[count f:where u in -9 -8h; @[x; f; :; roundTo[x f; knownPrecision]]; x]];
    $[99h=t; key[x]!.z.s value x;
      98h=t; flip .z.s flip x;
      x]};

/ the golden stored for a table. sublist keeps a keyed table's keys, and an empty table still pins its schema
/ through typed-empty head and tail
summarise:{ [t]
    h:{md5 "c"$-8! .qunit.roundDeep x} each value flip 0!t;
    `count`cols`head`tail!(count t; update hash:h from meta t; 10 sublist t; -10 sublist t)};

/ a failed hash check leaves the two hashes in ar: the column is named by finding the actual one in cols, never by
/ comparing the summaries again
hashCol:{ [s; h]
    if[not isSummary[s] and 4h=type h; :`$()];
    exec c from 0!s[`cols] where hash~\:h};

// assertKnown for big tables: a table is stored as its summary and compared under knownPrecision, so the golden
// stays small and a float wobble below the step is not a difference; anything else is saved whole and compared
// with assertAlmostEquals. Same arguments as assertKnown; the .txt beside the actual is by section.
// Neither the return nor the report row carries the summary: same-keyed dicts down a result column ARE a table,
// which then cannot join another namespace's results. The row shows a summary's cols table.
// @return actual object
assertAlmostKnown:{ [actual; expectedFilename; msg]
    s:$[.Q.qt actual; summarise actual; actual];
    m:saveActual[s; expectedFilename; msg];
    / caught so a failed check still reports under its caption: assertAlmostEquals leaves msg empty
    r:@[{(1b; assertAlmostEquals[x; y; .qunit.knownPrecision])}[s;]; getKnown expectedFilename; {(0b; x)}];
    bad:hashCol[s; ar`actual];
    ar::@[ar; `msg; :; m,$[count bad; " - hash moved: "," " sv string bad; ""]];
    ar::@[ar; `actual`expected; {$[isSummary x; x`cols; x]}];
    if[not r 0; 'r 1];
    actual};
    
assertKnownRun:{ [func; arg]
    cleanName:{
        / cope with very long queries as -3 truncates according to console
        originalc:system "c";
        system "c 2000 2000";
        st:ssr[;"=";"_equals_"] ssr[;">";"_gt_"] -3!x;
        setConsole originalc;
        / If st>33 characters add md5 and truncate.
        st:(-6#"" sv string md5 st),"-",44 sublist st;
        st:{@[x;where not lower[x] in .Q.an;:;"_"]} st;
        st:ssr[;"__";"_"] ssr[;"__";"_"] ssr[;"__";"_"] st;
        st};
    testName:string (` vs .qunit.currentTestBeingTested) 2;
    expectedFilename:testName,"_",cleanName (func;arg);
    assertKnown[value (func;arg); hsym `$expectedFilename; "knownRun:",-3!(func;arg)]};

/ 1b: known values go to and come from actualDict / expectedDict, keyed as the file would be named; the caller persists them
useKnownMemoryStorage:0b;
setUseKnownMemoryStorage:{[useIt] p:useKnownMemoryStorage; useKnownMemoryStorage::useIt; p};
resetActualDict:{[] .qunit.actualDict:``!(::;::); };
setExpectedDict:{[eDict] .qunit.expectedDict:eDict };

// Get a known binary file, or under useKnownMemoryStorage its entry in expectedDict.
// @param expectedFilename - Symbol - With filename containing binary kdb data with expected result.
getKnown:{ [expectedFilename]
    fn:`$$[":"=first p:string expectedFilename; 1 _ p; p];
    f:$[.qunit.useKnownMemoryStorage; .Q.dd[`.qunit.expectedDict;fn]; .Q.dd[expectedPath;currentNamespaceBeingTested,fn]];
    @[get; f; {$[.qunit.ignoreAllExceptions;`;`$"couldNotFindExpectedFilename ",x]}]};

// Assert that executing a given function causes an error to be thrown
// @param func A function that takes a single argument
// @param arg The argument for the function
// @param msg Description of this test or related message
// @return result of running function.
assertError:{ [func; arg; msg]   
    assertThrows[func; arg; "*"; msg] };

// Assert that executing a given function causes specific exception to be thrown
// @param exceptionLike A value that is used to check the likeness of an exception e.g. "type*"
assertThrows:{ [func; arg; exceptionLike; msg] 
    ar::`actual`expected`msg!(`noException;`ERR;msg);
    doCheck[(type func) within 100 104h; "assertT first arg should be function type within 100 104h. ",msg];
    r:@[{(1b;x y)}[func;]; arg; {(0b; x)}];
    if[not failFlag;  
        doCheck[not r 0; "assertThrows Function never threw exception. ",msg];
        doCheck[r[1] like (),exceptionLike; "exception like format expected: ",exceptionLike]];
    ar::`actual`expected`msg!(r 1;`ERR;msg);
    r 1};
    
// assert that actual is true
// @param msg Description of this test or related message
// @return actual object
assertTrue:{ [actual; msg]  assertThat[actual;=;1b; msg]};

// assert that actual is false
// @param msg Description of this test or related message
// @return actual object
assertFalse:{[actual; msg]  assertThat[actual;=;0b; msg]};


// assert that actual is empty i.e. count is zero.
// @param msg Description of this test or related message
// @return actual object
assertEmpty:{ [actual; msg]  assertThat[count actual;=;0; msg]};

// assert that actual is NOT empty i.e. count is greater than zero.
// @param msg Description of this test or related message
// @return actual object
assertNotEmpty:{ [actual; msg]  assertThat[count actual;>;0; msg]};

// delete every table of the root namespace, other globals untouched; with no table it deletes nothing, since a
// functional delete given no names would empty the whole namespace
// @return the names deleted
deleteGlobalTables:{ [] t:tables[]; if[count t; ![`.;();0b;t]]; t};

// delete every global of the root namespace (tables, values, functions), never a namespace such as .qunit; the null
// name a context may hold is kept, and with nothing to delete it deletes nothing, for the reason above
// @return the names deleted
deleteGlobals:{ [] g:(key `.) except `; if[count g; ![`.;();0b;g]]; g};

waitMs:10000; / the budget waitFor and waitForOrElse wait for, in milliseconds

// Call niladic f until check holds for its result, for up to waitMs milliseconds. An error signalled by f or check
// counts as not yet. Polls back off from 10ms, doubling up to 200ms; no sleep asked for ends past the deadline.
// @param f niladic function polled for a result
// @param check unary function of f's result, true once it is ready; :: accepts any result not 0b, null or empty
// @return the first result check accepted
// @throws waitFor timeout naming the budget and the last error seen: waitFor timeout <waitMs>ms, last: <error>
waitFor:{ [f; check]
    c:$[(::)~check; {$[(::)~x; 0b; 0>type x; not (0b~x) or null x; 0<count x]}; check];
    / a subprocess, not a busy-wait: this file runs standalone on kx q too, so no peachq builtin.  Windows has no
    / sleep command short of powershell, whose start alone is 250ms, so there the wait is a loop on the clock
    sleep:{ [ms] n:1|"j"$ms;
        $["w"=first string .z.o;
            [t:.z.p+1000000*n; while[.z.p<t; ]];
            system "sleep ",string[n div 1000],".",-3#"00",string n mod 1000]};
    t0:.z.p; w:10; e:"none"; ms:waitMs;
    while[1b;
        a:.[{[f;c] r:f[]; $[c r; (`ok; r); (`no; ::)]}; (f; c); {(`err; x)}];
        if[`ok~a 0; :a 1];
        if[`err~a 0; e:a 1];
        left:ms-1e-6*"j"$.z.p-t0;
        if[left<=0; '"waitFor timeout ",string[ms],"ms, last: ",e];
        sleep w&left;
        w:200&2*w]};

// waitFor that answers dflt on its timeout, as @[f;x;dflt] does: a function dflt is called with the error text,
// any other value is the answer
// @return the first result check accepted, else dflt or what dflt answered
waitForOrElse:{ [f; check; dflt] @[waitFor[f;]; check; dflt]};

/ One line saying how the run went, for a reader who reads nothing else.
/ Carries no timestamp, so two runs of the same suite diff to nothing.
/ @param resultTbl Table as returned by runTests
/ @return string
verdict:{ [resultTbl]
    s:resultTbl[`status] except `skip;
    p:sum s in `pass`kfail;
    e:raze {[t; st; w] $[c:sum st=t`status; ", ",string[c]," ",w; ""]}[resultTbl]'[`kfail`xpass`skip; ("kfail";"xpass";"skipped")];
    $[p=n:count s;
        "=== PASS - ",string[p]," of ",string[n],e," ===";
        "=== FAILED - ",string[p]," of ",string[n]," passed, ",string[n-p]," failed",e," ==="]};

/ Run all tests in selected namespaces, return table of pass/fails/timings.
/ @param nsList symbol list of namespaces that contains test e.g. `.mytests`yourtests, run as named; or :: for every
/        namespace ending in test; or a dict of include and/or exclude, each a symbol list used as given or a string
/        "a,b" of case-insensitive words matched anywhere in those namespace names
/ @return a table containing one row for each test, detailing if it passed/failed, and one skip row per excluded namespace.
/ @throws nsNoExist If the namespace you selected does not exist.
/ @throws noTestsFound If include and exclude leave no namespace.
runTests:{ [nsList]
    nsl:$[11h~abs type nsList; nsList; `$".",/:string a where (lower a:key `) like "*test"];
    sk:`$();
    if[99h=type nsList;
        raw:{ [d; k] $[k in key d; d k; ::]} nsList;
        sel:{ [v] $[10h<>abs type v; v; 0=count v; ::; [w:w where 0<count each w:"," vs (),v; "*",/:lower[w],\:"*"]]};
        hit:{ [v; l] $[11h=abs type v; l where l in v; count v; l where any (lower string l) like/: v; 0#l]};
        i:sel raw`include; e:sel raw`exclude;
        nsl:$[(::)~i; nsl; 11h=abs type i; (),i; hit[i; nsl]];
        if[not (::)~e; nsl:nsl except sk:hit[e; nsl]];
        if[0=count nsl;
            t:{ [s; r; d] $[(::)~s; d; 10h=abs type r; (),r; "," sv string (),r]};
            '"noTestsFound: no namespace selected - include ",t[i; raw`include; "*"],"; exclude ",t[e; raw`exclude; ""]]];
    l::("  ";"   ");
    lg "\r\n"; lg "########## .qunit.runTests `",("`" sv string (),nsl)," ##########";
    / uj, not raze: a parameterised namespace's parameter column is typed, an ordinary one's holds (), and only
    / uj joins the two either way round; a namespace with no tests answers () and must not reach it
    results:runNsTests each (),nsl;
    a:(uj/) results where 0<count each results;
    if[0=count a; 'noTestsFound];
    // if no parameters actually used, remove the column
    a:$[all ()~/:a`parameter; delete parameter from a; a];
    / what failed goes first, and stays first
    a:a uj ([] status:(count sk)#`skip; name:sk; namespace:sk);
    a:a iasc `xpass`error`fail`pass`kfail`skip?a`status;
    / the verdict leads so a long table cannot push it off the top, and trails so
    / it is the last line on screen but one: what was skipped is the last. The table between them is still the return.
    v:verdict a;
    if[not quiet; 1 v,"\r\n"]; lg a;
    if[not quiet; 1 v,"\r\n"; 1 "skipped: ",$[count sk; " " sv string sk; "none"],"\r\n"];
    a};
        
/ find functions with a certain name pattern within the selected namespace
/ @param logEmpty (boolean) If set to true write to log that no funcs found otherwise stay silent
findFuncs:{ [ns; pattern; logEmpty]
        fl:{x where x like y}[system "f ",string ns; pattern];
        if[logEmpty or 0<count fl; lg pattern," found: `","`" sv string fl];
        $[ns~`.; fl; `${"." sv x} each string ns,/:fl]};

/ Run fixture functions in turn: "" when all ran, else the first error's text, so the caller fails only what it owns
/ and the run goes on. In debug mode an error is not caught, as a test's is not.
run:{ [fl] $[debug; [{(value lg x)[]} each fl; ""]; @[{{(value lg x)[]} each x; ""}; fl; {lg "fixtureError ",x; x}]]};

/ the result row of a test whose fixture failed: error, unless its config skips it; a knownFail reads as kfail
fixtureRow:{ [fn; msg]
    c:getConf fn; k:`result`time`mem`status`actual`expected`msg`maxTime`maxMem;
    if[count c`skip; :k!(::;0N;0N;`skip;`;`;c`skip;c`maxTime;c`maxMem)];
    r:k!(::;0N;0N;`error;`;`;msg;c`maxTime;c`maxMem);
    $[count c`knownFail; r,`status`msg!(`kfail;c`knownFail); r]};
        

/ Run all tests for a single namespace, return table of pass/fails/timings.
/ @return table of results, or empty list if no tests found
/ @param ns symbol specifying a single namespace to test e.g. `.mytests
runNsTests:{ [ns]
    if[not (ns~`.) or (`$1_string ns) in key `; 'nsNoExist]; // can't find namespace
    currentNamespaceBeingTested::{$["."=first a:string x; `$1 _ a; x]} ns;
    / 0b: a sweep that found nothing says nothing. Every namespace announcing every
    / fixture pattern it does not have is most of what buries the result table.
    ff:findFuncs[ns;;0b];
    / an after* fixture failed: the block's passing rows are errors, the rest keep what they found
    afterFailed:{ [t; m] update status:`error, msg:(count i)#enlist m from t where status=`pass};
    bp:run findFuncs[ns;"beforeParameters*";0b];
    pFunc:first findFuncs[ns;"parameters*";0b];
    pVals:$[0<count pFunc; @[{(value lg x)[]}; pFunc; ()]; ()];
    if[count pVals; lg "parameters = ",-3!pVals];
    idx:0;
    c:();
    do[max 1,count pVals;
        if[count pVals; lg "parameter = ",-3!pVals idx];
        @[ns;`parameter;:;pVals idx];
        be:$[count bp; "beforeParameters: ",bp; count e:run ff "beforeNamespace*"; "beforeNamespace: ",e; ""];
        testList: ff "test*";
        runRes: $[count be; fixtureRow[;be] each testList; runTest each testList];
        / a namespace with setup but no tests yet runs none and answers ()
        if[count testList; runRes:update parameter:(count testList)#enlist pVals idx from runRes];
        if[count e:run ff "afterNamespace*"; runRes:afterFailed[runRes; "afterNamespace: ",e]];
        / uj, not comma: peachq signals type joining a typed column onto a general one; for same-column tables they agree
        c:$[count c; c uj runRes; runRes];
        idx+:1];
    if[count e:run findFuncs[ns;"afterParameters*";0b]; c:afterFailed[c; "afterParameters: ",e]];
    if[0=count c; :()];
    / c holds one block of testList rows per parameter, so the names cycle
    `status`name`result`actual`expected`msg`time`mem xcols update namespace:ns,name:(count c)#testList from c };
    
/ for fully specified test function in namespace get its config dictionary.
getConf:{ [fn]     
    d:`maxTime`maxMem`knownFail`skip!(0Wj;0Wj;"";""); / default
    conf: @[{{ .[`$".",string x 1;`qunitConfig,x 2] }` vs x}; fn; ``!``];
    $[99h~type conf; d,conf; d]};
    
/ protectively evaluate a single test. 
/ @return dictionary of test success/failure, name, result etc.
runTest:{ [fn]
    lg "#### .qunit.runTest `",string fn;
    currentTestBeingTested::fn;
    // check single arg function
    validTest:$[100h~type vFn:value fn; $[1~count (value vFn) 1; 1b; 0b]; 0b];
    if[not validTest; :(0b;0b;"test should be single arg function")];
    c:getConf fn;
    if[count c`skip; lg "skipped -> ",c`skip;
        :`result`time`mem`status`actual`expected`msg`maxTime`maxMem!(::;0N;0N;`skip;`;`;c`skip;c`maxTime;c`maxMem)];
    failFlag:: 0b;
    ar::EMPTYAR;
    // run setUp*
    ns:();
    if[2<=sum "."=a:string fn; 
        ns:`$(last ss[a;"."])#a;
        if[count e:run findFuncs[ns;"setUp*";0b];
            run findFuncs[ns;"tearDown*";0b];
            :fixtureRow[fn; "setUp: ",e]]];
    // run actual test
/   r:@[{(1b; value[x] y)}[fn;]; ::; {(0b;x)}]; / safer non escaping version.
    r:value "{a:system \"ts .qunit.r:@[{(1b; value[`",string[fn],"] x)}; ::",$[debug;"";"; {(0b;x)}"],"];\"; `ran`result`time`mem!.qunit.r,a}[]";
    if[not r `ran; lg "test threw exception"];
    td:$[count ns; run findFuncs[ns;"tearDown*";0b]; ""];
    // cleanup dict format
    r[`status]: $[failFlag; `fail; $[not r `ran; `error; `pass]];
    r,:ar,`maxTime`maxMem#c; / show last assert on failure
    if[count[td] and `pass=r`status; r[`status`msg]:(`error; "tearDown: ",td)];
    if[not[failFlag] and any r[`time`mem]>r`maxTime`maxMem;
        r[`status`msg]:(`fail;"exceeded max config time/mem")];
    if[count k:c`knownFail;
        r[`status`msg]:$[`pass=r`status; (`xpass;"known failure now passes: ",k); (`kfail;k)]];
    `ran _ r};    

mock:{ [name; val]
    r:@[{(1b;value x)}; name;00b];
    / if variable has an existing value
    $[(not name in unsetMocks) and first r;
        [if[not name in key mocks; mocks[name]:r 1]]; / store original value 
        unsetMocks,:name];
    / make sure func declared in same ns as any existing function        
    if[100h~type fn:mocks name;
        lg "isFunc";
        ns:string first (value fn) 3;
        lg "ns = ",ns;
        v:string $[ns~"";name;last ` vs name];
        lg "v = ",v;
        runInNs[ns; v,":",string val];
        :name];
    / else
    name set val}; 

/ Run a string of code in a given namespace. 
runInNs:{ [ns; code]
    cd:system "d";
    system "d .",ns;
    value code;
    system "d ",string cd;};
    
/ delete a variable of format `.ns.name whether it's defnined in ns or not
removeVar:{ [name]
    // two cases to cover if defined in ns or not
    @[ {![`.;();0b;enlist x]}; name; `]; 
    @[ {n:` vs x; ![`$".",string n 1;();0b;enlist n 2]}; name; `]; };

/ Reset any variables that were mocked
/ @param names list of variables to be reset or if unspecified, reset them all.
/ @return the list of variables unmocked.
reset:{ [names]
    / if no arg, then remove all variables
    n:$[names~(::); unsetMocks union key 1 _ mocks; (),names];
    / remove those that were unset
    removeVar each n inter unsetMocks;
    unsetMocks::unsetMocks except n;
    / remove cached original values
    k:n inter key mocks;
    k set' mocks k;
    emptyDict:{x!x}enlist (::);
    mocks::emptyDict,k _ 1 _ mocks; / the sentinal causes remove problems
    n };


//########## REPORTING FUNCTIONALITY ############ - Work in Progress

/ Generate an HTML report displaying the results of a test run
/ @param runTestsResult - Table returned from runTests
/ @param path - symbol - specifying location that HTML file is saved to e.g. `:html/qunit.html
generateReport:{ [runTestsResult; path]
    / expand console size to allow full display of data for diffs
    origC:system "c";
    system "c 2000 2000";
    f:hopen @[hdel; path; path];
    / @qlintsuppress LINE_LENGTH(1) a long HTML string literal, kept whole
    f "<html xmlns='http://www.w3.org/1999/xhtml' xml:lang='en' ><head><meta http-equiv='content-type' content='text/html; charset=iso-8859-1' /><title>qUnit Run - TimeStored.com</title><link rel='stylesheet' href='http://www.timestored.com/css/qunit.css' type='text/css' media='screen' /><link rel='shortcut icon' type='image/png' href='http://www.timestored.com/favicon.png' /></head><body><div id='wrap'><div id='page'><div id='header'><h2><a class='qlogo' href='http://www.timestored.com/kdb-guides/kdb-regression-unit-tests?utm_source=qunitrun&utm_medium=app&utm_campaign=qunitrun' target='a'>q<span>Unit</span></a> - <a target='a' href='http://www.timestored.com'>TimeStored.com</a></h2></div><div id='main'>";
    f formatTable update cssClass:status from delete actual,expected,result,msg from runTestsResult;
    testToHtml:{ [f; testDict]
        f "<div class='qtest'><h2>",string[testDict`name],"</h2><p>",testDict[`msg],"</p>";
        f "<textarea class='actual'>",.Q.s[testDict`actual],"</textarea>";
        f "<textarea class='expected'>",.Q.s[testDict`expected],"</textarea></div>";
        };
    testToHtml[f;] each select from runTestsResult where status in `fail`xpass;
    f "<h2>Log</h2><textarea class='log'>";
    f each 2 _ .qunit.l;
    f "</textarea>";
    / @qlintsuppress LINE_LENGTH(1) a long HTML string literal, kept whole
    f "<script src='http://www.timestored.com/js/qunit.js'></script></div><div id='footer'> <p>&copy; 2013 <a class='qlogo' href='http://www.timestored.com/kdb-guides/kdb-regression-unit-tests?utm_source=qunitrun&utm_medium=app&utm_campaign=qunitrun' target='a'>q<span>Unit</span></a> | <a target='a' href='http://www.timestored.com'>TimeStored.com</a> | <a target='a' href='http://www.timestored.com/kdb-training?utm_source=qunitrun&utm_medium=app&utm_campaign=qunitrun'>KDB Training</a> | <a target='a' href='http://www.timestored.com/contact?utm_source=qunitrun&utm_medium=app&utm_campaign=qunitrun'>Contact Us</a></p></div></div></div>";
    hclose f;
    setConsole origC;
    };

/ text safe in an XML attribute or element: XML 1.0 allows no control byte but tab, LF and CR, and .h.xs may leave
/ the quote and > alone - a > escaped keeps a "]]>" in the text well-formed
xmlText:{ssr[;">";"&gt;"] ssr[;"\"";"&quot;"] .h.xs @[x; where (x<" ") and not x in "\t\n\r"; :; " "]};

/ JUnit XML of a run, the subset Jenkins, GitLab, Azure DevOps and the GitHub test reporters read: a testsuite per
/ namespace, a fail as failure carrying expected and actual, an error as error, an excluded namespace as one skipped testcase
/ @param results Table as returned by runTests
/ @return list of strings, the lines of the XML document
junit:{ [results]
    t:update time:0^time from 0!results;
    if[not `parameter in cols t; t:update parameter:(count t)#enlist () from t];
    origC:system "c"; system "c 2000 2000";
    attrs:{" " sv {string[x],"=\"",xmlText[y],"\""}'[key x; value x]};
    tally:{`tests`failures`errors`skipped`time!(string count[x],sum each x[`status] in/:(`fail`xpass;`error;`skip`kfail)),
        enlist string sum[x`time]%1000};
    txt:{$[10h=abs type x; (),x; -11h=type x; string x; -3!x]};
    case:{ [attrs; txt; r]
        n:string[last ` vs r`name],$[0=count p:r`parameter; ""; "[",(-3!p),"]"];
        a:"<testcase ",attrs `classname`name`time!(string r`namespace; n; string r[`time]%1000);
        $[`pass=s:r`status; enlist a,"/>";
          s in `skip`kfail; (a,">"; $[count m:txt r`msg; "<skipped message=\"",xmlText[m],"\"/>"; "<skipped/>"]; "</testcase>");
          `error=s; (a,">"; "<error message=\"",xmlText[txt r`result],"\"/>"; "</testcase>");
          (a,">"; "<failure message=\"",xmlText[txt r`msg],"\">",xmlText["expected: ",-3!r`expected];
            xmlText["actual: ",-3!r`actual],"</failure>"; "</testcase>")]}[attrs; txt];
    suite:{ [attrs; tally; case; t; ns] r:select from t where namespace=ns;
        (enlist "<testsuite ",attrs[(enlist[`name]!enlist string ns),tally r],">"),(raze case each r),enlist "</testsuite>"};
    doc:("<?xml version=\"1.0\" encoding=\"UTF-8\"?>"; "<testsuites ",attrs[tally t],">"),
        (raze suite[attrs; tally; case; t] each distinct t`namespace),enlist "</testsuites>";
    setConsole origC;
    raze "\n" vs/: doc};

/ Write the JUnit XML of a run to a file
/ @param path symbol file handle or path e.g. `:reports/junit.xml
/ @param results Table as returned by runTests
/ @return the file handle written
saveJUnit:{ [path; results] hsym[path] 0: junit results};

/ Display a kdb table as HTML, using cssClass column for css class in HTML
formatTable:{  [tbl]
    t:() xkey tbl;
    w:{ a:string[x],">"; l:y,"<",a; r:"</",a; l,((r,l) sv z),r};
    header:.h.htc[`tr;]  w[`th;"\t";string (cols t) except `cssClass];
    toTabRow:{
        flattr:{"\t " sv  {.h.htc[`td;] .h.hc $[10h=type a:string x; a; .Q.s1 x]} each x};
        .h.htac[`tr; enlist[`class]!enlist x`cssClass; flattr value `cssClass _ x] };
    content:"\r\n" sv toTabRow each t;
    .h.htc[`table;] (.h.htc[`thead;] header),content}; 
