#!/bin/bash
# Do the C names of a module depend only on that module? For every test, compare its C with the
# C of the same program when another module, with lambdas, closures, a test and an instance of a
# generic, is imported first. Each function is identified by the first `#line` of its body (file and
# line; by its name when it has none): one that gets another name or disappears depends on code
# read before it. A build that recompiles only the modules that changed needs every name to stay
# (docs: the plan for incremental builds). It exits 1 when a name changes.
#
# Usage (from the repository root): scripts/check_stable_names.sh [-v] [ZC] [test.zc...]
#   ZC defaults to ./zc. Without test files it uses tests/scripts/list_tests.sh.
#   -v also lists the functions whose name changes.
#   ZC_TEST_JOBS sets the parallelism. The outputs go to a temporary folder, deleted at the end;
#   the program with the extra import is written next to the test (it imports relative paths)
#   as `_zz_stable_names_<name>.zc`, which the test lists skip, and deleted.
TEST_SCRIPTS="$(dirname "$0")/../tests/scripts"
export LC_ALL=C # sort and join must agree on the order
. "$TEST_SCRIPTS/lib_portable.sh"

VERBOSE=0
if [ "$1" = "-v" ]; then
    VERBOSE=1
    shift
fi
ZC=${1:-./zc}
[ $# -gt 0 ] && shift
JOBS=${ZC_TEST_JOBS:-8}

if [ $# -gt 0 ]; then
    TESTS=("$@")
else
    read_lines TESTS < <("$TEST_SCRIPTS/list_tests.sh")
fi
if [ ${#TESTS[@]} -eq 0 ]; then
    echo "Error: no tests to compare"
    exit 2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# The module imported first.
cat > "$WORK/zz_extra.zc" <<'EOF'
import "std/vec.zc"

struct ZzExtraItem { v: int; }

fn zz_extra_run() -> int {
    let add_one = fn(x: int) -> int { return x + 1; };
    let k = 3;
    let add_k = fn(x: int) -> int { return x + k; };
    let items = Vec<ZzExtraItem>::new();
    items.push(ZzExtraItem { v: 1 });
    return add_one(1) + add_k(2) + (int)items.length();
}

test "zz extra" {
    let zz_double = fn(x: int) -> int { return x * 2; };
    assert(zz_double(zz_extra_run()) > 0, "runs");
}
EOF

# Prints `<key> <name>` for each function defined in the C file $1: the key is the first
# `#line` of its body (file:line, with `$2` lines subtracted in the test's own file, $3), or
# `name:<name>`; `#<n>` tells apart functions with the same key.
functions_by_origin() {
    awk -v shift_lines="$2" -v main_file="$3" '
        function key_of(file, line) {
            sub(/_zz_stable_names_/, "", file)
            if (file == main_file) line -= shift_lines
            return file ":" line
        }
        name == "" && /^[A-Za-z_][A-Za-z0-9_ *]*[ *][A-Za-z_][A-Za-z0-9_]*\(.*\) *\{ *$/ \
            && !/^(typedef|struct|union|enum|extern|return|if|while|for|switch) / {
            head = $0
            sub(/\(.*/, "", head)
            n = split(head, words, /[ *]+/)
            name = words[n]; key = ""; depth = gsub(/\{/, "{") - gsub(/\}/, "}")
            if (depth <= 0) name = ""
            next
        }
        name != "" {
            if (key == "" && match($0, /^[ \t]*#line [0-9]+ "[^"]+"/)) {
                split($0, parts, "\"")
                line = $0; sub(/^[ \t]*#line /, "", line); sub(/ .*/, "", line)
                key = key_of(parts[2], line + 0)
            }
            depth += gsub(/\{/, "{") - gsub(/\}/, "}")
            if (depth <= 0) {
                if (key == "") key = "name:" name
                seen[key]++
                # The program with the import is another file: its tests take its name.
                gsub(/_zz_stable_names_/, "", name)
                print key "#" seen[key], name
                name = ""
            }
        }
    ' "$1"
}
export -f functions_by_origin

compare_one() {
    # $1 = zc binary, $2 = test file
    local id dir base extra
    id=$(printf '%s' "$2" | tr '/.' '__')
    dir="$WORK/$id"
    base=$(basename "$2")
    extra="$(dirname "$2")/_zz_stable_names_$base"
    mkdir -p "$dir"
    if ! "$1" transpile "$2" -o "$dir/alone.c" >/dev/null 2>&1; then
        rm -rf "$dir"
        return
    fi
    { echo "import \"$WORK/zz_extra.zc\""; cat "$2"; } > "$extra"
    if ! "$1" transpile "$extra" -o "$dir/extra.c" >/dev/null 2>&1; then
        rm -f "$extra"
        echo "$2" >> "$WORK/failed.txt"
        rm -rf "$dir"
        return
    fi
    rm -f "$extra"
    echo "$2" >> "$WORK/compared.txt"
    functions_by_origin "$dir/alone.c" 0 "$2" | sort > "$dir/alone.txt"
    functions_by_origin "$dir/extra.c" 1 "$2" | sort > "$dir/extra.txt"
    # A key of the extra module is not in the program alone, so it never shows up here.
    # A function whose key is not found is gone only when no function has its name: a `#line`
    # that does not move with the import (a statement mapped to line 1) changes the key alone.
    join -a 1 "$dir/alone.txt" "$dir/extra.txt" | awk -v test="$2" -v extra="$dir/extra.txt" '
        BEGIN { while ((getline row < extra) > 0) { split(row, f, " "); named[f[2]] = 1 } }
        $3 == "" { if (!($2 in named)) print test ": " $2 " is gone (" $1 ")"; next }
        $2 != $3 { print test ": " $2 " is now " $3 " (" $1 ")" }
    ' >> "$WORK/changed.txt"
    rm -rf "$dir"
}
export -f compare_one
export WORK

printf '%s\n' "${TESTS[@]}" | xargs -P "$JOBS" -I{} bash -c 'compare_one "$0" "$1"' "$ZC" {}

count() { [ -s "$1" ] && wc -l < "$1" | tr -d ' ' || echo 0; }
compared=$(count "$WORK/compared.txt")
failed=$(count "$WORK/failed.txt")
changed=$(count "$WORK/changed.txt")
programs=$( [ -s "$WORK/changed.txt" ] && cut -d: -f1 "$WORK/changed.txt" | sort -u | wc -l | tr -d ' ' || echo 0)
echo "Tests compared: $compared"
echo "Tests that do not compile with the extra module: $failed"
echo "Functions whose C name changes: $changed (in $programs tests)"
if [ $VERBOSE -eq 1 ]; then
    [ -s "$WORK/failed.txt" ] && sort "$WORK/failed.txt" | sed 's/^/  does not compile: /'
    [ -s "$WORK/changed.txt" ] && sort "$WORK/changed.txt" | sed 's/^/  /'
fi
[ "$changed" -eq 0 ]
