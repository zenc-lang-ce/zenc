// SPDX-License-Identifier: MIT

#ifndef ZC_ALLOW_INTERNAL
#error "parser/parser.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef PARSER_H
#define PARSER_H

#include "ast.h"
#include "compiler.h"
#include "../diagnostics/diagnostics.h"
#include "../utils/emitter.h"
#include "../utils/mangle.h"
#include "../utils/string_list.h"

// Growable lists the parser fills as it reads. They are generated after arena.h, so they
// allocate from the arena like the AST that keeps them; never call their zvec_free_*.
// (`zvec_Str`, in compiler_config.h, uses the libc heap.)
ZVEC_GENERATE_IMPL(char *, Text)
ZVEC_GENERATE_IMPL(int, Int)
ZVEC_GENERATE_IMPL(Type *, Type)
ZVEC_GENERATE_IMPL(Token, Token)

// Operator precedence for expression parsing

/**
 * @brief Operator precedence for expression parsing.
 */
typedef enum
{
    PREC_NONE,       ///< No precedence.
    PREC_ASSIGNMENT, ///< Assignment operators.
    PREC_TERNARY,    ///< Ternary operator.
    PREC_OR,         ///< Logical OR.
    PREC_AND,        ///< Logical AND.
    PREC_EQUALITY,   ///< Equality operators.
    PREC_COMPARISON, ///< Comparison operators.
    PREC_TERM,       ///< Addition and subtraction.
    PREC_FACTOR,     ///< Multiplication and division.
    PREC_POWER,      ///< Exponentiation (**).
    PREC_UNARY,      ///< Unary operators.
    PREC_CALL,       ///< Function calls.
    PREC_PRIMARY     ///< Primary expressions.
} Precedence;

// Main entry points
// Forward declarations
struct ParserContext;
struct MoveState;
typedef struct ParserContext ParserContext;

/**
 * @brief Attributes for a declaration (e.g., @packed, @cfg).
 */
typedef struct DeclarationAttributes
{
    int is_packed;
    int align;
    char *cfg_condition;
    int cfg_is_false; ///< A @cfg of the declaration does not hold in this compilation (never in
                      ///< the language server).
    int vector_size;
    int cuda_global;
    int cuda_device;
    int cuda_host;
    int is_pure;
    int is_required;
    int is_deprecated;
    char *deprecated_msg;
    int is_inline;
    int is_noinline;
    int is_noreturn;
    int is_cold;
    int is_hot;
    int is_constructor;
    int is_destructor;
    int is_unused;
    int is_weak;
    int is_export;
    int is_thread_local;
    int is_comptime;
    char *section;
    Attribute *custom_attributes;
    char **derived_traits;
    int derived_count;
    char *link_name;
    char *crepr_c_type; // @crepr("C.kind.name") attribute
    char *link_path;    // @link("path/to/file.c")
} DeclarationAttributes;

/**
 * @brief Parses attributes (prefixed with @).
 */
DeclarationAttributes parse_attributes(ParserContext *ctx, Lexer *l);

/**
 * @brief Starts `ctx` empty for a parse of `filename` (NULL when there is none yet) by
 *        `compiler`, with its configuration, and registers it as the context diagnostics and
 *        tokens report to.
 */
void parser_context_init(ParserContext *ctx, ZenCompiler *compiler, const char *filename);

/**
 * @brief Parses a program.
 */
ASTNode *parse_program(ParserContext *ctx, Lexer *l);

extern Type *curr_func_ret; ///< Return type of the function whose body is being parsed.
extern ParserContext *token_parser_ctx;

#include "ast/symbols.h"

/**
 * @brief Registry entry for a function signature.
 *
 * Stores metadata about declared functions for type checking and call validation.
 */
typedef struct FuncSig
{
    char *name;               ///< Function name.
    Token decl_token;         ///< declaration token.
    int total_args;           ///< Total argument count.
    ASTNode **default_values; ///< Default value of each argument, NULL where it has none.
    Type **arg_types;         ///< Argument types.
    Type *ret_type;           ///< Return type.
    int is_varargs;           ///< 1 if variadic.
    char *link_name;          ///< Overriding C identifier (from @link_name).
    const char *own_name;     ///< The name the program writes, when the C name adds to it:
                              ///< `push` of `Vec__int32_t__push`, `Rect` of `Shape__Rect`.
    int elide_from_idx;       ///< Index of parameter for lifetime elision (-1 if none)
    struct ASTNode *decl;     ///< The function's declaration (register_function); NULL for an
                              ///< enum variant's constructor, which has none.
} FuncSig;

/**
 * @brief Tracks a lambda (anonymous function) within the parser.
 */
typedef struct LambdaRef
{
    ASTNode *node; ///< The AST node for the lambda.
    struct LambdaRef *next;
} LambdaRef;

/**
 * @brief Template for a generic struct.
 */
typedef struct GenericTemplate
{
    char *name;           ///< Template name.
    ASTNode *struct_node; ///< The struct AST node (containing generic params).
    struct GenericTemplate *next;
} GenericTemplate;

/**
 * @brief Template for a generic function.
 */
typedef struct GenericFuncTemplate
{
    char *name;            ///< Template name.
    char **generic_params; ///< Its generic parameters: `T`, `U`.
    int generic_param_count;
    ASTNode *func_node; ///< The function AST node.
    struct GenericFuncTemplate *next;
} GenericFuncTemplate;

/**
 * @brief Template for a generic implementation block.
 */
typedef struct GenericImplTemplate
{
    char *struct_name;     ///< Target struct name.
    char **generic_params; ///< Its generic parameters (one: an impl declares one).
    int generic_param_count;
    ASTNode *impl_node; ///< The impl block AST node.
    struct GenericImplTemplate *next;
} GenericImplTemplate;

/**
 * @brief Tracks a concrete instantiation of a generic template.
 */
typedef struct Instantiation
{
    char *name;          ///< Mangled name of the instantiation (e.g. "Vec_int").
    char *template_name; ///< Original template name (e.g. "Vec").
    Type **args;         ///< The type each parameter of the template takes.
    int count;
    ASTNode *struct_node; ///< The AST node of the instantiated struct.
    struct Instantiation *next;
} Instantiation;

/**
 * @brief Reference to a parsed struct (list node).
 */
typedef struct StructRef
{
    ASTNode *node;
    struct StructRef *next;
} StructRef;

/**
 * @brief The tuples the program uses, each once, for the C structs codegen emits.
 */
typedef struct TupleType
{
    Type *type; ///< A TYPE_TUPLE.
    char *name; ///< Its C struct name (type_mangle_spelling), to find it without spelling it again.
    struct TupleType *next;
} TupleType;

/**
 * @brief Registry of enum variants.
 */
typedef struct EnumVariantReg
{
    char *enum_name;    ///< Name of the enum.
    char *variant_name; ///< Name of the variant.
    int tag_id;         ///< Integration tag value.
    int tag_pending; ///< The value waits for a constant (PendingConstant): `tag_id` is not it yet.
    struct EnumVariantReg *next;
    /// The next variant of the same enum, in the order of `next` (enum_variants_of).
    struct EnumVariantReg *next_of_enum;
} EnumVariantReg;

/**
 * @brief Functions marked as deprecated.
 */
typedef struct DeprecatedFunc
{
    char *name;
    char *reason; ///< Optional reason for deprecation.
    struct DeprecatedFunc *next;
} DeprecatedFunc;

/**
 * @brief Represents a module (namespace/file).
 */
typedef struct Module
{
    char *alias;      ///< Import alias (or default name).
    char *path;       ///< File path.
    char *base_name;  ///< Base name of the module.
    int is_c_header;  ///< 1 if this is a C header import.
    int is_re_export; ///< 1 if this module was re-exported.
} Module;

/**
 * @brief Symbol imported via selective import (import { X }).
 */
typedef struct SelectiveImport
{
    char *symbol;        ///< Symbol name.
    char *alias;         ///< Local alias.
    char *source_module; ///< Origin module.
    char *source_path;   ///< The origin module's file, whose declarations it names.
} SelectiveImport;

/**
 * @brief Registry for trait implementations.
 */
typedef struct ImplReg
{
    char *trait; ///< Trait name.
    char *strct; ///< Implementing struct name.
    struct ImplReg *next;
} ImplReg;

/**
 * @brief Loaded compiler plugin.
 */
typedef struct ImportedPlugin
{
    char *name;  ///< Plugin name (e.g., "brainfuck").
    char *alias; ///< Optional usage alias.
} ImportedPlugin;

/**
 * @brief Type alias definition.
 */
typedef struct TypeAlias
{
    char *alias;     ///< New type name.
    Type *type_info; ///< The aliased type.
    struct TypeAlias *next;
    int is_opaque;
    char *defined_in_file;
} TypeAlias;

#include "../utils/zmap_types.h"

/**
 * @brief Module/import state container (extracted from ParserContext god struct).
 */
typedef struct ModuleState
{
    zmap_ModMap modules;             ///< Map: alias → Module*.
    zmap_SelMap selective_imports;   ///< Map: symbol → SelectiveImport*.
    char *current_module_prefix;     ///< Prefix for current module (namespacing).
    char *current_module_alias;      ///< Alias the current module is imported with (`math` of
                                     ///< `import "m.zc" as math`); NULL for a selective import.
    zmap_FileSet imported_files;     ///< Set: imported file paths (key=value).
    zmap_FileSet currently_parsing;  ///< Set: files whose import is in progress: not read again.
    const char *primary_file;        ///< The file the program starts in, as the command names it.
    char *primary_real_path;         ///< Its real path, the one an import of it resolves to.
    char *shown_base;                ///< The directory paths are shown relative to, or NULL.
    zmap_PluginMap imported_plugins; ///< Map: alias → ImportedPlugin*.
    zmap_FileSet wildcard_imports;   ///< Set: module base names imported via `as *`.
    /// The same imports by the file that makes them (stage 4, step 5 of the architecture plan):
    /// `file<US>alias` → Module, `file<US>name` → SelectiveImport, `file<US>module` for `as *`.
    /// The tables above are of the whole program: an alias one file declares, every file sees.
    zmap_ModMap file_modules;
    zmap_SelMap file_selective_imports;
    zmap_FileSet file_wildcard_imports;
    zmap_FileSet module_prefixes; ///< Map: module file path → its symbol prefix.
    zmap_FileSet prefix_owners;   ///< Map: symbol prefix → the file path that owns it.
    zmap_FileSet module_tags;     ///< Map: file path as written → its module_tag.
} ModuleState;

