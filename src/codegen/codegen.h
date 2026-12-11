// SPDX-License-Identifier: MIT

#ifndef ZC_ALLOW_INTERNAL
#error "codegen/codegen.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef CODEGEN_H
#define CODEGEN_H

#include "../ast/ast.h"
#include <stdbool.h>
#include "../token.h"
#include "codegen_backend.h"
#include <stdio.h>
#include "../utils/emitter.h"
#include "../compat/c23_compat.h"

typedef struct ParserContext ParserContext;

#define EMIT(ctx, ...) emitter_printf(&(ctx)->cg.emitter, ##__VA_ARGS__)

// Main codegen entry points.

/**
 * @brief Generates code for a given AST node using the selected backend.
 * Dispatches through the registered backend's emit_program.
 *
 * @param ctx Parser context.
 * @param node The AST node to generate code for.
 */
void codegen_node(ParserContext *ctx, ASTNode *node);

/**
 * @brief Internal C codegen entry (used as the default backend).
 * Called by codegen_node() when the "c" backend is active.
 */
void codegen_c_program(ParserContext *ctx, ASTNode *node);

/**
 * @brief Generates code for a single AST node (non-recursive for siblings).
 */
void codegen_node_single(ParserContext *ctx, ASTNode *node);

/**
 * @brief Walker for list of nodes (calls codegen_node recursively).
 */
void codegen_walker(ParserContext *ctx, ASTNode *node);

/**
 * @brief Generates code for an expression node.
 */
void codegen_expression(ParserContext *ctx, ASTNode *node);

/**
 * @brief Generates code for an expression without outermost parentheses.
 *
 * Used in contexts where extra parentheses break semantics (e.g. OpenMP
 * canonical for-loop form requires bare controlling predicates).
 */
void codegen_expression_bare(ParserContext *ctx, ASTNode *node);

/**
 * @brief Internal handler for match statements.
 */
void codegen_match_internal(ParserContext *ctx, ASTNode *node, int use_result);

// Utility functions (codegen_utils.c + codegen_shared.c).
#include "codegen_shared.h"

#if FF_COMPATIBILITY_0_5
/**
 * @brief Writes the C name of a 0.5.1 `Enum_Variant` or `Enum_Variant_Tag` spelling.
 * @return 1 if `name` is one (and was written), 0 if it is a name of its own.
 */
int emit_legacy_variant_name(ParserContext *ctx, const char *name);
#endif

/**
 * @brief Whether `node` names a variant of an enum without payloads, which C writes as its
 *        constant (`Rate__Double_Tag`).
 */
int is_plain_enum_variant(ParserContext *ctx, ASTNode *node);

/**
 * @brief emit_c_decl for a variable, by its C name.
 */
void emit_var_decl_type(ParserContext *ctx, Type *t, const char *var_name);
/**
 * @brief Writes the C declaration of `name` with type `t` (c_declaration).
 */
void emit_c_decl(ParserContext *ctx, Type *t, const char *name);
/**
 * @brief The C declaration of `declarator` with type `t`, every struct or enum by its C name: the
 *        declarator goes where C puts it, `int32_t name[3]`, `int32_t (*fs[2])(int32_t)`,
 *        `int32_t (*(*p)[2])(int32_t)`. "" gives the type alone, as c_type_spelling.
 */
char *c_declaration(ParserContext *ctx, Type *t, const char *declarator);
/**
 * @brief The type of a struct field spelled in C: from its Type (a @link_name struct by its C
 *        name), or from its text when the compiler made the field without one.
 */
const char *field_c_type(ParserContext *ctx, ASTNode *field);
/**
 * @brief A type spelled in C, every struct or enum by the C name of its definition (its
 *        @link_name), wherever the Type comes from.
 */
char *c_type_spelling(ParserContext *ctx, Type *t);
/**
 * @brief Whether c_type_spelling can spell `t`: not when its type is unknown (it writes
 *        "unknown" then).
 */
int has_c_spelling(Type *t);
/**
 * @brief The C name of the local `name` declared at `site` (its declaration's token): the one the
 *        typechecker gave it when it hides another (local_c_name_at), or its own (c_name).
 */
const char *local_decl_c_name(ParserContext *ctx, Token site, const char *name);
/** @brief The C name of the variable a NODE_EXPR_VAR reads: its symbol's link_name, or c_name. */
const char *var_ref_c_name(ParserContext *ctx, ASTNode *ref);
/**
 * @brief What the drop flag of the local `name` declared at `site` is named after
 *        (`__z_drop_flag_<it>`): its C name when the typechecker renamed it, else its name.
 */
