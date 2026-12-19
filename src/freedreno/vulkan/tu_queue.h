/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 *
 * based in part on anv driver which is:
 * Copyright © 2015 Intel Corporation
 */

#ifndef TU_QUEUE_H
#define TU_QUEUE_H

#include "tu_common.h"

/* Draw contexts a KGSL queue can move past after GPU faults before the device
 * is lost.
 */
#define TU_KGSL_MAX_OLD_CONTEXTS 16

enum tu_queue_type
{
   TU_QUEUE_GFX,
   TU_QUEUE_SPARSE,
};

struct tu_queue
{
   struct vk_queue vk;

   struct tu_device *device;

   enum tu_queue_type type;
   uint32_t msm_queue_id;
   uint32_t priority;

   uint32_t sparse_queue_id;

   uint32_t sparse_syncobj, gfx_syncobj;
   uint64_t sparse_timepoint, gfx_timepoint;

   unsigned render_pass_idx;

   int fence;           /* timestamp/fence of the last queue submission */

   struct {
      uint32_t aux_queue_id;

      /* Faults are handled without losing the device: EPROTO is treated as
       * a notification and waits on an invalidated draw context complete.
       */
      bool fault_recovery;

      /* The current draw context ran sparse binds or traced submits, so it
       * is not replaced when it gets invalidated.
       */
      bool context_unrecoverable;

      /* Draw contexts replaced after being invalidated. They are destroyed
       * with the queue, so that their ids, which syncobjs may still
       * reference, are not reused in the meantime.
       */
      uint32_t old_context_count;
      uint32_t old_context_ids[TU_KGSL_MAX_OLD_CONTEXTS];
   } kgsl;
};
VK_DEFINE_HANDLE_CASTS(tu_queue, vk.base, VkQueue, VK_OBJECT_TYPE_QUEUE)

VkResult
tu_queue_init(struct tu_device *device,
              struct tu_queue *queue,
              enum tu_queue_type type,
              const VkQueueGlobalPriorityKHR global_priority,
              int idx,
              const VkDeviceQueueCreateInfo *create_info,
              struct tu_queue *shared_queue);

void
tu_queue_finish(struct tu_queue *queue);

#endif