/* * Initialize all maps in a ModuleState. Call once after zeroing the struct. */
static inline void module_state_init(ModuleState *ms)
{
    ms->modules = zmap_init(ModMap, zmap_hash_cstr, zmap_cmp_cstr);
    ms->selective_imports = zmap_init(SelMap, zmap_hash_cstr, zmap_cmp_cstr);
    ms->imported_files = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->imported_plugins = zmap_init(PluginMap, zmap_hash_cstr, zmap_cmp_cstr);
    ms->currently_parsing = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->wildcard_imports = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->module_prefixes = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->prefix_owners = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->module_tags = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    ms->file_modules = zmap_init(ModMap, zmap_hash_cstr, zmap_cmp_cstr);
    ms->file_selective_imports = zmap_init(SelMap, zmap_hash_cstr, zmap_cmp_cstr);
    ms->file_wildcard_imports = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
}

/**
 * @brief A generic parameter in scope (`T` of `fn max<T>`).
 */
typedef struct
{
    char *name;
    Token token; ///< Where it is declared, for the language server.
} GenericParameter;

/**
 * @brief A generic parameter written in a type, for the language server: the declaration
 *        itself too, where `at` is `declaration`.
 */
typedef struct GenericParameterUse
{
    Token at;
    Token declaration;
    struct GenericParameterUse *next;
} GenericParameterUse;

/**
 * @brief A function body whose parsing is postponed until all declarations are known.
 */
/** @brief A file the parser read (--incremental fingerprints it). */
typedef struct ParsedSource
{
    const char *path; ///< As the parser names it (`current_filename`).
    const char *text; ///< Its whole text.
    struct ParsedSource *next;
} ParsedSource;

/**
 * @brief Where the body of a function or a test is, `text[start..end)`, braces included. Only the
 *        bodies nothing outside their module reads: not those of generic templates.
 */
typedef struct BodyExtent
{
    const char *text; ///< The text of its file (ParsedSource.text).
    int start;
    int end;
    struct BodyExtent *next;
} BodyExtent;

typedef struct PendingBody
{
    ASTNode *node;           ///< Function or test whose body is still missing.
    char *name;              ///< Function name as written.
    Lexer body_start;        ///< Lexer positioned at the body's opening '{'.
    Scope *scope;            ///< Scope holding the parameters.
    int in_method_with_self; ///< `.field` shorthand allowed in this body.
    int is_template;         ///< The body of a generic template: parsed before the concrete ones.
    GenericParameter *generics; ///< The generic parameters in scope at the declaration (`T`, `U`).
    int generic_count;
    struct PendingBody *next;
} PendingBody;

/**
 * @brief A default value read while the declarations are: it may name one declared further down,
 *        so it is parsed once every declaration is read, before the bodies, whose calls copy it
 *        (parse_pending_default_values).
 */
/**
 * @brief A declaration read while the declarations are: it is registered once every one is read,
 *        first in the round (collect_pending_declarations). Or an import with `as *`, which
 *        names what its module declares and so waits for those declarations in the same queue.
 */
typedef struct PendingCollection
{
    ASTNode *node;               ///< The declaration; NULL for an import with `as *`.
    const char *wildcard_module; ///< For an import with `as *`: the prefix of its module.
    const char *wildcard_path;   ///< For an import with `as *`: the file of its module.
    struct Scope *scope;         ///< The scope it was read in.
    char *module_prefix;         ///< The module it was read in.
    const char *filename;        ///< The file it was read in.
    struct PendingCollection *next;
} PendingCollection;

/**
 * @brief A global's value read while the declarations are: it may name one declared further down,
 *        so it is read once every declaration is, first in the round
 *        (parse_pending_global_values).
 */
typedef struct PendingGlobalValue
{
    ASTNode *node;            ///< The global (NODE_VAR_DECL), whose value is still missing.
    char *type;               ///< Its type as written (type_mangle_spelling), or NULL.
    Lexer start;              ///< Lexer positioned at the value, after the `=`.
    char *module_prefix;      ///< The module it was read in.
    const char *filename;     ///< The file it was read in.
    struct ZenSymbol *symbol; ///< The global's symbol, which takes the value's type.
    struct PendingGlobalValue *next;
} PendingGlobalValue;

typedef struct PendingDefaultValue
{
    ASTNode **values;           ///< The parameters' default values; this one goes at `index`.
    int index;                  ///< Its parameter.
    char **param_names;         ///< The names of the parameters, which it cannot use.
    int param_count;            ///< How many parameters.
    Lexer start;                ///< Lexer positioned at the value, after the `=`.
    Scope *scope;               ///< The scope of the signature.
    char *module_prefix;        ///< The module it was read in.
    const char *filename;       ///< The file it was read in.
    Type *impl_target;          ///< The type of the impl the function is in, or NULL.
    GenericParameter *generics; ///< The generic parameters in scope at the signature (`T`).
    int generic_count;
    struct PendingDefaultValue *next;
} PendingDefaultValue;

/**
 * @brief Where the prototype of a function a whole program may leave out (see
 *        prototype_span_begin) is in the C file being written: bytes [start, end).
 */
typedef struct PrototypeSpan
{
    const char *name; ///< The function's name in C.
    long start;
    long end;
} PrototypeSpan;

/**
 * @brief Global compilation state and symbol table.
 *
 * ParserContext maintains the state of the compiler during parsing and analysis.
 * It holds symbol tables, type definitions, function registries, and configuration.
 */
struct ParserContext
{
    ZenCompiler *compiler;  ///< Reference to the unified compiler state.
    CompilerConfig *config; ///< Shortcut to compiler->config.
    int recursion_depth;    ///< Guard against stack overflow.
    int block_depth;        ///< Blocks being parsed, one inside another (up to MAX_BLOCK_DEPTH).
    Scope *global_scope;    ///< Root of the unified symbol table.
    Scope *current_scope;   ///< Current lexical scope for variable lookup.
    /// Every function declared, by its C name: the one registered last (find_func).
    zmap_FuncByName func_registry;
    /// Top-level declarations by module and written name, `file<US>name` (register_declaration).
    zmap_DeclByName declarations;

    // Lambdas
    LambdaRef *global_lambdas; ///< All lambdas generated during parsing, in creation order.

    // What --incremental needs to know which modules changed and how (driver_incremental.c).
    ParsedSource *parsed_sources;
    BodyExtent *body_extents;
    /// --incremental: whether the analysis can skip a function, impl or test, whose code the
    /// last build already compiled unchanged (cg_declaration_is_clean); NULL checks everything.
    int (*skips_declaration)(struct ParserContext *ctx, ASTNode *node);

// Generics
#define MAX_KNOWN_GENERICS 1024
    GenericParameter
        known_generics[MAX_KNOWN_GENERICS]; ///< Stack of currently active generic type parameters.
    int known_generics_count;               ///< Count of active generic parameters.
    GenericParameterUse *generic_parameter_uses; ///< Every one read, newest first.
    GenericTemplate *templates;                  ///< Struct generic templates.
    GenericFuncTemplate *func_templates;         ///< Function generic templates.
    GenericImplTemplate *impl_templates;         ///< Implementation block templates.

    // Instantiations
    Instantiation *instantiations;                  ///< Cache of instantiated generic types.
    struct PendingInstance *pending_instances;      ///< Instances waiting for the declarations.
    struct PendingInstance *pending_instances_tail; ///< Last of `pending_instances`.
    /// `instantiations` by C name (find_instantiation).
    zmap_InstantiationByName instantiations_by_name;
    int declarations_read; ///< Set once every declaration is read: instances are made at once.
    struct WaitingStruct *waiting_structs; ///< Structs whose `use` waits for the declarations.
    struct PendingCollection *pending_collections;      ///< Declarations read, not registered yet.
    struct PendingCollection *pending_collections_tail; ///< Last of `pending_collections`.
    struct PendingTypeName *pending_type_names;      ///< Type names read before their declaration.
    struct PendingConstant *pending_constants;       ///< Constants read before what they name.
    struct FileDependency *file_dependencies;        ///< Which file imports which (file_sees).
    struct PendingDeclaration *pending_declarations; ///< Impls and derives, in the order read.
    struct PendingDeclaration *pending_declarations_tail; ///< Last of `pending_declarations`.
    ASTNode *impl_slot; ///< The node an impl read now fills (parse_pending_declarations).
    ASTNode *instantiated_structs; ///< List of AST nodes for instantiated structs.
    ASTNode *instantiated_funcs;   ///< List of AST nodes for instantiated functions.

