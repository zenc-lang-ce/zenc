// SPDX-License-Identifier: MIT
#ifndef ZMAP_TYPES_H
#ifndef ZC_ALLOW_INTERNAL
#error "utils/zmap_types.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define ZMAP_TYPES_H

/**
 * @brief The compiler's hash map types.
 *
 * zmap.h generates every map type from one list, once, so they are all declared here, where
 * any part of the compiler can include them. A new map type is added to REGISTER_ZMAP_TYPES.
 */

#include "../arena.h"
#include <stdint.h>
#include <string.h>

// The maps allocate from the compiler's arena, which frees nothing.
#define ZMAP_MALLOC(sz) xmalloc(sz)
#define ZMAP_CALLOC(n, sz) xcalloc(n, sz)
#define ZMAP_FREE(p) ((void)(p))

static inline uint32_t zmap_hash_cstr(const char *k, uint32_t seed)
{
    // FNV-1a inline (avoids dependency on ZMAP_HASH_STR being defined yet)
    uint32_t hash = 2166136261u ^ seed;
    const uint8_t *data = (const uint8_t *)k;
    while (*data)
    {
        hash ^= *data++;
        hash *= 16777619;
    }
    return hash;
}
static inline int zmap_cmp_cstr(const char *a, const char *b)
{
    return strcmp(a, b);
}

struct Module;
struct SelectiveImport;
struct ImportedPlugin;
struct ZenSymbol;
struct FuncSig;
struct ASTNode;
struct SymbolUse;
struct CFunctionLocals;
struct MoveEntry;
struct EnumVariantReg;
struct Instantiation;
struct ProjectFile;

// A symbol by its identity, not its content: two declarations of one name are two keys.
static inline uint32_t zmap_hash_symbol(const struct ZenSymbol *k, uint32_t seed)
{
    uintptr_t v = (uintptr_t)k;
    return (uint32_t)(v ^ (v >> 32)) * 2654435761u ^ seed;
}
static inline int zmap_cmp_symbol(const struct ZenSymbol *a, const struct ZenSymbol *b)
{
    return a != b;
}

// A node by its identity.
static inline uint32_t zmap_hash_node(const struct ASTNode *k, uint32_t seed)
{
    uintptr_t v = (uintptr_t)k;
    return (uint32_t)(v ^ (v >> 32)) * 2654435761u ^ seed;
}

static inline int zmap_cmp_node(const struct ASTNode *a, const struct ASTNode *b)
{
    return a != b;
}

#define REGISTER_ZMAP_TYPES(X)                                                                     \
    X(const char *, struct Module *, ModMap)                                                       \
    X(const char *, struct SelectiveImport *, SelMap)                                              \
    X(const char *, const char *, FileSet)                                                         \
    X(const char *, struct ImportedPlugin *, PluginMap)                                            \
    X(const struct ZenSymbol *, struct ZenSymbol *, DeclSet)                                       \
    X(const char *, struct ZenSymbol *, SymbolByName)                                              \
    X(const char *, struct FuncSig *, FuncByName)                                                  \
    X(const char *, struct ASTNode *, DeclByName)                                                  \
    X(const char *, const char *, CNameByDecl)                                                     \
    X(const struct ZenSymbol *, struct SymbolUse *, UseBySymbol)                                   \
    X(const struct ASTNode *, struct CFunctionLocals *, LocalsByFunction)                          \
    X(const struct ASTNode *, struct ASTNode *, NodeSet)                                           \
    X(const char *, struct MoveEntry *, MoveEntryByName)                                           \
    X(const char *, struct EnumVariantReg *, VariantByName)                                        \
    X(const char *, struct Instantiation *, InstantiationByName)                                   \
    X(const char *, struct ProjectFile *, FileByPath)

#include "zmap.h"

/**
 * @brief The key of a name and what tells it from another of that name: "name", or the two
 * joined by the unit separator (0x1f), which no name or condition holds.
 *
 * Written in `small` when it fits there (a key that is only looked up); in the arena otherwise,
 * or when `small` is NULL (a key to keep).
 */
static inline char *name_pair_key(const char *name, const char *qualifier, char *small,
                                  size_t small_size)
{
    size_t name_len = strlen(name);
    size_t qualifier_len = qualifier ? strlen(qualifier) + 1 : 0;
    size_t size = name_len + qualifier_len + 1;
    char *key = small && size <= small_size ? small : (char *)xmalloc(size);
    memcpy(key, name, name_len);
    if (qualifier)
    {
        key[name_len] = '\x1f';
        memcpy(key + name_len + 1, qualifier, qualifier_len - 1);
    }
    key[size - 1] = '\0';
    return key;
}

/**
 * @brief Adds `name`, qualified by `qualifier`, to a set of names (a FileSet, zeroed or not).
 *
 * Two entries are one when their names are equal and their qualifiers are both NULL or equal,
 * as a `@cfg` condition distinguishes two definitions of a name.
 *
 * @return 1 if the entry is new, 0 if the set had it already.
 */
static inline int name_set_add(zmap_FileSet *set, const char *name, const char *qualifier)
{
    if (!set->hash_func)
    {
        *set = zmap_init(FileSet, zmap_hash_cstr, zmap_cmp_cstr);
    }
    // The key is looked up on the stack when it fits, and copied to the arena only to be added.
    char small[256];
    char *key = name_pair_key(name, qualifier, small, sizeof(small));
    if (zmap_get(set, key))
    {
        return 0;
    }
    if (key == small)
    {
        key = xstrdup(small);
    }
    zmap_put(set, key, key);
    return 1;
}

#endif
