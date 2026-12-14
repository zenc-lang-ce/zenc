// SPDX-License-Identifier: MIT

/**
 * @file ast.h
 * @brief AST node types, Type system, type introspection helpers.
 */

#ifndef ZC_ALLOW_INTERNAL
#error "ast/ast.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef AST_H
#define AST_H

#include "token.h"
#include "../feature_flags.h"
#include "operators.h"
#include <stdlib.h>

typedef struct ParserContext ParserContext;

// Forward declarations.
struct ASTNode;
typedef struct ASTNode ASTNode;

// ** Formal Type System **
// Used for Generics, Type Inference, and robust pointer handling.

/**
 * @brief Kind of literal value.
 */
typedef enum
{
    LITERAL_INT = 0,        ///< Integer literal.
    LITERAL_FLOAT = 1,      ///< Floating point literal.
    LITERAL_STRING = 2,     ///< String literal.
    LITERAL_CHAR = 3,       ///< Character literal.
    LITERAL_RAW_STRING = 4, ///< Raw string literal.
    LITERAL_BOOL = 5,       ///< `true` or `false`; int_val is 1 or 0.
    LITERAL_NULL = 6 ///< `null`, the null pointer constant: `void*` where nothing else is expected.
} LiteralKind;

/**
 * @brief Formal type system kinds.
 */
typedef enum
{
    TYPE_VOID,   ///< `void` type.
    TYPE_BOOL,   ///< `bool` type.
    TYPE_CHAR,   ///< `char` type.
    TYPE_STRING, ///< `string` type.
    TYPE_U0,     ///< `u0` type.
    TYPE_I8,     ///< `i8` type.
    TYPE_U8,     ///< `u8` type.
    TYPE_I16,    ///< `i16` type.
    TYPE_U16,    ///< `u16` type.
    TYPE_I32,    ///< `i32` type.
    TYPE_U32,    ///< `u32` type.
    TYPE_I64,    ///< `i64` type.
    TYPE_U64,    ///< `u64` type.
    TYPE_I128,   ///< `i128` type.
    TYPE_U128,   ///< `u128` type.
    TYPE_F32,    ///< `f32` type.
    TYPE_F64,    ///< `f64` type.
    TYPE_USIZE,  ///< `usize` (pointer size unsigned).
    TYPE_ISIZE,  ///< `isize` (pointer size signed).
    TYPE_BYTE,   ///< `byte`.
    TYPE_RUNE,   ///< `rune`.
    // Portable C Types (FFI)
    TYPE_C_INT,       ///< `c_int` (int).
    TYPE_C_UINT,      ///< `c_uint` (unsigned int).
    TYPE_C_LONG,      ///< `c_long` (long).
    TYPE_C_ULONG,     ///< `c_ulong` (unsigned long).
    TYPE_C_LONGLONG,  ///< `c_longlong` (long long).
    TYPE_C_ULONGLONG, ///< `c_ulonglong` (unsigned long long).
    TYPE_C_SHORT,     ///< `c_short` (short).
    TYPE_C_USHORT,    ///< `c_ushort` (unsigned short).
    TYPE_C_CHAR,      ///< `c_char` (char).
    TYPE_C_UCHAR,     ///< `c_uchar` (unsigned char).

    TYPE_STRUCT,     ///< Struct type.
    TYPE_TUPLE,      ///< Tuple `(int, bool)`: its elements are `args`.
    TYPE_ENUM,       ///< Enum type.
    TYPE_POINTER,    ///< Pointer type (*).
    TYPE_ARRAY,      ///< Fixed size array [N].
    TYPE_VECTOR,     ///< SIMD vector type.
    TYPE_FUNCTION,   ///< Function pointer or reference.
    TYPE_GENERIC,    ///< Generic type parameter (T).
    TYPE_ALIAS,      ///< Opaque type alias.
    TYPE_BITINT,     ///< C23 _BitInt(N).
    TYPE_UBITINT,    ///< C23 unsigned _BitInt(N).
    TYPE_UNSAFE_ANY, ///< Internal unsafe ANY type for match bindings.
    TYPE_UNKNOWN     ///< Unknown/unresolved type.
} TypeKind;

/**
 * @brief Why a type is TYPE_UNKNOWN. Only one not worked out is a gap of the compiler: the others
 *        are accepted where a type is expected.
 */
typedef enum
{
    UNKNOWN_NOT_WORKED_OUT = 0, ///< The checker has not worked it out (a gap).
    UNKNOWN_REPORTED,           ///< Its expression already gave an error: nothing more to say.
    UNKNOWN_FROM_C,             ///< It comes from C, whose declaration zc does not read.
} UnknownOrigin;

/**
 * @brief Represents a formal type in the type system.
 */
typedef struct Type
{
    TypeKind kind;          ///< The kind of type.
    int lifetime_depth;     ///< Nesting depth of this type's lifetime (0 = static, >0 = local).
    char *name;             ///< Name of the type (for STRUCT, GENERIC, ENUM).
    struct Type *inner;     ///< Inner type (for POINTER, ARRAY).
    struct Type **args;     ///< Generic arguments, a function's parameters, a tuple's elements.
    int count;              ///< Count of args.
    int is_const;           ///< 1 if const-qualified.
    int is_explicit_struct; ///< 1 if defined with "struct" keyword explicitly.
    int is_union;           ///< With is_explicit_struct: the keyword is "union" (a C union tag).
    int is_raw;             // Raw function pointer (fn*)
    char *c_typedef_name;   ///< The C typedef a header names this type with (`time_t` for a long):
                            ///< C writes it, everything else sees the kind.
    int array_size;         ///< Size for fixed-size arrays. For TYPE_BITINT, this is the bit width.
    struct
    {
        int has_drop;      ///< 1 if type implements Drop trait (RAII).
        int declares_drop; ///< 1 if the type has an `impl Drop` of its own (has_drop is also
                           ///< set by fields that need dropping): its glue calls its `drop`.
        int has_iterable;  ///< 1 if type implements Iterable trait.
    } traits;
    union
    {
        int is_varargs;  ///< 1 if function type is variadic.
        int is_restrict; ///< 1 if pointer is restrict-qualified.
        struct
        {
            int is_opaque_alias;
            char *alias_defined_in_file;
        } alias;
        UnknownOrigin unknown_origin; ///< For TYPE_UNKNOWN.
    };
} Type;