    // Structs/Enums
    StructRef *parsed_structs_list; ///< List of all parsed struct nodes.
    /// Every struct and enum, templates and instances too, by C name: the one registered last
    /// (find_struct_def).
    zmap_DeclByName type_registry;
    /// The C name of a local that does not keep its own, by where it is declared and its name
    /// (local_c_name_at): a local that hides another of its C function, or a name its
    /// initializer reads. The typechecker decides it; codegen writes it.
    zmap_CNameByDecl local_c_names;
    StructRef *parsed_enums_list;   ///< List of all parsed enum nodes.
    StructRef *parsed_funcs_list;   ///< List of all parsed function nodes.
    StructRef *parsed_impls_list;   ///< List of all parsed impl blocks.
    StructRef *parsed_globals_list; ///< List of all parsed global variables.
    EnumVariantReg *enum_variants;  ///< Registry of enum variants for global lookup.
    ImplReg *registered_impls;      ///< Cache of type/trait implementations.
    /// The nodes of parsed_funcs_list, parsed_impls_list and parsed_globals_list, so that a node
    /// is added once (add_to_func_list).
    zmap_NodeSet parsed_funcs_set;
    zmap_NodeSet parsed_impls_set;
    zmap_NodeSet parsed_globals_set;
    /// enum_variants by variant name, by enum and variant name (enum_variant_key), and by enum
    /// name: the one registered last, which comes first in the list (find_enum_variant,
    /// find_enum_variant_of, enum_variants_of).
    zmap_VariantByName enum_variants_by_name;
    zmap_VariantByName enum_variants_by_member;
    zmap_VariantByName enum_variants_by_enum;

    // The std modules the compiler loads on its own (std/mem.zc for Drop…), as NODE_IMPORTs
    // for the typechecker: they are not in the tree.
    ASTNode *implicit_std_imports;

    // Types
    TupleType *used_tuples;  ///< Cache of generated tuple types.
    TypeAlias *type_aliases; ///< Defined type aliases.

    // Modules/Imports
    ModuleState imports;
    const char *current_filename; ///< Current file being parsed (for token/file attribution).

    // Config/State
    Type *current_impl_target;     ///< Type the impl being read adds methods to (`Vec<T>` in
                                   ///< `impl Vec<T>`), or NULL outside an impl.
    ASTNode *current_impl_methods; ///< Head of method list for current impl block.
    int in_method_with_self;       ///< 1 if parsing body of method with self parameter.
    int in_constant_expression;    ///< 1 while parse_constant_expression reads an expression.

    // Deferred function bodies
    PendingGlobalValue *pending_global_values;   ///< Globals' values waiting, in reverse.
    PendingDefaultValue *pending_default_values; ///< Default values waiting, in the order read.
    PendingDefaultValue *pending_default_values_tail; ///< Last of `pending_default_values`.
    PendingBody *pending_bodies;                      ///< First body waiting to be parsed (FIFO).
    PendingBody *pending_bodies_tail;                 ///< Last one, to append in O(1).
    PendingBody *pending_template_bodies;      ///< Bodies of generic templates, parsed first.
    PendingBody *pending_template_bodies_tail; ///< Last of `pending_template_bodies`.
    struct BodyCopy *body_copies; ///< Instances made before their template's body was read.
    int parse_depth;              ///< Nesting of parse_program_nodes; bodies are parsed at 0.
    /// What a `comptime` block has used of its limits, with the blocks that the code it yields
    /// holds (comptime_nesting deep in it): one budget of steps and of memory for all of them.
    int comptime_steps;
    size_t comptime_memory;
    int comptime_nesting;

    // Internal tracking
    DeprecatedFunc *deprecated_funcs; ///< Registry of deprecated functions.

    // LSP / Fault Tolerance
    int is_fault_tolerant; ///< 1 if parser should recover from errors (LSP mode).
    int suppress_errors;   ///< 1 to swallow parser errors silently (probe parses).
    int had_error; ///< Set by zpanic_at when fault-tolerant; checked by parser loops to bail out.

    // Every symbol seen, for the language server, the MISRA checks and find_symbol_in_all
    ZenSymbol *all_symbols;                ///< comprehensive list of all symbols seen.
    zmap_DeclSet all_symbols_set;          ///< all_symbols by declaration (kind, name, position).
    zmap_SymbolByName all_symbols_by_name; ///< all_symbols by name: the last one registered.

    // External C interop: suppress undefined warnings for external symbols
    int has_external_includes;
    zmap_FileSet c_function_types; ///< C function name -> its return type as C text ("": none).
    zmap_FileSet c_typedef_types;  ///< C typedef name -> the type it names as C text.
    zmap_FileSet c_variable_types; ///< C variable name -> its type as C text.
    zmap_FileSet c_macro_names;    ///< C macro that is only another name -> that name.
    /// The first function or variable that C code of the program (a top-level `raw` block or
    /// a header included with `include "..."`) defines with external linkage, and where:
    /// --incremental cannot put that code in more than one unit. NULL when there is none.
    const char *c_external_definition;
    const char *c_external_definition_file;
    int c_external_definition_line; ///< 1-based.
    StringList c_system_includes;   ///< The headers of `include <x.h>`, as written.
    int c_system_headers_read;      ///< Those and the preamble's are in the maps above.
    char **extern_symbols;          ///< Explicitly declared extern symbols.
    int extern_symbol_count;        ///< Count of external symbols.

    // Codegen context (mutable state during code generation):
    struct
    {
        Emitter emitter;    ///< Emitter for code generation.
        FILE *hoist_out;    ///< File stream for hoisting code (e.g. from plugins).
        int skip_preamble;  ///< If 1, codegen won't emit standard preamble (includes etc).
        int is_repl;        ///< 1 if running in REPL mode.
        int in_defer_block; ///< 1 if currently parsing inside a defer block.

        char *current_impl_type;          ///< Type currently being implemented (in impl block).
        int tmp_counter;                  ///< Counter for temporary variables.
        int fstring_counter;              ///< Counter for the buffers of f-string values.
        ASTNode *defer_stack[1024];       ///< Stack of deferred nodes (max 1024).
        int defer_count;                  ///< Counter for defer statements in current scope.
        ASTNode *current_lambda;          ///< Current lambda being generated.
        Type *current_func_ret_type_info; ///< Return type of the function being generated.
        Type *expected_init_type; ///< Declared type of the `let` whose initializer is parsed.
        int *loop_defer_boundary; ///< Defer stack index at start of each enclosing loop.
        int loop_defer_capacity;  ///< Allocated slots of loop_defer_boundary.
        int loop_depth;           ///< Current loop nesting depth.
        int func_defer_boundary;  ///< Defer stack index at function entry.

        /// Write only the function bodies the program reaches (a whole program, written to a
        /// file): see emit_function_bodies.
        int emit_reached_only;
        PrototypeSpan *prototype_spans; ///< For remove_unused_prototypes.
        int prototype_span_count;
        int prototype_span_cap;
        const char *open_span_name; ///< The prototype being written, or NULL.
        long open_span_start;
        const char **written_bodies; ///< Sorted C names of the bodies emit_function_bodies wrote.
        int written_body_count;
        const char **left_out_bodies; ///< Sorted C names of the bodies it left out.
        int left_out_body_count;

        /// With --split-c (codegen_units.c): the header, the file the emitter started with, and
        /// the units opened (struct CodegenUnit, codegen.h).
        FILE *split_header;
        struct CodegenUnit *split_units;
        /// With --incremental, the units this build does not write again: their module's text
        /// and every module's interface did not change (incremental_choose_clean_units).
        char **clean_units;
        int clean_unit_count;
        FILE *split_sink;                    ///< Where what is written for a clean unit goes.
        struct CodegenHeader *split_headers; ///< The headers of prototypes (codegen.h).
        char **foreign_impl_units;           ///< cg_has_foreign_impl, computed once.
        int foreign_impl_unit_count;
        int foreign_impls_known;
        const char *current_unit; ///< The unit written to now; NULL for the header.
    } cg;

    // Type Validation
    struct TypeUsage *pending_type_validations; ///< List of types to validate after parsing.
    int is_speculative;     ///< Flag to suppress side effects during speculative parsing.
    int in_ternary_then;    ///< The expression being parsed ends at a ternary's `:`.
    int silent_warnings;    ///< Suppress warnings (e.g., during codegen interpolation).
    char *last_doc_comment; ///< Last seen doc-comment (for association).

    // Flow Analysis (Move Semantics)
    struct MoveState *move_state;

    // Extensibility hooks — function pointers for optional modules.
    // When NULL, the corresponding feature is disabled/no-op.
    // Set by driver.c at startup based on configuration.

    /// Hook: identifier collision check (MISRA Rule 5.1/5.2)
    void (*hook_check_identifier_collision)(Token tok, const char *name1, const char *name2,
                                            int limit);

    /// Hook: preprocessor expression check (MISRA Rule 20.8/20.9)
    void (*hook_check_preprocessor_expr)(struct ParserContext *ctx, Token tok,
                                         const char *expression);

    /// Hook: standard macro name check (MISRA Rule 5.10)
    void (*hook_check_standard_macro_name)(Token tok, const char *name);

    /// Hook: plugin lookup
    void *(*hook_find_plugin)(const char *name);

    /// Hook: plugin API initialization
    void (*hook_plugin_init_api)(void *api, const char *filename, int line,
                                 struct CompilerConfig *cfg);

    /// Hook: zen fact trigger
    int (*hook_zen_trigger)(int t, Token location, struct CompilerConfig *cfg);
};

// Intrusive linked-list iteration utilities
// zlist.h (src/utils/zlist.h) provides full node-based doubly-linked lists.
// These macros are for the compiler's existing intrusive singly-linked lists
// where the `next` pointer is embedded directly in the struct.
#define LIST_FOR_EACH(head, cursor, next_field)                                                    \
    for (cursor = (head); cursor; cursor = cursor->next_field)

#define LIST_FOR_EACH_SAFE(head, cursor, tmp, next_field)                                          \
    for (cursor = (head), tmp = cursor ? cursor->next_field : NULL; cursor;                        \
         cursor = tmp, tmp = cursor ? cursor->next_field : NULL)

