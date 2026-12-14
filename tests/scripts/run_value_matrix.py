#!/usr/bin/env python3
"""The value matrix: small programs that cross where a value comes from, where it
goes and what type it has, and check that the compiler agrees with itself.

A bug of the code generator shows up when two features meet: an `if` with a value
works as a `let` initializer and breaks as an argument, an array literal works
with integers and breaks with a struct that has Drop. A test written by hand
covers one meeting; this script writes one program per meeting, along three axes:

- construction: how the value is made (literal, `if`, `match`, a variable...);
- position: where the value goes (`let`, argument, `return`, struct field...);
- type class: integer, pointer, fixed array, slice, struct, struct with Drop,
  enum with payload, tuple, string, Option.

Each program computes a number from the value it received and exits with 0 if
the number is the expected one. For each cell:

  ok        `zc check` accepts it, it builds, runs and gets the right value
  rejected  `zc check` and `zc build` both reject it (not supported, not a bug)
  C-FAIL    `zc check` accepts it and `zc build` fails (the C compiler, usually)
  SPLIT     `zc check` rejects it and `zc build` accepts it
  WRONG     it runs and computes another value
  DROPS     it runs and a value with Drop is dropped zero or two times
  CRASH     it runs and dies (signal, or an exit code it does not use)
  HANG      it runs past the time limit
  ZC-CRASH  `zc` itself dies

tests/compiler/value_matrix.expected lists every cell that is not ok, with its
status: the cells that fail today are expected to fail until their bug is fixed,
and every cell it does not list must be ok. The run is compared with it, and the
exit code is 1 when any cell differs, in either direction: a cell that broke is
a regression, and a cell that now passes, or fails in another way, must leave
the file in the same change. After an intended change, rewrite the file and
review its diff:

  UPDATE=1 tests/scripts/run_value_matrix.py
  git diff tests/compiler/value_matrix.expected

The expected statuses are those of clang, the default of --cc: another C
compiler accepts or rejects other C.

Usage (from the repository root):
  tests/scripts/run_value_matrix.py [--zc ZC] [--cc CC] [--jobs N] [--keep DIR]
                                    [--markdown FILE] [--only TEXT]

--keep writes the program of every failing cell into DIR. --only runs the cells
whose name (type/construction/position) contains TEXT, and compares only those.
"""

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile

# --- Type classes -----------------------------------------------------------
#
# Each class gives: the type's spelling, the spelling of an array of two, the
# declarations it needs, a literal for value 1 and for value 2, and `fp`, an
# integer expression computed from a value (written `{v}`), different for value
# 1 and value 2. `expected` is fp of value 1. `member` reads one part of a value
# that may be a temporary, with the result for value 1.


class TypeClass:
    def __init__(self, name, spelling, array_of_two, literals, fp, expected,
                 decls="", imports=(), member=None, operand=None,
                 receiver=None, has_drop=False):
        self.name = name
        self.t = spelling
        self.array_of_two = array_of_two
        self.lit = literals
        self.fp = fp
        self.expected = expected
        self.decls = decls
        self.imports = imports
        self.member = member        # (template on {e}, expected) or None
        self.operand = operand      # (template on {e}, expected) or None
        self.receiver = receiver    # (decls, template on {e}, expected) or None
        self.has_drop = has_drop


DROP_DECLS = """\
let CREATED = 0;
let DROPPED = 0;
fn born() -> int { CREATED = CREATED + 1; return 0; }
struct D { a: int; t: int; }
impl Drop for D { fn drop(self) { DROPPED = DROPPED + 1; } }
"""

ENUM_DECLS = """\
enum E { A(int), B(int), N }
fn fp_e(e: E) -> int {
    match e {
        E::A(x) => { return x; },
        E::B(x) => { return 1000 + x; },
        E::N => { return 0; },
    }
    return -1;
}
"""