// ** AST Node Types **
/**
 * @brief AST Node Types.
 */
typedef enum
{
    NODE_ROOT,                ///< Root of the AST.
    NODE_FUNCTION,            ///< Function definition.
    NODE_BLOCK,               ///< Code block { ... }.
    NODE_RETURN,              ///< Return statement.
    NODE_VAR_DECL,            ///< Variable declaration.
    NODE_CONST,               ///< Constant definition.
    NODE_TYPE_ALIAS,          ///< Type alias (typedef).
    NODE_IF,                  ///< If statement.
    NODE_WHILE,               ///< While loop.
    NODE_FOR,                 ///< For loop.
    NODE_FOR_RANGE,           ///< For-range loop (iterator).
    NODE_FOR_EACH,            ///< `for x in items`: over a collection, lowered by lower.
    NODE_LOOP,                ///< Infinite loop.
    NODE_BREAK,               ///< Break statement.
    NODE_CONTINUE,            ///< Continue statement.
    NODE_MATCH,               ///< Match statement.
    NODE_MATCH_CASE,          ///< Case within match.
    NODE_EXPR_BINARY,         ///< Binary expression (a + b).
    NODE_EXPR_UNARY,          ///< Unary expression (!a).
    NODE_EXPR_LITERAL,        ///< Literal value.
    NODE_EXPR_VAR,            ///< Variable reference.
    NODE_EXPR_CALL,           ///< Function call.
    NODE_EXPR_MEMBER,         ///< Member access (a.b).
    NODE_EXPR_INDEX,          ///< Array index (a[b]).
    NODE_EXPR_CAST,           ///< Type cast.
    NODE_EXPR_SIZEOF,         ///< Sizeof expression.
    NODE_EXPR_STRUCT_INIT,    ///< Struct initializer.
    NODE_FIELD_INIT,          ///< Field of a struct initializer (var_decl: name, init_expr).
    NODE_EXPR_ARRAY_LITERAL,  ///< Array literal.
    NODE_EXPR_TUPLE_LITERAL,  ///< Tuple literal.
    NODE_EXPR_SLICE,          ///< Slice operation.
    NODE_STRUCT,              ///< Struct definition.
    NODE_FIELD,               ///< Struct field.
    NODE_ENUM,                ///< Enum definition.
    NODE_ENUM_VARIANT,        ///< Enum variant.
    NODE_TRAIT,               ///< Trait definition.
    NODE_IMPL,                ///< Impl block.
    NODE_IMPL_TRAIT,          ///< Trait implementation.
    NODE_INCLUDE,             ///< Include directive.
    NODE_LINK,                ///< Link directive (@link("path")).
    NODE_RAW_STMT,            ///< Raw statement (transpiler bypass).
    NODE_TEST,                ///< Test block.
    NODE_ASSERT,              ///< Assert statement.
    NODE_EXPECT,              ///< Expect statement (non-fatal assert).
    NODE_DEFER,               ///< Defer statement.
    NODE_DESTRUCT_VAR,        ///< Destructuring declaration.
    NODE_TERNARY,             ///< Ternary expression (?:).
    NODE_ASM,                 ///< Assembly block.
    NODE_LAMBDA,              ///< Lambda function.
    NODE_PLUGIN,              ///< Plugin invocation.
    NODE_GOTO,                ///< Goto statement.
    NODE_LABEL,               ///< Label.
    NODE_TYPEOF,              ///< Typeof operator.
    NODE_TRY,                 ///< Try statement (error handling).
    NODE_REFLECTION,          ///< Reflection info.
    NODE_REPL_PRINT,          ///< Implicit print (REPL).
    NODE_CUDA_LAUNCH,         ///< CUDA kernel launch (<<<...>>>).
    NODE_VA_START,            ///< va_start intrinsic.
    NODE_VA_END,              ///< va_end intrinsic.
    NODE_VA_COPY,             ///< va_copy intrinsic.
    NODE_VA_ARG,              ///< va_arg intrinsic.
    NODE_PREPROC_DIRECTIVE,   ///< C-style preprocessor directive (#define, etc).
    NODE_IMPORT,              ///< Import statement (recursive).
    NODE_COMPTIME,            ///< Comptime block (interpreted at compile time).
    NODE_AST_COMMENT,         ///< Comment node.
    NODE_EXPR_FSTRING,        ///< Interpolated string f"..." (a list of NODE_FSTRING_PART).
    NODE_FSTRING_PART,        ///< Piece of an f-string: literal text or a `{expr[:fmt]}`.
    NODE_ERRONEOUS,           ///< Error sentinel (safe no-op node).
    NODE_IMPLICIT_CONVERSION, ///< The typechecker's conversion of `expr` to the node's type_info,
                              ///< which C makes implicitly: `expr` keeps the type it has.
    NODE_EMBED                ///< `embed "file" as T`: the bytes of a file, as a value of T.
} NodeType;