// Recursion Safety
enum
{
    MAX_RECURSION_DEPTH = 1024,
    // Deepest nesting of blocks. Each level puts parse_statement and parse_block on the stack
    // again, about 7 KB at -O0, so 128 levels fit in a 1 MB stack, the default on Windows.
    MAX_BLOCK_DEPTH = 128,
    // Deepest chain of imports in progress at once (a imports b, which imports c...). Each
    // level puts the parser and the type checker on the stack again: at -O0, about 3 KB with gcc
    // and 5 KB with clang. On a 1 MB stack, the default on Windows, a chain overflows it at about
    // 320 levels with gcc, 200 with clang 18 and 130 with Apple clang 17, so this leaves at
    // least half of it.
    MAX_IMPORT_DEPTH = 64
};

#define RECURSION_GUARD(ctx, l, ret)                                                               \
    if (++((ctx)->recursion_depth) > MAX_RECURSION_DEPTH)                                          \
    {                                                                                              \
        zpanic_at(lexer_peek(l), "Recursion limit exceeded");                                      \
        (ctx)->recursion_depth--;                                                                  \
        return ret;                                                                                \
    }

#define RECURSION_GUARD_TOKEN(ctx, tok, ret)                                                       \
    if (++((ctx)->recursion_depth) > MAX_RECURSION_DEPTH)                                          \
    {                                                                                              \
        zpanic_at(tok, "Recursion limit exceeded");                                                \
        (ctx)->recursion_depth--;                                                                  \
        return ret;                                                                                \
    }

#define RECURSION_EXIT(ctx) ((ctx)->recursion_depth)--

// Break out of a parsing loop when EOF is reached unexpectedly.
// Place after the closing-delimiter checks in every while(1) token loop.
#define TOK_EOF_GUARD(tok)                                                                         \
    if ((tok).kind == TOK_EOF)                                                                     \
    {                                                                                              \
        zpanic_at(tok, "Unexpected end of file");                                                  \
        break;                                                                                     \
    }

#define ATTACH_DOC_COMMENT(ctx, node)                                                              \
    if ((node) && (ctx)->last_doc_comment)                                                         \
    {                                                                                              \
        (node)->doc_comment = (ctx)->last_doc_comment;                                             \
        (ctx)->last_doc_comment = NULL;                                                            \
    }

/** @brief A generic instance read in a declaration before its template or an argument was declared.
 */
typedef struct PendingInstance
{
    Type *type;  ///< The instance (`Vec<PId>`), resolved in place.
    Token token; ///< Where it was read, for errors.
    struct PendingInstance *next;
} PendingInstance;

/** @brief A `use` of a struct (`use Header;`), whose fields are copied into the struct that has it.
 */
typedef struct StructUse
{
    Type *type;     ///< The struct used (`Header`, `Header<int>`).
    Token token;    ///< Where it was written.
    ASTNode *after; ///< The struct's own field it follows; NULL before the first.
    struct StructUse *next;
} StructUse;

/** @brief A struct that uses a struct not read yet, or not complete yet: its fields wait until
 *         every declaration is read.
 */
typedef struct WaitingStruct
{
    ASTNode *strct;  ///< The struct, with only its own fields so far.
    StructUse *uses; ///< Its `use`s, in the order written.
    int resolving;   ///< Its uses are being copied: a struct it uses that uses it is an error.
    int done;
    struct WaitingStruct *next;
} WaitingStruct;

/** @brief A type name read with the declarations before anything declared it: the type keeps
 *         the name as written until every declaration is read, and is then resolved in place
 *         (resolve_pending_type_names): an alias, a template, or a type of its module.
 */
typedef struct PendingTypeName
{
    Type *type;           ///< The type, shared by whatever names it.
    char *name;           ///< The name as written; the member of `scope` for `scope::name`.
    char *scope;          ///< `m` of `m::Name`, a module imported further down; else NULL.
    TypeAlias *alias;     ///< For a copy of a known alias whose type waits: the alias; else NULL.
    Token token;          ///< Where it is written.
    char *module_prefix;  ///< The module it was read in.
    const char *filename; ///< The file it was read in.
    enum
    {
        PENDING_TYPE_WAITING,
        PENDING_TYPE_RESOLVING,
        PENDING_TYPE_DONE
    } state;
    struct PendingTypeName *next;
} PendingTypeName;

/**
 * @brief A constant read while the declarations are that names one without a value yet: the size
 *        of an array type, the value of a `def`, of an enum variant or of a `#define`. It is
 *        computed once every declaration is read, first in the round (resolve_pending_constants).
 */
typedef struct PendingConstant
{
    ASTNode *expr;         ///< The expression, as read.
    Lexer start;           ///< Where the expression starts, to read it again (`read_again`).
    int read_again;        ///< It was read before the declarations were registered.
    Type *array;           ///< The array type whose size it is, or NULL.
    struct ZenSymbol *def; ///< The `def`'s symbol, or NULL.
    ASTNode *variant;      ///< The enum variant whose value it is, or NULL.
    const char *enum_name; ///< The C name of the variant's enum.
    int followers;         ///< The variants after `variant` that count on from its value.
    int is_macro;          ///< The value of the `#define` named by `token`.
    Token token;           ///< Where it is written.
    char *module_prefix;   ///< The module it was read in.
    const char *filename;  ///< The file it was read in.
    int done;              ///< Computed.
    struct PendingConstant *next;
} PendingConstant;

/** @brief One import: the file `importer` imports the module `imported` (file_sees). */
typedef struct FileDependency
{
    const char *importer;
    const char *imported;
    struct FileDependency *next;
} FileDependency;

/** @brief An `impl` or a `@derive` read with the declarations, done once every declaration is
 *         read, in the order written: what an impl means depends on the type it is for, which
 *         may be declared further down, and a derive reads the impls of the fields' types.
 */
typedef struct PendingDeclaration
{
    ASTNode *impl;         ///< The impl's node, filled when it is read; NULL for an `impl Box<T>`.
    int is_impl;           ///< An impl (`start`), else a derive (`derived`).
    Lexer start;           ///< At the impl's `impl`.
    ASTNode *derived;      ///< The struct or enum that derives.
    char **derived_traits; ///< What it derives.
    int derived_count;
    char *module_prefix;  ///< The module it was read in.
    const char *filename; ///< The file it was read in.
    Scope *scope;         ///< The scope it was read in.
    struct PendingDeclaration *next;
} PendingDeclaration;

typedef struct TypeUsage
{
    char *name;
    Token location;
    struct TypeUsage *next;
} TypeUsage;

// Type validation prototypes

/**
 * @brief Registers a type usage.
 */
void register_type_usage(ParserContext *ctx, const char *name, Token t);

/**
 * @brief Whether `name`, read where a type goes, names one: a struct, enum, alias, trait,
 * primitive, extern symbol, a name `file` imports or a C type of the whitelist.
 */
int is_known_type_name(ParserContext *ctx, const char *file, const char *name);

/**
 * @brief Whether `file` imports `name`, one by one or with `as *`. In 0.5
 * (FF_COMPATIBILITY_0_5) any file's import counts.
 */
int imports_name(ParserContext *ctx, const char *file, const char *name);

// Token helpers

/**
 * @brief Duplicates a token.
 */
char *token_strdup(Token t);

/**
 * @brief Checks if a token matches a string.
 */
int is_token(Token t, const char *s);

/**
 * @brief Expects a token of a specific type.
 */
Token z_parse_expect(Lexer *l, ZenTokenType type, const char *msg);

/**
 * @brief An error in a type: reported as zpanic_at reports it, except in a speculative parse
 *        (ctx->is_speculative), a lookahead asking whether a type is there, which only gets no
 *        type: the caller returns NULL either way.
 */
ZEN_FORMAT_PRINTF(3, 4) void type_parse_error(ParserContext *ctx, Token t, const char *fmt, ...);

/**
 * @brief Skips comments in the lexer.
 */
void skip_comments(Lexer *l);
void token_set_parser_ctx(ParserContext *ctx);

/**
 * @brief Consumes tokens until a semicolon is found.
 */
char *consume_until_semicolon(Lexer *l);

/**
 * @brief Skips a `{ ... }` block, braces included. The next token must be `{`.
 * @return 1 on success, 0 if the file ends before the block is closed.
 */
int skip_braced_block(Lexer *l);

// Errors for syntax Zen C does not have, each with what to write instead
// (utils_syntax_hints.c).
void report_unexpected_toplevel(Token t);
void report_toplevel_const(Lexer *l, Token t);
void report_local_const(Token t);
/** @return 1 if `extern` is followed by `enum`, `const`, `def`, `type` or `alias` (reported). */
int report_extern_with_kind(Lexer *l);
void report_not_a_field(Lexer *l, Token t);

/**
 * @brief Consumes and rewrites tokens.
 */

// C reserved word warnings

// ZenSymbol table

/**
 * @brief Enters a new scope (pushes to scope stack).
 */
/**
 * @brief Checks if a character is valid in an identifier (isalnum or underscore).
 */
int is_ident_char(char c);

void enter_scope(ParserContext *ctx);

/**
 * @brief Exits the current scope (pops from scope stack).
 */
void exit_scope(ParserContext *ctx);

/**
 * @brief Adds a symbol to the current scope.
 */
void add_symbol(ParserContext *ctx, const char *n, Type *type_info, int is_export);
/**
 * @brief Creates the global scope if there is none yet, and makes it the current one when there
 *        is no current scope: whatever registers a symbol first finds it there.
 */
void ensure_global_scope(ParserContext *ctx);

/**
 * @brief Adds a symbol with definition token location.
 */
void add_symbol_with_token(ParserContext *ctx, const char *n, Type *type_info, Token tok,
                           int is_export);

/**
 * @brief Finds a symbol's type information.
 */
Type *find_symbol_type_info(ParserContext *ctx, const char *n);