const char *local_decl_flag_name(ParserContext *ctx, Token site, const char *name);
/** @brief The same for the variable a NODE_EXPR_VAR reads. */
const char *var_ref_flag_name(ASTNode *ref);
/** @brief A program's identifier as the generated C or C++ names it (c_safe_name). */
const char *c_name(ParserContext *ctx, const char *name);
/**
 * @brief The type of `node` (a declaration or an expression) spelled in C: its type_info, as the
 *        typechecker leaves it; NULL when it has none or C cannot spell it (has_c_spelling).
 */
char *node_c_type(ParserContext *ctx, ASTNode *node);
/**
 * @brief Whether `t`, through its aliases, is a fixed-size array (`int[3]`), not a slice. C
 *        cannot initialize or assign such an array from another one: codegen copies its bytes.
 */
int is_fixed_size_array(Type *t);
/**
 * @brief The C initializer that zeroes a value of type `t` (`{0}`, `0`, `0.0`, `false`...), or
 *        NULL for a type it has none for (a pointer, an enum, a closure...).
 */
const char *zero_initializer(ParserContext *ctx, Type *t);
/**
 * @brief Whether the value of capture `index` of a lambda needs dropping with the lambda's
 *        context, if it is captured by value: a struct or enum with Drop, or an owning closure.
 */
int capture_needs_drop(ParserContext *ctx, ASTNode *lambda, int index);
/**
 * @brief Writes the declaration of `declarator` with the type of `expr`: as C spells it when it
 *        is known, else with ZC_AUTO (`__typeof__` under tcc).
 */
void emit_auto_declaration(ParserContext *ctx, ASTNode *expr, const char *declarator);
/**
 * @brief Writes the parameters of the constructor of a variant whose payload is `tuple`, one per
 *        value: `int32_t _0, int32_t (*_1)(int32_t)`.
 */
void emit_variant_constructor_params(ParserContext *ctx, Type *tuple);
/**
 * @brief Writes one parameter of a variant's constructor. An array is written as the pointer to
 *        its element that C makes of it, which needs no definition of the element's type.
 */
void emit_variant_constructor_param(ParserContext *ctx, Type *t, const char *name);
/**
 * @brief Writes the start of the declaration of a function, `declarator` (its name, or `(*name)`
 *        for a function pointer), returning `ret`, up to the `(` of its parameters. Returns what
 *        the return type writes after their `)`: "" but for one that returns a function pointer,
 *        `int32_t (*f(int32_t x))(int32_t)`.
 */
char *emit_function_head(ParserContext *ctx, Type *ret, const char *declarator);
void emit_rvalue_address(ParserContext *ctx, ASTNode *expr);
void emit_func_signature(ParserContext *ctx, ASTNode *func, const char *name_override);
/**
 * @brief The C name of `func` when a whole program may leave it out: nothing outside the
 *        generated C calls it (it is not `main`, an @export...), and the C runtime and the
 *        linker do not reach it without a call by that name (@constructor, @section...).
 *        Otherwise NULL.
 */
const char *omissible_function_name(ParserContext *ctx, ASTNode *func, const char *name_override);
/**
 * @brief The name of `func` in C: its link_name, or function_c_name (name_override instead, when
 *        given) made safe for C.
 */
const char *func_c_name(ParserContext *ctx, ASTNode *func, const char *name_override);
/**
 * @brief Mark the start and the end of the prototype of `func` in the C file being written,
 *        when a whole program may leave the function out; remove_unused_prototypes reads them.
 *        Nothing is recorded when the code goes to a buffer.
 */
void prototype_span_begin(ParserContext *ctx, ASTNode *func, const char *name_override);
void prototype_span_end(ParserContext *ctx);
/**
 * @brief Writes the bodies of `funcs`, the functions and impls of the program. For a whole
 *        program written to a file (cg.emit_reached_only), only those the program reaches: the
 *        C written so far (main, tests, vtables, drop glue, raw blocks, initializers) names the
 *        functions it uses, and each body written names the ones it calls. Bodies keep their
 *        order.
 */
void emit_function_bodies(ParserContext *ctx, ASTNode *funcs);
/**
 * @brief Rewrites the C file `path`, just written by emit_function_bodies, without the
 *        prototypes of the functions whose bodies it left out. Returns the number of functions
 *        left out, or -1 if the file could not be rewritten.
 */
int remove_unused_prototypes(ParserContext *ctx, const char *path);
/** @brief Name of the drop glue of the value `value` holds by value, when it is a struct with
 * Drop or a tuple that needs dropping (the glue is `<name>__Drop__glue`); otherwise NULL. */
