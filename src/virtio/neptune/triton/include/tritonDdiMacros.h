/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The macros the generated DDI entry points are written in
 * (gen/triton_ddi_gen.py).  An entry point is a list of conversions of its
 * arguments followed by one call into the host API:
 *
 *   CONVERT       a DDI structure into the API's, by a generated or
 *                 hand-written convert_<TYPE>()
 *   CONVERT_MANY  the same for an array of `count`, at most `max`
 *   UNWRAP        a DDI handle into the object behind it, by a generated
 *                 unwrap_<type>()
 *   UNWRAP_MANY   the same for an array of `count`, at most `max`
 *   INVOKE        the call, on the object a handle unwraps to
 *
 * The arrays are on the stack, `max` long: the generated code clamps a count
 * to its `max` before either macro, and passes the clamped count on.  A call
 * whose start slot and count run past the slot range is asserted and dropped
 * (in release builds too); the host checks slot ranges as well.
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
