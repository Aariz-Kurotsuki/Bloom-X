#include "help.h"
#include "ffi.h"
#include "value.h"
#include "version.h"
#include <stdio.h>
#include <string.h>

#define BOLD   "\033[1m"
#define CYAN   "\033[1;36m"
#define YELLOW "\033[1;33m"
#define GREEN  "\033[1;32m"
#define DIM    "\033[2m"
#define RESET  "\033[0m"

static void rule(void) {
    printf(DIM "  ────────────────────────────────────────\n" RESET);
}

static void section(const char *title) {
    printf("\n" BOLD CYAN "  %s\n" RESET, title);
    rule();
}

static void fn_line(const char *sig, const char *desc) {
    printf("  " GREEN "%-36s" RESET " %s\n", sig, desc);
}

static void help_overview(void) {
    printf("\n" BOLD "  BloomX " BLOOMX_VERSION RESET " — help system\n");
    rule();
    printf("  " CYAN "help(\"syntax\")" RESET "   — complete syntax list\n");
    printf("  " CYAN "help(\"num\")" RESET "      — number functions\n");
    printf("  " CYAN "help(\"str\")" RESET "      — string functions\n");
    printf("  " CYAN "help(\"list\")" RESET "     — list functions\n");
    printf("  " CYAN "help(\"io\")" RESET "       — file and input/output\n");
    printf("  " CYAN "help(\"net\")" RESET "      — TCP sockets and file transfer\n");
    printf("  " CYAN "help(\"errors\")" RESET "   — error codes\n");
    printf("  " CYAN "help(my_func)" RESET "   — show a function's signature\n");
    printf("\n");
}

