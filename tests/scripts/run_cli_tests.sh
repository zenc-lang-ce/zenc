#!/bin/bash
# Zen C CLI integration tests.
#
# Verifies the top-level `zc` command surface: version output, usage/help,
# and error handling for bad invocations, plus a compile+run smoke test.
#
# Usage: ./tests/scripts/run_cli_tests.sh
# Env:   ZC=path/to/zc          (default: ./zc)
#        ZC_ROOT=path/to/stdlib (set when running from outside the repo)

ZC="${ZC:-./zc}"
if [ ! -f "$ZC" ]; then
    echo "Error: zc binary not found ($ZC). Build it first." >&2
    exit 1
fi

PASSED=0
FAILED=0
FAILED_TESTS=""

check() {
    local name="$1"
    local ok="$2"
    if [ "$ok" = "1" ]; then
        echo "  [PASS] $name"
        PASSED=$((PASSED + 1))
    else
        echo "  [FAIL] $name"
        FAILED=$((FAILED + 1))
        FAILED_TESTS="$FAILED_TESTS\n- $name"
    fi
}

# --- Version ---------------------------------------------------------------

out=$("$ZC" --version 2>&1)
if echo "$out" | grep -qE '^zc v[0-9]'; then
    check "--version prints version" 1
else
    check "--version prints version" 0
fi

out=$("$ZC" -V 2>&1)
if echo "$out" | grep -qE '^zc v[0-9]'; then
    check "-V prints version" 1
else
    check "-V prints version" 0
fi

# --- Usage / help ----------------------------------------------------------

out=$("$ZC" 2>&1)
if echo "$out" | grep -q "usage: zc"; then
    check "no arguments prints usage" 1
else
    check "no arguments prints usage" 0
fi

out=$("$ZC" help 2>&1)
if echo "$out" | grep -q "usage: zc"; then
    check "zc help prints usage" 1
else
    check "zc help prints usage" 0
fi

# --- Error paths -----------------------------------------------------------

out=$("$ZC" run 2>&1)
if echo "$out" | grep -q "no input file specified"; then
    check "zc run with no file reports error" 1
else
    check "zc run with no file reports error" 0
fi

out=$("$ZC" run "$ZC/does_not_exist.zc" 2>&1)
if echo "$out" | grep -q "could not read file"; then
    check "zc run with missing file reports error" 1
else
    check "zc run with missing file reports error" 0
fi

out=$("$ZC" --definitely-not-a-flag "$ZC" 2>&1)
if echo "$out" | grep -qiE "unknown|unrecognized|error"; then
    check "unknown flag reports error" 1
else
    check "unknown flag reports error" 0
fi

# An option that needs a value, given as the last argument, is an error: it is not ignored, nor
# passed to the C compiler on its own.
missing_ok=1
for option in -o -I -L -l -D --cc --backend --backend-opt; do
    out=$("$ZC" build "$ZC/does_not_exist.zc" "$option" 2>&1)
    if [ $? -eq 0 ] || ! echo "$out" | grep -q "missing .* after '$option'"; then
        echo "    $option: $out"
        missing_ok=0
    fi
done
check "an option without its value reports error" "$missing_ok"

# --- Compile + run smoke test ----------------------------------------------

workdir="$(mktemp -d)"
trap 'rm -rf "$workdir"' EXIT
printf 'import "std/io.zc"\nfn main() {\n    println("cli-smoke-ok")\n}\n' > "$workdir/smoke.zc"

out=$("$ZC" run "$workdir/smoke.zc" -o "$workdir/smoke" 2>&1)
if echo "$out" | grep -q "cli-smoke-ok"; then
    check "zc run executes a program" 1
else
    check "zc run executes a program" 0
fi

# Positional arguments after the file, and everything after `--`, go to the program.
printf 'fn main(argc: int, argv: char**) {\n    for i in 1..argc {\n        printf("[%%s]", argv[i]);\n    }\n}\n' > "$workdir/args.zc"
out=$("$ZC" run -q "$workdir/args.zc" -o "$workdir/args" one "two words" -- --version -o 2>&1)
if [ "$out" = "[one][two words][--version][-o]" ]; then
    check "zc run passes arguments to the program" 1
else
    check "zc run passes arguments to the program" 0
fi

out=$("$ZC" build "$workdir/args.zc" -o "$workdir/args" -- one 2>&1)
if [ $? -ne 0 ] && echo "$out" | grep -q "is only for zc run and zc debug"; then
    check "zc build rejects arguments after --" 1
else
    check "zc build rejects arguments after --" 0
fi

out=$("$ZC" transpile "$workdir/smoke.zc" -o "$workdir/smoke_out.c" 2>&1)
if [ -s "$workdir/smoke_out.c" ]; then
    check "zc transpile emits C source" 1
else
    check "zc transpile emits C source" 0
fi

# `-I <dir>` with a space reaches the C compiler as `-I<dir>`, not as a bare `-I` that would
# take the next flag as its directory.
mkdir -p "$workdir/hdr"
printf '#define CLI_INCLUDE_VALUE 42\n' > "$workdir/hdr/cli_include.h"
printf 'include "cli_include.h"\nfn main() {\n    let x: int = CLI_INCLUDE_VALUE;\n}\n' \
    > "$workdir/include_dir.zc"
out=$("$ZC" build -v -I "$workdir/hdr" "$workdir/include_dir.zc" -o "$workdir/include_dir" 2>&1)
if [ -x "$workdir/include_dir" ] && echo "$out" | grep -q -- " -I$workdir/hdr " &&
    ! echo "$out" | grep -qE -- ' -I( |$)'; then
    check "-I with a space passes the directory with the flag" 1
else
    check "-I with a space passes the directory with the flag" 0
fi

# A bare `-O` is the C compiler's `-O`: it does not take the next argument (here, the input file).
out=$("$ZC" build -v -O "$workdir/smoke.zc" -o "$workdir/smoke_o" 2>&1)
if [ -x "$workdir/smoke_o" ] && echo "$out" | grep -qE -- ' -O( |$)'; then
    check "a bare -O does not take the next argument" 1
else
    check "a bare -O does not take the next argument" 0
fi

# Options can come before the command, as the usage line shows; one that takes a value (`-o`)
# takes it there too, and `--` still goes with `run`.
"$ZC" -q -o "$workdir/before" build "$workdir/smoke.zc" > /dev/null 2>&1
if [ -x "$workdir/before" ] && "$workdir/before" | grep -q "cli-smoke-ok"; then
    check "options before the command" 1
else
    check "options before the command" 0
fi

out=$("$ZC" -q run "$workdir/args.zc" -o "$workdir/args_before" -- --version 2>&1)
if [ "$out" = "[--version]" ]; then
    check "-- after options before the command" 1
else
    check "-- after options before the command" 0
fi

# `-g` gives the C compiler `-g`, so a debugger finds the .zc lines; without it, or after
# `-g0`, it does not.
out_g=$("$ZC" build -v -g "$workdir/smoke.zc" -o "$workdir/smoke_g" 2>&1)
out_plain=$("$ZC" build -v "$workdir/smoke.zc" -o "$workdir/smoke_plain" 2>&1)
out_g0=$("$ZC" build -v -g -g0 "$workdir/smoke.zc" -o "$workdir/smoke_g0" 2>&1)
if echo "$out_g" | grep -qE -- ' -g( |$)' && ! echo "$out_plain" | grep -qE -- ' -g( |$)' &&
    ! echo "$out_g0" | grep -qE -- ' -g( |$)'; then
    check "-g passes -g to the C compiler" 1
else
    check "-g passes -g to the C compiler" 0
fi

