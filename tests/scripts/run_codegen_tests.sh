#!/bin/bash

# Codegen Verification Test Runner
ZC="./zc"
TEST_DIR="tests/compiler/codegen"
PASSED=0
FAILED=0

if [ ! -f "$ZC" ]; then
    echo "Error: zc binary not found."
    exit 1
fi

# Make forwards what tests to run as inputs to the script
# But this is not used by this script atm, since it only runs 1 cherry-picked file
# Consume the arguments and, if present, disable this script
# Example: run_codegen_tests.sh examples/simd.zc examples/area_test.zc
TEST_FILES=("$@")

if [ ${#TEST_FILES[@]} -gt 0 ]; then
    TEST_LIST=$(printf "%s\n" "${TEST_FILES[@]}" | grep "examples/")
else
    TEST_LIST=""
fi

# This script doesn't support running on set of target files currently
# But make passes the arguments forward, so treat it as wanting to disable this test
if [ -n "$TEST_LIST" ]; then
    echo "** Nothing to do **"
    exit 0
fi

echo "** Running Codegen Verification Tests **"

#
# Test 1: Duplicate Typedefs
#

TEST_NAME="test_dedup_typedefs.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Duplicate Typedefs)... "

if ! "$ZC" "$TEST_DIR/$TEST_NAME" --emit-c > /dev/null 2>&1; then
    echo "FAIL (Compilation error)"
    ((FAILED++))
else
    # Check generated C file for duplicates
    # We expect "typedef struct Vec2f Vec2f;" to appear exactly once
    COUNT=$(grep -c "typedef struct Vec2f Vec2f;" "${TEST_NAME%.zc}.c")
    
    if [ "$COUNT" -eq 1 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL (Found $COUNT typedefs for Vec2f, expected 1)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "${TEST_NAME%.zc}.c" "${TEST_NAME%.zc}" a.out

#
# Test 2: Emit source mappings
#         zc check "file.zc" -g --warn-errors
#         will result in source mapping warnings if it fails and treat warnings as errors
#         thus returning a non-zero error code
#

TEST_NAME="test_emit_source_mapping.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Source Mappings)... "

if ! "$ZC" check "$TEST_DIR/$TEST_NAME" -g --warn-errors > /dev/null 2>&1; then
    echo "FAIL"
    ((FAILED++))
else
    echo "PASS"
    ((PASSED++))
fi

#
# Test 3: Slice Instantiation Naming
#

TEST_NAME="test_slice_instantiation_offset.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Slice Naming)... "

if ! "$ZC" "$TEST_DIR/$TEST_NAME" --emit-c > /dev/null 2>&1; then
    echo "FAIL (Compilation error)"
    ((FAILED++))
else
    # Verify that Slice__Inner is used and NOT Slice___Inner
    # Also check that typedef is correct
    TRIPLE_UNDERSCORE=$(grep -c "Slice___Inner" "${TEST_NAME%.zc}.c")
    DOUBLE_UNDERSCORE=$(grep -c "Slice__Inner" "${TEST_NAME%.zc}.c")
    
    if [ "$TRIPLE_UNDERSCORE" -eq 0 ] && [ "$DOUBLE_UNDERSCORE" -gt 0 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL (Found $TRIPLE_UNDERSCORE mangled names, $DOUBLE_UNDERSCORE correct names)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "${TEST_NAME%.zc}.c" "${TEST_NAME%.zc}" a.out

#
# Test 4: println(f"...") written straight to the stream
#

TEST_NAME="test_direct_print.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Direct println)... "

if ! "$ZC" "$TEST_DIR/$TEST_NAME" --emit-c > /dev/null 2>&1; then
    echo "FAIL (Compilation error)"
    ((FAILED++))
else
    # The println(f"...") line writes to stdout without a buffer; the f-string value uses one
    DIRECT_STREAM=$(grep '"direct "' "${TEST_NAME%.zc}.c" | grep -c 'fprintf(stdout')
    DIRECT_BUFFER=$(grep '"direct "' "${TEST_NAME%.zc}.c" | grep -c '_fs_buf')
    VALUE_BUFFER=$(grep '"value "' "${TEST_NAME%.zc}.c" | grep -c '_fs_buf')

    if [ "$DIRECT_STREAM" -gt 0 ] && [ "$DIRECT_BUFFER" -eq 0 ] && [ "$VALUE_BUFFER" -gt 0 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL (direct: $DIRECT_STREAM stream, $DIRECT_BUFFER buffer; value: $VALUE_BUFFER buffer)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "${TEST_NAME%.zc}.c" "${TEST_NAME%.zc}" a.out

#
# Test 5: a temporary that needs an address names its type
#

TEST_NAME="test_rvalue_address.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Address of a temporary)... "

if ! "$ZC" "$TEST_DIR/$TEST_NAME" --emit-c > /dev/null 2>&1; then
    echo "FAIL (Compilation error)"
    ((FAILED++))
else
    # Method receiver, index overload and both operands of ==: lower holds each make_bag() in a
    # variable declared with its type before the statement
    NAMED=$(grep -cE 'Bag _z_value_[0-9]+ = make_bag\(\);' "${TEST_NAME%.zc}.c")
    TYPEOF=$(grep -c '__typeof__((make_bag' "${TEST_NAME%.zc}.c")

    if [ "$NAMED" -eq 4 ] && [ "$TYPEOF" -eq 0 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL ($NAMED in a variable, $TYPEOF through __typeof__)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "${TEST_NAME%.zc}.c" "${TEST_NAME%.zc}" a.out

#
# Test 6: in C++, a temporary that needs an address goes through _z_rval
#

TEST_NAME="test_rvalue_address.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (Address of a temporary, C++)... "

if ! "$ZC" "$TEST_DIR/$TEST_NAME" --cpp --emit-c > /dev/null 2>&1; then
    echo "FAIL (Compilation error)"
    ((FAILED++))
else
    # A variable declared in a statement expression dies before the call that uses it: lower
    # declares it before the statement instead
    RVAL=$(grep -cE 'Bag _z_value_[0-9]+ = make_bag\(\);' "${TEST_NAME%.zc}.cpp")
    STMT_EXPR=$(grep -c '&_tmp' "${TEST_NAME%.zc}.cpp")

    if [ "$RVAL" -eq 4 ] && [ "$STMT_EXPR" -eq 0 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL ($RVAL in a variable, $STMT_EXPR through a statement expression)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "${TEST_NAME%.zc}.cpp" "${TEST_NAME%.zc}" a.out

#
# Test 7: a C++ template in a parameter's @ctype is declared as written
#

TEST_NAME="_ctype_template_param.zc"
echo -n "Testing $TEST_DIR/$TEST_NAME (@ctype with a C++ template)... "
OUT="${TMPDIR:-/tmp}/zc_codegen_ctype_$$.cpp"

if ! "$ZC" transpile "$TEST_DIR/$TEST_NAME" --cpp -o "$OUT" > /dev/null 2>&1; then
    echo "FAIL (Transpile error)"
    ((FAILED++))
else
    # The prototype and the definition, with the template's arguments and the reference
    WHOLE=$(grep -c 'values_at(const std::map<int, std::vector<int>>& m, int32_t key)' "$OUT")
    CUT=$(grep -c 'values_at(const std::map m' "$OUT")

    if [ "$WHOLE" -eq 2 ] && [ "$CUT" -eq 0 ]; then
        echo "PASS"
        ((PASSED++))
    else
        echo "FAIL ($WHOLE declared as written, $CUT cut at the template)"
        ((FAILED++))
    fi
fi

# Cleanup
rm -f "$OUT"

echo "----------------------------------------"
echo "Summary:"
echo "-> Passed: $PASSED"
echo "-> Failed: $FAILED"
echo "----------------------------------------"

if [ $FAILED -ne 0 ]; then
    exit 1
else
    exit 0
fi