static void help_syntax(void) {
    section("syntax");
    printf("  " YELLOW "variables" RESET "\n");
    printf("    letx x: 10                 declare (must come before use)\n");
    printf("    x = 11                     update an existing binding\n");
    printf("    xs[0] = 99   m[\"k\"] = 1   list / map assignment\n\n");

    printf("  " YELLOW "literals" RESET "\n");
    printf("    42  -7  0                  int (signed 64-bit)\n");
    printf("    3.14  1e10  2e-3           float\n");
    printf("    \"text\\n\\t\\\"\\\\\"               str (escapes: \\n \\t \\\\ \\\")\n");
    printf("    \"\"\"multi\n    line\"\"\"                     str across several lines\n");
    printf("    </\"x = {x + 1}\"/>           interpolated str (expression in { })\n");
    printf("    true  false  none          bool, none\n");
    printf("    /[1, 2, 3]                 list        #{\"k\": v}   map\n\n");

    printf("  " YELLOW "operators" RESET " (loosest -> tightest)\n");
    printf("    or -> ?? -> and -> not -> comparisons / in -> + - -> * / %% -> unary - -> postfix\n");
    printf("    +  -  *  /  %%  -x\n");
    printf("    |>  greater than       <|  less than\n");
    printf("    >=  greater or equal   <=  less or equal\n");
    printf("    ==  equal              !=  not equal\n");
    printf("    and  or  not              short-circuit (return deciding operand)\n");
    printf("    x ?? fallback             fallback when x is none\n");
    printf("    v in list                 membership test (list or map)\n");
    printf("    (4) :> xs                 push into list: append\n");
    printf("    (0, 99) :> xs             push into list: insert at index\n");
    printf("    (\"k\", v) :> m             push into map: set key\n\n");

    printf("  " YELLOW "if / elif / else" RESET "\n");
    printf("    if x |> 10: [ write(\"big\") ]\n");
    printf("    elif x == 10: [ write(\"exact\") ]\n");
    printf("    else: [ write(\"small\") ]\n\n");

    printf("  " YELLOW "switch / case" RESET "\n");
    printf("    switch value: [\n");
    printf("        case 1: [ write(\"one\") ]\n");
    printf("        case \"a\": [ write(\"letter a\") ]\n");
    printf("        else: [ write(\"other\") ]      // optional, last\n");
    printf("    ]\n\n");

    printf("  " YELLOW "loops" RESET "\n");
    printf("    cycle 5: [ write(\"repeat\") ]              // repeat n times\n");
    printf("    cycle while x <| 10: [ x = x + 1 ]         // while\n");
    printf("    cycle each item in nums: [ write(item) ]   // list, string or map keys\n");
    printf("    cycle each i, item in nums: [ ... ]        // index, item\n");
    printf("    cycle each key, val in m: [ ... ]          // map key, value\n");
    printf("    cycle each ch in \"hello\": [ ... ]          // characters of a string\n");
    printf("    cycle each @throttle item in nums: [ ... ] // yield 1 ms per iteration\n");
    printf("    break                                      // leave the innermost loop\n");
    printf("    continue                                   // skip to the next iteration\n\n");

    printf("  " YELLOW "functions" RESET "\n");
    printf("    func add(a: int, b: int = 2) -> int: [\n");
    printf("        <~ a + b                   // <~ returns a value\n");
    printf("    ]\n");
    printf("    letx double: func(x) -> any: [ <~ x * 2 ]   // anonymous (lambda)\n");
    printf("    (falling off the end returns none; type names are documentation)\n\n");

    printf("  " YELLOW "errors" RESET "\n");
    printf("    try: [ ... ] catch err: [ write(err) ]     // err = message string\n");
    printf("    assert(cond, \"message\")    assert(cond)\n\n");

    printf("  " YELLOW "statements and helpers" RESET "\n");
    printf("    pulse: [ ... <~ value ]    run this block now as an anonymous function\n");
    printf("    probe x, y     probe *     debug: value and type, or whole scope\n");
    printf("    swap(a, b)                 swap two variables in place\n");
    printf("    eval(\"1 + 2\")              run source in the current scope -> 3\n");
    printf("    exit()   exit(1)           terminate with exit code 0 / 1\n");
    printf("    </>                        terminate the program (statement)\n\n");

    printf("  " YELLOW "modules" RESET "\n");
    printf("    resonate math                            // short stdlib name\n");
    printf("    resonate \"mylib/utils.bx\"                // path relative to this file\n");
    printf("    resonate \"stdlib/math.bx\" as math        // namespace map\n");
    printf("    resonate sq, dot from \"stdlib/math.bx\"   // selected names only\n\n");

    printf("  " YELLOW "foreign functions (FFI, top level only)" RESET "\n");
    printf("    foreign \"libm.so\": [\n");
    printf("        func cos(x: float64) -> float64\n");
    printf("    ]\n\n");

    printf("  " YELLOW "symbols" RESET "\n");
    printf("    <~   return value        </>  exit program\n");
    printf("    /[]  list literal        //   comment     ///  multi-line comment ///\n");
    printf("    #{}  map literal\n");
    printf("    </\"...\"/>  interpolated string    @throttle  loop hint\n\n");

    printf("  " YELLOW "keywords (reserved)" RESET "\n");
    printf("    func if elif else switch case cycle each while in true false none\n");
    printf("    and or not break continue resonate foreign as try catch probe pulse letx\n");
    printf("    int float str bool void\n");
    printf("    (`from` is contextual in resonate lines; `match` is not a keyword)\n");
    printf("    help(\"list\"), help(\"str\"), help(\"num\"), help(\"io\"), help(\"net\"), help(\"errors\")\n\n");
}

static void help_num(void) {
    section("num — number functions");
    fn_line("num.int(x)",      "convert to integer");
    fn_line("num.float(x)",    "convert to float");
    fn_line("num.abs(x)",      "absolute value");
    fn_line("num.sqrt(x)",     "square root");
    fn_line("num.pow(x, y)",   "x to the power of y");
    fn_line("num.floor(x)",    "round down");
    fn_line("num.ceil(x)",     "round up");
    fn_line("num.round(x)",    "round to nearest integer");
    fn_line("num.rand()",      "random float between 0.0 and 1.0");
    printf("\n");
}

static void help_str(void) {
    section("str — string functions");
    fn_line("str.len(s)",              "length of string in characters (UTF-8 code points)");
    fn_line("str.bytes(s)",            "length of string in bytes");
    fn_line("str.upper(s)",            "convert to uppercase");
    fn_line("str.lower(s)",            "convert to lowercase");
    fn_line("str.char(s, i)",          "character (UTF-8 code point) at index i");
    fn_line("str.from(x)",             "convert any value to string");
    fn_line("str.split(s, sep)",       "split string into a list");
    fn_line("str.has(s, sub)",         "true if s contains sub");
    fn_line("str.trim(s)",             "remove leading and trailing whitespace");
    fn_line("str.replace(s, old, new)","replace all occurrences of old with new");
    fn_line("str.starts_with(s, pre)", "true if s starts with prefix");
    fn_line("str.ends_with(s, suf)",   "true if s ends with suffix");
    fn_line("str.index(s, sub)",       "character index of sub in s, or -1 if not found");
    fn_line("str.join(lst, sep)",      "join list into string with separator");
    printf("\n");
}