/**
 * @brief Finds a symbol's entry.
 */
ZenSymbol *find_symbol_entry(ParserContext *ctx, const char *n);

/**
 * @brief Finds a symbol in all scopes.
 */
ZenSymbol *find_symbol_in_all(ParserContext *ctx, const char *n);
char *find_similar_symbol(ParserContext *ctx, const char *name);
/**
 * @brief Picks the instance for `Template::method` from the type of the `let` being
 * initialized: `let w: Wrap<int> = Wrap::make(3);` calls `Wrap__int32_t__make`.
 * @return That function's name, or NULL if the `let` is not declared as an instance of the
 * template or the instance has no such method.
 */
char *expected_instance_method(ParserContext *ctx, const char *template_name,
                               const char *method_name);
/**
 * @brief The function that `value.method()` calls on a value of the type `type_name` names
 * (as `type_impl_name` gives it): `Type__method`, the method of a trait the type implements
 * (`Type__Trait__method`), also through a generic impl, or the method of a struct it mixes in
 * with `use`.
 * @return 1 if there is one. Its name is `*owner_out` (`type_name`, or the mixed-in struct)
 * followed by `*method_out` (`method`, or `Trait__method`). 0 if the type has no such method.
 */
int find_method_call_target(ParserContext *ctx, const char *type_name, const char *method,
                            const char **owner_out, char **method_out);
/**
 * @brief Where a generic impl of `template_name` declares `method_name`: the declaration of
 * `Vec<int>::new`, whose instance is not a function until it is instantiated.
 * @return The token of the method's name, or TOKEN_UNKNOWN if no generic impl declares it.
 */
Token template_method_token(ParserContext *ctx, const char *template_name, const char *method_name);

/**
 * @brief Normalizes a type name (e.g., "int" -> "int32_t").
 */
const char *normalize_type_name(const char *name);

// Function registry

/**
 * @brief Registers a function. `own_name` is the name the program writes when the C name adds to
 * it (a method's or a variant's); NULL for a free function.
 */
FuncSig *register_func(ParserContext *ctx, Scope *scope, const char *name, int count,
                       ASTNode **default_values, Type **arg_types, Type *ret_type, int is_varargs,
                       const char *link_name, const char *own_name, Token decl_token,
                       int is_export);

/**
 * @brief Registers the function `fn` declares under the C name `name`, with what it declares
 *        (parameters, return type, link name...); its signature points at `fn` (FuncSig.decl).
 */
FuncSig *register_function(ParserContext *ctx, Scope *scope, ASTNode *fn, const char *name,
                           int is_export);

/**
 * @brief The name a call's callee was written with: a variant's (`Ok` of `Result__Ok`), a
 * method's (`push` of `Vec__int32_t__push`) or a generic function's (`id` of `id__int32_t`).
 * @return NULL when the C name is that name.
 */
const char *callee_own_name(ParserContext *ctx, ASTNode *callee);

/**
 * @brief A copy of the default value of argument `index` of `sig`, for a call that leaves the
 *        argument out. Each call gets its own: it is linked into the call's arguments, and
 *        later passes rewrite it in place.
 *
 * The copy is compiled where the call is, so a name in it that is a local variable there
 * would be that variable, not the one the function sees: that is an error, at `call`.
 */
ASTNode *copy_default_value(ParserContext *ctx, FuncSig *sig, int index, Token call);

/**
 * @brief Appends to `refs` (a copy of) each variable name `node` uses, f-string expressions
 *        included. Of a nested lambda, only the names it captures; nothing of a comptime block.
 */
void find_var_refs(ASTNode *node, char ***refs, int *ref_count);

/**
 * @brief What each parameter of a generic stands for in one of its instances: `T` is `int`.
 */
typedef struct Bindings
{
    char **params; ///< The template's parameters: `K`, `V`.
    Type **args;   ///< The type each one takes: `int`, `String`.
    int count;
} Bindings;

/**
 * @brief A function of an instance copied before its template's body was read: the body is
 * copied once it is.
 */
typedef struct BodyCopy
{
    ASTNode *instance;          ///< The copy, still without a body.
    ASTNode *template_function; ///< The function it was copied from.
    Bindings bindings;          ///< What the template's parameters stand for in the instance.
    const char *template_name;  ///< The template's type name (`Vec`), for copy_ast_replacing.
    const char *instance_name;  ///< The instance's type name (`Vec__int32_t`).
    struct BodyCopy *next;
} BodyCopy;

/** @brief The bindings of the `param_count` `params` (`K`, `V`) to the `count` `args`. */
ZEN_CONST Bindings bindings_new(char **params, int param_count, Type **args, int count);
/**
 * @brief A copy of `t` for an instance: each parameter becomes the type it is bound to, and the
 * template's name `os` without arguments (`Self`) becomes the instance's `ns`.
 */
Type *replace_type_formal(ParserContext *ctx, Type *t, const Bindings *b, const char *os,
                          const char *ns);
/** @brief A copy of the AST `n` for an instance, with replace_type_formal on its types. */
ASTNode *copy_ast_replacing(ParserContext *ctx, ASTNode *n, const Bindings *b, const char *os,
                            const char *ns);

/**
 * @brief Registers a function template.
 */
void register_func_template(ParserContext *ctx, const char *name, char **params, int param_count,
                            ASTNode *node);

/**
 * @brief Finds a function template.
 */
GenericFuncTemplate *find_func_template(ParserContext *ctx, const char *name);

// Generic/template helpers
/**
 * @brief Registers a known generic type parameter, declared at `name`.
 */
void register_generic(ParserContext *ctx, Token name);

/**
 * @brief Records `t`, a known generic parameter written in a type, for the language server.
 */
void record_generic_parameter_use(ParserContext *ctx, Token t);

/**
 * @brief Checks if a name is a known generic parameter.
 */
int is_known_generic(ParserContext *ctx, const char *name);

/** @brief Whether `t` still names a generic parameter (`Vec<T>` inside its template). */
int type_is_generic_dependent(ParserContext *ctx, Type *t);

/**
 * @brief Checks if a name is a primitive type.
 */
int is_primitive_type_name(const char *name);

/**
 * @brief Maps a primitive type name string to its `TypeKind` enum.
 */
TypeKind get_primitive_type_kind(const char *name);

/**
 * @brief Registers an implementation template.
 */
void register_impl_template(ParserContext *ctx, const char *sname, char **params, int param_count,
                            ASTNode *node);
/**
 * @brief Adds a struct to the list.
 */
void add_to_struct_list(ParserContext *ctx, ASTNode *node);

/**
 * @brief Adds an enum to the list.
 */
void add_to_enum_list(ParserContext *ctx, ASTNode *node);

/**
 * @brief Adds a function to the list.
 */
void add_to_func_list(ParserContext *ctx, ASTNode *node);

/**
 * @brief Adds an implementation to the list.
 */
void add_to_impl_list(ParserContext *ctx, ASTNode *node);

/**
 * @brief Adds a global to the list.
 */
void add_to_global_list(ParserContext *ctx, ASTNode *node);

/**
 * @brief Registers the built-in names: `true`, `false` and C's `va_list`. The C functions and
 * variables a program calls undeclared take their types from the C headers
 * (c_function_return_type, c_variable_type).
 */
void register_builtins(ParserContext *ctx);
void register_tuple(ParserContext *ctx, Type *tuple);
ASTNode *parse_tuple_expression(ParserContext *ctx, Lexer *l, Type *tuple, ASTNode *expr);
/** @brief Whether a tuple literal comes next: `(` and a comma before its `)`. */
int tuple_literal_follows(Lexer *l);

/** @brief Parses just the comptime block body, returning the statement list. */
ASTNode *parse_comptime_body(ParserContext *ctx, Lexer *l);

/**
 * @brief Patches self arguments in a function.
 */
char *escape_c_string(const char *input);
char *resolve_struct_name_from_type(ParserContext *ctx, Type *t, int *is_ptr_out,
                                    char **allocated_out);
/**
 * @brief Parses the pieces of an f-string into a NODE_EXPR_FSTRING.
 *
 * Text pieces keep their characters (braces unescaped); each `{expr[:fmt]}` is parsed and
 * typed with the current scope, with warnings silenced. No C is built here: the codegen
 * decides how each piece is written and where (a buffer for a value, a stream for a direct
 * print). Returns NULL after reporting an error.
 */
ASTNode *parse_fstring_parts(ParserContext *ctx, Token srctoken, const char *content);

/**
 * @brief Checks if a token is a reserved keyword.
 */
int is_reserved_keyword(Token t);

/**
 * @brief Checks if an identifier is valid (not a keyword).
 */
void check_identifier(Token t);
void check_reserved_keyword(Token t);
/** @brief The same for the name of a struct, enum, trait or alias: not a built-in type's either. */
void check_type_name(Token t);

/**
 * @brief Main loop to parse top-level nodes in a file.
 */
ASTNode *parse_program_nodes(ParserContext *ctx, Lexer *l);

// --- Parser function declarations (needed to avoid implicit declarations) ---
ASTNode *parse_statement(ParserContext *ctx, Lexer *l);
ASTNode *parse_block(ParserContext *ctx, Lexer *l);
/** A block that is the value of an expression: its last string literal is the value. */
ASTNode *parse_value_block(ParserContext *ctx, Lexer *l);
ASTNode *parse_expression(ParserContext *ctx, Lexer *l);

/**
 * @brief Parses the then branch of a ternary: an expression that ends at the ternary's `:`
 *        (ctx->in_ternary_then, which an expression inside brackets of its own does not see).
 */
ASTNode *parse_ternary_then(ParserContext *ctx, Lexer *l);
/**
 * An expression the compiler computes while parsing (an array size, the value of an enum
 * variant, a C macro): it may name a variant without its enum (`[int; Big]`).
 */
