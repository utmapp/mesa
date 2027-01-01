/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Helpers used by the DDI entry points emitted by gen/triton_ddi_gen.py.
 */
#ifndef TRITON_DDI_MACROS_H
#define TRITON_DDI_MACROS_H

#include <assert.h>

/* Generated conversions. */
#define CONVERT_DISPATCH(type, in_prefix, out_prefix, in_name, out_name)     \
    convert_##type(in_name, out_name)

/* Hand-written conversions between types which do not share a suffix. */
#define CONVERT_INDIRECT(in_type, out_type, in_name, out_name)               \
    convert_##in_type##_##out_type(in_name, out_name)

#define CONVERT(type, in_prefix, out_prefix, in_name, out_name)              \
    out_prefix##_##type out_name = { 0 };                                    \
    CONVERT_DISPATCH(type, in_prefix, out_prefix, in_name, &out_name)

#define CONVERT_MANY(type, in_prefix, out_prefix, in_name, out_name, count, max) \
    out_prefix##_##type out_name[max] = { 0 };                               \
    for (UINT i_ = 0; i_ < (count); i_++)                                    \
        CONVERT_DISPATCH(type, in_prefix, out_prefix, &(in_name)[i_],        \
                         &out_name[i_])

#define UNWRAP(type, handle) unwrap_##type(handle)

/* A NULL array with a count unbinds that many slots. */
#define UNWRAP_MANY(in_type, out_type, in_name, out_name, count, max)        \
    out_type *out_name[max] = { 0 };                                         \
    for (UINT i_ = 0; (in_name) && i_ < (count); i_++)                       \
        out_name[i_] = UNWRAP(out_type, (in_name)[i_])

#define INVOKE(type, handle, func, ...)                                      \
    type##_##func(UNWRAP(type, handle), ##__VA_ARGS__)

#endif /* TRITON_DDI_MACROS_H */