// ** AST Node Structure **
typedef struct Attribute
{
    char *name;
    char **args;
    int count;
    struct Attribute *next;
} Attribute;

/**
 * @brief A name as the source writes it, optionally qualified: `Variant`,
 *        `Enum::Variant`, `Type::method`. Codegen builds its C name.
 */
typedef struct QualifiedName
{
    char *scope; ///< `Enum` or `Type`; NULL if the name is not qualified.
    char *name;  ///< `Variant` or `method`.
} QualifiedName;

/**
 * @brief The member `member` of the type `owner`: `Color::Red` is the variant `Red` of the
 *        enum `Color`.
 */
typedef struct TypeMember
{
    Type *owner;  ///< The type the member belongs to: `Color`, `Option<int>`.
    char *member; ///< `Red`, `Some`.
    Token token;  ///< Where the member is written, for the language server; zeroed if nowhere.
} TypeMember;

/**
 * @brief An instance of a generic function, `f<int>`: the function and the types its
 *        parameters take. Its C name is computed from them.
 */
typedef struct FunctionInstance
{
    char *name;  ///< The generic function: `f`, or `Type__method` for a generic method.
    Type **args; ///< One type per generic parameter: `int`.
    int count;
} FunctionInstance;

/** A method as the typechecker resolves it: its function and the type that declares it. */
typedef struct MethodRef
{
    struct FuncSig *sig; ///< NULL until resolved.
    const char *owner;   ///< The receiver's type, or a struct it mixes in.
} MethodRef;

/** How a `for x in items` walks `items`, as the typechecker tells. */
typedef enum
{
    FOR_EACH_UNRESOLVED, ///< Not told: the type of `items` is unknown or generic.
    FOR_EACH_ELEMENTS,   ///< An array or a slice: by the index of each element.
    FOR_EACH_ITERATOR,   ///< `iterator()`, then `next()` until `is_none()`, `unwrap()` each.
} ForEachForm;

/** How a `for x in items` walks `items` (for_each_walk): the typechecker tells, lower writes it. */
typedef struct ForEachWalk
{
    ForEachForm form;
    Type *element_type; ///< The type of `x`: the element, or a pointer to it.
    // FOR_EACH_ITERATOR: `items.iterator()` (`iter_ref()` by address), `next()` on what it gives,
    // `is_none()` and `unwrap()` on what that gives.
    MethodRef iterator;
    MethodRef next;
    MethodRef is_none;
    MethodRef unwrap;
} ForEachWalk;

/** The kind of one alternative of a match case. */
typedef enum
{
    PATTERN_WILDCARD, ///< `_`.
    PATTERN_NAME,     ///< A name: a variant (`Variant`, `Enum::Variant`) or a constant (`MAX`).
    PATTERN_LITERAL,  ///< A number, char or string literal, as written.
    PATTERN_RANGE     ///< `start..end` or `start..=end`.
} PatternKind;

/** One alternative of a match case: `A || B` is a list of two. */
typedef struct MatchPattern
{
    PatternKind kind;
    QualifiedName name;   ///< PATTERN_NAME: the name; its scope by the name the type is declared
                          ///< under (`base__Shape` for `m::Shape`, see type_declaration_name).
    Token name_token;     ///< PATTERN_NAME: where the name is written, for the language server.
    Token scope_token;    ///< PATTERN_NAME: where the last part of its scope is (`Color` of
                          ///< `Color::Red`).
    TypeMember variant;   ///< PATTERN_NAME: the enum variant it names, which the typechecker
                          ///< resolves (match_pattern_variant); no member for a constant.
    ASTNode *value;       ///< PATTERN_LITERAL: the value (`5`, `-1`, `'a'`, `"text"`).
    ASTNode *range_start; ///< PATTERN_RANGE: the start.
    ASTNode *range_end;   ///< PATTERN_RANGE: the end.
    int is_inclusive;     ///< PATTERN_RANGE: `..=` rather than `..`.
    struct MatchPattern *next;
} MatchPattern;

struct ASTNode
{
    NodeType kind;
    ASTNode *next;
    int line;          // Source line number for debugging.
    char *doc_comment; // Attached documentation comment.

    // Type information.
    Type *type_info; // Formal type object (for inference/generics).
    Token token;
    Token definition_token; // For LSP: Location where the symbol used in this
                            // node was defined.
    char *cfg_condition;    // C preprocessor condition from @cfg
    char *link_name;        // Optional override for external C name

    union
    {
        struct
        {
            ASTNode *children;
        } root;

        struct
        {
            char *name; // As the program writes it (`push`, `helper`); function_c_name gives C's.
            char **generic_params; // `T`, `U` of `fn f<T, U>`; NULL when not generic.
            int generic_param_count;
            ASTNode *body;
            Type **arg_types;
            ASTNode **default_values; // Default value of each parameter, NULL where it has none.
            char **param_names;       // Explicit parameter names.
            Token *param_tokens;      // Where each name is written (NULL for trait prototypes).
            int count;
            Type *ret_type_info;
            int is_varargs;
            int is_inline;
            int required; // @required: warn if return value is discarded.
            // GCC attributes
            int noinline;    // @noinline
            int constructor; // @constructor
            int destructor;  // @destructor
            int unused;      // @unused
            int weak;        // @weak
            int is_export;   // @export (visibility default).
            int cold;        // @cold
            int hot;         // @hot
            int noreturn;    // @noreturn
            int pure;        // @pure
            char *section;   // @section("name")
            int is_comptime; // @comptime function
            int is_extern;   // extern fn (C linkage in C++ mode)
            // CUDA qualifiers
            int cuda_global; // @global -> __global__
            int cuda_device; // @device -> __device__
            int cuda_host;   // @host -> __host__