char *value_drop_struct(ParserContext *ctx, ASTNode *value);
/** @brief A C statement that drops `lvalue`, of type `t`, which needs dropping: its glue, a
 * closure's `drop`, or a loop over the elements of an array (`depth` names its index). */
char *drop_value_stmt(Type *t, const char *lvalue, int depth);
/** @brief The struct or enum definition the named type `t` refers to, or NULL. */
/** @brief Name of the drop glue of a value of type `t` that needs dropping: a struct's name, or
 * the C name of a tuple's struct. The glue is `<name>__Drop__glue`. */
char *drop_glue_name(Type *t);
/** @brief Whether using `node` by value moves a value that is dropped, so the place it was read
 * from must be invalidated: a closure that owns its context, or a struct or enum with Drop. */
int moves_drop_value(ParserContext *ctx, ASTNode *node);
int emit_move_invalidation(ParserContext *ctx, ASTNode *node);
/** @brief Marks `node`, a variable or a field whose value was moved, as moved out: clears the
 * variable's drop flag, or zeroes the field. Returns 0 when it emitted nothing. */
int emit_moved_out(ParserContext *ctx, ASTNode *node);
void codegen_expression_with_move(ParserContext *ctx, ASTNode *node);
// A value where C initializes an object with it, after the `=` of a declaration: an array literal
// is a brace list there, and an expression anywhere else (handle_expr_array_literal).
void emit_initializer(ParserContext *ctx, ASTNode *value);
// The same for a member of a brace list (a struct's field, a tuple's or an array's element),
// whose value is moved out of where it was if it needs dropping.
void emit_member(ParserContext *ctx, ASTNode *value);
/** @brief Whether C can initialize an array with `value` as written: a string literal, or an array
 * literal whose own arrays are literals too. It cannot with an array that is in a variable. */
int is_array_initializer(ASTNode *value);
/** @brief Whether storing `value` in a place of type `target` copies an array, that C has no
 * initializer for (emit_array_value gives what to copy). */
int copies_array(Type *target, ASTNode *value);
/** @brief The array `value` as an operand of `memcpy`: if its elements need dropping, marks the
 * variable or the field it is in as moved out. */
void emit_array_value(ParserContext *ctx, ASTNode *value);
/** @brief A tuple of type `type` with the values of the list `elements`. */
void emit_tuple(ParserContext *ctx, Type *type, ASTNode *elements);
void emit_mangled_name(ParserContext *ctx, const char *base, const char *method);
int is_enum_type(ParserContext *ctx, Type *t);

// Declaration emission  (codegen_decl.c).
/**
 * @brief Emits the standard preamble (includes, macros) to the output file.
 */
typedef struct VisitedModules VisitedModules;