TYPE_CLASSES = [
    TypeClass("int", "int", "int[2]", ("11", "22"), "{v}", 11,
              operand=("({e}) + 0", 11),
              receiver=("impl int { fn fpm(self) -> int { return *self; } }",
                        "({e}).fpm()", 11)),
    TypeClass("pointer", "int*", "int*[2]", ("&G1", "&G2"), "*{v}", 11,
              decls="let G1: int = 11;\nlet G2: int = 22;\n",
              operand=("*({e}) + 0", 11),
              member=("({e})[0]", 11)),
    TypeClass("array", "int[3]", "int[2][3]", ("[11, 12, 13]", "[21, 22, 23]"),
              "{v}[0] * 10000 + {v}[1] * 100 + {v}[2]", 111213,
              member=("({e})[1]", 12)),
    TypeClass("slice", "[int]", "[int][2]", ("A1[0..3]", "A2[0..3]"),
              "(int){v}.len * 1000000 + {v}[0] * 10000 + {v}[1] * 100 + {v}[2]",
              3111213,
              decls="let A1: int[3] = [11, 12, 13];\nlet A2: int[3] = [21, 22, 23];\n",
              member=("({e})[1]", 12)),
    TypeClass("struct", "P", "P[2]", ("P{a: 11, b: 12}", "P{a: 21, b: 22}"),
              "{v}.a * 100 + {v}.b", 1112,
              decls="struct P { a: int; b: int; }\n",
              member=("({e}).b", 12),
              receiver=("impl P { fn fpm(self) -> int { return self.a * 100 + self.b; } }",
                        "({e}).fpm()", 1112)),
    TypeClass("drop", "D", "D[2]", ("D{a: 11, t: born()}", "D{a: 22, t: born()}"),
              "{v}.a", 11, decls=DROP_DECLS, has_drop=True,
              member=("({e}).a", 11),
              receiver=("impl D { fn fpm(self) -> int { return self.a; } }",
                        "({e}).fpm()", 11)),
    TypeClass("enum", "E", "E[2]", ("E::A(11)", "E::B(22)"), "fp_e({v})", 11,
              decls=ENUM_DECLS,
              receiver=("impl E { fn fpm(self) -> int { return fp_e(*self); } }",
                        "({e}).fpm()", 11)),
    TypeClass("tuple", "(int, int)", "(int, int)[2]", ("(11, 12)", "(21, 22)"),
              "{v}.0 * 100 + {v}.1", 1112,
              operand=("({e}) == (11, 12) ? 1112 : -1", 1112),
              member=("({e}).1", 12)),
    TypeClass("string", "string", "string[2]", ('"s11"', '"s22"'),
              "(int){v}[1] * 100 + (int){v}[2]", 4949,
              operand=('({e}) == "s11" ? 4949 : -1', 4949),
              member=("(int)({e})[1]", 49)),
    TypeClass("option", "Option<int>", "Option<int>[2]",
              ("Option<int>::Some(11)", "Option<int>::None()"),
              "{v}.unwrap_or(-1)", 11, imports=("std/option.zc",),
              receiver=("", "({e}).unwrap_or(-1)", 11)),
]

# --- Constructions ----------------------------------------------------------
#
# A construction gives the statements that must run before the value
# (`prelude`), the expression of the value, and declarations. It may need a
# parameter `p` holding value 1 (`param`) or the enclosing function to return an
# Option (`try`).


class Construction:
    def __init__(self, prelude="", expr="", decls="", imports=(), param=False,
                 try_=False):
        self.prelude = prelude
        self.expr = expr
        self.decls = decls
        self.imports = imports
        self.param = param
        self.try_ = try_


def construction(name, tc):
    l1, l2 = tc.lit
    t = tc.t
    if name == "literal":
        return Construction(expr=l1)
    if name == "if":
        return Construction(expr=f"if yes() {{ {l1} }} else {{ {l2} }}")
    if name == "block":
        return Construction(
            expr=f"if yes() {{ let blk: {t} = {l1}; blk }} else {{ {l2} }}")
    if name == "match":
        return Construction(expr=f"match sel() {{ 1 => {l1}, _ => {l2} }}")
    if name == "ternary":
        return Construction(expr=f"yes() ? {l1} : {l2}")
    if name == "call":
        return Construction(expr="make1()",
                            decls=f"fn make1() -> {t} {{ return {l1}; }}\n")
    if name == "fstring":
        if tc.name != "string":
            return None
        return Construction(expr='f"s{eleven()}"',
                            decls="fn eleven() -> int { return 11; }\n")
    if name == "try":
        return Construction(
            expr="some1()?", try_=True, imports=("std/option.zc",),
            decls=f"fn some1() -> Option<{t}> {{ return Option<{t}>::Some({l1}); }}\n")
    if name == "variable":
        return Construction(prelude=f"let src: {t} = {l1};", expr="src")
    if name == "param":
        return Construction(expr="p", param=True)
    if name == "field":
        return Construction(prelude=f"let holder = H{{f: {l1}}};", expr="holder.f",
                            decls=f"struct H {{ f: {t}; }}\n")
    if name == "element":
        return Construction(prelude=f"let elems: {tc.array_of_two} = [{l1}, {l2}];",
                            expr="elems[0]")
    raise ValueError(name)