            char **c_type_overrides; // @ctype("...") per parameter
            int elide_from_idx;      // Index of parameter for lifetime elision (-1 if none)
            // An instance of a generic: whether its return type and each parameter are written
            // as a type parameter (`-> T`, `val: T`), whatever type T takes. 0 and NULL else.
            int ret_is_type_param;
            char *arg_is_type_param;
            // A method: whether its body keeps the value given to each parameter in `self`
            // (`self.f = val`), as the typechecker reads it once (keeps_in_receiver). NULL until
            // read; `keeps_being_read` while the body is read.
            char *keeps_in_receiver;
            int keeps_being_read;

            Attribute *attributes; // Custom attributes

            // Declaration context (to parse a deferred body)
            char *module_prefix; // C prefix of the declaring module (NULL if none)
            // `name` is the name the module writes; its C name has the module's prefix
            // (function_c_name), as module_prefixed_name decided when it was declared.
            int is_module_prefixed;
            Type *impl_target;      // Type of the enclosing impl block (NULL for free function)
            int is_method;          // Declared in an impl or a trait (`get` of `Point__get`)
            const char *trait_name; // The trait an `impl Trait for T` method implements (`Show`
                                    // of `Point__Show__show`); NULL in an inherent impl
            Type **instance_args;   // An instance of a generic function: the types its generic
            int instance_arg_count; // parameters take (`int` of `id__int32_t`); 0 otherwise
            char *written_name;     // As programs write it when `name` has a module prefix:
                                    // `geo::helper` for `_geo__helper`
            const char *filename;   // Source file that declares the function
        } func;

        struct
        {
            ASTNode *statements;
        } block;

        struct
        {
            ASTNode *value;
        } ret;

        struct
        {
            char *name; // As the program writes it; variable_c_name gives C's.
            ASTNode *init_expr;
            Type *type_info;
            int is_static;
            int is_thread_local;
            int is_export;
            char *module_prefix; // C prefix of the module that declares a global (NULL if none)
            // Whether the C name of a global is `name` with the module's prefix
            // (variable_c_name), as module_prefixed_name decided when it was declared.
            int is_module_prefixed;
        } var_decl;

        struct
        {
            char *name;
            Type *payload;
            int payload_count; ///< Values the variant carries; several make a tuple payload.
            int tag_id;
            int value_pending; ///< Its value waits for a constant: `tag_id` is not it yet.
        } variant;

        struct
        {
            char *name;
            char *written_name;     // As programs write it, when `name` has a module prefix.
            char *module_prefix;    // C prefix of the declaring module (NULL if none)
            int is_module_prefixed; // As the struct's: see declared_type_c_name.
            ASTNode *variants;
            int is_template;
            char **generic_params; // `T` of `enum Option<T>` (an enum declares one at most).
            int generic_param_count;
            int is_export;
            char *written_link_name; ///< Its @link_name as written, which names its constructors.
            int variants_collected;  ///< Its variants were registered as they were read.
        } enm;

        struct
        {
            char *alias; // The aliased type is the node's type_info.
            int is_opaque;
            char *defined_in_file;
            int is_export;
        } type_alias;

        struct
        {
            ASTNode *condition;
            ASTNode *then_body;
            ASTNode *else_body;
        } if_stmt;

        struct
        {
            ASTNode *condition;
            ASTNode *body;
            char *loop_label;
        } while_stmt;

        struct
        {
            ASTNode *init;
            ASTNode *condition;
            ASTNode *step;
            ASTNode *body;
            char *loop_label;
        } for_stmt;

        struct
        {
            char *var_name;
            Token var_token; ///< Where the loop variable is written: its declaration.
            ASTNode *start;
            ASTNode *end;
            ASTNode *step; ///< `2` or `-1` of `step 2`; NULL without `step` (one at a time).
            int is_inclusive;
            ASTNode *body;
            char *loop_label;
            char *index_name;  ///< `i` of `for i, x in a..b` (counts the turns), or NULL.
            Token index_token; ///< Where the index is written: its declaration.
        } for_range;

        // `for x in items`, `for x in &items`, `for i, x in items`. The parser reads it; the
        // typechecker tells how it walks `items` and with which methods; lower writes the loop.
        struct
        {
            char *var_name;
            Token var_token;   ///< Where the variable is written: its declaration.
            char *index_name;  ///< `i` of `for i, x in items`, or NULL.
            Token index_token; ///< Where the index is written: its declaration.
            ASTNode *iterable; ///< `items`, without the `&` of `for x in &items`.
            int by_address;    ///< `for x in &items`: `x` points to each element.
            ASTNode *body;
            char *loop_label;
            ForEachWalk walk; ///< Set by the typechecker.
        } for_each;

        struct
        {
            ASTNode *body;
            char *loop_label;
        } loop_stmt;

        struct
        {
            ASTNode *expr;
            ASTNode *cases;
        } match_stmt;

        struct
        {
            MatchPattern *patterns; ///< The alternatives of the case, as written.
            char **binding_names;   // Multiple bindings
            int binding_count;      // Count
            int *binding_refs;      // Ref flags per binding
            Token *binding_tokens;  ///< Where each binding is named.
            int is_destructuring;
            ASTNode *guard;
            ASTNode *body;
            int is_default;
        } match_case;

        struct
        {
            OperatorKind op;
            ASTNode *left;
            ASTNode *right;
        } binary;

        struct
        {
            OperatorKind op;
            ASTNode *operand;
            int owns_temp; ///< `&_rval` of a temporary that the enclosing call must drop.
            int temp_id;   ///< While emitting that call: 1 + id of the named temporary.
        } unary;