static void help_list(void) {
    section("list — list functions");
    fn_line("list.len(lst)",        "number of items");
    fn_line("list.push(lst, x)",    "add item to end");
    fn_line("list.pop(lst)",        "remove and return last item");
    fn_line("list.first(lst)",      "first item");
    fn_line("list.last(lst)",       "last item");
    fn_line("list.slice(l,s,e)",    "sublist from index s to e (exclusive)");
    fn_line("list.at(lst, i)",      "item at i, or none if out of range");
    fn_line("list.type(lst)",       "\"empty\", one type name, or \"mixed\"");
    fn_line("list.typed(lst, t)",   "error unless every item is type t");
    printf("\n  " DIM "stdlib (resonate \"stdlib/list.bx\"):\n" RESET);
    fn_line("sum(lst)",             "total of all numbers");
    fn_line("map(lst, f)",          "apply f to every item");
    fn_line("filter(lst, f)",       "keep items where f returns true");
    fn_line("reduce(lst, f, init)", "fold list into one value");
    fn_line("walk(lst, f)",         "call f(cur, next, i) for each item (next = none at end; lst must be a list)");
    fn_line("reverse(lst)",         "reversed copy");
    fn_line("range(start, stop)",   "list of integers start..stop-1");
    fn_line("has(lst, val)",        "true if val ?> lst (primary: fast, reference)");
    fn_line("has_deep(lst, val)",  "true if val ?> lst (secondary: stdlib, value equality)");
    printf("\n");
}

static void help_io(void) {
    section("io — input and output");
    fn_line("write(x)",                   "print value to terminal");
    fn_line("read(prompt)",               "read a line of input");
    fn_line("io.read_file(path)",         "read file as string");
    fn_line("io.write_file(path, text)",  "write string to file");
    fn_line("io.append_file(path, text)", "append string (cached handle per path)");
    fn_line("io.exists(path)",            "true if file exists");
    fn_line("io.delete_file(p)",          "delete file at path p, returns bool");
    fn_line("io.time()",                  "current unix timestamp");
    fn_line("sys.time_ms()",              "monotonic timestamp in milliseconds");
    fn_line("sys.args()",                 "list of command-line args passed to script");
    fn_line("map.get(m, k)",              "get key k from map m (none if missing)");
    fn_line("map.has(m, k)",              "true if key k exists in map m");
    fn_line("map.del(m, k)",              "delete key k from map m");
    fn_line("map.keys(m)",                "list of all keys in map m");
    fn_line("map.vals(m)",                "list of all values in map m");
    fn_line("map.len(m)",                 "number of entries in map m");
    fn_line("num.log(x)",                 "natural logarithm of x");
    fn_line("num.exp(x)",                 "e raised to the power x");
    fn_line("num.sigmoid(x)",             "sigmoid activation: 1/(1+e^-x)");
    fn_line("num.tanh(x)",                "hyperbolic tangent of x");
    fn_line("num.relu(x)",                "ReLU activation: max(0, x)");
    printf("\n");
}

