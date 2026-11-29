/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The runtime callbacks a device needs, checked once when it is created.
 *
 * The runtime does not leave a callback NULL at random: one is NULL only
 * when the table is of an interface version older than the callback.  So
 * CreateDevice checks the tables it was given against the list of what the
 * driver calls and refuses the device with a log line; nothing after that
 * tests a callback.  With the versions the driver offers every row is
 * always there: the lists are a tripwire, and say what a port to an older
 * runtime would have to do without.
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

/* The name of the first row of `rows` whose slot in `table` is NULL, or
 * NULL when the table has them all. */
static inline const char *
tritonMissingCallback(const void *table,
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