        struct
        {
            LiteralKind kind;
            /// Written without a suffix (`15`, `0.5`): its type comes from where it is used.
            /// Also a `def` without a type, folded into a literal.
            int is_untyped;
            unsigned long long int_val;
            double float_val;
            char *string_val;
        } literal;

        struct
        {
            char *name;
            char *suggestion;
            struct ZenSymbol *symbol;
            TypeMember variant;        ///< An enum variant: its enum and its name.
            FunctionInstance instance; ///< An instance of a generic function: `f<int>`.
            /// `Vec<T>` in `Vec<T>::new` inside a template: the instance whose `member` this
            /// names. The copy for an instance of the template renames it from this type.
            Type *owner;
            char *member;
            /// Where a path writes its last segment (`sta` of `Cpu6502::sta`, `of` of
            /// `Id::of(1)`), for the language server: the node's token is where the path starts.
            /// TOKEN_UNKNOWN for a plain name.
            Token member_token;
        } var_ref;

        struct
        {
            ASTNode *callee;
            ASTNode *args;
            char **arg_names;
            int count;
            // For a call the typechecker made from other syntax (`v[i]` with a `get` method), the
            // expression as the program writes it. Not a child: it shares its parts with the call.
            ASTNode *written;
            // The function a call of a name (`f(x)`) calls, as the typechecker resolved it.
            struct FuncSig *function;
        } call;

        struct
        {
            ASTNode *target;
            char *field;
            int is_pointer_access;
            // A method, as the typechecker resolves it (find_method_call_target): its function
            // and the type that declares it (the receiver's, or a struct it mixes in). NULL for a
            // field.
            struct FuncSig *method;
            const char *method_owner;
        } member;

        struct
        {
            ASTNode *array;
            ASTNode *index;
            ASTNode *extra_indices; // Linked list of additional indices (for v[i, j, k])
            int index_count;        // Total index count (1 for v[i], 2 for v[i,j], etc.)
        } index;

        struct
        {
            ASTNode *array;
            ASTNode *start;
            ASTNode *end;
        } slice;

        struct
        {
            ASTNode *expr; // The target type is the node's type_info.
        } cast;

        struct
        {
            ASTNode *expr; // Converted to the node's type_info; it keeps its own type.
        } conversion;

        struct
        {
            char *path;           ///< The file, as written.
            unsigned char *bytes; ///< Its contents, read when the program is parsed.
            size_t len;
            Type *as_type;   ///< The type written after `as`, or `[char]` without one. The
                             ///< node's type_info is what the value is: a pointer to the
                             ///< elements for an array.
            int in_function; ///< Written in a function body, not in a global's initializer.
        } embed;

        struct
        {
            char *struct_name;
            ASTNode *fields;
        } struct_init;

        struct
        {
            ASTNode *elements;
            int count;
        } array_literal;

        struct
        {
            ASTNode *elements;
            int count;
        } tuple_literal;

        struct
        {
            char *name;
            char *written_name;  // As programs write it when `name` has a module prefix:
                                 // `math::Vector` for `_math__Vector`.
            char *module_prefix; // C prefix of the declaring module (NULL if none)
            // `name` is the name the module writes; its C name has the module's prefix
            // (declared_type_c_name), as module_prefixed_name decided when it was declared.
            int is_module_prefixed;
            ASTNode *fields;
            int is_template;
            char **generic_params;   // Array of generic parameter names (for example, ["K", "V"])
            int generic_param_count; // Number of generic parameters
            int is_union;
            int is_packed;         // @packed attribute.
            int align;             // @align(N) attribute, 0 = default.
            int is_incomplete;     // Forward declaration (prototype)
            int is_export;         // @export attribute
            Attribute *attributes; // Custom attributes
            char **used_structs;   // Names of structs used/mixed-in
            int used_struct_count;
            int is_opaque;
            char *defined_in_file; // File where the struct is defined (for privacy check)
            char *crepr_c_type;    // @crepr("C.kind") - use C type instead of redefining
        } strct;

        struct
        {
            char *name; // The field's type is the node's type_info.
            int bit_width;
            // The field this one copies when the struct mixes it in with `use`; NULL when the
            // struct declares it. The copy keeps that field's token.
            ASTNode *mixed_in_from;
        } field;

        struct
        {
            char *name;
            ASTNode *methods;
            char **generic_params;
            int generic_param_count;
        } trait;

        struct
        {
            Type *target;       // the type the methods belong to; type_impl_name gives their prefix
            Token target_token; // Where the target's name is written (`Point` of `impl Point`).
            ASTNode *methods;
            char *generic_param; // `T` of `impl Box<T>`: the impl is a template; NULL if none.
        } impl;

        struct
        {
            char *trait_name;
            Type *target;       // the type the methods belong to; type_impl_name gives their prefix
            Token trait_token;  // Where the trait's name is written (`Show` of `impl Show for`).
            Token target_token; // Where the target's name is written.
            ASTNode *methods;
            char *generic_param; // `T` of `for Box<T>`; NULL if the target is written without it.
            // The trait's declaration, as the typechecker resolves it; NULL for one the program
            // does not declare.
            ASTNode *trait;
        } impl_trait;

        struct
        {
            char *path;
            int is_system;
        } include;

        struct
        {
            char *path;
        } link;

        struct
        {
            char *content;
        } raw_stmt;

        struct
        {
            char *name;
            ASTNode *body;

            // Declaration context
            char *module_prefix;  // C prefix of the declaring module
            const char *filename; // Source file that declares the test
            int number; ///< Its place among the tests of its file: its C name (test_c_name).
        } test_stmt;