CONSTRUCTIONS = ["literal", "if", "block", "match", "ternary", "call", "fstring",
                 "try", "variable", "param", "field", "element"]

# --- Positions --------------------------------------------------------------
#
# A position places the construction and sets `got`. It returns the statements,
# extra declarations and the expected value, or None when the position does
# not apply to the type class.


def fp(tc, v):
    # `tup.0.0` reads as `tup` and the float `0.0`: anything but a name goes
    # in parentheses.
    if not v.isidentifier():
        v = f"({v})"
    return tc.fp.replace("{v}", v)


def position(name, tc, c):
    t = tc.t
    l2 = tc.lit[1]
    pre = c.prelude
    e = c.expr
    exp = tc.expected
    if name == "let":
        return [pre, f"let r: {t} = {e};", f"got = {fp(tc, 'r')};"], "", exp
    if name == "let_infer":
        return [pre, f"let r = {e};", f"got = {fp(tc, 'r')};"], "", exp
    if name == "assign":
        return [f"let r: {t} = {l2};", pre, f"r = {e};",
                f"got = {fp(tc, 'r')};"], "", exp
    if name == "argument":
        return ([pre, f"got = take({e});"],
                f"fn take(x: {t}) -> int {{ return {fp(tc, 'x')}; }}\n", exp)
    if name == "return":
        if c.try_:
            return None
        params = f"p: {t}" if c.param else ""
        args = "p" if c.param else ""
        give = f"fn give({params}) -> {t} {{\n    {pre}\n    return {e};\n}}\n"
        return [f"let r: {t} = give({args});", f"got = {fp(tc, 'r')};"], give, exp
    if name == "ternary_branch":
        return [pre, f"let r: {t} = yes() ? {e} : {l2};",
                f"got = {fp(tc, 'r')};"], "", exp
    if name == "match_arm":
        return [pre, f"let r: {t} = match sel() {{ 1 => {e}, _ => {l2} }};",
                f"got = {fp(tc, 'r')};"], "", exp
    if name == "struct_field":
        return ([pre, f"let outer = K{{f: {e}}};", f"got = {fp(tc, 'outer.f')};"],
                f"struct K {{ f: {t}; }}\n", exp)
    if name == "tuple_element":
        return [pre, f"let tup = ({e}, 5);", f"got = {fp(tc, 'tup.0')};"], "", exp
    if name == "array_element":
        return [pre, f"let arr: {tc.array_of_two} = [{e}, {l2}];",
                f"got = {fp(tc, 'arr[0]')};"], "", exp
    if name == "variant_payload":
        return ([pre, f"let w = W::Has({e});",
                 f"match w {{ W::Has(x) => {{ got = {fp(tc, 'x')}; }}, _ => {{}} }}"],
                f"enum W {{ Has({t}), Nil }}\n", exp)
    if name == "receiver":
        if tc.receiver is None:
            return None
        decls, template, value = tc.receiver
        return [pre, f"got = {template.replace('{e}', e)};"], decls + "\n", value
    if name == "operand":
        if tc.operand is None:
            return None
        template, value = tc.operand
        return [pre, f"got = {template.replace('{e}', e)};"], "", value
    if name == "member":
        if tc.member is None:
            return None
        template, value = tc.member
        return [pre, f"got = {template.replace('{e}', e)};"], "", value
    if name == "index":
        if tc.name != "int":
            return None
        table = ", ".join(str(i) for i in range(32))
        return ([pre, f"got = TABLE[{e}];"],
                f"let TABLE: int[32] = [{table}];\n", exp)
    raise ValueError(name)


POSITIONS = ["let", "let_infer", "assign", "argument", "return", "ternary_branch",
             "match_arm", "struct_field", "tuple_element", "array_element",
             "variant_payload", "receiver", "operand", "member", "index"]

COMMON_DECLS = """\
fn yes() -> bool { return true; }
fn sel() -> int { return 1; }
"""

