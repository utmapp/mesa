/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * See npt_recorder.h.
 */

#include "npt_recorder.h"

#include <stdlib.h>
#include <string.h>

#include "npt_common.h"
#include "npt_device.h"
#include "npt_renderer.h"
#include "npt_ring.h"

#include "neptune-protocol/npt_protocol_transport.h"

/* A piece of a recording: a window of shared memory with commands in it,
 * end to end.  [emitted, used) is what the ring has no reference to yet. */
struct npt_recorder_chunk {
   struct list_head head;
   struct npt_renderer_shmem *shmem;
   uint32_t offset;
   uint32_t size;
   uint32_t used;
   uint32_t emitted;
   /* The ring's position after the last reference to this chunk: the host
    * reads the chunk no later than its head gets there. */
   uint32_t ref_seqno;
   /* A window of the pool's blobs, or memory of its own for one command
    * larger than a chunk. */
   bool own_shmem;
};

/* A blob of the pool and the chunks it was cut into. */
struct npt_recorder_blob {
   struct list_head head;
   struct npt_renderer_shmem *shmem;
   struct npt_recorder_chunk *chunks;
};

struct npt_recorder {
   struct npt_device *dev;
   /* The recording, in order. */
   struct list_head chunks;
   bool emitted_any;
   bool failed;
};

static struct npt_recorder_chunk *
chunk_alloc(struct npt_device *dev, uint32_t need)
{
   struct npt_recorder_chunk *c = NULL;

   mtx_lock(&dev->recorder_mutex);
   /* What the host has read comes back first: the oldest references are at
    * the front. */
   while (!list_is_empty(&dev->recorder_retired)) {
      struct npt_recorder_chunk *r = list_first_entry(
         &dev->recorder_retired, struct npt_recorder_chunk, head);
      if (!npt_ring_seqno_passed(dev->ring, r->ref_seqno))
         break;
      list_del(&r->head);
      if (r->own_shmem) {
         npt_renderer_shmem_unref(dev->renderer, r->shmem);
         free(r);
      } else {
         list_add(&r->head, &dev->recorder_free);
      }
   }
   if (need <= NPT_RECORDER_CHUNK_SIZE && !list_is_empty(&dev->recorder_free)) {
      c = list_first_entry(&dev->recorder_free, struct npt_recorder_chunk,
                           head);
      list_del(&c->head);
   }
   mtx_unlock(&dev->recorder_mutex);

   if (c) {
      c->used = c->emitted = 0;
      return c;
   }

   if (need > NPT_RECORDER_CHUNK_SIZE) {
      /* One command, memory of its own. */
      const size_t size = ((size_t)need + NPT_RECORDER_CHUNK_SIZE - 1) &
                          ~((size_t)NPT_RECORDER_CHUNK_SIZE - 1);
      c = calloc(1, sizeof(*c));
      if (!c)
         return NULL;
      c->shmem = npt_renderer_shmem_create(dev->renderer, size);
      if (!c->shmem) {
         free(c);
         return NULL;
      }
      c->size = (uint32_t)size;
      c->own_shmem = true;
      return c;
   }

   /* The pool grows by a blob, cut into chunks; the blobs live as long as
    * the device. */
   struct npt_renderer_shmem *blob =
      npt_renderer_shmem_create(dev->renderer, NPT_RECORDER_BLOB_SIZE);
   if (!blob)
      return NULL;
   const uint32_t count = NPT_RECORDER_BLOB_SIZE / NPT_RECORDER_CHUNK_SIZE;
   struct npt_recorder_chunk *cut = calloc(count, sizeof(*cut));
   struct npt_recorder_blob *b = malloc(sizeof(*b));
   if (!cut || !b) {
      free(cut);
      free(b);
      npt_renderer_shmem_unref(dev->renderer, blob);
      return NULL;
   }
   b->shmem = blob;
   b->chunks = cut;
   mtx_lock(&dev->recorder_mutex);
   list_addtail(&b->head, &dev->recorder_blobs);
   /* The first chunk is the caller's, the others the pool's. */
   for (uint32_t i = 0; i < count; i++) {
      cut[i].shmem = blob;
      cut[i].offset = i * NPT_RECORDER_CHUNK_SIZE;
      cut[i].size = NPT_RECORDER_CHUNK_SIZE;
      if (i)
         list_addtail(&cut[i].head, &dev->recorder_free);
   }
   mtx_unlock(&dev->recorder_mutex);
   return &cut[0];
}

/* A chunk leaves a recording: back to the pool at once when the ring has no
 * reference to it, otherwise when the ring has read past the last one.  The
 * retired chunks are kept in the order of their last references, which is
 * not the order lists release them in (a list executed long ago may be
 * reset late), so that chunk_alloc stops at the first one still read. */
static void
chunk_release(struct npt_device *dev, struct npt_recorder_chunk *c)
{
   mtx_lock(&dev->recorder_mutex);
   if (c->emitted) {
      /* Mostly the latest: looked for from the back. */
      struct list_head *after = &dev->recorder_retired;
      list_for_each_entry_rev(struct npt_recorder_chunk, r,
                              &dev->recorder_retired, head) {
         if ((int32_t)(c->ref_seqno - r->ref_seqno) >= 0) {
            after = &r->head;
            break;
         }
      }
      list_add(&c->head, after);
   } else if (!c->own_shmem)
      list_add(&c->head, &dev->recorder_free);
   mtx_unlock(&dev->recorder_mutex);
   if (!c->emitted && c->own_shmem) {
      npt_renderer_shmem_unref(dev->renderer, c->shmem);
      free(c);
   }
}