        struct
        {
            ASTNode *condition;
            char *message;
            ASTNode *message_fstring; ///< The message when it interpolates (message is NULL).
        } assert_stmt;

        struct
        {
            ASTNode *stmt;
        } defer_stmt;

        struct
        {
            char *plugin_name;
            char *body;
            int start_line;
            int start_col;
            int end_line;
            int end_col;
        } plugin_stmt;

        struct
        {
            char **names;
            Type **type_infos; // Explicit types (NULL entries if inferred)
            int count;
            ASTNode *init_expr;
            int is_struct_destruct;
            char *struct_name;  // "Point" (or NULL if unchecked/inferred).
            char **field_names; // NULL if same as 'names', otherwise mapped.
            // A struct's: where each field and each name is written. In `Point{x}` the two are
            // the same token, in `Point{x: a}` they are not.
            Token *field_tokens;
            Token *name_tokens;
            int is_guard;
            char *guard_variant; // "Some", "Ok".
            ASTNode *else_block;
        } destruct;

        struct
        {
            ASTNode *cond;
            ASTNode *true_expr;
            ASTNode *false_expr;
        } ternary;

        struct
        {
            char *code;
            int is_volatile;
            int register_size; // The register size to use of 32/64/128 bits
            char **outputs;
            int *output_is_inout; // `inout(x)`: read and written (`+r`); `out(x)`: written (`=r`).
            char **inputs;
            char **clobbers;
            int output_count;
            int input_count;
            int clobber_count;
        } asm_stmt;

        struct
        {
            char *path;
            ASTNode *module_root;
        } import_stmt;

        struct
        {
            char **param_names;  // Parameter and return types: type_info->args and ->inner.
            Token *param_tokens; // Where each name is written.
            ASTNode *body;
            int count;
            /// The function, test or global whose code holds it, which names it in C
            /// (lambda_c_name); NULL until codegen names it (name_lambdas).
            ASTNode *owner;
            int number; ///< Its place among the lambdas of `owner`, in source order.
            int is_expression;
            int is_bare; // 1 if should be emitted without void* ctx (for fn*)
            char **captured_vars;
            Type **captured_types_info; // NULL where the parser found no type.
            int capture_count;
            int *capture_modes;
            int default_capture_mode;
            char **explicit_captures;
            int *explicit_capture_modes;
            int explicit_capture_count;
        } lambda;

        struct
        {
            ASTNode *expr;
            Type *target_type_info;
            int is_type;
        } size_of;

        struct
        {
            char *label_name;
            ASTNode *goto_expr;
        } goto_stmt;

        struct
        {
            char *label_name;
        } label_stmt;

        struct
        {
            char *target_label;
        } break_stmt;

        struct
        {
            char *target_label;
        } continue_stmt;

        struct
        {
            ASTNode *expr;
        } try_stmt;

        struct
        {
            int kind; // 0=type_name, 1=fields.
            Type *target_type;
        } reflection;

        struct
        {
            ASTNode *expr;
        } repl_print;

        struct
        {
            ASTNode *parts; ///< NODE_FSTRING_PART list, in source order.
        } fstring;

        struct
        {
            char *text;        ///< Literal text, braces unescaped (NULL for a `{expr}`).
            ASTNode *expr;     ///< The interpolated expression (NULL for text).
            char *fmt;         ///< printf conversion written after ':' (`.2f`), or NULL.
            Type *symbol_type; ///< Type of `expr` found by name when it has no type_info.
        } fstring_part;

        struct
        {
            ASTNode *call;       // The kernel call (NODE_EXPR_CALL)
            ASTNode *grid;       // Grid dimensions expression
            ASTNode *block;      // Block dimensions expression
            ASTNode *shared_mem; // Optional shared memory size (NULL = default)
            ASTNode *stream;     // Optional CUDA stream (NULL = default)
        } cuda_launch;

        struct
        {
            ASTNode *ap;
            ASTNode *last_arg;
        } va_start_args;

        struct
        {
            ASTNode *ap;
        } va_end_args;

        struct
        {
            ASTNode *dest;
            ASTNode *src;
        } va_copy_args;

        struct
        {
            ASTNode *ap;
            Type *type_info;
        } va_arg_val;

        struct
        {
            char *content;
        } comment;

        struct
        {
            ASTNode *body;      ///< The comptime block body (parsed statements).
            ASTNode *generated; ///< Generated AST nodes (from yield() output).
            int in_block;       ///< Inside a function body: the output is statements.
        } comptime;
    };
};

ASTNode *ast_create(NodeType type);
void ast_free(ASTNode *node);

/// Most child fields a node kind has (NODE_CUDA_LAUNCH has 5).
#define AST_MAX_CHILDREN 8

/**
 * @brief Where the children of a node are stored.
 *
 * Each slot is the address of a child field of the node; the field holds the
 * head of a list linked by `next`, or NULL. Through a slot a walker can read
 * the child (`*slot`) or replace it (`*slot = other`).
 */
typedef struct
{
    ASTNode **slots[AST_MAX_CHILDREN];
    int count;
} ASTChildren;

/**
 * @brief The child fields of a node, in source order.
 *
 * Not included: the tree of an imported module (`import_stmt.module_root`,
 * shared between importers; walk it yourself with a visited set), the array
 * `func.default_values`, and the pieces of an f-string (`fstring.parts`): a walker that
 * needs their expressions reads them itself (see find_var_refs and lsp_walk_node).
 * For NODE_COMPTIME, both `body` (the code written) and `generated` (the code
 * it produced).
 */
ASTChildren ast_children(ASTNode *node);