# Exit codes of a generated program.
EXIT_OK, EXIT_WRONG, EXIT_DROPS = 0, 1, 2


def program(tc, cname, pname):
    """The source of one cell, or None when the cell does not apply."""
    c = construction(cname, tc)
    if c is None:
        return None
    placed = position(pname, tc, c)
    if placed is None:
        return None
    stmts, pos_decls, expected = placed
    imports = sorted(set(tc.imports) | set(c.imports))
    head = "".join(f'import "{i}"\n' for i in imports)
    params = f"p: {tc.t}" if c.param else ""
    ret = "Option<int>" if c.try_ else "int"
    body = "\n".join(f"    {s}" for s in stmts if s)
    tail = "return Option<int>::Some(got);" if c.try_ else "return got;"
    args = tc.lit[0] if c.param else ""
    result = f"cell({args})" + (".unwrap_or(-999)" if c.try_ else "")
    drops = (f"    if CREATED == 0 || CREATED != DROPPED {{ return {EXIT_DROPS}; }}\n"
             if tc.has_drop else "")
    return (f"// value matrix: {tc.name} / {cname} / {pname}\n{head}"
            f"{tc.decls}{COMMON_DECLS}{c.decls}{pos_decls}"
            f"fn cell({params}) -> {ret} {{\n    let got = 0;\n{body}\n    {tail}\n}}\n"
            f"fn main() -> int {{\n    let got = {result};\n"
            f"    if got != {expected} {{ return {EXIT_WRONG}; }}\n{drops}"
            f"    return {EXIT_OK};\n}}\n")


# --- Running ----------------------------------------------------------------

def first_error(text):
    for line in text.splitlines():
        s = line.strip()
        if s.startswith("error"):
            return s[:200]
        if ": error:" in s:  # the C compiler's, with the path of the file in front
            return s[s.index(": error:") + 2:][:200]
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    return lines[-1][:200] if lines else ""


def run(cmd, cwd, timeout):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                           timeout=timeout)
        return p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return None, "timeout"


def classify(zc, cc, work, name, source):
    d = os.path.join(work, name.replace("/", "__"))
    os.makedirs(d, exist_ok=True)
    src = os.path.join(d, "cell.zc")
    with open(src, "w") as f:
        f.write(source)
    try:
        crc, cout = run([zc, "check", src], d, 60)
        brc, bout = run([zc, "build", "-w", "--cc", cc, src, "-o", os.path.join(d, "cell")],
                        d, 120)
        for rc, out in ((crc, cout), (brc, bout)):
            if rc is None or rc < 0 or rc >= 128:
                return "ZC-CRASH", first_error(out)
        if crc != 0 and brc != 0:
            return "rejected", first_error(cout)
        if crc != 0:
            return "SPLIT", first_error(cout)
        if brc != 0:
            return "C-FAIL", first_error(bout)
        rrc, rout = run([os.path.join(d, "cell")], d, 10)
        if rrc is None:
            return "HANG", ""
        if rrc == EXIT_OK:
            return "ok", ""
        if rrc == EXIT_WRONG:
            return "WRONG", ""
        if rrc == EXIT_DROPS:
            return "DROPS", ""
        return "CRASH", f"exit {rrc} {first_error(rout)}"
    finally:
        shutil.rmtree(d, ignore_errors=True)


SYMBOL = {"ok": ".", "rejected": "r", "C-FAIL": "C", "SPLIT": "S", "WRONG": "W",
          "DROPS": "D", "CRASH": "X", "HANG": "H", "ZC-CRASH": "Z"}
FAILING = {"C-FAIL", "SPLIT", "WRONG", "DROPS", "CRASH", "HANG", "ZC-CRASH"}
EXPECTED = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "compiler",
                        "value_matrix.expected")
EXPECTED_HEADER = """\
# The cells of tests/scripts/run_value_matrix.py that are not ok, with their status.
# Every cell not listed here must be ok. Rewrite with:
#   UPDATE=1 tests/scripts/run_value_matrix.py
"""


def read_expected(path):
    expected = {}
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                status, name = line.split()
                expected[name] = status
    return expected


def write_expected(path, results):
    with open(path, "w") as f:
        f.write(EXPECTED_HEADER)
        for name in sorted(results):
            if results[name][0] != "ok":
                f.write(f"{results[name][0]} {name}\n")