ASTNode *parse_constant_expression(ParserContext *ctx, Lexer *l);
ASTNode *parse_expr_prec(ParserContext *ctx, Lexer *l, Precedence min_prec);
ASTNode *parse_return(ParserContext *ctx, Lexer *l);
ASTNode *parse_assert(ParserContext *ctx, Lexer *l);
ASTNode *parse_expect(ParserContext *ctx, Lexer *l);
ASTNode *parse_plugin(ParserContext *ctx, Lexer *l, Token tk);
char *token_get_string_content(Token t);
/**
 * @brief Enters the top-level declaration `node` in the registry of declarations by module: the
 *        file that declares it, and the name that file writes for it (stage 4, step 5 of the
 *        architecture plan). The parser calls it once per declaration it hands to the program.
 */
void register_declaration(ParserContext *ctx, ASTNode *node);

/**
 * @brief The declaration the file `file` makes of the name `name`, as written there; NULL when
 *        it makes none.
 */
ASTNode *find_file_declaration(ParserContext *ctx, const char *file, const char *name);

/**
 * @brief Records, for the file being parsed, an import of the module at `path` under `alias`;
 *        `module` is the record of the whole program's table (its base name and kind).
 */
void record_file_import(ParserContext *ctx, const char *alias, const char *path, Module *module);

/** @brief Records, for the file being parsed, `symbol` imported one by one (as `alias`). */
void record_file_selective_import(ParserContext *ctx, const char *symbol, const char *alias,
                                  const char *source_module, const char *source_path);

/** @brief Records, for the file being parsed, the module at `path` imported with `as *`. */
void record_file_wildcard_import(ParserContext *ctx, const char *module_base, const char *path);

/**
 * @brief The declaration (struct or enum node) of the named type `t`, or NULL for any other type.
 *        The way to go from a type to its declaration: by the type, not by a name built from it.
 */
ASTNode *named_type_def(ParserContext *ctx, Type *t);

/**
 * @brief Where the content of the string literal `t` starts in its text: the length of its
 *        opening quotes (`"`, `f"`, `"""`...). *end_offset, if given, gets that of its closing
 * ones.
 */
int token_string_content_offset(Token t, int *end_offset);
ASTNode *find_struct_def(ParserContext *ctx, const char *name);
/**
 * @brief The vector type `t` names: the type of the `@vector` struct it refers to, with its lane
 *        count (`array_size`) and element type (`inner`). NULL if `t` is not a vector.
 */
Type *vector_type_of(ParserContext *ctx, Type *t);
/**
 * @brief The method an index on a value of type `t` calls (`method` is "get" for `v[i]`,
 *        "set" for `v[i] = x`): the operator overload of a struct, not through a pointer and not a
 *        slice. NULL when there is none.
 */
FuncSig *index_method(ParserContext *ctx, Type *t, const char *method);

/**
 * @brief The address of `operand`, for an operator overload that takes a pointer. A temporary is
 *        materialised and dropped after the call.
 */
ASTNode *operand_by_reference(ParserContext *ctx, ASTNode *operand);
/**
 * @brief Builds the second argument of an operator overload call from its right operand.
 *
 * When the overload takes a pointer, a value is passed by reference; a temporary (also one
 * written as `&make()`) is materialised and dropped after the call. An operand that can never
 * match a struct parameter (a C string, a number) is reported.
 */
ASTNode *overload_rhs_argument(ParserContext *ctx, Token op_tok, OperatorKind op, FuncSig *sig,
                               ASTNode *rhs);
/**
 * @brief The vector type of the struct called `name`; NULL if it is not a `@vector` struct.
 */
Type *vector_type_named(ParserContext *ctx, const char *name);
/**
 * @brief Whether `enum_name` names an enum with no payload in any variant: C emits it as a plain
 *        `enum`, an integer, not as a tag and a union.
 */
int is_simple_enum(ParserContext *ctx, const char *enum_name);
/**
 * @brief The field `field_name` of the struct that `struct_type` is or points to; NULL when it
 *        has no such field. A field mixed in with `use` has the token of the struct it comes
 *        from.
 */
ASTNode *find_struct_field(ParserContext *ctx, Type *struct_type, const char *field_name);
ASTNode *parse_function(ParserContext *ctx, Lexer *l, int is_extern, const char *link_name,
                        int is_export);
void push_pending_body(ParserContext *ctx, PendingBody *pending);
/** @brief Records that the parser read `text` as the file `path` (ParsedSource). */
void record_parsed_source(ParserContext *ctx, const char *path, const char *text);
/**
 * @brief Skips the braced body at `l`, as skip_braced_block, and records where it is
 *        (BodyExtent): a body that only its module's code depends on.
 */
int skip_module_private_body(ParserContext *ctx, Lexer *l);
void check_unused_parameters(ParserContext *ctx, Scope *scope, const char *func_name);
void parse_pending_bodies(ParserContext *ctx);
/**
 * @brief Reads the value of the `def` `node` at `l`, and gives `symbol` its integer value and,
 *        when none was written, its type. With `may_wait`, a value that cannot be computed yet
 *        waits for the other constants (wait_for_constant).
 */
void read_def_value(ParserContext *ctx, Lexer *l, ASTNode *node, struct ZenSymbol *symbol,
                    int may_wait);
/**
 * @brief Makes the value of the global `node` (a `let` or a `def`), at `start`, wait for the
 *        declarations.
 */
void wait_for_global_value(ParserContext *ctx, ASTNode *node, char *type, Lexer start);
/**
 * @brief Reads the values of the globals read while the declarations were (PendingGlobalValue), in
 *        the order written, each in its module.
 */
void parse_pending_global_values(ParserContext *ctx);
/**
 * @brief Moves `l` past the expression it is on, as parse_expression would read it, without
 *        reading it: up to the `,`, `;` or `)` that ends it. A `<` opens generic arguments where
 *        parse_expression takes it so (tokens_could_be_generic_args). 0 when the expression runs
 *        into the end of the file or a `]` or `}` it did not open.
 */
int skip_expression(Lexer *l);
/**
 * @brief Parses the default values read while the declarations were (PendingDefaultValue), in the
 *        order read, each where its function is.
 */
void parse_pending_default_values(ParserContext *ctx);
ASTNode *parse_struct(ParserContext *ctx, Lexer *l, int is_union, int is_packed, int align,
                      const char *link_name, int is_export);
ASTNode *parse_enum(ParserContext *ctx, Lexer *l, const char *link_name, int is_export);
ASTNode *parse_impl(ParserContext *ctx, Lexer *l);
ASTNode *parse_trait(ParserContext *ctx, Lexer *l);
/**
 * @brief Parses an `include` statement and reads the header it names.
 *
 * @param is_skipped The statement's @cfg does not hold: the statement is parsed, and the header
 *        is not read or included.
 */
ASTNode *parse_include(ParserContext *ctx, Lexer *l, int is_skipped);
/**
 * @brief Parses an `import` statement and reads the file it names.
 *
 * @param is_skipped The statement's @cfg does not hold: the statement is parsed, and what it
 *        names is not looked for, read or registered.
 */
ASTNode *parse_import(ParserContext *ctx, Lexer *l, int is_re_export, int is_skipped);
ASTNode *parse_def(ParserContext *ctx, Lexer *l, int is_export);
ASTNode *parse_test(ParserContext *ctx, Lexer *l);
ASTNode *parse_var_decl(ParserContext *ctx, Lexer *l, int is_export);
ASTNode *parse_type_alias(ParserContext *ctx, Lexer *l, int is_opaque, int is_export);
int parse_and_convert_args(ParserContext *ctx, Lexer *l, ASTNode ***default_values, int *count,
                           Type ***arg_types, char ***param_names, Token **param_tokens,
                           int *is_varargs, char ***ctype_overrides);
Type *parse_type_formal(ParserContext *ctx, Lexer *l);

/**
 * @brief Reads the type at `look`, a copy of the lexer, as a lookahead asking whether a type is
 *        there: nothing is reported or recorded (ctx->is_speculative). Returns NULL when there is
 *        none; `look` is left after what was read, for the caller to see what follows the type.
 */
Type *probe_type(ParserContext *ctx, Lexer *look);
Type *type_from_string_helper(ParserContext *ctx, const char *c);
Type *type_from_name(ParserContext *ctx, const char *name);
Type *alias_type(TypeAlias *alias_node);
FuncSig *find_func(ParserContext *ctx, const char *name);
EnumVariantReg *find_enum_variant(ParserContext *ctx, const char *name);
/**
 * @brief The C name of the struct or enum `name`: the @link_name of its definition, or NULL
 *        when it has none. A CNameLookup over a ParserContext.
 */
const char *link_name_of(void *ctx, const char *name);
/**
 * @brief The C name a struct or enum definition takes: its @link_name (`link_name`, may be
 *        NULL), else `name__zc` when `name` is a keyword of the C or C++ being generated, else
 *        NULL (the definition goes by its name).
 */
char *definition_link_name(ParserContext *ctx, const char *link_name, const char *name);
EnumVariantReg *find_enum_variant_of(ParserContext *ctx, const char *enum_name,
                                     const char *variant_name);
/**
 * @brief The variants registered for the enum `enum_name`, newest first as in
 *        `ctx->enum_variants`, linked by `next_of_enum`; NULL when it has none.
 */
EnumVariantReg *enum_variants_of(ParserContext *ctx, const char *enum_name);
/**
 * @brief The type a match on a value of type `scrutinee` takes apart: the value's type, with
 *        aliases and pointers followed.
 */
Type *match_subject_type(Type *scrutinee);
/**
 * @brief Whether a match covers every value of its subject (of type `scrutinee`, may be
 *        NULL): NULL if it does, else the first variant it misses, or "_" when the subject is
 *        not an enum, an Option or a Result, so only a default case covers it. A case with a
 *        guard covers nothing.
 */