void emit_preamble(ParserContext *ctx);
void emit_includes_and_aliases(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_type_aliases(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_global_aliases(ParserContext *ctx);
void emit_struct_defs(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_trait_defs(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_trait_wrappers(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_enum_protos(ParserContext *ctx, ASTNode *node);
void emit_globals(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
// The C split into units (--split-c; codegen_units.c). Without it, these do nothing and the
// unit names are not used.
/** @brief A unit of a split C, `<split dir>/<name>.c`; ctx->cg.split_units lists them. */
typedef struct CodegenUnit
{
    char *name;
    FILE *file; ///< NULL once codegen has finished (cg_end_split), and for a clean unit.
    int clean;  ///< Not written again (--incremental): its cached C serves.
    /// The headers it includes, by name (`<split dir>/<name>.h`): zc-types, then the prototypes
    /// of the modules it may call and of the instances.
    char **includes;
    int include_count;
    char *text; ///< What codegen wrote, once it has finished; NULL for a clean unit.
    size_t length;
    struct CodegenUnit *next;
} CodegenUnit;

/** @brief A header of prototypes of a split C: one per module and per instance unit. */
typedef struct CodegenHeader
{
    char *name;
    FILE *file; ///< NULL once codegen has finished.
    char *text; ///< What codegen wrote, once it has finished.
    size_t length;
    struct CodegenHeader *next;
} CodegenHeader;

/** @brief Whether the C is split into units (--split-c). */
int cg_is_split(ParserContext *ctx);
/**
 * @brief Before a function defined in the header so every unit has it (an enum's constructors,
 *        a trait's dispatch, an @inline function): `static inline ` when the C is split.
 */
const char *header_definition_prefix(ParserContext *ctx);
/** @brief At the start of the program: the file the emitter writes to is the header. */
void cg_begin_split(ParserContext *ctx);
/** @brief What is written from now on goes to the header of types (zc-types.h). */
void cg_use_header(ParserContext *ctx);
/**
 * @brief What is written from now on goes to the header of prototypes of the unit `unit`
 *        (`<unit>.h`): the prototypes, `extern` globals and vtables that other units call.
 */
void cg_use_prototypes(ParserContext *ctx, const char *unit);
/**
 * @brief Whether the module of the unit `unit` has an impl for a type of another module: it acts
 *        where nothing imports it, so every unit includes its prototypes.
 */
int cg_has_foreign_impl(ParserContext *ctx, const char *unit);
/** @brief What is written from now on goes to the unit `unit` (`<split dir>/<unit>.c`). */
void cg_use_unit(ParserContext *ctx, const char *unit);
/**
 * @brief At the end of the program: closes the units (ctx->cg.split_units keeps their names) and
 *        writes to the header again.
 */
void cg_end_split(ParserContext *ctx);
/**
 * @brief Whether the unit `unit` is clean (--incremental): its cached C serves, and codegen does
 *        not write it again.
 */
int cg_unit_is_clean(ParserContext *ctx, const char *unit);
/** @brief Whether the unit of `node` (declaration_unit) is clean. */
int cg_declaration_is_clean(ParserContext *ctx, ASTNode *node);
/**
 * @brief Writes every unit and header of prototypes codegen made in memory to the split
 *        directory (--split-c; --incremental writes only those that changed).
 */
void cg_save_split_files(ParserContext *ctx);
/** @brief The unit of the module in `file`: its module_tag. */
const char *module_unit(ParserContext *ctx, const char *file);
/** @brief The unit of the file the program starts in. */
const char *program_unit(ParserContext *ctx);
/** @brief The name of the instance unit number `index` (`zc-inst-<index>`). */
const char *instance_unit_name(int index);
/** @brief The unit of the generic instance named `instance_c_name` (one of a few, by its name). */
const char *instance_unit(const char *instance_c_name);
/**
 * @brief The unit a function, impl, struct or enum goes to: its instance's, if it is one, or its
 *        module's.
 */
const char *declaration_unit(ParserContext *ctx, ASTNode *node);

/**
 * @brief Gives every lambda its owner and its number (lambda_c_name), and every test of `nodes`
 *        its number in its file (test_c_name), before any of them is written. The owner of a lambda
 * is the function (instances and methods included), test or global whose code holds it.
 */
void name_lambdas(ParserContext *ctx, ASTNode *nodes);
/**
 * @brief The C name of `lambda`: `owner__lambda_N` (mangle_lambda_symbol). Its closure context
 *        and its drop function add `_Ctx` and `_drop`.
 */
char *lambda_c_name(ParserContext *ctx, ASTNode *lambda);
/**
 * @brief The C name of the test `test`: `_z_test__<module>_N`, the module_tag of its file and
 *        its place among the tests of that file (name_lambdas).
 */
char *test_c_name(ParserContext *ctx, ASTNode *test);
void emit_lambda_defs(ParserContext *ctx);
void emit_protos(ParserContext *ctx, ASTNode *node, VisitedModules **visited);
void emit_impl_vtables(ParserContext *ctx);

/**
 * @brief Emits test runner and test cases if testing is enabled.
 */
int emit_tests_and_runner(ParserContext *ctx, ASTNode *node);
void print_type_defs(ParserContext *ctx, ASTNode *nodes);
int enum_has_payload(ASTNode *node);
void emit_simple_enum(ParserContext *ctx, ASTNode *node);

/**
 * @brief Emits C preprocessor directives for source mapping.
 */
void emit_source_mapping(ParserContext *ctx, ASTNode *node);
/** @brief The next emit_source_mapping writes its #line even if it repeats the last one. */
void forget_source_mapping(void);
/**
 * @brief Emits C preprocessor directives for source mapping.
 * Special override for emit_source_mapping that allows duplicate source mappings for 1:N expression
 * mapping. This is a QoL function that improves the debugging experience.
 */
void emit_source_mapping_duplicate(ParserContext *ctx, ASTNode *node);

// Defer stack size limit
enum
{
    MAX_DEFER = 1024
};

/**
 * @brief Whether an impl adds methods to a template (`impl Vec<T>`, `impl Show for Box<T>`):
 * its copy for each instance is emitted instead.
 */
int impl_on_template(ParserContext *ctx, ASTNode *impl);

#endif
int should_emit_source_mapping(ASTNode *node);