def compare(results, expected):
    """The lines that say how the run differs from the expected statuses."""
    broke, fixed, changed = [], [], []
    for name in sorted(results):
        now = results[name][0]
        was = expected.get(name, "ok")
        if now == was:
            continue
        line = f"- `{name}` {was} -> {now} {results[name][1]}".rstrip()
        if was == "ok":
            broke.append(line)
        elif now == "ok":
            fixed.append(line)
        else:
            changed.append(line)
    out = []
    for title, lines in (("Cells that broke", broke),
                         ("Cells that now pass: remove them from the expected file", fixed),
                         ("Cells whose status changed", changed)):
        if lines:
            out += ["", f"## {title}", ""] + lines
    if out:
        out += ["", "To accept the run as the new expectation: "
                "UPDATE=1 tests/scripts/run_value_matrix.py"]
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--zc", default="./zc")
    ap.add_argument("--cc", default="clang", help="the C compiler (default clang)")
    ap.add_argument("--jobs", type=int, default=int(os.environ.get("ZC_TEST_JOBS", 8)))
    ap.add_argument("--keep", help="write the program of each failing cell here")
    ap.add_argument("--markdown", help="write the tables and failures here")
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    zc = os.path.abspath(args.zc)

    cells = []
    for tc in TYPE_CLASSES:
        for cname in CONSTRUCTIONS:
            for pname in POSITIONS:
                name = f"{tc.name}/{cname}/{pname}"
                if args.only and args.only not in name:
                    continue
                source = program(tc, cname, pname)
                if source is not None:
                    cells.append((name, source))

    work = tempfile.mkdtemp(prefix="value_matrix.", dir=os.environ.get("ZC_WORK"))
    results = {}
    try:
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            futures = {pool.submit(classify, zc, args.cc, work, n, s): n for n, s in cells}
            for fut in concurrent.futures.as_completed(futures):
                results[futures[fut]] = fut.result()
    finally:
        shutil.rmtree(work, ignore_errors=True)

    sources = dict(cells)
    if args.keep:
        os.makedirs(args.keep, exist_ok=True)
        for name, (status, _) in results.items():
            if status in FAILING:
                path = os.path.join(args.keep, name.replace("/", "__") + ".zc")
                with open(path, "w") as f:
                    f.write(sources[name])

    out = []
    counts = {}
    for status, _ in results.values():
        counts[status] = counts.get(status, 0) + 1
    out.append(f"Cells: {len(results)}  " + "  ".join(
        f"{k}: {counts[k]}" for k in SYMBOL if k in counts))
    out.append("Legend: " + "  ".join(f"{v} {k}" for k, v in SYMBOL.items())
               + "  (blank: does not apply)")
    short = {p: p[:5] for p in POSITIONS}
    for tc in TYPE_CLASSES:
        rows = [c for c in CONSTRUCTIONS
                if any(f"{tc.name}/{c}/{p}" in results for p in POSITIONS)]
        if not rows:
            continue
        out.append("")
        out.append(f"## {tc.name}")
        out.append("")
        out.append("| construction | " + " | ".join(short[p] for p in POSITIONS) + " |")
        out.append("|---|" + "---|" * len(POSITIONS))
        for c in rows:
            marks = []
            for p in POSITIONS:
                r = results.get(f"{tc.name}/{c}/{p}")
                marks.append(SYMBOL[r[0]] if r else " ")
            out.append(f"| {c} | " + " | ".join(marks) + " |")
    failing = sorted((n, r) for n, r in results.items() if r[0] in FAILING)
    if failing:
        out.append("")
        out.append("## Failing cells")
        out.append("")
        for name, (status, detail) in failing:
            out.append(f"- `{name}` {status}: {detail}")
    differences = []
    if os.environ.get("UPDATE") == "1":
        if args.only:
            print("UPDATE=1 rewrites the whole file: run it without --only", file=sys.stderr)
            return 2
        write_expected(EXPECTED, results)
        out += ["", f"Wrote {os.path.relpath(EXPECTED)}"]
    else:
        differences = compare(results, read_expected(EXPECTED))
        out += differences or ["", "Every cell has its expected status."]
    text = "\n".join(out) + "\n"
    print(text, end="")
    if args.markdown:
        with open(args.markdown, "w") as f:
            f.write(text)
    return 1 if differences else 0


if __name__ == "__main__":
    sys.exit(main())