const char *match_missing_variant(ParserContext *ctx, ASTNode *match, Type *scrutinee);

/**
 * @brief The registered variant the pattern `p` names (its `variant`, which the typechecker
 *        resolves), or NULL for a pattern that names none: a constant, `_`, a literal.
 */
EnumVariantReg *pattern_variant(ParserContext *ctx, MatchPattern *p);
/**
 * @brief Whether `e` designates a place whose address C can take: a variable, a field of one
 *        (or reached through a pointer), an element of an array or through a pointer, `*p`. A
 *        call, an operation, a literal, an overloaded index (its `get`) and a variant
 *        constructor are values without one.
 */
int expr_has_address(ParserContext *ctx, ASTNode *e);
TypeAlias *find_type_alias_node(ParserContext *ctx, const char *name);
/**
 * @brief The alias a type name written in the current file names: the one declared by that name,
 *        or the one the file imports under it (`import { Width as Span }`); NULL when none.
 */
TypeAlias *find_written_type_alias(ParserContext *ctx, const char *name);
/**
 * @brief The alias `scope::name` names: the one the module imported as `scope` declares by
 *        `name`; NULL when `scope` is not a module or it declares no alias by that name.
 */
TypeAlias *find_module_type_alias(ParserContext *ctx, const char *scope, const char *name);
char *extract_module_name(const char *path);
char *module_prefix_for(ParserContext *ctx, const char *path);
/**
 * @brief The name of a module's file in C, which depends only on where the file is: its path
 *        from the standard library's root (`std/vec.zc` is `std__vec`), or else from the
 *        directory of the file the program starts in, with `up` for each directory above it
 *        (`geo/shapes.zc` is `geo__shapes`, `../src/geo.zc` is `up__src__geo`). Without the
 *        extension; a separator is `__`, any other character that cannot be in a C name `_`.
 */
char *module_tag(ParserContext *ctx, const char *path);
int check_impl(ParserContext *ctx, const char *trait_name, const char *type_name);
Instantiation *find_instantiation(ParserContext *ctx, const char *name);
int check_opaque_alias_compat(ParserContext *ctx, Type *a, Type *b);
/**
 * @brief The module the alias `scope` names in the file being parsed; NULL when none. In 0.5
 * (FF_COMPATIBILITY_0_5) the program's table: an alias any file imports, the first import of it.
 * From 0.6 the file's own imports.
 */
Module *imported_module(ParserContext *ctx, const char *scope);
/**
 * @brief How programs write `name`, declared in the module being parsed: `math::Vector` when
 * the module is imported with an alias, `Vector` when its names are imported one by one.
 */
char *module_written_name(ParserContext *ctx, const char *name);

/**
 * @brief The C name a module gives its declaration of `name`: the module's prefix and the name
 * (`prefix__name`); NULL when it keeps the name, in a module parsed without a prefix or for a
 * name declared extern (C's own). The one rule for the prefix: the parsers of declarations
 * apply it, and the names of declarations not parsed yet are worked out with it.
 */
char *module_prefixed_name(ParserContext *ctx, const char *prefix, const char *name);
/**
 * @brief The struct or enum a bare type name names in the module being parsed: its C name
 *        when that is not `name` itself, NULL when it is. In a module parsed with a prefix
 *        (imported with `as`, one by one or as `*`), the module's own type comes first
 *        (`prefix__Point`), then a type of the program called so, then one the module
 *        declares further down. A generic parameter, a primitive, `Self` and a C type keep
 *        their names.
 */
char *module_type_name(ParserContext *ctx, const char *name);
/**
 * @brief The name the type written `name` is declared under, when that is not `name`
 *        itself; NULL when it is. A type imported one by one (or with `as *`) is the
 *        module's (`base__Vector` for the `MathVec` of `import { Vector as MathVec }`); in
 *        a module parsed with a prefix, module_type_name decides. Every place that reads a
 *        type's bare name asks here: a type, `Type::member`, `Enum.Variant`, a struct
 *        literal, a `match` pattern, the target of an `impl`.
 */
char *type_declaration_name(ParserContext *ctx, const char *name);
/**
 * @brief The name `scope::name` is declared under, `scope` being the path before it: the
 *        first name as written, or the name the path read so far is declared under. For a
 *        module imported as `m`, `m::Point` is `base__Point` (a C header's names and extern
 *        ones keep theirs, registered as extern symbols); otherwise `scope__name`.
 *        Together with type_declaration_name for the first name, it is how every path to a
 *        type is read: a type, `m::Type::member`, a `match` pattern.
 */
char *qualified_type_name(ParserContext *ctx, const char *scope, const char *name);
/**
 * @brief The function, global or `def` a bare name names where it is written: one the file
 *        imports by name or with `as *`, or, in a module parsed with a prefix, the module's own
 *        (`prefix__helper`) before one of the program called so. NULL when it names neither, or
 *        when a local or a parameter called so hides it. Same rule as type_declaration_name.
 */
char *module_value_name(ParserContext *ctx, const char *name);
/**
 * @brief A type as the program writes it (type_to_zen_c_string_with), with a struct or enum of
 * a module written as its importer writes it: `math::Vector`, not `_math__Vector`.
 */
char *zen_c_type_spelling(ParserContext *ctx, Type *t);
SelectiveImport *find_selective_import(ParserContext *ctx, const char *name);
void re_export_wildcard_symbols(ParserContext *ctx, const char *module_base,
                                const char *module_path);
void re_export_propagated(ParserContext *ctx, const char *alias, const char *parent_prefix,
                          const char *base_name);
/**
 * @brief The struct or enum declared by `name` (find_struct_def), unless it is a generic
 * template; NULL when none.
 */
ASTNode *find_concrete_struct_def(ParserContext *ctx, const char *name);
Type *find_type_alias(ParserContext *ctx, const char *alias);
Type *parse_type_base(ParserContext *ctx, Lexer *l);
char *parse_type(ParserContext *ctx, Lexer *l);
ASTNode *find_trait_def(ParserContext *ctx, const char *name);
/**
 * @brief Whether `name` names a trait the program declares (find_trait_def): `Shape`, also written
 * `struct Shape` or `Shape*`.
 */
int is_trait(ParserContext *ctx, const char *name);
int is_extern_symbol(ParserContext *ctx, const char *name);
int is_file_imported(ParserContext *ctx, const char *path);
/**
 * @brief Records that the file `importer` imports the module `imported`.
 */
void record_file_dependency(ParserContext *ctx, const char *importer, const char *imported);
/**
 * @brief Whether the file `from` sees the declarations of the file `to`: it is that file, or
 *        imports it, directly or through the modules it imports.
 */
int file_sees(ParserContext *ctx, const char *from, const char *to);
/**
 * @brief Every file `from` sees (file_sees), itself included, in one walk of the imports: for
 *        many questions about one file. Returns how many it put in `*files`.
 */
int files_seen_from(ParserContext *ctx, const char *from, const char ***files);
void mark_file_imported(ParserContext *ctx, const char *path);
/**
 * @brief Records `path` as the file the program starts in, being read: a module that imports it
 *        back names that file, and does not read it again as a module of its own.
 */
void begin_primary_file(ParserContext *ctx, const char *path);
/**
 * @brief The name the compiler knows the file at the resolved path `path` by: the one the
 *        command gave for the file the program starts in, else `path`.
 */
const char *known_file_name(ParserContext *ctx, const char *path);
/**
 * @brief The name a diagnostic or a #line shows for the file `path`, as the primary file's is
 *        shown: relative to the current directory when the command named that one so (then
 *        `shown_base` holds it). A path outside that directory is shown as it is.
 */
const char *shown_file_name(ParserContext *ctx, const char *path);
/**
 * @brief Whether the headers of the C preamble declare `name` (strstr, fputs, va_end...): it
 *        can be called without a Zen C declaration, and a declaration needs no prototype.
 */
int is_preamble_c_function(ParserContext *ctx, const char *name);
/**
 * @brief Whether a call to or use of the undeclared `name` may still reach C: a preamble
 *        function, a runtime helper, an extern symbol, a zenc.json function, a macro (all
 *        caps), or anything when the program includes or imports C headers.
 */
int should_suppress_undef_warning(ParserContext *ctx, const char *name);
struct CHeaderFile;
/// The Type of a C type written as C text (`const char *`, `size_t`, `struct tm *`), or NULL.
Type *c_type_from_text(ParserContext *ctx, const char *text);
/// Remembers the return types of the functions a C header declares, and the types its
/// typedefs name.
void register_c_header_types(ParserContext *ctx, const struct CHeaderFile *header);
/// The return type of a C function the program calls undeclared, from the headers it includes
/// and those of the hosted preamble; NULL when it is not known.
Type *c_function_return_type(ParserContext *ctx, const char *name);
/// Whether a C header the program sees (its includes and those of the preamble) declares the
/// function `name`: a definition of it in the program must keep external linkage.
int c_headers_declare_function(ParserContext *ctx, const char *name);
/// The type of the C variable `name` its header declares (`stdin`, through a macro such as
/// `#define stdin __stdinp`), or NULL.
Type *c_variable_type(ParserContext *ctx, const char *name);
/// Reads the headers of the hosted preamble again into the cache on disk (`zc cache
/// c-headers`): how many headers it holds, or -1 when it could not be written.
int refresh_c_header_cache(const CompilerConfig *config);
void init_builtins(void);
void register_extern_symbol(ParserContext *ctx, const char *name);
void register_impl(ParserContext *ctx, const char *trait, const char *type);
void register_struct_def(ParserContext *ctx, const char *name, ASTNode *node);
void register_type_alias(ParserContext *ctx, const char *alias, Type *type, int is_opaque,
                         const char *defined_in_file, Token tok, int is_export);