# `-Werror` and `--warn-errors` make zc's own warnings errors: the build stops. Without them an
# unused variable is a warning and the program builds.
printf 'fn main() {\n    let unused = 3;\n}\n' > "$workdir/werror.zc"
"$ZC" build "$workdir/werror.zc" -o "$workdir/werror_plain" > "$workdir/werror_plain.txt" 2>&1
plain_code=$?
"$ZC" build "$workdir/werror.zc" -o "$workdir/werror_w" -Werror > "$workdir/werror_w.txt" 2>&1
werror_code=$?
"$ZC" build "$workdir/werror.zc" -o "$workdir/werror_long" --warn-errors > "$workdir/werror_long.txt" 2>&1
long_code=$?
if [ "$plain_code" -eq 0 ] && grep -q "^warning: Unused variable 'unused'" "$workdir/werror_plain.txt" &&
    [ "$werror_code" -ne 0 ] && grep -q "^error: Unused variable 'unused'" "$workdir/werror_w.txt" &&
    [ ! -e "$workdir/werror_w" ] &&
    [ "$long_code" -ne 0 ] && grep -q "^error: Unused variable 'unused'" "$workdir/werror_long.txt"; then
    check "-Werror and --warn-errors make zc's warnings errors" 1
else
    check "-Werror and --warn-errors make zc's warnings errors" 0
fi

# A message about a declaration of a module imported with an alias names it as the module writes
# it (`helper`), not by its C name (`geo_names__helper`).
mkdir -p "$workdir/written_names"
cat > "$workdir/written_names/geo_names.zc" <<'ZC'
fn helper(flag: int) -> int {
    if flag > 0 {
        return 1;
    }
}

fn ignore(value: int) -> int {
    return 0;
}

struct Point {
    x: int;
}

struct Point {
    y: int;
}
ZC
printf 'import "./geo_names.zc" as geo\nfn main() {\n    let _n = geo::helper(2);\n}\n' \
    > "$workdir/written_names/main.zc"
out=$("$ZC" check "$workdir/written_names/main.zc" 2>&1)
if echo "$out" | grep -qF "Function 'helper' may not return" &&
    echo "$out" | grep -qF "Unused parameter 'value' in function 'ignore'" &&
    echo "$out" | grep -qF "Redefinition of struct 'Point'" && ! echo "$out" | grep -qF "geo_names__"; then
    check "messages name a module's declarations as the module writes them" 1
else
    check "messages name a module's declarations as the module writes them" 0
fi

# --- zc-doc ------------------------------------------------------------------

# A declaration of a module is titled as its importer writes it (`geo::Vector`), its code
# block keeps the name it declares (`struct Vector`), and a name with `__` stays whole.
ZC_DOC="${ZC_DOC:-$(dirname "$ZC")/zc-doc}"
if [ -x "$ZC_DOC" ]; then
    printf 'struct Vector { x: int; }\nfn helper() -> int { return 1; }\n' > "$workdir/_doc_geo.zc"
    printf 'import "./_doc_geo.zc" as geo;\nfn split__name() -> int { return 0; }\nfn main() { }\n' \
        > "$workdir/doc.zc"
    out=$("$ZC_DOC" "$workdir/doc.zc" 2>/dev/null)
    if echo "$out" | grep -qF '## struct `geo::Vector`' && echo "$out" | grep -qF 'struct Vector {' &&
        echo "$out" | grep -qF '## function `geo::helper`' &&
        echo "$out" | grep -qF 'fn helper() -> i32;' &&
        echo "$out" | grep -qF '## function `split__name`'; then
        check "zc-doc writes names as the program does" 1
    else
        check "zc-doc writes names as the program does" 0
    fi

    # A method's signature has its parameters, and the receiver as the program writes it.
    printf 'struct P { x: int; }\nimpl P {\n    fn len(self) -> int { return self.x; }\n    fn %s\n}\nfn main() { }\n' \
        'scaled(const self, k: int) -> int { return self.x * k; }' > "$workdir/doc_methods.zc"
    out=$("$ZC_DOC" "$workdir/doc_methods.zc" 2>/dev/null)
    if echo "$out" | grep -qF 'fn len(self) -> i32;' &&
        echo "$out" | grep -qF 'fn scaled(const self, k: i32) -> i32;'; then
        check "zc-doc writes a method's signature" 1
    else
        check "zc-doc writes a method's signature" 0
    fi
fi

# --- Program output ----------------------------------------------------------

# Runs a program and compares its exact standard output (stdin from $3).
output_check() {
    local name="$1"
    local code="$2"
    local input="$3"
    local expected="$4"
    printf '%s\n' "$code" > "$workdir/output.zc"
    "$ZC" build -w "$workdir/output.zc" -o "$workdir/output_bin" >/dev/null 2>&1
    local actual
    actual=$(printf '%s' "$input" | "$workdir/output_bin" 2>/dev/null)
    if [ "$actual" = "$expected" ]; then
        check "$name" 1
    else
        check "$name" 0
    fi
}

output_check "statements print without semicolons" 'import "std/io.zc"
fn main() {
    let x = 3
    println("first")
    println(f"x is {x}")
    println("last")
}' "" "first
x is 3
last"

out=$("$ZC" build "$workdir/smoke.zc" -o "$workdir/smoke_build" 2>&1)
if [ -x "$workdir/smoke_build" ]; then
    check "zc build compiles a program" 1
else
    check "zc build compiles a program" 0
fi

out=$("$ZC" "$workdir/smoke.zc" -o "$workdir/smoke_implicit" 2>&1)
if [ -x "$workdir/smoke_implicit" ]; then
    check "zc <file> builds without a command" 1
else
    check "zc <file> builds without a command" 0
fi

# The intermediate C file must not overwrite a C file of the user with the
# same name as the output. The builds run inside the directory, so they need
# an absolute path to zc.
zc_abs="$(cd "$(dirname "$ZC")" && pwd)/$(basename "$ZC")"
mkdir -p "$workdir/own_c"
printf 'import "std/io.zc"\nfn main() {\n    println("own-c-ok")\n}\n' > "$workdir/own_c/foo.zc"
printf '// user code\n' > "$workdir/own_c/foo.c"
printf '// user code\n' > "$workdir/own_c/app.c"
(cd "$workdir/own_c" && "$zc_abs" build -w foo.zc >/dev/null 2>&1)
if [ -x "$workdir/own_c/foo" ] && [ "$(cat "$workdir/own_c/foo.c" 2>/dev/null)" = "// user code" ]; then
    check "zc build keeps a user C file named like the output" 1
else
    check "zc build keeps a user C file named like the output" 0
fi
(cd "$workdir/own_c" && "$zc_abs" build -w foo.zc -o app >/dev/null 2>&1)
if [ -x "$workdir/own_c/app" ] && [ "$(cat "$workdir/own_c/app.c" 2>/dev/null)" = "// user code" ]; then
    check "zc build -o keeps a user C file named like the output" 1
else
    check "zc build -o keeps a user C file named like the output" 0
fi

out=$("$ZC" frobnicate "$workdir/smoke.zc" -o "$workdir/smoke_unknown" 2>&1)
rc=$?
if [ "$rc" -ne 0 ] && echo "$out" | grep -q "unknown command 'frobnicate'" &&
    [ ! -e "$workdir/smoke_unknown" ]; then
    check "unknown command reports error" 1
else
    check "unknown command reports error" 0
fi

out=$("$ZC" transpile "$workdir/smoke.zc" --backend astdump -o "$workdir/smoke_bad_backend" 2>&1)
rc=$?
if [ "$rc" -ne 0 ] && echo "$out" | grep -q "unknown backend 'astdump'" &&
    echo "$out" | grep -q "did you mean 'ast-dump'" && [ ! -e "$workdir/smoke_bad_backend" ]; then
    check "unknown backend reports error and suggests a name" 1
else
    check "unknown backend reports error and suggests a name" 0
fi