/**
 * @brief The name of a node kind, as the tree backends print it ("BINARY",
 * "VAR_DECL"...).
 *
 * Every NodeType has one: a new kind fails to compile until it is named here.
 */
const char *ast_kind_name(NodeType kind);

Type *type_new(TypeKind kind);
/**
 * @brief A TYPE_UNKNOWN that says why it is unknown.
 */
Type *type_new_unknown(UnknownOrigin origin);
/**
 * @brief Why the type `t` of an expression is unknown: no type is one not worked out. For a type
 *        that is known, UNKNOWN_NOT_WORKED_OUT too: ask only of an unknown one.
 */
UnknownOrigin unknown_origin(Type *t);
/**
 * @brief Whether the type `t` of an expression is known: not NULL nor TYPE_UNKNOWN. A check that
 *        asks what kind of type a value has skips one that is not: it comes from C, its
 *        expression already gave an error, or check_compatibility reports it.
 */
int type_is_known(Type *t);
/**
 * @brief The unknown type of an expression made of operands of types `a` and `b`, either of which
 *        may be NULL: reported if one of them was, from C if one comes from C.
 */
Type *type_new_unknown_of(Type *a, Type *b);
Type *type_new_ptr(Type *inner);
Type *type_new_array(Type *inner, int size);
Type *type_new_tuple(Type **elements, int count);
/** @brief The instance `tpl<args>` of a generic struct or enum. */
Type *type_new_instance(const char *tpl, Type **args, int count);
/** @brief The enum declared as `name`. */
Type *type_new_enum(const char *name);
/**
 * @brief The name the definition of a struct, enum, alias or trait type is registered under,
 * which its C name and its methods' C names build on: for a generic instance, the mangled name
 * (`Vec__int32_t`), computed from its template and arguments; for one that still names a generic
 * parameter (`Vec<T>` inside the template), the template's.
 */
char *type_def_name(Type *t);

/**
 * @brief The name a program's identifier takes in the generated code: `name` itself, or
 * `name__zc` when it is a keyword of C, or of C++ when `cpp` is set (`class`, `new`). A C++
 * keyword is a valid name in C, and can be the name of a C declaration (a field `class`).
 */
const char *c_safe_name(const char *name, int cpp);

/**
 * @brief Whether `t` is an instance of the generic `tpl` (`Option<int>` of "Option").
 */
int type_is_instance_of(Type *t, const char *tpl);

/**
 * @brief The name the methods of an `impl` on `t` are registered under (`Point__len`): its
 * type_def_name for a struct, an enum or an opaque alias, and the spelling of a C name for
 * any other type (`uint32_t` for `impl Meters` with `alias Meters = u32`).
 */
char *type_impl_name(Type *t);
// Whether the type `t` is known in full: it names no generic parameter and no type still
// unknown, at any depth (`Vec<T>*` and a function type with an unknown parameter are not).
int type_is_concrete(Type *t);
/** @brief Whether `t` is the generic parameter `param` (`T`). */
int type_is_generic_param(Type *t, const char *param);
/** @brief Whether `t` names the generic parameter `param` anywhere: `T`, `T*`, `Vec<T>`. */
int type_names_param(Type *t, const char *param);
/** @brief Whether `t` is `part` or holds it anywhere (as `inner` or among its `args`). */
int type_refers_to(Type *t, Type *part);
/** @brief The element type of a slice, `[T]` or `Slice<T>`; NULL if `t` is not one. */
Type *slice_element(Type *t);
/** @brief `t` if it is a tuple, or the tuple it points to; else NULL. */
Type *tuple_of(Type *t);
/** @brief Whether `t` is a closure that owns its context (freed by its `drop`), not a raw `fn*`. */
int is_owning_closure(Type *t);
/** @brief The type of the element `field` (`0` or `v0`) of `tuple`, or NULL. */
Type *tuple_element_type(Type *tuple, const char *field);
/**
 * @brief The type a function returning `ret` returns in C: a fixed-size array is returned as a
 * tuple of one element holding it (C cannot return an array), anything else as it is.
 */
Type *function_result_type(Type *ret);
Type *type_clone(Type *t);
int type_eq(Type *a, Type *b);
int is_integer_type(Type *t);
int is_incomplete_type(struct ParserContext *ctx, Type *t);
int is_unsigned_type(Type *t);
Type *resolve_alias(Type *t);
/**
 * @brief `t` as the code of `file` sees it: an alias is the type it names, and so is an opaque
 *        alias in the file that defines it. Anywhere else an opaque alias is a type of its own.
 */
Type *type_seen_from(Type *t, const char *file);
/** @brief Whether `t`, after aliases, is a character: `char`, `c_char` or `c_uchar`. */
int is_char_type(Type *t);
int integer_type_width(Type *t);
Type *common_integer_type(Type *a, Type *b);
/**
 * @brief The type of an operation on two integer operands: the other operand's for an integer
 * literal without a suffix (`b & 15` with a u8 `b` is a u8), common_integer_type otherwise.
 */
Type *integer_operation_type(struct ASTNode *left, struct ASTNode *right);
int is_signed_type(Type *t);
int is_boolean_type(Type *t);
int is_float_type(Type *t);
/**
 * @brief The bits of the significand of the float type `t` (24 in an `f32`, 53 in an `f64`):
 * every integer whose magnitude fits in them is exact in `t`.
 */
int float_significand_bits(Type *t);

/**
 * @brief The characters a string literal stands for, as a new string: a raw literal's text as
 *        it is, any other with its escapes (`\n`, `\x41`...) decoded.
 */
char *string_literal_text(ASTNode *literal);

/**
 * @brief Whether `node` is a string literal, plain or raw.
 */
