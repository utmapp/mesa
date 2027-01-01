/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Validate the runtime callbacks required by each device at creation time.
 */

#ifndef TRITON_CALLBACKS_H
#define TRITON_CALLBACKS_H

#include <stddef.h>
#include <string.h>

struct triton_required_callback {
   size_t offset;
   const char *name;
};

#define TRITON_REQUIRED_CALLBACK(type, field) { offsetof(type, field), #field }

/* Return the first required slot with a NULL function pointer. */
static inline const char *
triton_missing_callback(const void *table,
                        const struct triton_required_callback *rows,
                        size_t count)
{
   for (size_t i = 0; i < count; i++) {
      void *fn;
      memcpy(&fn, (const char *)table + rows[i].offset, sizeof(fn));
      if (!fn)
         return rows[i].name;
   }
   return NULL;
}

#endif /* TRITON_CALLBACKS_H */