"$ZC" transpile "$workdir/smoke.zc" --backend ast-dump -o "$workdir/smoke_ast" >/dev/null 2>&1
if [ -s "$workdir/smoke_ast" ]; then
    check "a known backend is selected by name" 1
else
    check "a known backend is selected by name" 0
fi

# --- Robustness: pathological inputs must exit cleanly (never crash) -------

# A crash (signal) yields exit code > 128; a clean compile or a normal
# diagnostic error stays <= 128. This guards the parser/codegen overflow
# fixes against regressions.
robust_check() {
    local name="$1"
    local code="$2"
    printf '%s\n' "$code" > "$workdir/robust.zc"
    "$ZC" build "$workdir/robust.zc" -o "$workdir/robust_out" >/dev/null 2>&1
    local rc=$?
    if [ "$rc" -le 128 ]; then
        check "$name" 1
    else
        check "$name" 0
    fi
}

robust_check "20-arg ?() scan does not crash" 'import "std/io.zc"
fn main() {
    let x = ?("prompt", 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20);
    println("x");
}'

long_ident=$(python3 -c "print('A' * 1500)")
robust_check "very long qualified identifier does not crash" "import \"std/io.zc\"
fn main() {
    let x = Foo::$long_ident;
    println(\"x\");
}"

robust_check "enum variant with 40 type args does not crash" "import \"std/io.zc\"
fn gen_enum() {
    return 0;
}
enum E { V(int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int, int) }
fn main() {
    let e = E::V(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40);
    println(\"e\");
}"

robust_check "@derive on a struct with many long fields does not crash" "import \"std/io.zc\"
fn gen_derive() {
    return 0;
}
@derive(Eq)
struct S {
    field_0_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_1_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_2_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_3_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_4_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_5_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_6_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_7_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_8_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_9_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_10_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_11_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_12_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_13_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_14_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_15_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_16_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_17_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_18_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_19_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_20_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_21_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_22_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_23_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_24_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_25_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_26_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_27_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_28_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
    field_29_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa: int;
}
fn main() {
    println(\"ok\");
}"

garg=$(python3 -c "print('B' * 1500)")
robust_check "generic call with a very long type argument does not crash" "import \"std/io.zc\"
fn f<T>(x: T) -> T {
    return x;
}
fn main() {
    let y = f<$garg>(1);
    println(\"y\");
}"

# --- Diagnostics: errors reported by Zen C, not by the C compiler ------------

# Builds a program that must fail with a Zen C error matching $3 (and never
# reach the C compiler).
diag_check() {
    local name="$1"
    local code="$2"
    local pattern="$3"
    printf '%s\n' "$code" > "$workdir/diag.zc"
    local out
    out=$("$ZC" build "$workdir/diag.zc" -o "$workdir/diag_out" 2>&1)
    if echo "$out" | grep -q "$pattern" && ! echo "$out" | grep -q "C compilation failed"; then
        check "$name" 1
    else
        check "$name" 0
    fi
}

diag_check "redefined function is a Zen C error" 'import "std/io.zc"
fn twice() -> int { return 1; }
fn twice() -> int { return 2; }
fn main() { println(f"{twice()}"); }' "Redefinition of function 'twice'"

diag_check "redefined method is a Zen C error" 'import "std/io.zc"
struct Counter { value: int; }
impl Counter { fn get(self) -> int { return 1; } }
impl Counter { fn get(self) -> int { return 2; } }
fn main() { let c = Counter { value: 0 }; println(f"{c.get()}"); }' "Redefinition of method 'Counter::get'"

diag_check "a struct named like an enum is a Zen C error" 'enum Shape { Dot, Line }
struct Shape { sides: int; }
fn main() {}' "Redefinition of struct 'Shape'"

# --- Imported files: diagnostics and #line name the imported file -----------

mkdir -p "$workdir/imported"
printf 'fn make() -> int {\n    let x: int = "text";\n    return 1;\n}\n' > "$workdir/imported/broken.zc"
printf 'import "std/io.zc"\nimport "imported/broken.zc"\nfn main() {\n    println(f"{make()}");\n}\n' > "$workdir/imported_main.zc"
out=$("$ZC" build "$workdir/imported_main.zc" -o "$workdir/imported_out" 2>&1)
if echo "$out" | grep -q "imported/broken.zc:2:" && ! echo "$out" | grep -q "imported_main.zc:"; then
    check "error in an imported file is reported at its own path" 1
else
    check "error in an imported file is reported at its own path" 0
fi

printf 'struct Box { v: int; }\nstruct Res { id: int; }\nimpl Drop for Res { fn drop(self) { } }\nfn main() {}\n' > "$workdir/implicit_std.zc"
if out=$("$ZC" check "$workdir/implicit_std.zc" 2>&1); then
    check "error in an implicit std import is reported at the module path" 0
elif echo "$out" | grep -q "Struct 'Box' clashes" &&
    echo "$out" | grep -qE 'std/mem\.zc:[0-9]+:[0-9]+' &&
    ! echo "$out" | grep -q 'implicit_std.zc:'; then
    check "error in an implicit std import is reported at the module path" 1
else
    check "error in an implicit std import is reported at the module path" 0
fi

mkdir -p "$workdir/lib"
printf 'struct Counter { hits: int; }\nimpl Counter {\n    fn bump(self) { self.hits = self.hits + 1; }\n}\n' > "$workdir/lib/counter.zc"
printf 'import "std/io.zc"\nimport "lib/counter.zc"\nfn main() {\n    let c = Counter { hits: 0 };\n    c.bump();\n    println(f"{c.hits}");\n}\n' > "$workdir/lib_main.zc"
"$ZC" build --emit-c "$workdir/lib_main.zc" -o "$workdir/lib_out" >/dev/null 2>&1
line=$(awk '/#line/{l=$0} /^ZC_FUNC void Counter__bump\(Counter\* self\)$/{print l; exit}' "$workdir/lib_out.c" 2>/dev/null)
if echo "$line" | grep -q 'lib/counter.zc"'; then
    check "emit-c #line of an imported method names the imported file" 1
else
    check "emit-c #line of an imported method names the imported file" 0
fi

# --- Deeply nested imports -----------------------------------------------

# A chain of imports (d0 imports d1, which imports d2...) puts the parser on the
# stack again for every level. MAX_IMPORT_DEPTH (64) levels must work, on a 1 MB stack
# too (the default on Windows); one more must be a clear error at the import, not a
# stack overflow.
make_import_chain() {
    local dir="$1" n="$2" i
    mkdir -p "$dir"
    for ((i = 0; i < n; i++)); do
        if [ $((i + 1)) -lt "$n" ]; then
            printf 'import "d%d.zc"\n' $((i + 1)) > "$dir/d$i.zc"
        else
            : > "$dir/d$i.zc"
        fi
        printf 'fn d%d_f(x: int) -> int { return x + 1; }\n' "$i" >> "$dir/d$i.zc"
    done
    printf 'import "std/io.zc"\nimport "d0.zc"\nfn main() { println(f"deep-ok {d%d_f(1)}"); }\n' $((n - 1)) > "$dir/main.zc"
}

zc_abs="$(cd "$(dirname "$ZC")" && pwd)/$(basename "$ZC")"
make_import_chain "$workdir/chain_ok" 64
out=$(cd "$workdir/chain_ok" && ulimit -s 1024 2>/dev/null; "$zc_abs" run main.zc -o chain_ok 2>&1)
if echo "$out" | grep -q "deep-ok 2"; then
    check "imports nested 64 deep compile on a 1 MB stack" 1
else
    check "imports nested 64 deep compile on a 1 MB stack" 0
    echo "$out" | head -5
fi

make_import_chain "$workdir/chain_deep" 65
out=$(cd "$workdir/chain_deep" && "$zc_abs" transpile main.zc -o chain_deep.c 2>&1)
rc=$?
if [ "$rc" -eq 1 ] && echo "$out" | grep -q "Imports are nested more than 64 levels deep" &&
    echo "$out" | grep -q "d63.zc:1:8"; then
    check "imports nested 65 deep are an error at the import" 1
else
    check "imports nested 65 deep are an error at the import" 0
    echo "rc=$rc"
    echo "$out" | head -5
fi


# main's last mapped statement and helper are both on line 3, in different files.
printf '// helper module\n\nfn helper() -> int { return 7; }\n' > "$workdir/same_line_helper.zc"
printf 'import "same_line_helper.zc"\nfn main() {\n    printf("%%d\\n", helper());\n}\n' > "$workdir/same_line_main.zc"
"$ZC" build --emit-c "$workdir/same_line_main.zc" -o "$workdir/same_line_out" >/dev/null 2>&1
line=$(awk '/#line/{l=$0} /^ZC_FUNC int32_t helper\(void\)$/{print l; exit}' "$workdir/same_line_out.c" 2>/dev/null)
if echo "$line" | grep -q 'same_line_helper.zc"'; then
    check "emit-c #line changes with the file when the line number is the same" 1
else
    check "emit-c #line changes with the file when the line number is the same" 0
fi

# Calls and methods by the name the program writes, not cut from the C name
# (`Pool__with_capacity`, `Pool__get__raw`, `Shape__Rect`).
cat > "$workdir/own_names.zc" <<'ZC'
enum Shape {
    Rect(int),
}

struct Pool {
    n: int;
}

impl Pool {
    fn with_capacity(n: int) -> Pool {
        return Pool { n: n };
    }
    fn get__raw(self) -> int {
        return self.n;
    }
}

fn main() {
    let p = Pool::with_capacity(4);
    let n = p.get__raw();
    let s = Shape.Rect(n);
}
ZC
"$ZC" transpile --backend ast-dump "$workdir/own_names.zc" -o "$workdir/own_names.ast" >/dev/null 2>&1
if grep -q "CALL 'with_capacity'" "$workdir/own_names.ast" && grep -q "CALL 'get__raw'" "$workdir/own_names.ast" &&
    grep -q "CALL 'Rect'" "$workdir/own_names.ast"; then
    check "ast-dump names a call as the program writes it" 1
else
    check "ast-dump names a call as the program writes it" 0
fi
if "$ZC" doc "$workdir/own_names.zc" 2>/dev/null | grep -q 'method `get__raw`'; then
    check "doc names a method with __ in it whole" 1
else
    check "doc names a method with __ in it whole" 0
fi

# A @link whose @cfg does not hold leaves no node in the tree, as a raw block does.
printf 'int link_cfg_one(void) { return 1; }\n' > "$workdir/link_cfg_one.c"
cat > "$workdir/link_cfg_node.zc" << 'ZC'
@cfg(LINK_CFG_NODE_NEVER)
@link("link_cfg_missing.c")
@link("link_cfg_one.c")
extern fn link_cfg_one() -> int;
fn main() -> int {
    return link_cfg_one() - 1;
}
ZC
"$ZC" transpile --backend ast-dump "$workdir/link_cfg_node.zc" -o "$workdir/link_cfg_node.ast" >/dev/null 2>&1
if [ "$(grep -c ' LINK$' "$workdir/link_cfg_node.ast" 2>/dev/null)" = "1" ]; then
    check "a @link whose @cfg does not hold is not in the tree" 1
else
    check "a @link whose @cfg does not hold is not in the tree" 0
fi

# --- Build directives of imported modules -------------------------------------

# A module's `//> include:`, `link:` and OS-guarded directives reach the build of a program
# that imports it, also through another module.
mkdir -p "$workdir/directives/vendor/include/probe" "$workdir/directives/lib"
printf 'int zc_directive_probe(void);\n' > "$workdir/directives/vendor/include/probe/probe.h"
printf 'int zc_directive_probe(void) { return 42; }\n' > "$workdir/directives/vendor/probe.c"
cat > "$workdir/directives/lib/probe.zc" <<EOF
//> include: $workdir/directives/vendor/include
//> link: $workdir/directives/vendor/probe.c
//> linux: define: ZC_DIRECTIVE_OS=1
//> windows: define: ZC_DIRECTIVE_OS=1
//> macos: define: ZC_DIRECTIVE_OS=1
include <probe/probe.h>

fn probe() -> int { return zc_directive_probe(); }
EOF
printf 'import "probe.zc"\n\nfn wrapped() -> int { return probe(); }\n' > "$workdir/directives/lib/wrap.zc"
printf 'import "lib/wrap.zc"\n\nfn main() {\n    printf("value=%%d os=%%d\\n", wrapped(), ZC_DIRECTIVE_OS);\n}\n' \
    > "$workdir/directives/main.zc"
zc_path="$(cd "$(dirname "$ZC")" && pwd)/$(basename "$ZC")"
out=$(cd "$workdir/directives" && XDG_CACHE_HOME="$workdir/directives/cache" "$zc_path" run -q main.zc -o main 2>&1)
if echo "$out" | grep -q "value=42 os=1"; then
    check "the build directives of an imported module apply" 1
else
    check "the build directives of an imported module apply" 0
fi

# The paths a module writes are relative to it, wherever the program is and zc runs: its
# `include "x.h"` finds the header beside it, and a relative `//> include:`, `lib:` or `link:`
# path, or `@link`, is taken from its directory. Two modules each have a header named local.h.
mkdir -p "$workdir/modpaths/app" "$workdir/modpaths/libs/a/third" "$workdir/modpaths/libs/b/lib"
printf 'static inline int mod_a_local(void) { return 1; }\n' > "$workdir/modpaths/libs/a/local.h"
printf 'static inline int mod_a_third(void) { return 20; }\n' > "$workdir/modpaths/libs/a/third/third.h"
printf 'static inline int mod_b_local(void) { return 300; }\n' > "$workdir/modpaths/libs/b/local.h"
printf '//> include: third\ninclude "local.h"\ninclude <third.h>\n\nfn from_a() -> int { return mod_a_local() + mod_a_third(); }\n' \
    > "$workdir/modpaths/libs/a/a.zc"
printf 'include "local.h"\n\nfn from_b() -> int { return mod_b_local(); }\n' > "$workdir/modpaths/libs/b/b.zc"
printf 'import "../libs/a/a.zc"\nimport "../libs/b/b.zc"\n\nfn main() {\n    printf("sum=%%d\\n", from_a() + from_b());\n}\n' \
    > "$workdir/modpaths/app/main.zc"
out_app=$(cd "$workdir/modpaths/app" && "$zc_path" run -q main.zc -o main 2>&1)
out_top=$(cd "$workdir/modpaths" && "$zc_path" run -q app/main.zc -o main 2>&1)
if echo "$out_app" | grep -q "sum=321" && echo "$out_top" | grep -q "sum=321"; then
    check "a module's include \"x.h\" and //> include: are relative to it" 1
else
    check "a module's include \"x.h\" and //> include: are relative to it" 0
    echo "$out_app" "$out_top" | head -8 | sed 's/^/      /'
fi
printf 'int mod_c_at(void) { return 5; }\n' > "$workdir/modpaths/libs/b/at.c"
printf 'int mod_c_directive(void) { return 60; }\n' > "$workdir/modpaths/libs/b/directive.c"
printf '//> link: directive.c\n@link("at.c")\n\nextern fn mod_c_at() -> int;\nextern fn mod_c_directive() -> int;\n\nfn from_c() -> int { return mod_c_at() + mod_c_directive(); }\n' \
    > "$workdir/modpaths/libs/b/c.zc"
printf 'import "../libs/b/c.zc"\n\nfn main() {\n    printf("c=%%d\\n", from_c());\n}\n' > "$workdir/modpaths/app/usec.zc"
out_app=$(cd "$workdir/modpaths/app" && "$zc_path" run -q usec.zc -o usec 2>&1)
out_top=$(cd "$workdir/modpaths" && "$zc_path" run -q app/usec.zc -o usec 2>&1)
if echo "$out_app" | grep -q "c=65" && echo "$out_top" | grep -q "c=65"; then
    check "a module's @link and //> link: files are relative to it" 1
else
    check "a module's @link and //> link: files are relative to it" 0
    echo "$out_app" "$out_top" | head -8 | sed 's/^/      /'
fi
# The same modules under a directory with a space in its name, the program named by its full
# path: each joined path is one argument to the C compiler.
cp -r "$workdir/modpaths" "$workdir/mod paths"
out_sum=$(cd "$workdir" && "$zc_path" run -q "$workdir/mod paths/app/main.zc" -o "$workdir/mod paths/main" 2>&1)
out_c=$(cd "$workdir" && "$zc_path" run -q "$workdir/mod paths/app/usec.zc" -o "$workdir/mod paths/usec" 2>&1)
if echo "$out_sum" | grep -q "sum=321" && echo "$out_c" | grep -q "c=65"; then
    check "a module's paths are relative to it in a directory with a space" 1
else
    check "a module's paths are relative to it in a directory with a space" 0
    echo "$out_sum" "$out_c" | head -8 | sed 's/^/      /'
fi
if command -v cc >/dev/null 2>&1 && command -v ar >/dev/null 2>&1; then
    printf 'int mod_b_lib(void) { return 4000; }\n' > "$workdir/modpaths/libs/b/lib/blib.c"
    cc -c "$workdir/modpaths/libs/b/lib/blib.c" -o "$workdir/modpaths/libs/b/lib/blib.o" &&
        ar rcs "$workdir/modpaths/libs/b/lib/libzcmodb.a" "$workdir/modpaths/libs/b/lib/blib.o"
    printf '//> lib: lib\n//> link: -lzcmodb\nextern fn mod_b_lib() -> int;\n\nfn from_lib() -> int { return mod_b_lib(); }\n' \
        > "$workdir/modpaths/libs/b/withlib.zc"
    printf 'import "../libs/b/withlib.zc"\n\nfn main() {\n    printf("lib=%%d\\n", from_lib());\n}\n' \
        > "$workdir/modpaths/app/uselib.zc"
    out=$(cd "$workdir/modpaths/app" && "$zc_path" run -q uselib.zc -o uselib 2>&1)
    if echo "$out" | grep -q "lib=4000"; then
        check "a module's //> lib: directory is relative to it" 1
    else
        check "a module's //> lib: directory is relative to it" 0
        echo "$out" | head -8 | sed 's/^/      /'
    fi
fi

# --- Linkage of the program's functions --------------------------------------

# With --prune-unused, a build of the generated C alone makes the functions that are not `main`
# or @export static, so the C compiler leaves out the ones nothing calls.
mkdir -p "$workdir/linkage"
printf 'fn used() -> int { return 1; }\nfn never_called() -> int { return 7; }\n@export fn api() -> int { return 2; }\nfn main() {\n    if used() + api() != 3 { exit(1); }\n}\n' > "$workdir/linkage/whole.zc"
"$ZC" build -w --prune-unused "$workdir/linkage/whole.zc" -o "$workdir/linkage/whole" >/dev/null 2>&1
if [ -x "$workdir/linkage/whole" ] && "$workdir/linkage/whole"; then
    check "a whole-program build runs" 1
else
    check "a whole-program build runs" 0
fi
if command -v nm >/dev/null 2>&1 && [ -x "$workdir/linkage/whole" ]; then
    syms=$(nm "$workdir/linkage/whole" 2>/dev/null)
    if ! echo "$syms" | grep -q 'never_called' && echo "$syms" | grep -Eq ' T _?api$'; then
        check "a whole-program build drops unused functions and keeps @export ones" 1
    else
        check "a whole-program build drops unused functions and keeps @export ones" 0
    fi
fi

# A function of the program that a C header of the preamble also declares (`abs`) keeps external
# linkage: C rejects a static definition after an extern declaration.
printf 'fn abs(n: int) -> int {\n    if n < 0 { return -n; }\n    return n;\n}\nfn main() {\n    if abs(-3) != 3 { exit(1); }\n}\n' > "$workdir/linkage/own_abs.zc"
"$ZC" build -w --prune-unused "$workdir/linkage/own_abs.zc" -o "$workdir/linkage/own_abs" >/dev/null 2>&1
if [ -x "$workdir/linkage/own_abs" ] && "$workdir/linkage/own_abs"; then
    check "a whole-program build defines a function a C header declares" 1
else
    check "a whole-program build defines a function a C header declares" 0
fi
# zc also leaves those functions out of the C it compiles (kept here with --emit-c), but not
# one that the C runtime calls without its name.
"$ZC" build -w --prune-unused --emit-c "$workdir/linkage/whole.zc" -o "$workdir/linkage/whole" >/dev/null 2>&1
if [ -f "$workdir/linkage/whole.c" ] && ! grep -q 'never_called' "$workdir/linkage/whole.c" &&
    grep -q ' used(void)' "$workdir/linkage/whole.c"; then
    check "a whole-program build leaves unused functions out of its C" 1
else
    check "a whole-program build leaves unused functions out of its C" 0
fi
printf 'let ready: int = 0;\n@constructor\nfn set_ready() {\n    ready = 1;\n}\nfn main() {\n    if ready != 1 { exit(1); }\n}\n' > "$workdir/linkage/ctor.zc"
"$ZC" build -w --prune-unused "$workdir/linkage/ctor.zc" -o "$workdir/linkage/ctor" >/dev/null 2>&1
if [ -x "$workdir/linkage/ctor" ] && "$workdir/linkage/ctor"; then
    check "a whole-program build keeps a @constructor nothing calls" 1
else
    check "a whole-program build keeps a @constructor nothing calls" 0
fi

# A C file of the user may call any function of the program by name: with one, they keep
# external linkage.
printf 'extern fn from_c() -> c_int;\nfn called_from_c() -> int { return 40; }\nfn main() {\n    if from_c() != 42 { exit(1); }\n}\n' > "$workdir/linkage/with_c.zc"
printf 'int called_from_c(void);\nint from_c(void) { return called_from_c() + 2; }\n' > "$workdir/linkage/helper.c"
"$ZC" build -w --prune-unused "$workdir/linkage/with_c.zc" "$workdir/linkage/helper.c" -o "$workdir/linkage/with_c" >/dev/null 2>&1
if [ -x "$workdir/linkage/with_c" ] && "$workdir/linkage/with_c"; then
    check "a C file of the user calls a function of the program" 1
else
    check "a C file of the user calls a function of the program" 0
fi

# Without --prune-unused, zc writes every function.
"$ZC" build -w --emit-c "$workdir/linkage/whole.zc" -o "$workdir/linkage/whole" >/dev/null 2>&1
if [ -f "$workdir/linkage/whole.c" ] && grep -q 'never_called' "$workdir/linkage/whole.c"; then
    check "a build without --prune-unused keeps unused functions in its C" 1
else
    check "a build without --prune-unused keeps unused functions in its C" 0
fi

# --incremental: the C split by module in <output>.zc-cache. A change inside a function body
# compiles one unit again, and the program sees it; a change to what other modules see generates
# and compiles again only the modules that see it (other.zc does not). The warnings of a module
# not checked again are repeated.
mkdir -p "$workdir/incremental"
printf 'import "std/io.zc"\nimport "./part.zc"\nimport "./other.zc"\nfn main() {\n    println(f"{value() + other()}");\n}\n' > "$workdir/incremental/main.zc"
printf 'fn value() -> int { return 1; }\n' > "$workdir/incremental/part.zc"
printf 'fn other() -> int {\n    return 0;\n    return 9;\n}\n' > "$workdir/incremental/other.zc"
# Prints "<units compiled> <units> <units not generated again> <warnings repeated>".
inc_build() {
    local out
    out=$("$ZC" -v build -w --incremental "$workdir/incremental/main.zc" -o "$workdir/incremental/main" 2>&1)
    echo "$(echo "$out" | sed -n 's/.*Compiling \([0-9]*\) of \([0-9]*\) units.*(\([0-9]*\) not.*/\1 \2 \3/p') $(echo "$out" | grep -c "Unreachable code")"
}
read -r c1 total k1 w1 <<< "$(inc_build)"
out1=$("$workdir/incremental/main" 2>&1)
printf 'fn value() -> int { return 2; }\n' > "$workdir/incremental/part.zc"
read -r c2 _ k2 w2 <<< "$(inc_build)"
out2=$("$workdir/incremental/main" 2>&1)
printf 'fn value() -> int { return 3; }\nfn extra() -> int { return 4; }\n' > "$workdir/incremental/part.zc"
read -r c3 _ k3 w3 <<< "$(inc_build)"
out3=$("$workdir/incremental/main" 2>&1)
if [ "$out1" = "1" ] && [ "$out2" = "2" ] && [ "$out3" = "3" ] &&
    [ "$c1" = "$total" ] && [ "$k1" = "0" ] &&
    [ "$c2" = "1" ] && [ "$k2" = "$((total - 1))" ] &&
    [ "$c3" -gt 1 ] && [ "$c3" -lt "$total" ] && [ "$k3" -gt 0 ] && [ "$k3" -lt "$((total - 1))" ] &&
    [ "$w1" = "1" ] && [ "$w2" = "1" ] && [ "$w3" = "1" ]; then
    check "--incremental compiles again only the module whose body changed" 1
else
    echo "    builds: '$c1 $total $k1' '$c2 $k2' '$c3 $k3', outputs: '$out1' '$out2' '$out3', warnings: $w1 $w2 $w3"
    check "--incremental compiles again only the module whose body changed" 0
fi
# Every unit sees the C of `raw` blocks: a type one module declares there serves another. A
# function or variable defined there with external linkage would be defined once per unit, so
# --incremental says so and builds the program as usual.
mkdir -p "$workdir/incremental_raw"
printf 'raw {\n    typedef struct CBox { int v; } CBox;\n    static int cbox_twice(CBox *b) { return b->v * 2; }\n}\nextern struct CBox;\nextern fn cbox_twice(b: CBox*) -> int;\nfn make_box(v: int) -> CBox { return CBox { v: v }; }\n' > "$workdir/incremental_raw/box.zc"
printf 'import "./box.zc"\nfn twice_of(b: CBox*) -> int { return cbox_twice(b); }\n' > "$workdir/incremental_raw/user.zc"
printf 'import "std/io.zc"\nimport "./box.zc"\nimport "./user.zc"\nfn main() {\n    let b = make_box(21);\n    println(f"{twice_of(&b)}");\n}\n' > "$workdir/incremental_raw/main.zc"
out=$("$ZC" -v build -w --incremental "$workdir/incremental_raw/main.zc" -o "$workdir/incremental_raw/main" 2>&1)
if [ "$("$workdir/incremental_raw/main" 2>&1)" = "42" ] && echo "$out" | grep -q 'Compiling [0-9]* of [0-9]* units'; then
    check "--incremental: a type of a raw block serves every unit" 1
else
    echo "$out" | tail -5
    check "--incremental: a type of a raw block serves every unit" 0
fi
printf 'raw {\n    int c_total(int a, int b) { return a + b; }\n}\nextern fn c_total(a: int, b: int) -> int;\n' >> "$workdir/incremental_raw/box.zc"
printf 'import "std/io.zc"\nimport "./box.zc"\nfn main() {\n    println(f"{c_total(40, 2)}");\n}\n' > "$workdir/incremental_raw/main.zc"
out=$("$ZC" build -w --incremental "$workdir/incremental_raw/main.zc" -o "$workdir/incremental_raw/main" 2>&1)
if [ "$("$workdir/incremental_raw/main" 2>&1)" = "42" ] &&
    echo "$out" | grep -q '`c_total`, which C code defines with external linkage at .*box.zc:9'; then
    check "--incremental names a C definition with external linkage and builds as usual" 1
else
    echo "$out" | tail -5
    check "--incremental names a C definition with external linkage and builds as usual" 0
fi
# --depfile: the files the compilation read, as a Make rule whose target is the file zc was
# asked for. Each file once, as an absolute path: a source, what it imports and what that
# imports, a C header in quotes, an embedded file (the space of its name escaped). A file
# nothing imports is not there. Run from the program's directory: embed reads from there.
mkdir -p "$workdir/depfile/sub"
printf 'import "std/io.zc"\nimport "./sub/part.zc"\ninclude "local.h"\nfn main() {\n    let data = embed "some data.bin";\n    println(f"{part()} {LOCAL_VALUE} {data.len}");\n}\n' \
    > "$workdir/depfile/main.zc"
printf 'import "./leaf.zc"\nimport "../sub/leaf.zc"\nfn part() -> int { return leaf(); }\n' > "$workdir/depfile/sub/part.zc"
printf 'fn leaf() -> int { return 1; }\n' > "$workdir/depfile/sub/leaf.zc"
printf 'fn unused() -> int { return 0; }\n' > "$workdir/depfile/unused.zc"
printf '#define LOCAL_VALUE 7\n' > "$workdir/depfile/local.h"
printf 'abc' > "$workdir/depfile/some data.bin"
depfile="$workdir/depfile/main.d"
(cd "$workdir/depfile" && "$zc_abs" transpile -q -w main.zc -o main.c --depfile main.d) > "$workdir/depfile/out.txt" 2>&1
listed() { grep -c "^  [/A-Za-z][^ ]*/$1 *\\\\\{0,1\}\$" "$depfile" 2>/dev/null; }
if [ "$(head -1 "$depfile" 2>/dev/null)" = 'main.c: \' ] &&
    [ "$(listed 'depfile/main\.zc')" = "1" ] && [ "$(listed 'sub/part\.zc')" = "1" ] &&
    [ "$(listed 'sub/leaf\.zc')" = "1" ] && [ "$(listed 'depfile/local\.h')" = "1" ] &&
    [ "$(listed 'depfile/some\\ data\.bin')" = "1" ] && [ "$(listed 'std/io\.zc')" = "1" ] &&
    ! grep -q 'unused\.zc' "$depfile" && ! grep -q '/\.\{1,2\}/' "$depfile"; then
    check "--depfile lists every file the compilation read, once" 1
else
    cat "$workdir/depfile/out.txt"
    grep -v '/usr/' "$depfile" 2>/dev/null | head -20
    check "--depfile lists every file the compilation read, once" 0
fi
# Make reads it: the C is up to date until a file imported by an import changes.
if command -v make >/dev/null 2>&1; then
    printf 'main.c:\n\t"%s" transpile -q -w main.zc -o main.c --depfile main.d\n-include main.d\n' "$zc_abs" > "$workdir/depfile/Makefile"
    make -C "$workdir/depfile" -q main.c >/dev/null 2>&1
    fresh=$?
    sleep 1
    printf 'fn leaf() -> int { return 2; }\n' > "$workdir/depfile/sub/leaf.zc"
    make -C "$workdir/depfile" -q main.c >/dev/null 2>&1
    stale=$?
    make -C "$workdir/depfile" main.c >/dev/null 2>&1
    make -C "$workdir/depfile" -q main.c >/dev/null 2>&1
    rebuilt=$?
    if [ "$fresh" = "0" ] && [ "$stale" = "1" ] && [ "$rebuilt" = "0" ] && grep -q 'return 2' "$workdir/depfile/main.c"; then
        check "--depfile: make transpiles again when an imported file changes" 1
    else
        echo "    make -q: fresh $fresh, after the edit $stale, after the build $rebuilt"
        check "--depfile: make transpiles again when an imported file changes" 0
    fi
fi
# A build's target is the program, as the C compiler named it (on Windows gcc adds .exe to a
# name without an extension). The program depends on the C files it is compiled with too, the
# one of an @link and the one of the command line; the C of a transpile does not.
printf '@link("linked.c")\nextern fn linked_value() -> int;\nextern fn given_value() -> int;\nfn main() -> int { return linked_value() + given_value() + leaf() - 10; }\nimport "./sub/leaf.zc"\n' \
    > "$workdir/depfile/withc.zc"
printf 'int linked_value(void) { return 7; }\n' > "$workdir/depfile/linked.c"
printf 'int given_value(void) { return 1; }\n' > "$workdir/depfile/given.c"
(cd "$workdir/depfile" && "$zc_abs" build -q -w withc.zc given.c -o prog --depfile prog.d) >/dev/null 2>&1
depfile="$workdir/depfile/prog.d"
prog=prog
[ -f "$workdir/depfile/prog.exe" ] && prog=prog.exe
if [ "$(head -1 "$depfile" 2>/dev/null)" = "$prog: \\" ] && [ -f "$workdir/depfile/$prog" ] &&
    [ "$(listed 'sub/leaf\.zc')" = "1" ] && [ "$(listed 'depfile/linked\.c')" = "1" ] &&
    [ "$(listed 'depfile/given\.c')" = "1" ]; then
    check "--depfile of a build names the program and the C files it is compiled with" 1
else
    grep -v '/usr/' "$depfile" 2>/dev/null | head -8
    check "--depfile of a build names the program and the C files it is compiled with" 0
fi
(cd "$workdir/depfile" && "$zc_abs" transpile -q -w withc.zc -o withc.c --depfile withc.d) >/dev/null 2>&1
depfile="$workdir/depfile/withc.d"
if [ "$(listed 'depfile/withc\.zc')" = "1" ] && ! grep -q 'linked\.c\|given\.c' "$depfile"; then
    check "--depfile of a transpile leaves out the C files of the build" 1
else
    grep -v '/usr/' "$depfile" 2>/dev/null | head -8
    check "--depfile of a transpile leaves out the C files of the build" 0
fi
# Make builds the program again when the linked C file changes.
if command -v make >/dev/null 2>&1; then
    printf '%s:\n\t"%s" build -q -w withc.zc given.c -o prog --depfile prog.d\n-include prog.d\n' "$prog" "$zc_abs" > "$workdir/depfile/Makefile.prog"
    make -C "$workdir/depfile" -f Makefile.prog -q "$prog" >/dev/null 2>&1
    fresh=$?
    sleep 1
    printf 'int linked_value(void) { return 8; }\n' > "$workdir/depfile/linked.c"
    make -C "$workdir/depfile" -f Makefile.prog -q "$prog" >/dev/null 2>&1
    stale=$?
    make -C "$workdir/depfile" -f Makefile.prog "$prog" >/dev/null 2>&1
    (cd "$workdir/depfile" && "./$prog")
    ran=$?
    if [ "$fresh" = "0" ] && [ "$stale" = "1" ] && [ "$ran" = "1" ]; then
        check "--depfile: make builds again when a linked C file changes" 1
    else
        echo "    make -q: fresh $fresh, after the edit $stale; the program returned $ran"
        check "--depfile: make builds again when a linked C file changes" 0
    fi
fi
# A depfile that cannot be written fails the compilation and leaves no C behind.
out=$(cd "$workdir/depfile" && "$zc_abs" transpile -q -w main.zc -o nodep.c --depfile no/such/dir/x.d 2>&1)
if [ $? -ne 0 ] && echo "$out" | grep -q "could not write the dependency file" &&
    [ -z "$(ls "$workdir/depfile" | grep nodep)" ]; then
    check "--depfile that cannot be written is an error" 1
else
    echo "$out" | head -3
    check "--depfile that cannot be written is an error" 0
fi
out=$("$ZC" transpile "$workdir/depfile/main.zc" --depfile 2>&1)
if [ $? -ne 0 ] && echo "$out" | grep -q "missing file after '--depfile'"; then
    check "--depfile without a file is an error" 1
else
    check "--depfile without a file is an error" 0
fi
# --prune-unused reports how many functions it left out, and -v which ones.
out=$("$ZC" build -w --prune-unused -v "$workdir/linkage/whole.zc" -o "$workdir/linkage/whole" 2>&1)
if echo "$out" | grep -Eq 'Pruned [0-9]+ of [0-9]+ functions \([0-9]+%\)' &&
    echo "$out" | grep -Eq '^ +never_called$'; then
    check "--prune-unused reports the functions it left out" 1
else
    check "--prune-unused reports the functions it left out" 0
    echo "$out" | head -5
fi
# It warns when the build is not a whole program, instead of doing nothing silently.
out=$("$ZC" build -w --prune-unused "$workdir/linkage/with_c.zc" "$workdir/linkage/helper.c" \
    -o "$workdir/linkage/with_c" 2>&1)
if echo "$out" | grep -q -- '--prune-unused has no effect with'; then
    check "--prune-unused warns when other code may call the program" 1
else
    check "--prune-unused warns when other code may call the program" 0
    echo "$out" | head -5
fi

# --- @packed and @align under tcc --------------------------------------------

# tcc can't make a packed struct more aligned, so zc says so when it writes C for tcc, and only
# then.
printf '@packed @align(4)\nstruct Both { a: u8; b: u32; }\nfn main() { let x: Both; }\n' \
    > "$workdir/packed_align.zc"
out_tcc=$("$ZC" transpile --cc tcc "$workdir/packed_align.zc" -o "$workdir/packed_align_tcc.c" 2>&1)
out_gcc=$("$ZC" transpile --cc gcc "$workdir/packed_align.zc" -o "$workdir/packed_align_gcc.c" 2>&1)
if echo "$out_tcc" | grep -q "tcc can't make a @packed struct more aligned: 'Both'" &&
    ! echo "$out_gcc" | grep -q "tcc can't"; then
    check "@packed with @align warns only when writing C for tcc" 1
else
    check "@packed with @align warns only when writing C for tcc" 0
fi

# --- Installed layout ------------------------------------------------------

# `make install` puts the binary in PREFIX/bin and the stdlib in
# PREFIX/share/zenc. A copy of that layout in a temporary directory must find
# its own stdlib, without -I and whatever ZEN_SHARE_DIR it was built with. It
# runs from the temporary directory so that "./std" cannot be found instead.
repo_root="$(cd "$(dirname "$0")/../.." && pwd)"
prefix="$workdir/prefix"
mkdir -p "$prefix/bin" "$prefix/share/zenc"
cp "$ZC" "$prefix/bin/zc"
ln -s "$repo_root/std" "$prefix/share/zenc/std"
ln -s "$repo_root/std.zc" "$prefix/share/zenc/std.zc"
printf 'import "std/io.zc"\nimport "std/vec.zc"\nfn main() {\n    let v = Vec<int>::new();\n    v.push(7);\n    println(f"installed-std-ok {v.len}");\n}\n' > "$workdir/uses_std.zc"
out=$(cd "$workdir" && env -u ZC_ROOT "$prefix/bin/zc" run uses_std.zc -o uses_std 2>&1)
if echo "$out" | grep -q "installed-std-ok 1"; then
    check "installed zc finds its stdlib in PREFIX/share/zenc" 1
else
    check "installed zc finds its stdlib in PREFIX/share/zenc" 0
    echo "$out" | head -5
fi

# A zc with no stdlib next to it finds the one ZC_ROOT names.
mkdir -p "$workdir/bare"
cp "$ZC" "$workdir/bare/zc"
out=$(cd "$workdir" && ZC_ROOT="$repo_root" "$workdir/bare/zc" run uses_std.zc -o uses_std 2>&1)
if echo "$out" | grep -q "installed-std-ok 1"; then
    check "ZC_ROOT names the stdlib" 1
else
    check "ZC_ROOT names the stdlib" 0
    echo "$out" | head -5
fi

# ZC_ROOT may name an installation prefix, as an installed zc finds PREFIX/share/zenc itself.
out=$(cd "$workdir" && ZC_ROOT="$prefix" "$workdir/bare/zc" run uses_std.zc -o uses_std 2>&1)
if echo "$out" | grep -q "installed-std-ok 1"; then
    check "ZC_ROOT names an installation prefix" 1
else
    check "ZC_ROOT names an installation prefix" 0
    echo "$out" | head -5
fi

# The zenc.json beside the stdlib is read from there too: PREFIX/share/zenc, for ZC_ROOT=PREFIX.
# The C function it lists is called without "Undefined function".
printf 'fn main() { zc_root_listed_fn(); }\n' > "$workdir/listed_fn.zc"
unlisted=$(cd "$workdir" && ZC_ROOT="$prefix" "$workdir/bare/zc" transpile listed_fn.zc -o listed_fn.c 2>&1)
printf '{ "c_functions": ["zc_root_listed_fn"] }\n' > "$prefix/share/zenc/zenc.json"
rm -f "$workdir/listed_fn.c"
out=$(cd "$workdir" && ZC_ROOT="$prefix" "$workdir/bare/zc" transpile listed_fn.zc -o listed_fn.c 2>&1)
if echo "$unlisted" | grep -q "Undefined function 'zc_root_listed_fn'" &&
    ! echo "$out" | grep -q "Undefined function" && [ -f "$workdir/listed_fn.c" ]; then
    check "ZC_ROOT=PREFIX reads PREFIX/share/zenc/zenc.json" 1
else
    check "ZC_ROOT=PREFIX reads PREFIX/share/zenc/zenc.json" 0
    echo "$out" | head -5
fi
rm -f "$prefix/share/zenc/zenc.json"

# --- Cache of the C headers ----------------------------------------------------

# A preamble header found through -I first, so the test controls what it declares.
mkdir -p "$workdir/c_include"
printf 'int zc_cache_probe(void);\n' > "$workdir/c_include/stdbool.h"
out=$(XDG_CACHE_HOME="$workdir/cache" "$ZC" cache c-headers -I "$workdir/c_include" 2>&1)
cache_file=$(ls "$workdir"/cache/zenc/c-headers-*.txt 2>/dev/null | head -1)
if echo "$out" | grep -q "^Cached [0-9]* C headers in $workdir/cache/zenc/" &&
    grep -q "^function zc_cache_probe int$" "$cache_file" 2>/dev/null; then
    check "zc cache c-headers caches what the headers declare" 1
else
    check "zc cache c-headers caches what the headers declare" 0
    echo "$out" | head -5
fi

# A header that changed on disk is read again by the next compilation.
printf 'long zc_cache_probe(void); /* changed */\n' > "$workdir/c_include/stdbool.h"
printf 'fn main() {\n    let n = strlen("abc");\n}\n' > "$workdir/calls_c.zc"
XDG_CACHE_HOME="$workdir/cache" "$ZC" transpile "$workdir/calls_c.zc" -I "$workdir/c_include" \
    -o "$workdir/calls_c.c" >/dev/null 2>&1
if grep -q "^function zc_cache_probe long$" "$cache_file" 2>/dev/null; then
    check "a changed C header is read again" 1
else
    check "a changed C header is read again" 0
fi

# A header of `include <x.h>` gives the type of the functions it declares, through the cache.
printf 'double zc_probe_ratio(void);\n' > "$workdir/c_include/zc_probe.h"
printf 'include <zc_probe.h>\nfn main() {\n    let ratio = zc_probe_ratio();\n}\n' \
    > "$workdir/calls_include.zc"
XDG_CACHE_HOME="$workdir/cache" "$ZC" transpile "$workdir/calls_include.zc" \
    -I "$workdir/c_include" -o "$workdir/calls_include.c" >/dev/null 2>&1
if grep -q "double ratio = zc_probe_ratio();" "$workdir/calls_include.c" 2>/dev/null &&
    grep -q "^function zc_probe_ratio double$" "$cache_file" 2>/dev/null; then
    check "include <x.h> gives the type of its functions" 1
else
    check "include <x.h> gives the type of its functions" 0
fi

# A typedef of an arithmetic type, through another typedef, is that type, written by its name.
printf 'typedef long __zc_probe_base_t;\ntypedef __zc_probe_base_t zc_probe_t;\nzc_probe_t zc_probe_now(void);\n' \
    > "$workdir/c_include/zc_probe_time.h"
printf 'include <zc_probe_time.h>\nfn main() {\n    let now = zc_probe_now();\n}\n' \
    > "$workdir/calls_typedef.zc"
XDG_CACHE_HOME="$workdir/cache" "$ZC" transpile "$workdir/calls_typedef.zc" \
    -I "$workdir/c_include" -o "$workdir/calls_typedef.c" >/dev/null 2>&1
if grep -q "zc_probe_t now = zc_probe_now();" "$workdir/calls_typedef.c" 2>/dev/null &&
    grep -q "^type zc_probe_t __zc_probe_base_t$" "$cache_file" 2>/dev/null; then
    check "a C typedef of an arithmetic type keeps its name in C" 1
else
    check "a C typedef of an arithmetic type keeps its name in C" 0
fi

# A C variable a header declares, through a macro that stands for it, has its type.
printf 'extern long __zc_probe_counter;\n#define zc_probe_counter __zc_probe_counter\n' \
    > "$workdir/c_include/zc_probe_variable.h"
printf 'include <zc_probe_variable.h>\nfn main() {\n    let counter = zc_probe_counter;\n}\n' \
    > "$workdir/uses_variable.zc"
XDG_CACHE_HOME="$workdir/cache" "$ZC" transpile "$workdir/uses_variable.zc" \
    -I "$workdir/c_include" -o "$workdir/uses_variable.c" >/dev/null 2>&1
if grep -q "long counter = zc_probe_counter;" "$workdir/uses_variable.c" 2>/dev/null &&
    grep -q "^macro zc_probe_counter __zc_probe_counter$" "$cache_file" 2>/dev/null; then
    check "a C variable gets the type its header declares" 1
else
    check "a C variable gets the type its header declares" 0
fi

# Many comments in a row are skipped in a loop: the lexer called itself once per comment and ran
# out of stack at about 20000 of them.
awk 'BEGIN { printf "fn main() {\n    let _x = 1 + "; for (i = 0; i < 100000; i++) printf "/**/"; printf " 2;\n}\n" }' \
    > "$workdir/comments.zc"
if "$ZC" check "$workdir/comments.zc" > "$workdir/comments.txt" 2>&1; then
    check "zc check reads 100000 comments in a row" 1
else
    check "zc check reads 100000 comments in a row" 0
fi

out=$("$ZC" cache 2>&1)
if [ $? -ne 0 ] && echo "$out" | grep -q "usage: zc cache c-headers"; then
    check "zc cache without what to cache prints usage" 1
else
    check "zc cache without what to cache prints usage" 0
fi

echo "----------------------------------------"
echo "Results (CLI):"
echo "-> Passed:  $PASSED"
echo "-> Failed:  $FAILED"
echo "----------------------------------------"

if [ "$FAILED" -ne 0 ]; then
    echo -e "Failed tests:$FAILED_TESTS"
    exit 1
fi
echo "All CLI tests passed!"
exit 0