struct npt_ring *
npt_recorder_create(struct npt_device *dev)
{
   if (!dev || !dev->ring || !npt_renderer_queued(dev->renderer))
      return NULL;
   struct npt_ring *ring = calloc(1, sizeof(*ring));
   struct npt_recorder *rec = calloc(1, sizeof(*rec));
   if (!ring || !rec) {
      free(ring);
      free(rec);
      return NULL;
   }
   rec->dev = dev;
   list_inithead(&rec->chunks);
   /* Nothing of a ring but what says whose it is: every entry point which
    * may be given one looks at `recorder` first. */
   ring->id = dev->ring->id;
   ring->renderer = dev->renderer;
   ring->device = dev;
   list_inithead(&ring->instance_head);
   ring->recorder = rec;
   return ring;
}

static void
recorder_drop(struct npt_recorder *rec)
{
   list_for_each_entry_safe(struct npt_recorder_chunk, c, &rec->chunks, head) {
      list_del(&c->head);
      chunk_release(rec->dev, c);
   }
   rec->emitted_any = false;
   rec->failed = false;
}

void
npt_recorder_destroy(struct npt_ring *recorder)
{
   if (!recorder || !recorder->recorder)
      return;
   recorder_drop(recorder->recorder);
   free(recorder->recorder);
   free(recorder);
}

void
npt_recorder_begin(struct npt_ring *recorder)
{
   struct npt_recorder *rec = recorder->recorder;
   /* The host has the beginning of the last recording (a command with a
    * reply made it necessary): it gets the end too, the list's Close with
    * it, before the Reset this recording starts with. */
   if (rec->emitted_any)
      npt_recorder_hand_over(recorder);
   recorder_drop(rec);
}

bool
npt_recorder_failed(const struct npt_ring *recorder)
{
   return recorder->recorder->failed;
}

bool
npt_recorder_append(struct npt_ring *recorder, const void *data, uint32_t size)
{
   struct npt_recorder *rec = recorder->recorder;
   if (rec->failed || !size)
      return false;

   struct npt_recorder_chunk *c =
      list_is_empty(&rec->chunks)
         ? NULL
         : list_last_entry(&rec->chunks, struct npt_recorder_chunk, head);
   if (!c || c->size - c->used < size) {
      c = chunk_alloc(rec->dev, size);
      if (!c) {
         npt_log("recorder: no memory for a %u byte command; the recording "
                 "is lost", size);
         rec->failed = true;
         return false;
      }
      list_addtail(&c->head, &rec->chunks);
   }
   /* End to end, as on the ring: a command says its own size. */
   memcpy((uint8_t *)c->shmem->mmap_ptr + c->offset + c->used, data, size);
   c->used += size;
   return true;
}

void
npt_recorder_hand_over(struct npt_ring *recorder)
{
   struct npt_recorder *rec = recorder->recorder;
   struct npt_ring *ring = rec->dev->ring;
   if (rec->failed) {
      /* The host would run the list's previous recording, or the empty one
       * it was created with, in place of this one. */
      npt_log("recorder: a list whose recording was lost is handed over; "
              "the device is lost");
      npt_device_set_lost(rec->dev);
      return;
   }

   list_for_each_entry(struct npt_recorder_chunk, c, &rec->chunks, head) {
      if (c->emitted == c->used)
         continue;
      /* The reference names the memory's resource id. */
      npt_ring_ensure_shmem_visible(ring, c->shmem);

      struct npt_cmd_execute_command_stream cmd;
      memset(&cmd, 0, sizeof(cmd));
      cmd.header.cmd_type =
         NPT_TRANSPORT_CMD_TYPE(NPT_TRANSPORT_SUBGROUP_RESOURCE,
                                NPT_TRANSPORT_RESOURCE_EXECUTE_CMD_STREAM);
      cmd.header.cmd_size = sizeof(cmd);
      cmd.res_id = c->shmem->res_id;
      cmd.offset = c->offset + c->emitted;
      cmd.size = c->used - c->emitted;
      uint32_t seqno = 0;
      if (!npt_ring_submit_raw_seqno(ring, &cmd, sizeof(cmd), &seqno)) {
         /* A lost ring: nothing of the recording will run. */
         rec->failed = true;
         return;
      }
      c->emitted = c->used;
      c->ref_seqno = seqno;
      rec->emitted_any = true;
   }
}

struct npt_ring *
npt_recorder_wire_ring(struct npt_ring *ring)
{
   return ring && ring->recorder ? ring->recorder->dev->ring : ring;
}

void
npt_recorder_pool_fini(struct npt_device *dev)
{
   /* The ring is gone: nothing reads any chunk. */
   list_for_each_entry_safe(struct npt_recorder_chunk, c,
                            &dev->recorder_retired, head) {
      list_del(&c->head);
      if (c->own_shmem) {
         npt_renderer_shmem_unref(dev->renderer, c->shmem);
         free(c);
      }
   }
   list_inithead(&dev->recorder_free);
   list_for_each_entry_safe(struct npt_recorder_blob, b, &dev->recorder_blobs,
                            head) {
      list_del(&b->head);
      npt_renderer_shmem_unref(dev->renderer, b->shmem);
      free(b->chunks);
      free(b);
   }
   mtx_destroy(&dev->recorder_mutex);
}
