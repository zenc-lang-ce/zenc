// SPDX-License-Identifier: MIT
// The C of `embed "file" as T`: the file's bytes as an initializer of T.

#include "../parser/parser.h"
#include "codegen.h"
#include "codegen_internal.h"
#include <stdio.h>
#include <string.h>

// The C an embed writes spells its types in C.
static char *embed_c_type(ParserContext *ctx, Type *t)
{
    return type_to_c_string(t, ctx->config->misra_mode);
}

void handle_embed(ParserContext *ctx, ASTNode *node)
{
    Type *target_type = node->embed.as_type;
    const unsigned char *b = node->embed.bytes;
    long len = (long)node->embed.len;
    int use_cpp_stmt = (ctx->config->use_cpp && node->embed.in_function);

    // How the bytes are written, decided once: a string or a pointer to char (`const` or not) is
    // a string literal of them; a slice, an array and any other type, the elements of an
    // initializer. An array is a compound literal of its elements, whose value is a pointer.
    Type *slice_elem = slice_element(target_type);
    Type *array_elem = !slice_elem && target_type->kind == TYPE_ARRAY ? target_type->inner : NULL;
    int is_text = !slice_elem && !array_elem &&
                  (target_type->kind == TYPE_STRING ||
                   (target_type->kind == TYPE_POINTER && target_type->inner &&
                    target_type->inner->kind == TYPE_CHAR));
    int is_const_text = is_text && (target_type->is_const || (target_type->kind == TYPE_POINTER &&
                                                              target_type->inner->is_const));

    if (slice_elem)
    {
        char *slice_name = embed_c_type(ctx, target_type);
        char *inner_ts = embed_c_type(ctx, slice_elem);
        if (use_cpp_stmt)
        {
            EMIT(ctx, "({ static const %s __tmp[] = {", inner_ts);
        }
        else if (ctx->config->use_cpp)
        {
            EMIT(ctx, "(%s){(%s[]){", slice_name, inner_ts);
        }
        else
        {
            EMIT(ctx, "(%s){.data=(%s[]){", slice_name, inner_ts);
        }
        zfree(slice_name);
        zfree(inner_ts);
    }
    else if (array_elem)
    {
        char *inner_ts = embed_c_type(ctx, array_elem);
        if (use_cpp_stmt)
        {
            EMIT(ctx, "({ static const %s __tmp[] = {", inner_ts);
        }
        else
        {
            EMIT(ctx, "(%s[]){", inner_ts);
        }
        zfree(inner_ts);
    }
    else if (is_text)
    {
        EMIT(ctx, is_const_text ? "(const char*)\"" : "(char*)\"");
    }
    else
    {
        char *ts = embed_c_type(ctx, target_type);
        EMIT(ctx, "(%s){", ts);
        zfree(ts);
    }

    for (long i = 0; i < len; i++)
    {
        EMIT(ctx, is_text ? "\\x%02X" : "0x%02X,", b[i]);
    }

    if (is_text)
    {
        EMIT(ctx, "\"");
    }
    else if (slice_elem)
    {
        if (use_cpp_stmt)
        {
            char *ts = embed_c_type(ctx, target_type);
            if (ctx->config->use_cpp)
            {
                char *inner_ts = embed_c_type(ctx, slice_elem);
#if FF_COMPATIBILITY_0_5
                EMIT(ctx, "}; (%s){(%s*)__tmp, %ld, %ld}; })", ts, inner_ts, len, len);
#else
                EMIT(ctx, "}; (%s){(%s*)__tmp, %ld}; })", ts, inner_ts, len);
#endif
                zfree(inner_ts);
            }
            else
            {
#if FF_COMPATIBILITY_0_5
                EMIT(ctx, "}; (%s){.data=__tmp, .len=%ld, .cap=%ld}; })", ts, len, len);
#else
                EMIT(ctx, "}; (%s){.data=__tmp, .len=%ld}; })", ts, len);
#endif
            }
            zfree(ts);
        }
        else if (ctx->config->use_cpp)
        {
#if FF_COMPATIBILITY_0_5
            EMIT(ctx, "}, %ld, %ld}", len, len);
#else
            EMIT(ctx, "}, %ld}", len);
#endif
        }
        else
        {
#if FF_COMPATIBILITY_0_5
            EMIT(ctx, "},.len=%ld,.cap=%ld}", len, len);
#else
            EMIT(ctx, "},.len=%ld}", len);
#endif
        }
    }
    else if (array_elem && use_cpp_stmt)
    {
        char *inner_ts = embed_c_type(ctx, array_elem);
        EMIT(ctx, "}; (%s*)__tmp; })", inner_ts);
        zfree(inner_ts);
    }
    else
    {
        EMIT(ctx, "}");
    }
}