/** @brief The type of a slice of `elem`, `[T]`: the instance `Slice<T>` of a built-in template. */
Type *instantiate_slice(ParserContext *ctx, Type *elem, Token token);
#if FF_COMPATIBILITY_0_5
/**
 * @brief The slice a 0.5.1 name stands for (`Slice_char` is `Slice<char>`), or NULL when the
 * name is not `Slice_` followed by a primitive, a struct, an enum or an alias.
 */
Type *compat_slice_from_name(ParserContext *ctx, const char *name, Token token);
#endif
void register_lambda(ParserContext *ctx, ASTNode *node);
void register_template(ParserContext *ctx, const char *name, ASTNode *node);
void register_enum_variant(ParserContext *ctx, const char *vname, const char *ename, int tag);
void register_plugin(ParserContext *ctx, const char *name, const char *alias);
void register_selective_import(ParserContext *ctx, const char *symbol, const char *alias,
                               const char *source_module, const char *source_path);
void register_deprecated_func(ParserContext *ctx, const char *name, const char *replacement);
/**
 * @brief Reads the `#define` in `content` and, when its value is a constant integer, declares its
 *        name as a constant. With `may_wait`, a value that cannot be computed yet waits for the
 *        other constants (wait_for_constant).
 */
void try_parse_macro_const(ParserContext *ctx, const char *content, int may_wait);
void parser_audit_preprocessor(ParserContext *ctx, Token t);
char *normalize_raw_content(const char *content);

/**
 * @brief Reads a raw block's body up to its closing '}' (the '{' is already read).
 *
 * The body stays C text, but each name in it that resolves to a symbol marks
 * that symbol used, so it is not reported as unused.
 *
 * @return The body text, or NULL after reporting an unterminated block.
 */
char *parse_raw_block_body(ParserContext *ctx, Lexer *l);
char *parse_condition_raw(ParserContext *ctx, Lexer *l);
const char *resolve_plugin(ParserContext *ctx, const char *name_or_alias);
ASTNode *parse_embed(ParserContext *ctx, Lexer *l);
ASTNode *parse_macro_call(ParserContext *ctx, Lexer *l, char *macro_name);
/** @brief The C name of an instance of a generic function: `f__int32_t` for `f<int>`. */
char *function_instance_name(FunctionInstance instance);
/**
 * @brief Instantiates a generic function, unless its arguments still name a generic parameter.
 * @return Its C name, or NULL if `instance.name` is not a generic function.
 */
char *instantiate_function(ParserContext *ctx, FunctionInstance instance, Token token);
/** @brief The generic struct or enum template named `name`, or NULL. */
GenericTemplate *find_generic_template(ParserContext *ctx, const char *name);
/**
 * @brief Instantiates the generic a type names (`Vec<int>`), unless its arguments still name a
 * generic parameter. While declarations are read, it waits for them (resolve_pending_instances).
 */
void instantiate_type(ParserContext *ctx, Type *instance, Token token);
/**
 * @brief Instantiates the generic instances named while declarations were read, once every one
 *        is.
 */
void resolve_pending_instances(ParserContext *ctx);
/**
 * @brief The struct `strct` while it waits for a struct it uses, or NULL.
 */
WaitingStruct *find_waiting_struct(ParserContext *ctx, ASTNode *strct);
/**
 * @brief Copies into each waiting struct the fields of the structs it uses, once every
 *        declaration is read.
 */
void resolve_waiting_structs(ParserContext *ctx);
/**
 * @brief Resolves, in place, the type names read before their declaration, each in its module,
 *        once every declaration is read.
 */
void resolve_pending_type_names(ParserContext *ctx);
/**
 * @brief Whether `t` holds a type name that waits for its declaration, or an array size that
 *        waits for a constant.
 */
int type_names_pending(ParserContext *ctx, Type *t);
/**
 * @brief The size `size_expr` of an array type, in *size: 1 when it is known now. While the
 *        declarations are read, 0 for one that cannot be computed yet (it may name a constant
 *        declared further down): the caller makes the array wait (wait_for_constant). -1 when it
 *        is no constant integer.
 */
int array_size_now(ParserContext *ctx, ASTNode *size_expr, int *size);
/**
 * @brief Makes the size of `array`, or the value of the `def` whose symbol is `def`, wait for
 *        the declarations: `expr` is computed then (resolve_pending_constants). With neither,
 *        the caller says what waits in the PendingConstant it gets (a variant, a `#define`).
 *        `start` is where `expr` starts when it was read before the declarations were
 *        registered: it may name one of them, so it is read again first; NULL when it was read
 *        after.
 */
struct PendingConstant *wait_for_constant(ParserContext *ctx, ASTNode *expr, Type *array,
                                          struct ZenSymbol *def, Token token, Lexer *start);
/**
 * @brief Declares the `#define` `name` as a constant of value `value`, unless the name is taken.
 */
void define_macro_constant(ParserContext *ctx, Token name, long long value);
/**
 * @brief Computes the constants that waited for the declarations, each in its module, in passes
 *        until no more can be (a `def` may name another that waits), and reports an array size
 *        that is still no constant.
 */
void resolve_pending_constants(ParserContext *ctx);
/**
 * @brief Gives the `def` whose symbol is `s` the integer value `val`, and the type `int` (or
 *        `i64` when it does not fit) if it has none.
 */
void set_def_value(struct ZenSymbol *s, long long val, ASTNode *value);
/**
 * @brief Appends `pending` to the impls and derives that wait for the declarations.
 */
void push_pending_declaration(ParserContext *ctx, PendingDeclaration *pending);
/**
 * @brief Reads the impls and makes the derives that waited for the declarations, in the order
 *        written, each in the module it was read in.
 */
void parse_pending_declarations(ParserContext *ctx);
/**
 * @brief Whether the struct or enum `type_name` derives `trait` with a derive not made yet.
 */
int derives_pending(ParserContext *ctx, const char *type_name, const char *trait);
/**
 * @brief Gives the instances copied before their template's body was read a copy of that body,
 *        and instantiates the generics the copies name.
 */
void copy_instance_bodies(ParserContext *ctx);

// stmt/ declarations
ASTNode *parse_match_after_keyword(ParserContext *ctx, Lexer *l, Token start_token);
ASTNode *parse_match(ParserContext *ctx, Lexer *l);
ASTNode *parse_loop(ParserContext *ctx, Lexer *l);
ASTNode *parse_defer(ParserContext *ctx, Lexer *l);
ASTNode *parse_asm(ParserContext *ctx, Lexer *l);
ASTNode *parse_if(ParserContext *ctx, Lexer *l);
ASTNode *parse_while(ParserContext *ctx, Lexer *l);
ASTNode *parse_for(ParserContext *ctx, Lexer *l);

// utils/ declarations
void audit_section_5(ParserContext *ctx, Scope *scope, const char *name, const char *link_name,
                     Token tok);
void instantiate_methods(ParserContext *ctx, GenericImplTemplate *it,
                         const char *mangled_struct_name, Type **args, int count);
const char *get_closest_type_hint(ParserContext *ctx, const char *name);
void add_instantiated_func(ParserContext *ctx, ASTNode *fn);
char *ast_to_string(ASTNode *node);
/** @brief Registers the struct or enum `node` under its C name `name` (find_struct_def). */
void register_named_type(ParserContext *ctx, const char *name, ASTNode *node);
/** @brief Records `c_name` as the C name of the local `name` declared at `site`. */
void record_local_c_name(ParserContext *ctx, const char *site, const char *name,
                         const char *c_name);
/**
 * @brief The C name the typechecker gave the local `name` declared at `site` (a declaration's
 *        token start); NULL when it keeps its own name.
 */
const char *local_c_name_at(ParserContext *ctx, const char *site, const char *name);
/** @brief Adds a copy of s to ctx->all_symbols, unless its declaration is already there. */
void register_in_all_symbols(ParserContext *ctx, ZenSymbol *s);

// core/ declarations
// Rejects a name `@derive` does not know, listing the ones it does.
void check_derivable_trait(Token t, const char *name);
ASTNode *generate_derive_impls(ParserContext *ctx, ASTNode *strct, char **traits, int count);
/**
 * @brief Registers the declaration `node` where later code looks it up: a struct, an enum, a
 *        function outside an impl, an impl and its methods, a type alias, a trait, or a global
 *        constant or variable. While the declarations are read it only notes it: reading one
 *        does not depend on the ones read before it (collect_pending_declarations).
 */
void collect_declaration(ParserContext *ctx, ASTNode *node);
/**
 * @brief Gives the file the names of the module `module_base` (the file `module_path`) it imports
 *        with `as *` (re_export_wildcard_symbols). While the declarations are read it only notes
 *        it: the module's declarations are not registered yet.
 */
void collect_wildcard_import(ParserContext *ctx, const char *module_base, const char *module_path);
/**
 * @brief Registers the variant `variant` of the enum `enum_node`: its value, and its constructor
 *        when it carries values.
 */
void collect_variant(ParserContext *ctx, ASTNode *enum_node, ASTNode *variant);
/**
 * @brief Registers the declarations read while the declarations were (PendingCollection), in the
 *        order read, each in its module: first in the round, before anything looks one up.
 */
void collect_pending_declarations(ParserContext *ctx);

// decl/ declarations
void replace_it_with_var(ASTNode *node, char *var_name);

// struct/ declarations
void load_std_module(ParserContext *ctx, const char *path);
void auto_import_std_mem(ParserContext *ctx);
Type *parse_type_obj(ParserContext *ctx, Lexer *l);

// expr/ declarations
ASTNode *parse_primary(ParserContext *ctx, Lexer *l);
OperatorKind binary_operator_of_token(Token t);
Precedence get_token_precedence(Token t);

#endif // PARSER_H