static void help_net(void) {
    section("net — TCP sockets (Linux/POSIX)");
    fn_line("net.tcp()",                        "new unconnected socket handle (int)");
    fn_line("net.bind(host, port)",             "new socket bound to host:port (port 0 = ephemeral)");
    fn_line("net.bind(sock, host, port)",       "bind an existing net.tcp() handle");
    fn_line("net.listen(sock, backlog)",        "start listening");
    fn_line("net.accept(sock)",                 "wait for and return a connected handle");
    fn_line("net.connect(host, port)",          "connect (negotiates the largest common chunk)");
    fn_line("net.connect(host, port, forced)",  "connect forcing a standard chunk size (512..1024..65536)");
    fn_line("net.send(sock, text)",             "queue text for sending, returns bytes queued");
    fn_line("net.flush(sock)",                  "confirm the transfer, retry resends, wait for ACK");
    fn_line("net.recv(sock [, max_bytes])",     "str data, \"\" on timeout, none on EOF");
    fn_line("net.send_file(sock, path)",        "queue a file, returns bytes queued");
    fn_line("net.recv_file(sock, path)",        "receive a file (needs no unread data); -> #{name, bytes}");
    fn_line("net.close(sock)",                  "auto-flush pending transfer, disconnect, free handle");
    fn_line("net.settimeout(sock, seconds)",    "socket timeout (default 5; 0 = do not wait)");
    fn_line("net.setheartbeat(sock, seconds)",  "idle heartbeat interval (0 = off)");
    fn_line("net.local_port(sock)",             "port the socket is bound/listening on");
    fn_line("net.chunk(sock)",                  "negotiated chunk size (0 = not yet known)");
    fn_line("net.negotiate(list_a, list_b)",    "largest common standard chunk size, or 0");
    printf("\n");
    printf("  " YELLOW "test hooks (for the network tests and fuzzing)\n" RESET);
    fn_line("net.test_drop(sock, n)",           "drop the next n outgoing frames");
    fn_line("net.test_dup(sock, n)",            "send the next n outgoing frames twice");
    fn_line("net.test_fd(sock)",                "file descriptor (-1 if closed)");
    fn_line("net.test_raw(sock, ...)",          "write raw frame bytes to the socket");
    fn_line("net.test_legacy(sock, 0|1)",       "switch a socket to the old DATA/DATA_ACK path");
    printf("\n  " DIM "stdlib (resonate \"stdlib/net.bx\"):\n" RESET);
    fn_line("net_send_all(sock, text)",         "net.send + net.flush, returns bytes sent");
    fn_line("net_recv_exact(sock, n)",          "collect up to n bytes into one string");
    fn_line("net_recv_until_eof(sock)",         "read until the peer closes or times out");
    fn_line("net_send_file(sock, path)",        "net.send_file + net.flush");
    fn_line("net_recv_file(sock, path)",        "receive one file into path");
    fn_line("net_server(host, port, backlog)",  "bind + listen, returns the listening handle");
    printf("\n  " DIM "net.send() splits into PACKAGE frames of chunk - 9 bytes. flush() (or close())\n"
           "  confirms the transfer and retries lost pieces; the receiver asks for missing\n"
           "  packages and answers with TRANSFER_OK / FILE_END_OK.\n" RESET);
    printf("\n");
}

static void help_errors(void) {
    section("error codes");
    printf("  E001-E099  lexer errors   (bad characters, unterminated strings)\n");
    printf("  E100-E199  parser errors  (unexpected tokens, missing brackets)\n");
    printf("  E200-E299  compile errors (too many args, unknown names)\n");
    printf("  E300-E399  runtime errors (undefined variable, type mismatch)\n");
    printf("\n");
}

static void help_func(BloomValue fn) {
    if (fn.type != VAL_FUNC) {
        printf("  help(): argument is not a function\n");
        return;
    }
    printf("\n" BOLD "  %s" RESET, fn.func.name ? fn.func.name : "(anonymous)");
    printf("(");
    for (int i = 0; i < fn.func.pcount; i++) {
        if (i > 0) printf(", ");
        printf("%s", fn.func.param_names[i]);
    }
    printf(")\n");
    rule();
    if (!ffi_is_foreign(&fn) && !bx_hostfn_is(&fn) && fn.func.meta.doc && fn.func.meta.doc[0])
        printf("  %s\n", fn.func.meta.doc);
    else
        printf(DIM "  no description\n" RESET);
    printf("\n");
}

void bx_help(BloomValue v) {
    if (v.type == VAL_NONE)  { help_overview(); return; }
    if (v.type == VAL_FUNC)  { help_func(v);    return; }
    if (v.type != VAL_STR)   { help_overview(); return; }

    if (strcmp(v.s, "syntax") == 0) { help_syntax(); return; }
    if (strcmp(v.s, "num")    == 0) { help_num();    return; }
    if (strcmp(v.s, "str")    == 0) { help_str();    return; }
    if (strcmp(v.s, "list")   == 0) { help_list();   return; }
    if (strcmp(v.s, "io")     == 0) { help_io();     return; }
    if (strcmp(v.s, "net")    == 0) { help_net();    return; }
    if (strcmp(v.s, "errors") == 0) { help_errors(); return; }

    printf("  no help for '%s' — try help() for a list of topics\n\n", v.s);
}