int is_string_literal(ASTNode *node);

/**
 * @brief The expression as the program writes it: `node` without the implicit conversions the
 *        typechecker wrapped it in (NODE_IMPLICIT_CONVERSION). For questions about its form
 *        ("is it the literal 0?"); its type is the converted one's.
 */
ASTNode *written_expr(ASTNode *node);

/**
 * @brief Turns `node` into an empty node of kind `kind`, in place, and returns what it was, in a
 *        node of its own (outside any list). Whoever points at `node` then points at the new
 *        node, which keeps the place in the list, the position and the type: the way to wrap a
 *        node (the old one becomes a child) or to elaborate it (the old one is kept as written).
 */
ASTNode *ast_turn_into(ASTNode *node, NodeType kind);

/**
 * @brief The value a branch of an `if` used as a value gives: the last statement of its block,
 *        or the branch itself when it is not a block. NULL for an empty block or no branch.
 */
ASTNode *branch_value(ASTNode *body);

/**
 * @brief Whether `t` is a pointer: a `T*`, or a `string`, which is a `char*`.
 */
int is_pointer_type(Type *t);

/**
 * @brief What the pointer `t` points to: the `T` of a `T*`, `char` for a `string`. NULL for
 *        anything else.
 */
Type *pointee_of(Type *t);
/**
 * @brief Whether the float type `float_type` holds every value of the integer type `integer_type`
 * exactly: the integer's magnitude fits in the float's significand (24 bits in an `f32`, 53 in an
 * `f64`). An integer of unknown width counts as held.
 */
int float_holds_integer_type(Type *float_type, Type *integer_type);
/** @brief Whether the float type `float_type` holds the integer `value` exactly. */
int float_holds_integer(Type *float_type, long long value);
int is_composite_expression(ASTNode *node);
/**
 * @brief Whether `node` is `let _ = <value>`, which declares nothing: it evaluates the value and
 *        drops it at once if it needs dropping.
 */
int is_discard(ASTNode *node);

/**
 * @brief Whether the range loop `node` (`for i in a..b step s`) counts down: its step is written
 *        negated (`step -1`). It ends when its variable reaches `b` from above.
 */
int for_range_counts_down(ASTNode *node);
/**
 * @brief The spelling of a type inside a C name (`Vec__int32_t`, `Tuple__int32_t__bool`):
 * primitives by their C name, structs and enums by the name the program gives them. The names
 * of instances and tuples are built from it.
 */
char *type_mangle_spelling(Type *t);
char *type_to_string(Type *t);
/**
 * @brief How programs write the struct or enum `name` when it is not its name (`math::Vector`
 * for `_math__Vector`), or NULL to write `name`.
 */
typedef const char *(*WrittenNameLookup)(void *context, const char *name);
/**
 * @brief A type as the program writes it, for diagnostics and the editor: `Vec<Vec<f64>>`,
 * `(int, bool)`, and a struct or enum by what `lookup` gives. type_to_string spells instances
 * and tuples by their C name, as the compiler identifies them; this is never a name to look
 * up. The parser's zen_c_type_spelling passes the lookup.
 */
char *type_to_zen_c_string_with(Type *t, WrittenNameLookup lookup, void *context);
char *type_to_c_string(Type *t, int misra_mode);
/**
 * @brief The C name of the struct or enum `name` (its @link_name), or NULL to write `name`.
 */
typedef const char *(*CNameLookup)(void *context, const char *name);
/**
 * @brief type_to_c_string, asking `lookup` for the C name of each struct and enum.
 */
char *type_to_c_string_with(Type *t, int misra_mode, CNameLookup lookup, void *context);
/**
 * @brief The C declaration of `declarator` (a name, a declarator such as `buf[]`, or "" for the
 *        type alone) with type `t`: `int32_t x`, `int32_t (*fs[2])(int32_t)`, `int32_t (*)[3]`.
 */
char *type_to_c_declaration_with(Type *t, const char *declarator, int misra_mode,
                                 CNameLookup lookup, void *context);
Type *get_inner_type(Type *t);
/**
 * @brief The C name of the function `fn`, from its written name (`name`): a method's
 *        (method_c_name), or its name with its module's prefix when it has one (`geo__helper`
 *        for `helper`); an instance of a generic function adds its type arguments
 *        (`id__int32_t`, `Vec__int32_t__map__double`). The one rule for every function.
 */
char *function_c_name(struct ASTNode *fn);
/**
 * @brief The C name of the `let` or `def` `decl`, from its written name: with its module's
 *        prefix for a global of a module (`geo__count` for `count`), the name itself otherwise.
 *        Symbols are registered by it.
 */
char *variable_c_name(struct ASTNode *decl);
/**
 * @brief The C name of the method `fn`: its owner's (impl_target, the instance's type in an
 *        instance), its trait's if it implements one, and its written name (`Vec__int32_t__push`,
 *        `Point__Show__show`). NULL when `fn` is no method.
 */
char *method_c_name(struct ASTNode *fn);
/**
 * @brief The C name of the struct or enum `decl`: its name, with its module's prefix when it has
 *        one (`geo__Point` for `Point`). A template or an instance has its C name as its name.
 */
char *declared_type_c_name(struct ASTNode *decl);
/**
 * @brief `expr` dereferenced down to one level of pointer: `pp`, a `P**`, becomes `*pp`, a `P*`.
 * `.` reaches a field or a method through every level of pointer, as the field and method
 * lookup do (resolve_struct_name_from_type). Returns `expr` itself when it is not a pointer to
 * a pointer.
 */
ASTNode *deref_to_one_pointer(ASTNode *expr);

#endif
