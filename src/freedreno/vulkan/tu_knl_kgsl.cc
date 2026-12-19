/*
 * Copyright © 2020 Google, Inc.
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-heap.h>
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define __user
#include "ion/ion.h"
#include "ion/ion_4.19.h"
#include "msm_kgsl.h"

#include "util/libsync.h"
#include "util/os_file.h"
#include "util/os_misc.h"
#include "util/timespec.h"
#include "util/u_debug.h"
#include "util/u_vector.h"
#include "vk_util.h"

#include "tu_cmd_buffer.h"
#include "tu_cs.h"
#include "tu_device.h"
#include "tu_dynamic_rendering.h"
#include "tu_knl.h"
#include "tu_queue.h"
#include "tu_rmv.h"

/* ION_HEAP(ION_SYSTEM_HEAP_ID) */
#define KGSL_ION_SYSTEM_HEAP_MASK (1u << 25)


static int
safe_ioctl(int fd, unsigned long request, void *arg)
{
   int ret;

   do {
      ret = ioctl(fd, request, arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));

   return ret;
}

static int
kgsl_drawctxt_create_ioctl(int fd,
                           uint32_t *id)
{
   struct kgsl_drawctxt_create req = {
      .flags = KGSL_CONTEXT_SAVE_GMEM |
              KGSL_CONTEXT_NO_GMEM_ALLOC |
              KGSL_CONTEXT_PREAMBLE,
   };
   int ret = safe_ioctl(fd, IOCTL_KGSL_DRAWCTXT_CREATE, &req);

   if (!ret) {
      /* Sentinel value, returned valid ID should be non-zero. */
      assert(req.drawctxt_id != 0);
      *id = req.drawctxt_id;
   }
   return ret;
}

static int
kgsl_drawctxt_destroy_ioctl(int fd,
                            uint32_t id)
{
   assert(id != 0);
   struct kgsl_drawctxt_destroy req = {
      .drawctxt_id = id,
   };
   return safe_ioctl(fd, IOCTL_KGSL_DRAWCTXT_DESTROY, &req);
}

static int
kgsl_timeline_create_ioctl(int fd,
                           uint64_t initial_value,
                           uint32_t *id)
{
   struct kgsl_timeline_create req = { .seqno = initial_value };
   int ret = safe_ioctl(fd, IOCTL_KGSL_TIMELINE_CREATE, &req);

   if (!ret) {
      /* Sentinel value, returned valid ID should be non-zero. */
      assert(req.id != 0);
      *id = req.id;
   }
   return ret;
}

static int
kgsl_timeline_destroy_ioctl(int fd,
                            uint32_t id)
{
   /* Sentinel value, valid ID should be non-zero. */
   assert(id != 0);
   return safe_ioctl(fd, IOCTL_KGSL_TIMELINE_DESTROY, &id);
}

static int
kgsl_timeline_signal_ioctl(int fd,
                           struct kgsl_timeline_val *timeline_vals,
                           uint32_t count)
{
   struct kgsl_timeline_signal req = {
      .timelines = (uint64_t)(uintptr_t) timeline_vals,
      .count = count,
      .timelines_size = sizeof(struct kgsl_timeline_val)
   };

   return safe_ioctl(fd, IOCTL_KGSL_TIMELINE_SIGNAL, &req);
}

static int
kgsl_timeline_wait_ioctl(int fd,
                         uint64_t abs_timeout_ns,
                         struct kgsl_timeline_val *timeline_vals,
                         uint32_t count,
                         uint32_t flags)
{
   struct kgsl_timeline_wait req = {
      .timelines = (uint64_t)(uintptr_t) timeline_vals,
      .count = count,
      .timelines_size = sizeof(struct kgsl_timeline_val),
      .flags = flags
   };

   /* KGSL treats tv_sec >= KTIME_SEC_MAX as forever and otherwise converts
    * the timeout with msecs_to_jiffies(), which takes an unsigned int: a
    * finite timeout of 2^32 ms (~49.7 days) or more wraps, and one that
    * wraps to 0 becomes a poll that fails with EBUSY at once. Send every
    * such wait as forever (tv_sec = INT64_MAX, tv_nsec = 0).
    */
   uint64_t now = os_time_get_nano();
   uint64_t rel = abs_timeout_ns > now ? abs_timeout_ns - now : 0;
   if (abs_timeout_ns >= INT64_MAX || rel / 1000000ull >= UINT32_MAX) {
      req.tv_sec = INT64_MAX;
      req.tv_nsec = 0;
   } else {
      req.tv_sec = rel / 1000000000ull;
      req.tv_nsec = rel % 1000000000ull;
   }

   return ioctl(fd, IOCTL_KGSL_TIMELINE_WAIT, &req);
}

static int
kgsl_timeline_query_ioctl(int fd,
                          uint32_t id,
                          uint64_t *value)
{
   struct kgsl_timeline_val req = { .timeline = id };
   int ret = safe_ioctl(fd, IOCTL_KGSL_TIMELINE_QUERY, &req);

   if (!ret)
      *value = req.seqno;
   return ret;
}

/* Fault recovery is limited to A6XX and A8XX with the default syncobj sync
 * implementation. With KGSL timelines a fault still loses the device.
 */
static bool
kgsl_fault_recovery_supported(struct tu_device *dev)
{
   const struct tu_physical_device *pdev = dev->physical_device;
   return pdev->kgsl_sync_impl_type == TU_KGSL_SYNC_IMPL_TYPE_SYNCOBJ &&
          (pdev->info->chip == A6XX || pdev->info->chip == A8XX);
}

static int
kgsl_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
{
   queue->kgsl.fault_recovery = kgsl_fault_recovery_supported(dev);
   queue->kgsl.context_unrecoverable = false;
   queue->kgsl.old_context_count = 0;

   int ret = kgsl_drawctxt_create_ioctl(dev->physical_device->local_fd, &queue->msm_queue_id);
   if (ret)
      goto fail;

   if (dev->physical_device->kgsl_sync_impl_type == TU_KGSL_SYNC_IMPL_TYPE_TIMELINE) {
      ret = kgsl_drawctxt_create_ioctl(dev->physical_device->local_fd, &queue->kgsl.aux_queue_id);
      if (ret)
         goto fail;
   }

   return 0;

fail:
   if (queue->msm_queue_id)
      kgsl_drawctxt_destroy_ioctl(dev->physical_device->local_fd, queue->msm_queue_id);
   if (queue->kgsl.aux_queue_id)
      kgsl_drawctxt_destroy_ioctl(dev->physical_device->local_fd, queue->kgsl.aux_queue_id);
   return ret;
}

static void
kgsl_submitqueue_close(struct tu_device *dev, struct tu_queue *queue)
{
   for (uint32_t i = 0; i < queue->kgsl.old_context_count; i++)
      kgsl_drawctxt_destroy_ioctl(dev->physical_device->local_fd,
                                  queue->kgsl.old_context_ids[i]);
   if (queue->msm_queue_id)
      kgsl_drawctxt_destroy_ioctl(dev->physical_device->local_fd, queue->msm_queue_id);
   if (queue->kgsl.aux_queue_id)
      kgsl_drawctxt_destroy_ioctl(dev->physical_device->local_fd, queue->kgsl.aux_queue_id);
}

static void kgsl_bo_finish(struct tu_device *dev, struct tu_bo *bo);

static VkResult
bo_init_new_dmaheap(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size,
                uint64_t align, enum tu_bo_alloc_flags flags)
{
   struct dma_heap_allocation_data alloc = {
      .len = size,
      .fd_flags = O_RDWR | O_CLOEXEC,
   };

   int ret;
   ret = safe_ioctl(dev->physical_device->kgsl_dma_fd, DMA_HEAP_IOCTL_ALLOC,
                    &alloc);

   if (ret) {
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "DMA_HEAP_IOCTL_ALLOC failed (%s)", strerror(errno));
   }

   /* tu_bo_init_dmabuf() only borrows the fd: it keeps a dup of its own in
    * bo->shared_fd, which is what kgsl_bo_finish() closes. That is correct for
    * an imported dma-buf, whose fd belongs to the caller, but here the fd is
    * ours and nobody else will ever drop it. Leaking it keeps the dma-buf
    * alive after the BO is destroyed, so the memory is never reclaimed.
    */
   VkResult result =
      tu_bo_init_dmabuf(dev, out_bo, -1, align, TU_BO_ALLOC_NO_FLAGS, alloc.fd);
   close(alloc.fd);

   return result;
}

static VkResult
bo_init_new_ion(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size,
                uint64_t align, enum tu_bo_alloc_flags flags)
{
   struct ion_new_allocation_data alloc = {
      .len = size,
      .heap_id_mask = KGSL_ION_SYSTEM_HEAP_MASK,
      .flags = 0,
      .fd = -1,
   };

   int ret;
   ret = safe_ioctl(dev->physical_device->kgsl_dma_fd, ION_IOC_NEW_ALLOC, &alloc);
   if (ret) {
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "ION_IOC_NEW_ALLOC failed (%s)", strerror(errno));
   }

   /* See bo_init_new_dmaheap(): the fd is ours to close. */
   VkResult result =
      tu_bo_init_dmabuf(dev, out_bo, -1, align, TU_BO_ALLOC_NO_FLAGS, alloc.fd);
   close(alloc.fd);

   return result;
}

static VkResult
bo_init_new_ion_legacy(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size,
                       uint64_t align, enum tu_bo_alloc_flags flags)
{
   struct ion_allocation_data alloc = {
      .len = size,
      .align = 4096,
      .heap_id_mask = KGSL_ION_SYSTEM_HEAP_MASK,
      .flags = 0,
      .handle = -1,
   };

   int ret;
   ret = safe_ioctl(dev->physical_device->kgsl_dma_fd, ION_IOC_ALLOC, &alloc);
   if (ret) {
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "ION_IOC_ALLOC failed (%s)", strerror(errno));
   }

   struct ion_fd_data share = {
      .handle = alloc.handle,
      .fd = -1,
   };

   ret = safe_ioctl(dev->physical_device->kgsl_dma_fd, ION_IOC_SHARE, &share);
   if (ret) {
      struct ion_handle_data free = {
         .handle = alloc.handle,
      };
      safe_ioctl(dev->physical_device->kgsl_dma_fd, ION_IOC_FREE, &free);

      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "ION_IOC_SHARE failed (%s)", strerror(errno));
   }

   struct ion_handle_data free = {
      .handle = alloc.handle,
   };
   ret = safe_ioctl(dev->physical_device->kgsl_dma_fd, ION_IOC_FREE, &free);
   if (ret) {
      close(share.fd);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "ION_IOC_FREE failed (%s)", strerror(errno));
   }

   /* See bo_init_new_dmaheap(): the fd is ours to close. */
   VkResult result =
      tu_bo_init_dmabuf(dev, out_bo, -1, align, TU_BO_ALLOC_NO_FLAGS, share.fd);
   close(share.fd);

   return result;
}

static VkResult
kgsl_bo_user_map(struct tu_device *dev, struct tu_bo *bo, uint64_t client_iova)
{
   uint64_t offset = bo->gem_handle << 12;
   /* KGSL may free the GPU VA of a destroyed BO asynchronously, and without MAP_FIXED_NOREPLACE,
    * it then silently places the BO elsewhere. With MAP_FIXED_NOREPLACE, KGSL flushes pending frees
    * and retries instead. Kernels older than 4.17 ignore the flag and treat client_iova as a hint.
    */
   int flags = MAP_SHARED | (client_iova ? MAP_FIXED_NOREPLACE : 0);
   void *map = mmap(reinterpret_cast<void *>(client_iova), bo->size, PROT_READ | PROT_WRITE,
                    flags, dev->physical_device->local_fd, offset);
   if (map == MAP_FAILED) {
      int err = errno;
      kgsl_bo_finish(dev, bo);

      if (client_iova && err == EEXIST) {
         return vk_errorf(dev, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
                          "mmap could not map the given address");
      }

      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "mmap failed (%s)", strerror(err));
   }

   if (client_iova && reinterpret_cast<uint64_t>(map) != client_iova) {
      munmap(map, bo->size);
      kgsl_bo_finish(dev, bo);

      return vk_errorf(dev, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
                       "mmap could not map the given address");
   }

   bo->map = map;
   bo->iova = reinterpret_cast<uint64_t>(map);

   /* Because we're using SVM, the CPU mapping and GPU mapping are the same
    * and the CPU mapping must stay fixed for the lifetime of the BO.
    */
   bo->never_unmap = true;

   return VK_SUCCESS;
}

static VkResult
kgsl_sparse_vma_map(struct tu_device *dev,
                    struct tu_sparse_vma *vma,
                    struct tu_bo *bo, uint64_t bo_offset)
{
   struct kgsl_gpumem_bind_range range = {
      .child_offset = bo_offset,
      .target_offset = 0,
      .length = vma->kgsl.virtual_bo->size,
      .child_id = bo->gem_handle,
      .op = KGSL_GPUMEM_RANGE_OP_BIND,
   };

   struct kgsl_gpumem_bind_ranges req = {
      .ranges = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&range)),
      .ranges_nents = 1,
      .ranges_size = sizeof(range),
      .id = vma->kgsl.virtual_bo->gem_handle,
      .flags = 0,
   };

   int ret;

   ret = safe_ioctl(dev->physical_device->local_fd,
                    IOCTL_KGSL_GPUMEM_BIND_RANGES, &req);
   if (ret) {
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "GPUMEM_BIND_RANGES failed (%s)", strerror(errno));
   }

   return VK_SUCCESS;
}

static uint32_t
kgsl_align_flag(uint64_t align)
{
   if (align > os_page_size) {
      /* kgsl treats the alignment as a hint and will round it down, but
       * at least with current behavior, a 64K alignment and 1 MB alignment
       * are respected.
       */
      if (align <= (1 << 16)) { /* 64K */
         return 16 << KGSL_MEMALIGN_SHIFT;
      } else {
         assert(align <= (1 << 20)); /* 1 MB */
         return 20 << KGSL_MEMALIGN_SHIFT;
      }
   }

   return 0;
}

/* On A8XX, freeing IB memory with a plain GPUMEM_FREE_ID has been reported
 * to hang the GPU in some games. Fetching IBs through a virtual BO alias whose
 * range is unbound before the memory is freed avoids that. Opt-in through
 * TU_DEBUG=ibalias or the tu_ib_alias driconf option.
 */
static bool
kgsl_bo_needs_alias(struct tu_device *dev, enum tu_bo_alloc_flags flags)
{
   return (TU_DEBUG_START(IB_ALIAS) ||
           dev->instance->drirc.misc.ib_alias) &&
          !TU_DEBUG_START(NO_IB_ALIAS) &&
          (flags & TU_BO_ALLOC_NO_32B_ROLLOVER) &&
          dev->physical_device->has_sparse &&
          dev->physical_device->info->chip >= A8XX;
}

static void
kgsl_free_id(int fd, uint32_t id)
{
   struct kgsl_gpumem_free_id req = {
      .id = id,
   };
   safe_ioctl(fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req);
}

static bool
kgsl_range_crosses_4gb(uint64_t iova, uint64_t size)
{
   return (iova >> 32) != ((iova + size - 1) >> 32);
}

static VkResult
kgsl_bo_create_alias(struct tu_device *dev, struct tu_bo *bo)
{
   int fd = dev->physical_device->local_fd;

   /* The alias is aligned to its own size, up to 1 MB, rather than to the
    * alignment the BO was allocated with.
    */
   uint64_t align = util_next_power_of_two64(MAX2(MIN2(bo->size, 1 << 20), 1));

   struct kgsl_gpuobj_alloc alloc = {
      .size = bo->size,
      .flags = KGSL_MEMFLAGS_VBO | KGSL_MEMFLAGS_VBO_NO_MAP_ZERO |
               kgsl_align_flag(align),
   };

   struct kgsl_gpumem_get_info info;

   /* The BO was allocated with NO_32B_ROLLOVER, so its alias must not
    * straddle a 4 GB boundary either. If the first alias does, retry once
    * in the 32-bit range.
    */
   for (unsigned attempt = 0;; attempt++) {
      if (safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_ALLOC, &alloc)) {
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "GPUOBJ_ALLOC failed (%s)", strerror(errno));
      }

      info = (struct kgsl_gpumem_get_info) {
         .id = alloc.id,
      };

      if (safe_ioctl(fd, IOCTL_KGSL_GPUMEM_GET_INFO, &info)) {
         int err = errno;
         kgsl_free_id(fd, alloc.id);
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "querying IB alias failed (%s)", strerror(err));
      }

      if (!kgsl_range_crosses_4gb(info.gpuaddr, bo->size))
         break;

      kgsl_free_id(fd, alloc.id);
      if (attempt > 0) {
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "IB alias crosses a 4GB boundary");
      }
      alloc.flags |= KGSL_MEMFLAGS_FORCE_32BIT;
   }

   struct kgsl_gpumem_bind_range range = {
      .length = bo->size,
      .child_id = bo->gem_handle,
      .op = KGSL_GPUMEM_RANGE_OP_BIND,
   };

   struct kgsl_gpumem_bind_ranges bind = {
      .ranges = (uint64_t)(uintptr_t)&range,
      .ranges_nents = 1,
      .ranges_size = sizeof(range),
      .id = alloc.id,
   };

   if (safe_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &bind)) {
      VkResult result =
         vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                   "binding IB alias failed (%s)", strerror(errno));
      kgsl_free_id(fd, alloc.id);
      return result;
   }

   bo->alias_handle = alloc.id;
   bo->iova = info.gpuaddr;
   return VK_SUCCESS;
}

static void
kgsl_bo_destroy_alias(struct tu_device *dev, struct tu_bo *bo)
{
   int fd = dev->physical_device->local_fd;

   struct kgsl_gpumem_bind_range range = {
      .length = bo->size,
      .child_id = bo->gem_handle,
      .op = KGSL_GPUMEM_RANGE_OP_UNBIND,
   };

   struct kgsl_gpumem_bind_ranges unbind = {
      .ranges = (uint64_t)(uintptr_t)&range,
      .ranges_nents = 1,
      .ranges_size = sizeof(range),
      .id = bo->alias_handle,
   };

   safe_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &unbind);

   struct kgsl_gpumem_free_id req = {
      .id = bo->alias_handle,
   };
   safe_ioctl(fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req);
}

static VkResult
kgsl_bo_init(struct tu_device *dev,
             struct vk_object_base *base,
             struct tu_bo **out_bo,
             uint64_t size,
             uint64_t align,
             uint64_t client_iova,
             VkMemoryPropertyFlags mem_property,
             enum tu_bo_alloc_flags flags,
             struct tu_sparse_vma *lazy_vma,
             const char *name)
{
   if (flags & TU_BO_ALLOC_SHAREABLE) {
      /* The Vulkan spec doesn't forbid allocating exportable memory with a
       * fixed address, only imported memory, but on kgsl we can't sensibly
       * implement it so just always reject it.
       */
      if (client_iova) {
         return vk_errorf(dev, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS,
                          "cannot allocate an exportable BO with a fixed address");
      }

      switch(dev->physical_device->kgsl_dma_type) {
      case TU_KGSL_DMA_TYPE_DMAHEAP:
         return bo_init_new_dmaheap(dev, out_bo, size, align, flags);
      case TU_KGSL_DMA_TYPE_ION:
         return bo_init_new_ion(dev, out_bo, size, align, flags);
      case TU_KGSL_DMA_TYPE_ION_LEGACY:
         return bo_init_new_ion_legacy(dev, out_bo, size, align, flags);
      }
   }

   uint64_t kgsl_flags = 0;

   if (mem_property & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
      if (mem_property & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) {
         kgsl_flags |= KGSL_MEMFLAGS_IOCOHERENT;
      }

      kgsl_flags |= KGSL_CACHEMODE_WRITEBACK << KGSL_CACHEMODE_SHIFT;
   } else {
      kgsl_flags |= KGSL_CACHEMODE_WRITECOMBINE << KGSL_CACHEMODE_SHIFT;
   }

   if (flags & TU_BO_ALLOC_GPU_READ_ONLY)
      kgsl_flags |= KGSL_MEMFLAGS_GPUREADONLY;

   if (flags & TU_BO_ALLOC_REPLAYABLE)
      kgsl_flags |= KGSL_MEMFLAGS_USE_CPU_MAP;

   kgsl_flags |= kgsl_align_flag(align);

   /* Forcing everything in the first 4GB is overkill, but we don't have many
    * other options here since we don't control iova addresses and kgsl
    * doesn't have a flag to avoid 32B rollover.
    */
   if (flags & TU_BO_ALLOC_NO_32B_ROLLOVER)
      kgsl_flags |= KGSL_MEMFLAGS_FORCE_32BIT;

   uint32_t id;
   uint64_t mmapsize, gpuaddr;
   int ret;

   if (kgsl_flags >> 32) {
      /* kgsl_gpumem_alloc_id only has a 32-bit flags field, which would
       * silently drop flags such as KGSL_MEMFLAGS_FORCE_32BIT.
       */
      struct kgsl_gpuobj_alloc req = {
         .size = size,
         .flags = kgsl_flags,
      };

      ret = safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUOBJ_ALLOC, &req);
      if (ret) {
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "GPUOBJ_ALLOC failed (%s)", strerror(errno));
      }

      struct kgsl_gpuobj_info info_req = {
         .id = req.id,
      };

      ret = safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUOBJ_INFO, &info_req);
      if (ret) {
         const int error = errno;
         struct kgsl_gpumem_free_id free_req = {
            .id = req.id,
         };
         safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &free_req);

         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "GPUOBJ_INFO failed (%s)", strerror(error));
      }

      id = req.id;
      mmapsize = req.mmapsize;
      gpuaddr = info_req.gpuaddr;
   } else {
      struct kgsl_gpumem_alloc_id req = {
         .flags = (unsigned int) kgsl_flags,
         .size = size,
      };

      ret = safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &req);
      if (ret) {
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "GPUMEM_ALLOC_ID failed (%s)", strerror(errno));
      }

      id = req.id;
      mmapsize = req.mmapsize;
      gpuaddr = req.gpuaddr;
   }

   struct tu_bo* bo = tu_device_lookup_bo(dev, id);
   assert(bo && bo->gem_handle == 0);

   *bo = (struct tu_bo) {
      .gem_handle = id,
      .size = mmapsize,
      .iova = gpuaddr,
      .name = tu_debug_bos_add(dev, mmapsize, name),
      .refcnt = 1,
      .shared_fd = -1,
      .base = base,
   };

   tu_dump_bo_init(dev, bo);

   VkResult result = VK_SUCCESS;

   if (lazy_vma) {
      result = kgsl_sparse_vma_map(dev, lazy_vma, bo, 0);
   } else if (flags & TU_BO_ALLOC_REPLAYABLE) {
      result = kgsl_bo_user_map(dev, bo, client_iova);
   } else if (kgsl_bo_needs_alias(dev, flags)) {
      result = kgsl_bo_create_alias(dev, bo);
      if (result != VK_SUCCESS)
         kgsl_bo_finish(dev, bo);
   }

   if (result != VK_SUCCESS)
      return result;

   *out_bo = bo;

   TU_RMV(bo_allocate, dev, bo);
   if (flags & TU_BO_ALLOC_INTERNAL_RESOURCE) {
      TU_RMV(internal_resource_create, dev, bo);
      TU_RMV(resource_name, dev, bo, name);
   }

   return VK_SUCCESS;
}

static VkResult
kgsl_bo_init_dmabuf(struct tu_device *dev,
                    struct tu_bo **out_bo,
                    uint64_t size,
                    uint64_t align,
                    enum tu_bo_alloc_flags flags,
                    int fd)
{
   struct kgsl_gpuobj_import_dma_buf import_dmabuf = {
      .fd = fd,
   };
   struct kgsl_gpuobj_import req = {
      .priv = reinterpret_cast<uintptr_t>(&import_dmabuf),
      .priv_len = sizeof(import_dmabuf),
      .flags = 0,
      .type = KGSL_USER_MEM_TYPE_DMABUF,
   };
   int ret;

   req.flags |= kgsl_align_flag(align);

   ret = safe_ioctl(dev->physical_device->local_fd,
                    IOCTL_KGSL_GPUOBJ_IMPORT, &req);
   if (ret)
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "Failed to import dma-buf (%s)\n", strerror(errno));

   struct kgsl_gpuobj_info info_req = {
      .id = req.id,
   };

   ret = safe_ioctl(dev->physical_device->local_fd,
                    IOCTL_KGSL_GPUOBJ_INFO, &info_req);
   if (ret) {
      struct kgsl_gpumem_free_id free_req = {
         .id = req.id,
      };
      safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_FREE_ID,
                 &free_req);

      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "Failed to get dma-buf info (%s)\n", strerror(errno));
   }

   struct tu_bo* bo = tu_device_lookup_bo(dev, req.id);
   assert(bo && bo->gem_handle == 0);

   *bo = (struct tu_bo) {
      .gem_handle = req.id,
      .size = info_req.size,
      .iova = info_req.gpuaddr,
      .name = tu_debug_bos_add(dev, info_req.size, "dmabuf"),
      .refcnt = 1,
      .shared_fd = os_dupfd_cloexec(fd),
   };

   struct stat st;
   if (fstat(fd, &st) == 0)
      /* Use the inode number as the unique ID, but set the MSB to avoid
       * collisions with 32-bit KGSL handles (which are used for native BOs).
       */
      bo->unique_id = st.st_ino | (1ULL << 63);

   tu_dump_bo_init(dev, bo);

   *out_bo = bo;

   return VK_SUCCESS;
}

static int
kgsl_import_host_ptr(int fd, void *host_ptr, uint64_t size,
                     struct kgsl_gpuobj_info *info)
{
   struct kgsl_gpuobj_import_useraddr import_useraddr = {
      .virtaddr = reinterpret_cast<uintptr_t>(host_ptr),
   };
   struct kgsl_gpuobj_import req = {
      .priv = reinterpret_cast<uintptr_t>(&import_useraddr),
      .priv_len = size,
      .flags = KGSL_MEMFLAGS_IOCOHERENT,
      .type = KGSL_USER_MEM_TYPE_ADDR,
   };

   int ret = safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_IMPORT, &req);
   if (ret)
      return -errno;

   *info = (struct kgsl_gpuobj_info) {
      .id = req.id,
   };
   ret = safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_INFO, info);

   /* The import is only usable if it covers the whole range and the kernel
    * kept it IO-coherent: we expose it only as a HOST_COHERENT type and
    * never flush it.
    */
   if (ret || info->size < size || !(info->flags & KGSL_MEMFLAGS_IOCOHERENT)) {
      int err = ret ? errno : EINVAL;
      struct kgsl_gpuobj_free free_req = {
         .id = req.id,
      };
      safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_FREE, &free_req);
      return -err;
   }

   return 0;
}

static bool
kgsl_is_host_ptr_import_supported(int fd)
{
   void *map = mmap(NULL, os_page_size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   if (map == MAP_FAILED)
      return false;

   struct kgsl_gpuobj_info info;
   bool supported = kgsl_import_host_ptr(fd, map, os_page_size, &info) == 0;
   if (supported) {
      struct kgsl_gpuobj_free free_req = {
         .id = info.id,
      };
      safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_FREE, &free_req);
   }

   munmap(map, os_page_size);
   return supported;
}

static VkResult
kgsl_bo_init_host_ptr(struct tu_device *dev,
                      struct tu_bo **out_bo,
                      uint64_t size,
                      void *host_ptr)
{
   struct kgsl_gpuobj_info info;
   int ret = kgsl_import_host_ptr(dev->physical_device->local_fd, host_ptr,
                                  size, &info);
   if (ret)
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "Failed to import host memory (%s)", strerror(-ret));

   struct tu_bo *bo = tu_device_lookup_bo(dev, info.id);
   assert(bo && bo->gem_handle == 0);

   *bo = (struct tu_bo) {
      .gem_handle = info.id,
      .size = size,
      .iova = info.gpuaddr,
      .map = host_ptr,
      .name = tu_debug_bos_add(dev, size, "host-import"),
      .refcnt = 1,
      .shared_fd = -1,
      .never_unmap = true,
      .host_ptr = true,
   };

   tu_dump_bo_init(dev, bo);

   *out_bo = bo;

   return VK_SUCCESS;
}

static int
kgsl_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
   assert(bo->shared_fd != -1);
   return os_dupfd_cloexec(bo->shared_fd);
}

static VkResult
kgsl_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   void *map = MAP_FAILED;
   if (bo->shared_fd == -1) {
      uint64_t offset = bo->gem_handle << 12;
      map = mmap(placed_addr, bo->size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | (placed_addr != NULL ? MAP_FIXED : 0),
                 dev->physical_device->local_fd, offset);
   } else {
      map = mmap(placed_addr, bo->size, PROT_READ | PROT_WRITE,
                 MAP_SHARED | (placed_addr != NULL ? MAP_FIXED : 0),
                 bo->shared_fd, 0);
   }

   if (map == MAP_FAILED)
      return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);

   bo->map = map;
   TU_RMV(bo_map, dev, bo);

   return VK_SUCCESS;
}

static void
kgsl_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
}

static void
kgsl_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   assert(bo->gem_handle);

   if (!p_atomic_dec_zero(&bo->refcnt))
      return;

   tu_debug_bos_del(dev, bo);
   tu_dump_bo_del(dev, bo);

   /* The mapping of imported host memory belongs to the application. */
   if (bo->map && !bo->host_ptr) {
      TU_RMV(bo_unmap, dev, bo);
      munmap(bo->map, bo->size);
   }

   if (bo->shared_fd != -1)
      close(bo->shared_fd);

   TU_RMV(bo_destroy, dev, bo);

   if (bo->alias_handle)
      kgsl_bo_destroy_alias(dev, bo);

   struct kgsl_gpumem_free_id req = {
      .id = bo->gem_handle
   };

   /* Tell sparse array that entry is free */
   memset(bo, 0, sizeof(*bo));

   safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req);
}

static VkResult
kgsl_sparse_vma_init(struct tu_device *dev,
                     struct vk_object_base *base,
                     struct tu_sparse_vma *out_vma,
                     uint64_t *out_iova,
                     enum tu_sparse_vma_flags flags,
                     uint64_t size, uint64_t align, uint64_t client_iova)
{
   /* Note: we cannot use kgsl_gpumem_alloc_id because it only has a 32-bit
    * flags value. kgsl_gpuobj_alloc seems to be the only ioctl we can use.
    */
   struct kgsl_gpuobj_alloc req = {
      .size = size,
      .flags = KGSL_MEMFLAGS_VBO,
      .va_len = 0, /* seems to be unused? */
   };

   if (flags & TU_SPARSE_VMA_REPLAYABLE)
      req.flags |= KGSL_MEMFLAGS_USE_CPU_MAP;

   if (!(flags & TU_SPARSE_VMA_MAP_ZERO))
      req.flags |= KGSL_MEMFLAGS_VBO_NO_MAP_ZERO;

   req.flags |= kgsl_align_flag(align);

   int ret;

   ret = safe_ioctl(dev->physical_device->local_fd,
                    IOCTL_KGSL_GPUOBJ_ALLOC, &req);
   if (ret) {
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "GPUOBJ_ALLOC failed (%s)", strerror(errno));
   }

   struct tu_bo *bo = tu_device_lookup_bo(dev, req.id);
   assert(bo && bo->gem_handle == 0);

   *bo = (struct tu_bo) {
      .gem_handle = req.id,
      .size = req.mmapsize,
      .name = NULL,
      .refcnt = 1,
      .shared_fd = -1,
      .base = base,
   };

   if (flags & TU_SPARSE_VMA_REPLAYABLE) {
      VkResult result = kgsl_bo_user_map(dev, bo, client_iova);
      if (result != VK_SUCCESS)
         return result;
   } else {
      /* For some cursed reason, the ioctl doesn't return the GPU address so
       * we have to query it.
       */
      struct kgsl_gpumem_get_info info = {
         .id = req.id,
      };

      ret = safe_ioctl(dev->physical_device->local_fd,
                       IOCTL_KGSL_GPUMEM_GET_INFO, &info);
      if (ret) {
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "GPUMEM_GET_INFO failed (%s)", strerror(errno));
      }

      bo->iova = info.gpuaddr;
   }

   out_vma->kgsl.virtual_bo = bo;
   *out_iova = bo->iova;
   return VK_SUCCESS;
}

static void
kgsl_sparse_vma_finish(struct tu_device *dev,
                       struct tu_sparse_vma *vma)
{
   struct kgsl_gpuobj_free req = {
      .id = vma->kgsl.virtual_bo->gem_handle
   };

   /* Tell sparse array that entry is free */
   memset(vma->kgsl.virtual_bo, 0, sizeof(*vma->kgsl.virtual_bo));

   safe_ioctl(dev->physical_device->local_fd, IOCTL_KGSL_GPUOBJ_FREE, &req);
}

static VkResult
get_kgsl_prop(int fd, unsigned int type, void *value, size_t size)
{
   struct kgsl_device_getproperty getprop = {
      .type = type,
      .value = value,
      .sizebytes = size,
   };

   return safe_ioctl(fd, IOCTL_KGSL_DEVICE_GETPROPERTY, &getprop)
             ? VK_ERROR_UNKNOWN
             : VK_SUCCESS;
}

static bool
kgsl_is_memory_type_supported(int fd, uint32_t flags)
{
   struct kgsl_gpumem_alloc_id req_alloc = {
      .flags = flags,
      .size = 0x1000,
   };

   int ret = safe_ioctl(fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &req_alloc);
   if (ret) {
      return false;
   }

   /* The kernel echoes back the *actual* flags it used. Some KGSL
    * versions silently strip unsupported flags (e.g. IOCOHERENT on
    * GPUs that lack IO-coherence) instead of failing the ioctl.
    * Detect this by checking the requested bits are still present.
    */
   bool supported = (req_alloc.flags & flags) == flags;

   struct kgsl_gpumem_free_id req_free = { .id = req_alloc.id };

   safe_ioctl(fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req_free);

   return supported;
}

static bool
kgsl_is_virtual_bo_supported(int fd)
{
   bool supported = false;
   struct kgsl_gpuobj_alloc req_alloc_parent = {
      .size = 0x2000,
      .flags = KGSL_MEMFLAGS_VBO,
   };
   struct kgsl_gpumem_alloc_id req_alloc_child = {
      .size = 0x1000,
   };
   struct kgsl_gpumem_bind_range req_range = {};
   struct kgsl_gpumem_bind_ranges req_ranges = {};
   struct kgsl_gpumem_free_id req_free_child = {};
   struct kgsl_gpuobj_free req_free_parent = {};

   int ret = safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_ALLOC, &req_alloc_parent);
   if (ret) {
      return false;
   }

   ret = safe_ioctl(fd, IOCTL_KGSL_GPUMEM_ALLOC_ID, &req_alloc_child);
   if (ret) {
      goto free_parent;
   }

   req_range = {
      .child_offset = 0,
      .target_offset = 0,
      .length = 0x1000,
      .child_id = req_alloc_child.id,
      .op = KGSL_GPUMEM_RANGE_OP_BIND,
   };

   req_ranges = {
      .ranges = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&req_range)),
      .ranges_nents = 1,
      .ranges_size = sizeof(req_range),
      .id = req_alloc_parent.id,
      .flags = 0,
   };

   ret = safe_ioctl(fd, IOCTL_KGSL_GPUMEM_BIND_RANGES, &req_ranges);
   if (ret) {
      goto free_child;
   }

   supported = true;

free_child:
   req_free_child = { .id = req_alloc_child.id };
   safe_ioctl(fd, IOCTL_KGSL_GPUMEM_FREE_ID, &req_free_child);

free_parent:
   req_free_parent = { .id = req_alloc_parent.id };
   safe_ioctl(fd, IOCTL_KGSL_GPUOBJ_FREE, &req_free_parent);

   return supported;
}

enum kgsl_syncobj_state {
   KGSL_SYNCOBJ_STATE_UNSIGNALED,
   KGSL_SYNCOBJ_STATE_SIGNALED,
   KGSL_SYNCOBJ_STATE_TS,
   KGSL_SYNCOBJ_STATE_FD,
};

struct kgsl_syncobj
{
   struct vk_object_base base;
   enum kgsl_syncobj_state state;

   /* For KGSL_SYNCOBJ_STATE_TS: the queue that submitted the work and the
    * draw context the timestamp belongs to. A queue's draw context can
    * change over its lifetime, so the context is recorded at signal time
    * and timestamps are only ever compared within the same context.
    */
   struct tu_queue *queue;
   uint32_t context_id;
   uint32_t timestamp;

   int fd;
};

static void
kgsl_syncobj_init(struct kgsl_syncobj *s, bool signaled)
{
   s->state =
      signaled ? KGSL_SYNCOBJ_STATE_SIGNALED : KGSL_SYNCOBJ_STATE_UNSIGNALED;

   s->timestamp = UINT32_MAX;
   s->fd = -1;
}

static void
kgsl_syncobj_reset(struct kgsl_syncobj *s)
{
   if (s->state == KGSL_SYNCOBJ_STATE_FD && s->fd >= 0) {
      ASSERTED int ret = close(s->fd);
      assert(ret == 0);
   }

   s->state = KGSL_SYNCOBJ_STATE_UNSIGNALED;
   s->timestamp = UINT32_MAX;
   s->fd = -1;
}

static void
kgsl_syncobj_destroy(struct kgsl_syncobj *s)
{
   kgsl_syncobj_reset(s);
}

static VkResult
kgsl_sync_error(struct tu_device *device, const char *operation, int error)
{
   VkResult result = VK_ERROR_UNKNOWN;
   if (error == ENOMEM)
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
   else if (error == EMFILE || error == ENFILE)
      result = VK_ERROR_TOO_MANY_OBJECTS;

   return vk_errorf(device, result, "KGSL %s failed: %s", operation, strerror(error));
}

static VkResult
kgsl_syncobj_dup(struct tu_device *device, const struct kgsl_syncobj *s, struct kgsl_syncobj *out)
{
   struct kgsl_syncobj copy = *s;
   if (s->state == KGSL_SYNCOBJ_STATE_FD) {
      copy.fd = os_dupfd_cloexec(s->fd);
      if (copy.fd < 0)
         return kgsl_sync_error(device, "sync FD duplication", errno);
   }
   *out = copy;
   return VK_SUCCESS;
}

static int
timestamp_to_fd(struct tu_device *device, uint32_t context_id, uint32_t timestamp)
{
   int fd;
   struct kgsl_timestamp_event event = {
      .type = KGSL_TIMESTAMP_EVENT_FENCE,
      .timestamp = timestamp,
      .context_id = context_id,
      .priv = &fd,
      .len = sizeof(fd),
   };

   int ret = safe_ioctl(device->fd, IOCTL_KGSL_TIMESTAMP_EVENT, &event);
   if (ret)
      return -1;

   return fd;
}

static bool
kgsl_queue_can_replace_context(const struct tu_queue *queue)
{
   return queue->kgsl.fault_recovery && !queue->kgsl.context_unrecoverable &&
          queue->kgsl.old_context_count < TU_KGSL_MAX_OLD_CONTEXTS;
}

/* After a GPU fault KGSL may invalidate the faulting draw context. It then
 * writes the context's last queued timestamp as retired and flushes the
 * context's events, so every timestamp of an invalidated context counts as
 * signaled, while waits on it fail with EDEADLK (or ENOENT once it is
 * detached) and fence creation on it fails.
 *
 * Treat that as signaled only if the queue already moved past the context
 * or will on its next submit. Otherwise the device is lost, as the work
 * dropped with the context (such as sparse binds) must not look complete.
 */
static bool
kgsl_wait_error_is_recoverable_fault(const struct tu_queue *queue,
                                     uint32_t context_id, int error)
{
   if (error != EDEADLK && error != ENOENT)
      return false;

   return queue->kgsl.fault_recovery &&
          (context_id != p_atomic_read(&queue->msm_queue_id) ||
           kgsl_queue_can_replace_context(queue));
}

/* Creates a sync_file for a timestamp of the given context. If that fails
 * but the timestamp counts as signaled, typically because the context was
 * invalidated, returns -1 with *signaled set. Otherwise returns -1 with
 * errno set.
 */
static int
kgsl_timestamp_to_fd(struct tu_queue *queue, uint32_t context_id,
                     uint32_t timestamp, bool *signaled)
{
   *signaled = false;

   int fd = timestamp_to_fd(queue->device, context_id, timestamp);
   if (fd >= 0 || !queue->kgsl.fault_recovery)
      return fd;

   /* Find out why with a short wait, as 0 would mean an infinite one. */
   const int error = errno;
   struct kgsl_device_waittimestamp_ctxtid wait = {
      .context_id = context_id,
      .timestamp = timestamp,
      .timeout = 1,
   };
   int ret = safe_ioctl(queue->device->fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wait);
   *signaled = ret == 0 || errno == EPROTO ||
               kgsl_wait_error_is_recoverable_fault(queue, context_id, errno);

   errno = error;
   return -1;
}

static int
kgsl_syncobj_ts_to_fd(const struct kgsl_syncobj *syncobj, bool *signaled)
{
   assert(syncobj->state == KGSL_SYNCOBJ_STATE_TS);
   return kgsl_timestamp_to_fd(syncobj->queue, syncobj->context_id,
                               syncobj->timestamp, signaled);
}

static bool
kgsl_syncobj_same_context(const struct kgsl_syncobj *a,
                          const struct kgsl_syncobj *b)
{
   return a->context_id == b->context_id;
}

/* return true if timestamp a is greater (more recent) then b
 * this relies on timestamps never having a difference > (1<<31)
 */
static inline bool
timestamp_cmp(uint32_t a, uint32_t b)
{
   return static_cast<int32_t>(a - b) >= 0;
}

static uint32_t
max_ts(uint32_t a, uint32_t b)
{
   return timestamp_cmp(a, b) ? a : b;
}

static uint32_t
min_ts(uint32_t a, uint32_t b)
{
   return timestamp_cmp(a, b) ? b : a;
}

static int
get_relative_ms(uint64_t abs_timeout_ns)
{
   if (abs_timeout_ns >= INT64_MAX)
      /* We can assume that a wait with a value this high is a forever wait
       * and return -1 here as it's the infinite timeout for ppoll() while
       * being the highest unsigned integer value for the wait KGSL IOCTL
       */
      return -1;

   uint64_t cur_time_ns = os_time_get_nano();
   if (abs_timeout_ns <= cur_time_ns)
      return 0;

   uint64_t relative_ns = abs_timeout_ns - cur_time_ns;
   uint64_t relative_ms = relative_ns / 1000000 + (relative_ns % 1000000 != 0);
   return relative_ms > INT_MAX ? -1 : relative_ms;
}

static VkResult
kgsl_timestamp_error(
   struct tu_device *device, unsigned int context_id, unsigned int timestamp, const char *operation, int error)
{
   if (error == ETIMEDOUT)
      return VK_TIMEOUT;

   /* - EPROTO - Device faulted since the last check;
    * - ENOENT - Context has been detached.
    */
   if (error == EDEADLK || error == EPROTO || error == ENOENT)
      return vk_device_set_lost(&device->vk, "KGSL timestamp %s failed: context %u, timestamp %u, errno %d (%s)",
                                operation, context_id, timestamp, error, strerror(error));

   return vk_errorf(device, VK_ERROR_UNKNOWN, "KGSL timestamp %s failed: context %u, timestamp %u, errno %d (%s)",
                    operation, context_id, timestamp, error, strerror(error));
}

static VkResult
kgsl_poll_timestamp(struct tu_device *device, unsigned int context_id, unsigned int timestamp)
{
   struct kgsl_cmdstream_readtimestamp_ctxtid read = {
      .context_id = context_id,
      .type = KGSL_TIMESTAMP_RETIRED,
   };

   if (safe_ioctl(device->fd, IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID, &read))
      return vk_errorf(device, VK_ERROR_UNKNOWN, "KGSL timestamp read failed: context %u, timestamp %u, errno %d (%s)",
                       context_id, timestamp, errno, strerror(errno));

   return timestamp_cmp(read.timestamp, timestamp) ? VK_SUCCESS : VK_TIMEOUT;
}

/* safe_ioctl is not enough as restarted waits would not adjust the timeout
 * which could lead to waiting substantially longer than requested
 */
static VkResult
wait_timestamp_safe(struct tu_device *device, const struct tu_queue *queue,
                    unsigned int context_id, unsigned int timestamp, uint64_t abs_timeout_ns)
{
   struct kgsl_device_waittimestamp_ctxtid wait = {
      .context_id = context_id,
      .timestamp = timestamp,
   };

   while (true) {
      int timeout_ms = get_relative_ms(abs_timeout_ns);
      /* A poll only reads the retired timestamp and cannot see a fault: for
       * an invalidated context it reports the timestamp signaled once the
       * kernel has written the context's last timestamp as retired, and
       * unsignaled before that.
       */
      if (timeout_ms == 0)
         return kgsl_poll_timestamp(device, context_id, timestamp);

      wait.timeout = timeout_ms;
      int ret = ioctl(device->fd, IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &wait);
      if (ret == 0)
         return VK_SUCCESS;

      const int error = errno;
      if (error == EINTR || error == EAGAIN)
         continue;

      /* EPROTO is only returned instead of success, to report that the
       * context faulted since the last check. Wait again to re-check.
       */
      if (error == EPROTO && queue->kgsl.fault_recovery)
         continue;

      if (kgsl_wait_error_is_recoverable_fault(queue, context_id, error))
         return VK_SUCCESS;

      return kgsl_timestamp_error(device, context_id, timestamp, "wait", error);
   }
}

static VkResult
kgsl_queue_wait_fence(struct tu_queue *queue, uint32_t fence,
                      uint64_t timeout_ns)
{
   uint64_t abs_timeout_ns = os_time_get_absolute_timeout(timeout_ns);

   return wait_timestamp_safe(queue->device, queue, queue->msm_queue_id, fence, abs_timeout_ns);
}

static VkResult
kgsl_syncobj_wait(struct tu_device *device,
                  struct kgsl_syncobj *s,
                  uint64_t abs_timeout_ns)
{
   if (s->state == KGSL_SYNCOBJ_STATE_UNSIGNALED) {
      /* If this syncobj is unsignaled we need to wait for it to resolve to a
       * valid syncobj prior to letting the rest of the wait continue, this
       * avoids needing kernel support for wait-before-signal semantics.
       */

      if (abs_timeout_ns == 0)
         return VK_TIMEOUT; // If this is a simple poll then we can return early

      mtx_lock(&device->submit_mutex);
      struct timespec abstime;
      timespec_from_nsec(&abstime, abs_timeout_ns);

      while (s->state == KGSL_SYNCOBJ_STATE_UNSIGNALED) {
         int ret;
         if (abs_timeout_ns == UINT64_MAX) {
            ret = u_cnd_monotonic_wait(&device->timeline_cond,
                                       &device->submit_mutex);
         } else {
            ret = u_cnd_monotonic_timedwait(&device->timeline_cond,
                                            &device->submit_mutex, &abstime);
         }
         if (ret != thrd_success) {
            mtx_unlock(&device->submit_mutex);
            if (ret == thrd_timedout)
               return VK_TIMEOUT;

            return vk_errorf(device, VK_ERROR_UNKNOWN, "KGSL pending sync wait failed: %d", ret);
         }
      }

      mtx_unlock(&device->submit_mutex);
   }

   switch (s->state) {
   case KGSL_SYNCOBJ_STATE_SIGNALED:
      return VK_SUCCESS;

   case KGSL_SYNCOBJ_STATE_UNSIGNALED:
      return VK_TIMEOUT;

   case KGSL_SYNCOBJ_STATE_TS: {
      return wait_timestamp_safe(device, s->queue, s->context_id, s->timestamp, abs_timeout_ns);
   }

   case KGSL_SYNCOBJ_STATE_FD: {
      int ret = sync_wait(s->fd, get_relative_ms(abs_timeout_ns));
      if (ret) {
         const int error = errno;
         if (error == ETIME)
            return VK_TIMEOUT;

         return vk_errorf(device, VK_ERROR_UNKNOWN, "KGSL sync FD wait failed: fd %d, errno %d (%s)", s->fd, error,
                          strerror(error));
      } else {
         return VK_SUCCESS;
      }
   }

   default:
      UNREACHABLE("invalid syncobj state");
   }
}

#define kgsl_syncobj_foreach_state(syncobjs, filter)                                                                   \
   for (uint32_t i = 0; i < count && (sync = syncobjs[i]); i++)                                                        \
      if (sync->state == filter)

static VkResult
kgsl_syncobj_wait_any(struct tu_device* device, struct kgsl_syncobj **syncobjs, uint32_t count, uint64_t abs_timeout_ns)
{
   if (count == 0)
      return VK_TIMEOUT;
   else if (count == 1)
      return kgsl_syncobj_wait(device, syncobjs[0], abs_timeout_ns);

   uint32_t num_fds = 0;
   /* First timestamp syncobj, representing its draw context. */
   const struct kgsl_syncobj *first_ts = NULL;
   struct kgsl_syncobj *sync = NULL;

   /* Simple case, we already have a signal one */
   kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_SIGNALED)
      return VK_SUCCESS;

   kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_FD)
      num_fds++;

   /* If we have TS from different contexts we cannot compare them and would
    * have to convert them into FDs
    */
   bool convert_ts_to_fd = false;
   kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_TS) {
      if (first_ts != NULL && !kgsl_syncobj_same_context(sync, first_ts)) {
         convert_ts_to_fd = true;
         break;
      }
      if (first_ts == NULL)
         first_ts = sync;
   }

   /* If we have no FD nor TS syncobjs then we can return immediately */
   if (num_fds == 0 && first_ts == NULL)
      return VK_TIMEOUT;

   VkResult result = VK_TIMEOUT;

   struct u_vector poll_fds = { 0 };
   uint32_t lowest_timestamp = 0;

   const bool use_poll = convert_ts_to_fd || num_fds > 0;
   if (use_poll)
      u_vector_init(&poll_fds, 4, sizeof(struct pollfd));

   uint32_t owned_fds = 0;

   if (convert_ts_to_fd) {
      kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_TS) {
         struct pollfd *poll_fd = static_cast<struct pollfd *>(u_vector_add(&poll_fds));
         bool signaled;
         poll_fd->fd = kgsl_syncobj_ts_to_fd(sync, &signaled);
         if (poll_fd->fd < 0) {
            result = signaled ? VK_SUCCESS :
               kgsl_sync_error(device, "timestamp fence creation", errno);
            goto finish;
         }
         owned_fds++;
         poll_fd->events = POLLIN;
      }
   } else {
      /* TSs could be merged by finding the one with the lowest timestamp */
      if (first_ts) {
         lowest_timestamp = first_ts->timestamp;
         kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_TS)
            lowest_timestamp = min_ts(lowest_timestamp, sync->timestamp);
      }

      if (num_fds && first_ts) {
         struct pollfd *poll_fd = static_cast<struct pollfd *>(u_vector_add(&poll_fds));
         bool signaled;
         poll_fd->fd = kgsl_timestamp_to_fd(first_ts->queue, first_ts->context_id,
                                            lowest_timestamp, &signaled);
         if (poll_fd->fd < 0) {
            result = signaled ? VK_SUCCESS :
               kgsl_sync_error(device, "timestamp fence creation", errno);
            goto finish;
         }
         owned_fds++;
         poll_fd->events = POLLIN;
      }
   }

   if (num_fds) {
      kgsl_syncobj_foreach_state(syncobjs, KGSL_SYNCOBJ_STATE_FD) {
         struct pollfd *poll_fd = static_cast<struct pollfd *>(u_vector_add(&poll_fds));
         poll_fd->fd = sync->fd;
         poll_fd->events = POLLIN;
      }
   }

   if (!use_poll) {
      result = wait_timestamp_safe(device, first_ts->queue, first_ts->context_id, lowest_timestamp,
                                   MIN2(abs_timeout_ns, INT64_MAX));
   } else {
      int ret, i;

      struct pollfd *fds = static_cast<struct pollfd *>(poll_fds.data);
      uint32_t fds_count = u_vector_length(&poll_fds);
      do {
         ret = poll(fds, fds_count, get_relative_ms(abs_timeout_ns));
         if (ret > 0) {
            for (i = 0; i < fds_count; i++) {
               if (fds[i].revents & (POLLERR | POLLNVAL)) {
                  errno = EINVAL;
                  ret = -1;
                  break;
               }
            }
            break;
         } else if (ret == 0) {
            errno = ETIME;
            break;
         }
      } while (ret == -1 && (errno == EINTR || errno == EAGAIN));

      const int error = errno;
      if (ret > 0) {
         result = VK_SUCCESS;
      } else if (ret == 0) {
         result = VK_TIMEOUT;
      } else {
         result =
            vk_errorf(device, VK_ERROR_UNKNOWN, "KGSL sync FD poll failed: errno %d (%s)", error, strerror(error));
      }
   }

finish:
   for (uint32_t i = 0; i < owned_fds; i++)
      close(((struct pollfd *) poll_fds.data)[i].fd);
   u_vector_finish(&poll_fds);
   return result;
}

static VkResult
kgsl_syncobj_export(struct tu_device *device, struct kgsl_syncobj *s, int *pFd)
{
   if (!pFd)
      return VK_SUCCESS;

   switch (s->state) {
   case KGSL_SYNCOBJ_STATE_SIGNALED:
   case KGSL_SYNCOBJ_STATE_UNSIGNALED:
      /* Getting a sync FD from an unsignaled syncobj is UB in Vulkan */
      *pFd = -1;
      return VK_SUCCESS;

   case KGSL_SYNCOBJ_STATE_FD: {
      int fd = os_dupfd_cloexec(s->fd);
      if (fd < 0)
         return kgsl_sync_error(device, "sync FD export", errno);
      *pFd = fd;
      return VK_SUCCESS;
   }

   case KGSL_SYNCOBJ_STATE_TS: {
      bool signaled;
      int fd = kgsl_syncobj_ts_to_fd(s, &signaled);
      if (fd < 0 && signaled) {
         *pFd = -1;
         return VK_SUCCESS;
      }
      if (fd < 0)
         return kgsl_sync_error(device, "timestamp fence export", errno);
      *pFd = fd;
      return VK_SUCCESS;
   }

   default:
      UNREACHABLE("Invalid syncobj state");
   }
}

static VkResult
kgsl_syncobj_import(struct kgsl_syncobj *s, int fd)
{
   kgsl_syncobj_reset(s);
   if (fd >= 0) {
      s->state = KGSL_SYNCOBJ_STATE_FD;
      s->fd = fd;
   } else {
      s->state = KGSL_SYNCOBJ_STATE_SIGNALED;
   }

   return VK_SUCCESS;
}

/* Merges multiple kgsl_syncobjs into a single one which is only signalled
 * after all submitted syncobjs are signalled
 */
static VkResult
kgsl_syncobj_merge(struct tu_device *device,
                   const struct kgsl_syncobj **syncobjs,
                   uint32_t count,
                   struct kgsl_syncobj *out)
{
   struct kgsl_syncobj ret;
   kgsl_syncobj_init(&ret, true);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < count; ++i) {
      const struct kgsl_syncobj *sync = syncobjs[i];
      if (sync->state == KGSL_SYNCOBJ_STATE_SIGNALED)
         continue;
      if (sync->state == KGSL_SYNCOBJ_STATE_UNSIGNALED) {
         kgsl_syncobj_reset(&ret);
         *out = ret;
         return VK_SUCCESS;
      }

      if (ret.state == KGSL_SYNCOBJ_STATE_SIGNALED) {
         /* If `ret` wasn't assigned before - just dup the `sync` into it. */
         result = kgsl_syncobj_dup(device, sync, &ret);
         if (result != VK_SUCCESS)
            goto fail;
         continue;
      }

      if (ret.state == KGSL_SYNCOBJ_STATE_TS && sync->state == KGSL_SYNCOBJ_STATE_TS &&
          kgsl_syncobj_same_context(&ret, sync)) {
         /* On the same context we can pick the highest TS, since we wait for all. */
         ret.timestamp = max_ts(ret.timestamp, sync->timestamp);
         continue;
      }

      bool signaled;
      if (ret.state == KGSL_SYNCOBJ_STATE_TS) {
         /* Contexts don't match or sync is an FD - convert aggregate `ret` to FD. */
         int fd = kgsl_syncobj_ts_to_fd(&ret, &signaled);
         if (fd < 0 && signaled) {
            /* Everything merged so far is signaled, start over from sync. */
            kgsl_syncobj_init(&ret, true);
            result = kgsl_syncobj_dup(device, sync, &ret);
            if (result != VK_SUCCESS)
               goto fail;
            continue;
         }
         if (fd < 0) {
            result = kgsl_sync_error(device, "timestamp fence creation", errno);
            goto fail;
         }
         ret.fd = fd;
         ret.state = KGSL_SYNCOBJ_STATE_FD;
      }

      int sync_fd = sync->fd;
      if (sync->state == KGSL_SYNCOBJ_STATE_TS) {
         sync_fd = kgsl_syncobj_ts_to_fd(sync, &signaled);
         if (sync_fd < 0 && signaled)
            continue;
         if (sync_fd < 0) {
            result = kgsl_sync_error(device, "timestamp fence creation", errno);
            goto fail;
         }
      }

      int fd = sync_merge("tu_sync", ret.fd, sync_fd);
      const int error = errno;
      if (sync->state == KGSL_SYNCOBJ_STATE_TS)
         close(sync_fd);
      if (fd < 0) {
         result = kgsl_sync_error(device, "sync FD merge", error);
         goto fail;
      }
      close(ret.fd);
      ret.fd = fd;
   }

   *out = ret;
   return VK_SUCCESS;

fail:
   kgsl_syncobj_destroy(&ret);
   return result;
}

struct vk_kgsl_syncobj
{
   struct vk_sync vk;
   struct kgsl_syncobj syncobj;
};

static VkResult
vk_kgsl_sync_init(struct vk_device *device,
                  struct vk_sync *sync,
                  uint64_t initial_value)
{
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);
   kgsl_syncobj_init(&s->syncobj, initial_value != 0);
   return VK_SUCCESS;
}

static void
vk_kgsl_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);
   kgsl_syncobj_destroy(&s->syncobj);
}

static VkResult
vk_kgsl_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);
   kgsl_syncobj_reset(&s->syncobj);
   return VK_SUCCESS;
}

static VkResult
vk_kgsl_sync_move(struct vk_device *device,
                  struct vk_sync *dst,
                  struct vk_sync *src)
{
   struct vk_kgsl_syncobj *d = container_of(dst, struct vk_kgsl_syncobj, vk);
   struct vk_kgsl_syncobj *s = container_of(src, struct vk_kgsl_syncobj, vk);
   kgsl_syncobj_reset(&d->syncobj);
   d->syncobj = s->syncobj;
   kgsl_syncobj_init(&s->syncobj, false);
   return VK_SUCCESS;
}

static VkResult
vk_kgsl_sync_wait(struct vk_device *_device,
                  struct vk_sync *sync,
                  uint64_t wait_value,
                  enum vk_sync_wait_flags wait_flags,
                  uint64_t abs_timeout_ns)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);

   if (wait_flags & VK_SYNC_WAIT_PENDING)
      return VK_SUCCESS;

   return kgsl_syncobj_wait(device, &s->syncobj, abs_timeout_ns);
}

static VkResult
vk_kgsl_sync_wait_many(struct vk_device *_device,
                       uint32_t wait_count,
                       const struct vk_sync_wait *waits,
                       enum vk_sync_wait_flags wait_flags,
                       uint64_t abs_timeout_ns)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);

   if (wait_flags & VK_SYNC_WAIT_PENDING)
      return VK_SUCCESS;

   if (wait_flags & VK_SYNC_WAIT_ANY) {
      struct kgsl_syncobj *syncobjs[wait_count];
      for (uint32_t i = 0; i < wait_count; i++) {
         syncobjs[i] =
            &container_of(waits[i].sync, struct vk_kgsl_syncobj, vk)->syncobj;
      }

      return kgsl_syncobj_wait_any(device, syncobjs, wait_count,
                                   abs_timeout_ns);
   } else {
      for (uint32_t i = 0; i < wait_count; i++) {
         struct vk_kgsl_syncobj *s =
            container_of(waits[i].sync, struct vk_kgsl_syncobj, vk);

         VkResult result =
            kgsl_syncobj_wait(device, &s->syncobj, abs_timeout_ns);
         if (result != VK_SUCCESS)
            return result;
      }
      return VK_SUCCESS;
   }
}

static VkResult
vk_kgsl_sync_import_sync_file(struct vk_device *device,
                              struct vk_sync *sync,
                              int fd)
{
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);
   if (fd >= 0) {
      fd = os_dupfd_cloexec(fd);
      if (fd < 0) {
         mesa_loge("vk_kgsl_sync_import_sync_file: dup failed: %s",
                   strerror(errno));
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
   }
   return kgsl_syncobj_import(&s->syncobj, fd);
}

static VkResult
vk_kgsl_sync_export_sync_file(struct vk_device *device,
                              struct vk_sync *sync,
                              int *pFd)
{
   struct vk_kgsl_syncobj *s = container_of(sync, struct vk_kgsl_syncobj, vk);
   return kgsl_syncobj_export(container_of(device, struct tu_device, vk), &s->syncobj, pFd);
}

const struct vk_sync_type vk_kgsl_sync_type = {
   .size = sizeof(struct vk_kgsl_syncobj),
   .features = static_cast<enum vk_sync_features>(
               VK_SYNC_FEATURE_BINARY |
                VK_SYNC_FEATURE_GPU_WAIT |
                VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                VK_SYNC_FEATURE_CPU_WAIT |
                VK_SYNC_FEATURE_CPU_RESET |
                VK_SYNC_FEATURE_WAIT_ANY |
                VK_SYNC_FEATURE_WAIT_PENDING),
   .init = vk_kgsl_sync_init,
   .finish = vk_kgsl_sync_finish,
   .reset = vk_kgsl_sync_reset,
   .move = vk_kgsl_sync_move,
   .wait = vk_kgsl_sync_wait,
   .wait_many = vk_kgsl_sync_wait_many,
   .import_sync_file = vk_kgsl_sync_import_sync_file,
   .export_sync_file = vk_kgsl_sync_export_sync_file,
};

struct vk_kgsl_timeline
{
   struct vk_sync vk;
   uint32_t id;
};

static VkResult
vk_kgsl_timeline_init(struct vk_device *_device,
                      struct vk_sync *sync,
                      uint64_t initial_value)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);
   struct vk_kgsl_timeline *timeline = container_of(sync, struct vk_kgsl_timeline, vk);

   int ret = kgsl_timeline_create_ioctl(device->physical_device->local_fd,
                                        initial_value, &timeline->id);
   if (ret) {
      return vk_errorf(_device, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "KGSL timeline creation failed: %s", strerror(errno));
   }
   return VK_SUCCESS;
}

static void
vk_kgsl_timeline_finish(struct vk_device *_device,
                        struct vk_sync *sync)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);
   struct vk_kgsl_timeline *timeline = container_of(sync, struct vk_kgsl_timeline, vk);

   if (timeline->id) {
      kgsl_timeline_destroy_ioctl(device->physical_device->local_fd,
                                  timeline->id);
      timeline->id = 0;
   }
}

static VkResult
vk_kgsl_timeline_signal_many(struct vk_device *_device,
                             uint32_t signal_count,
                             const struct vk_sync_signal *signals)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);

   STACK_ARRAY(struct kgsl_timeline_val, timeline_vals, signal_count);
   for (uint32_t i = 0; i < signal_count; ++i) {
      struct vk_kgsl_timeline *timeline = container_of(signals[i].sync, struct vk_kgsl_timeline, vk);
      timeline_vals[i] = (struct kgsl_timeline_val) {
         .seqno = signals[i].signal_value,
         .timeline = timeline->id
      };
   }

   VkResult result = VK_SUCCESS;
   int ret = kgsl_timeline_signal_ioctl(device->physical_device->local_fd,
                                        timeline_vals, signal_count);
   STACK_ARRAY_FINISH(timeline_vals);

   if (ret) {
      result = vk_device_set_lost(_device, "KGSL timeline signal failed: %s",
                                  strerror(errno));
   }
   return result;
}

static VkResult
vk_kgsl_timeline_signal(struct vk_device *device,
                        struct vk_sync *sync,
                        uint64_t value)
{
   struct vk_sync_signal signal = {
      .sync = sync,
      .stage_mask = ~(VkPipelineStageFlags2)0,
      .signal_value = value
   };

   return vk_kgsl_timeline_signal_many(device, 1, &signal);
}

static VkResult
vk_kgsl_timeline_wait_many(struct vk_device *_device,
                           uint32_t wait_count,
                           const struct vk_sync_wait *waits,
                           enum vk_sync_wait_flags wait_flags,
                           uint64_t abs_timeout_ns)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);

   STACK_ARRAY(struct kgsl_timeline_val, timeline_vals, wait_count);
   for (uint32_t i = 0; i < wait_count; ++i) {
      struct vk_kgsl_timeline *timeline = container_of(waits[i].sync, struct vk_kgsl_timeline, vk);
      timeline_vals[i] = (struct kgsl_timeline_val) {
         .seqno = waits[i].wait_value,
         .timeline = timeline->id
      };
   }

   uint32_t flag = KGSL_TIMELINE_WAIT_ALL;
   if (wait_flags & VK_SYNC_WAIT_ANY)
      flag = KGSL_TIMELINE_WAIT_ANY;

   VkResult result = VK_SUCCESS;
   while (true) {
      int ret = kgsl_timeline_wait_ioctl(device->physical_device->local_fd,
                                         abs_timeout_ns,
                                         timeline_vals, wait_count, flag);
      if (!ret)
         break;

      const int error = errno;
      if (error == EINTR || error == EAGAIN)
         continue;
      if (error == EBUSY || error == ETIMEDOUT)
         result = VK_TIMEOUT;
      else
         result = vk_device_set_lost(_device, "KGSL timeline wait failed: %s",
                                     strerror(error));
      break;
   }

   STACK_ARRAY_FINISH(timeline_vals);
   return result;
}

static VkResult
vk_kgsl_timeline_get_value(struct vk_device *_device,
                           struct vk_sync *sync,
                           uint64_t *value)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);
   struct vk_kgsl_timeline *timeline = container_of(sync, struct vk_kgsl_timeline, vk);

   int ret = kgsl_timeline_query_ioctl(device->physical_device->local_fd,
                                       timeline->id, value);
   if (ret) {
      return vk_device_set_lost(_device, "KGSL timeline query failed: %s",
                                strerror(errno));
   }
   return VK_SUCCESS;
}

const struct vk_sync_type vk_kgsl_timeline_type = {
   .size = sizeof(struct vk_kgsl_timeline),
   .features = (enum vk_sync_features)
               (VK_SYNC_FEATURE_TIMELINE |
                VK_SYNC_FEATURE_GPU_WAIT |
                VK_SYNC_FEATURE_CPU_WAIT |
                VK_SYNC_FEATURE_CPU_SIGNAL |
                VK_SYNC_FEATURE_WAIT_ANY |
                VK_SYNC_FEATURE_WAIT_BEFORE_SIGNAL),
   .init = vk_kgsl_timeline_init,
   .finish = vk_kgsl_timeline_finish,
   .signal = vk_kgsl_timeline_signal,
   .signal_many = vk_kgsl_timeline_signal_many,
   .get_value = vk_kgsl_timeline_get_value,
   .wait_many = vk_kgsl_timeline_wait_many,
};

enum vk_kgsl_sync_file_state {
   VK_KGSL_SYNC_FILE_STATE_UNSIGNALED,
   VK_KGSL_SYNC_FILE_STATE_SIGNALED,
   VK_KGSL_SYNC_FILE_STATE_FD,
};

struct vk_kgsl_sync_file
{
   struct vk_sync vk;
   enum vk_kgsl_sync_file_state state;
   /* Owned sync_file, only valid in VK_KGSL_SYNC_FILE_STATE_FD, else -1. */
   int fd;
};

/* Takes ownership of fd and closes the previously held one, if any. The
 * submit path must call this under device->submit_mutex, as CPU waits on
 * unsignaled syncs observe the state change through device->timeline_cond.
 */
static void
vk_kgsl_sync_file_set_state(struct vk_kgsl_sync_file *sync_file,
                            enum vk_kgsl_sync_file_state state,
                            int fd)
{
   if (sync_file->fd != -1)
      close(sync_file->fd);

   sync_file->state = state;
   sync_file->fd = fd;
}

/* Dups fd, translating failures into a VkResult. */
static VkResult
vk_kgsl_sync_file_dup(struct vk_device *device, int fd, int *out_fd)
{
   int dup_fd = os_dupfd_cloexec(fd);
   if (dup_fd < 0) {
      const int error = errno;
      if (error == ENOMEM || error == EMFILE || error == ENFILE)
         return VK_ERROR_OUT_OF_HOST_MEMORY;

      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "sync_file dup failed: %s", strerror(error));
   }

   *out_fd = dup_fd;
   return VK_SUCCESS;
}

static VkResult
vk_kgsl_sync_file_init(struct vk_device *_device,
                       struct vk_sync *sync,
                       uint64_t initial_value)
{
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   sync_file->state = initial_value ? VK_KGSL_SYNC_FILE_STATE_SIGNALED :
                                      VK_KGSL_SYNC_FILE_STATE_UNSIGNALED;
   sync_file->fd = -1;
   return VK_SUCCESS;
}

static void
vk_kgsl_sync_file_finish(struct vk_device *_device,
                         struct vk_sync *sync)
{
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   if (sync_file->fd != -1)
      close(sync_file->fd);
}

static VkResult
vk_kgsl_sync_file_reset(struct vk_device *_device,
                     struct vk_sync *sync)
{
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   vk_kgsl_sync_file_set_state(sync_file, VK_KGSL_SYNC_FILE_STATE_UNSIGNALED, -1);
   return VK_SUCCESS;
}

static VkResult
vk_kgsl_sync_file_wait(struct vk_device *_device,
                       struct vk_sync *sync,
                       uint64_t wait_value,
                       enum vk_sync_wait_flags wait_flags,
                       uint64_t abs_timeout_ns)
{
   struct tu_device *device = container_of(_device, struct tu_device, vk);
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   /* The sync may be waited on before the submit that signals it, e.g. a
    * vkWaitForFences() racing a vkQueueSubmit() on another thread. The
    * submit path updates the state under submit_mutex and the runtime
    * broadcasts timeline_cond afterwards, so wait for that first.
    */
   if (sync_file->state == VK_KGSL_SYNC_FILE_STATE_UNSIGNALED) {
      if (abs_timeout_ns == 0)
         return VK_TIMEOUT;

      const bool infinite = abs_timeout_ns >= INT64_MAX;
      struct timespec abstime;
      if (!infinite)
         timespec_from_nsec(&abstime, abs_timeout_ns);

      mtx_lock(&device->submit_mutex);
      while (sync_file->state == VK_KGSL_SYNC_FILE_STATE_UNSIGNALED) {
         int ret = infinite ?
            u_cnd_monotonic_wait(&device->timeline_cond,
                                 &device->submit_mutex) :
            u_cnd_monotonic_timedwait(&device->timeline_cond,
                                      &device->submit_mutex, &abstime);
         if (ret != thrd_success) {
            mtx_unlock(&device->submit_mutex);
            if (ret == thrd_timedout)
               return VK_TIMEOUT;

            return vk_errorf(_device, VK_ERROR_UNKNOWN,
                             "sync_file pending wait failed: %d", ret);
         }
      }
      mtx_unlock(&device->submit_mutex);
   }

   if (sync_file->state == VK_KGSL_SYNC_FILE_STATE_SIGNALED)
      return VK_SUCCESS;

   assert(sync_file->state == VK_KGSL_SYNC_FILE_STATE_FD);

   /* Not sync_wait(): its EINTR handling doesn't adjust the timeout
    * correctly. Recompute the remaining time on every pass instead, like
    * wait_timestamp_safe() does.
    */
   while (true) {
      struct pollfd fds = {
         .fd = sync_file->fd,
         .events = POLLIN,
      };

      int ret = poll(&fds, 1, get_relative_ms(abs_timeout_ns));
      if (ret > 0) {
         if (fds.revents & (POLLERR | POLLNVAL)) {
            return vk_errorf(_device, VK_ERROR_UNKNOWN,
                             "sync_file wait failed: fd %d, revents 0x%x",
                             sync_file->fd, fds.revents);
         }
         return VK_SUCCESS;
      }

      if (ret == 0)
         return VK_TIMEOUT;

      const int error = errno;
      if (error != EINTR && error != EAGAIN) {
         return vk_errorf(_device, VK_ERROR_UNKNOWN,
                          "sync_file wait failed: fd %d, %s",
                          sync_file->fd, strerror(error));
      }
   }
}

static VkResult
vk_kgsl_sync_file_import_sync_file(struct vk_device *_device,
                                   struct vk_sync *sync,
                                   int fd)
{
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   /* The type has no .signal, so vk_sync_import_sync_file() passes -1
    * through to here. It means an already signaled payload.
    */
   if (fd < 0) {
      vk_kgsl_sync_file_set_state(sync_file, VK_KGSL_SYNC_FILE_STATE_SIGNALED, -1);
      return VK_SUCCESS;
   }

   /* The runtime closes the caller's fd after a successful import, so keep
    * our own reference. On failure the sync must stay untouched and the
    * caller's fd stays open.
    */
   int dup_fd;
   VkResult result = vk_kgsl_sync_file_dup(_device, fd, &dup_fd);
   if (result != VK_SUCCESS)
      return result;

   vk_kgsl_sync_file_set_state(sync_file, VK_KGSL_SYNC_FILE_STATE_FD, dup_fd);
   return VK_SUCCESS;
}

static VkResult
vk_kgsl_sync_file_export_sync_file(struct vk_device *_device,
                                   struct vk_sync *sync,
                                   int *pFd)
{
   struct vk_kgsl_sync_file *sync_file = container_of(sync, struct vk_kgsl_sync_file, vk);

   switch (sync_file->state) {
   case VK_KGSL_SYNC_FILE_STATE_SIGNALED:
      *pFd = -1;
      return VK_SUCCESS;

   case VK_KGSL_SYNC_FILE_STATE_FD:
      return vk_kgsl_sync_file_dup(_device, sync_file->fd, pFd);

   case VK_KGSL_SYNC_FILE_STATE_UNSIGNALED:
      /* Invalid usage: VUID-VkSemaphoreGetFdInfoKHR-handleType-03254 (and
       * the equivalent rule for fences) requires a signal operation to have
       * been submitted. Exporting -1 would claim the payload is signaled.
       */
      assert(!"Exporting an unsignaled sync_file payload");
      return vk_errorf(_device, VK_ERROR_UNKNOWN,
                       "Cannot export an unsignaled sync_file payload");
   }

   UNREACHABLE("invalid sync_file state");
}

const struct vk_sync_type vk_kgsl_sync_file_type = {
   .size = sizeof(struct vk_kgsl_sync_file),
   .features = static_cast<enum vk_sync_features>(
               VK_SYNC_FEATURE_BINARY |
               VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_RESET),
   .init = vk_kgsl_sync_file_init,
   .finish = vk_kgsl_sync_file_finish,
   .reset = vk_kgsl_sync_file_reset,
   .wait = vk_kgsl_sync_file_wait,
   .import_sync_file = vk_kgsl_sync_file_import_sync_file,
   .export_sync_file = vk_kgsl_sync_file_export_sync_file,
};

enum vk_kgsl_sync_type {
   VK_KGSL_SYNC_TYPE_TIMELINE,
   VK_KGSL_SYNC_TYPE_SYNC_FILE,
};

static enum vk_kgsl_sync_type
vk_kgsl_get_sync_type(struct vk_sync *sync)
{
   const struct vk_sync_type *type = sync->type;

   if (type == &vk_kgsl_timeline_type)
      return VK_KGSL_SYNC_TYPE_TIMELINE;
   if (type == &vk_kgsl_sync_file_type)
      return VK_KGSL_SYNC_TYPE_SYNC_FILE;
   UNREACHABLE("invalid sync type");
}

static struct vk_kgsl_timeline *
vk_kgsl_get_timeline(struct vk_sync *sync)
{
   assert(sync->type == &vk_kgsl_timeline_type);
   return container_of(sync, struct vk_kgsl_timeline, vk);
}

static struct vk_kgsl_sync_file *
vk_kgsl_get_sync_file(struct vk_sync *sync)
{
   assert(sync->type == &vk_kgsl_sync_file_type);
   return container_of(sync, struct vk_kgsl_sync_file, vk);
}

struct tu_kgsl_queue_submit {
   struct util_dynarray commands;
   struct util_dynarray ranges;
   struct util_dynarray bind_cmds;
   struct tu_sparse_vma *cur_vma;
   unsigned cur_vma_range_start;
   VkResult bind_result;
};

static void *
kgsl_submit_create(struct tu_device *device)
{
   return vk_zalloc(&device->vk.alloc, sizeof(struct tu_kgsl_queue_submit), 8,
                    VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
}

static void
kgsl_submit_finish(struct tu_device *device,
                   void *_submit)
{
   struct tu_kgsl_queue_submit *submit =
      static_cast<struct tu_kgsl_queue_submit *>(_submit);

   util_dynarray_fini(&submit->commands);
   util_dynarray_fini(&submit->ranges);
   util_dynarray_fini(&submit->bind_cmds);
   vk_free(&device->vk.alloc, submit);
}

static void
kgsl_submit_add_entries(struct tu_device *device, void *_submit,
                        struct tu_cs_entry *entries, unsigned num_entries)
{
   struct tu_kgsl_queue_submit *submit =
      static_cast<struct tu_kgsl_queue_submit *>(_submit);

   struct kgsl_command_object *cmds = static_cast<struct kgsl_command_object *>(
      util_dynarray_grow(&submit->commands, struct kgsl_command_object,
                      num_entries));

   for (unsigned i = 0; i < num_entries; i++) {
      cmds[i] = (struct kgsl_command_object) {
         .gpuaddr = entries[i].bo->iova + entries[i].offset,
         .size = entries[i].size,
         .flags = KGSL_CMDLIST_IB,
         .id = entries[i].bo->gem_handle,
      };
   }
}

#define TU_KGSL_SPARSE_UNBIND_BO_SIZE (1024 * 1024)

static struct tu_bo *
kgsl_get_sparse_unbind_bo(struct tu_device *device)
{
   mtx_lock(&device->sparse_unbind_bo_mutex);
   if (!device->sparse_unbind_bo) {
      struct tu_bo *bo;
      VkResult result =
         kgsl_bo_init(device, NULL, &bo, TU_KGSL_SPARSE_UNBIND_BO_SIZE, 0, 0,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                      TU_BO_ALLOC_INTERNAL_RESOURCE, NULL,
                      "sparse unbind temporary");
      if (result == VK_SUCCESS)
         device->sparse_unbind_bo = bo;
   }
   mtx_unlock(&device->sparse_unbind_bo_mutex);

   return device->sparse_unbind_bo;
}

static void
kgsl_submit_add_bind(struct tu_device *device,
                     void *_submit,
                     struct tu_sparse_vma *vma, uint64_t vma_offset,
                     struct tu_bo *bo, uint64_t bo_offset,
                     uint64_t size)
{
   struct tu_kgsl_queue_submit *submit =
      static_cast<struct tu_kgsl_queue_submit *>(_submit);

   if (vma != submit->cur_vma) {
      unsigned range_count =
         util_dynarray_num_elements(&submit->ranges,
                                    struct kgsl_gpumem_bind_range);
      if (submit->cur_vma) {
         struct kgsl_gpu_aux_command_bind *last_bind =
            util_dynarray_top_ptr(&submit->bind_cmds,
                                  struct kgsl_gpu_aux_command_bind);
         last_bind->numranges = range_count - submit->cur_vma_range_start;
      }

      struct kgsl_gpu_aux_command_bind bind = {
         .rangeslist = submit->ranges.size,
         .numranges = 0,
         .rangesize = sizeof(struct kgsl_gpumem_bind_range),
         .target = vma->kgsl.virtual_bo->gem_handle,
      };


      util_dynarray_append(&submit->bind_cmds, bind);

      submit->cur_vma = vma;
      submit->cur_vma_range_start = range_count;
   }

   if (submit->bind_result != VK_SUCCESS)
      return;

   if (!bo && (TU_DEBUG(SPARSE_PLACEHOLDER) ||
               device->instance->drirc.misc.sparse_unbind_placeholder)) {
      /* KGSL rejects unbinding a range that is not fully bound, which
       * happens when sparse residency unbinds pages that were never bound.
       * Bind a placeholder over the whole range first so that the unbind
       * that follows is always valid.
       */
      struct tu_bo *placeholder = kgsl_get_sparse_unbind_bo(device);
      if (!placeholder) {
         submit->bind_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
         return;
      }

      for (uint64_t offset = 0; offset < size; offset += placeholder->size) {
         struct kgsl_gpumem_bind_range bind_range = {
            .child_offset = 0,
            .target_offset = vma_offset + offset,
            .length = MIN2(placeholder->size, size - offset),
            .child_id = placeholder->gem_handle,
            .op = KGSL_GPUMEM_RANGE_OP_BIND,
         };
         util_dynarray_append(&submit->ranges, bind_range);
      }
   }

   struct kgsl_gpumem_bind_range range = {
      .child_offset = bo_offset,
      .target_offset = vma_offset,
      .length = size,
      .child_id = bo ? bo->gem_handle : 0,
      .op = bo ? KGSL_GPUMEM_RANGE_OP_BIND : KGSL_GPUMEM_RANGE_OP_UNBIND,
   };

   util_dynarray_append(&submit->ranges, range);
}

/* We don't know the actual CPU pointers until we've finished adding all the
 * bind commands, so we put the offset from the base instead. We need to write
 * the actual pointer after all the ranges are added. We also need to fill out
 * of the size of the last command.
 */
static void
kgsl_bind_finalize(struct tu_kgsl_queue_submit *submit)
{
   unsigned range_count =
      util_dynarray_num_elements(&submit->ranges,
                                 struct kgsl_gpumem_bind_range);
   struct kgsl_gpu_aux_command_bind *last_bind =
      util_dynarray_top_ptr(&submit->bind_cmds,
                            struct kgsl_gpu_aux_command_bind);
   last_bind->numranges = range_count - submit->cur_vma_range_start;

   util_dynarray_foreach (&submit->bind_cmds,
                          struct kgsl_gpu_aux_command_bind, bind) {
      bind->rangeslist += static_cast<uint64_t>(reinterpret_cast<uintptr_t>(submit->ranges.data));
   }
}

struct kgsl_profiling {
   struct kgsl_command_object cmd_obj;

#if HAVE_PERFETTO
   uint64_t start_ts;
#endif
};

static VkResult
kgsl_profiling_alloc(struct kgsl_profiling *profiling,
                     struct tu_queue *queue,
                     struct tu_u_trace_submission_data *u_trace_submission_data)
{
   mtx_lock(&queue->device->kgsl_profiling_mutex);
   VkResult result =
      tu_suballoc_bo_alloc(&u_trace_submission_data->kgsl.timestamp_bo,
                           &queue->device->kgsl_profiling_suballoc,
                           sizeof(struct kgsl_cmdbatch_profiling_buffer), 4);
   mtx_unlock(&queue->device->kgsl_profiling_mutex);
   if (result != VK_SUCCESS)
      return result;

   struct tu_suballoc_bo *bo = &u_trace_submission_data->kgsl.timestamp_bo;
   profiling->cmd_obj = {
      .offset = bo->iova - bo->bo->iova,
      .gpuaddr = bo->bo->iova,
      .size = sizeof(struct kgsl_cmdbatch_profiling_buffer),
      .flags = KGSL_OBJLIST_MEMOBJ | KGSL_OBJLIST_PROFILE,
      .id = bo->bo->gem_handle,
   };

   void *buffer_data = tu_suballoc_bo_map(bo);
   memset(buffer_data, 0, sizeof(struct kgsl_cmdbatch_profiling_buffer));

   return VK_SUCCESS;
}

static void
kgsl_profiling_free(struct kgsl_profiling *profiling,
                    struct tu_queue *queue,
                    struct tu_u_trace_submission_data *u_trace_submission_data)
{
   mtx_lock(&queue->device->kgsl_profiling_mutex);
   tu_suballoc_bo_free(&queue->device->kgsl_profiling_suballoc,
                       &u_trace_submission_data->kgsl.timestamp_bo);
   u_trace_submission_data->kgsl.timestamp_bo = {};
   mtx_unlock(&queue->device->kgsl_profiling_mutex);
}

#if HAVE_PERFETTO
static void
kgsl_profiling_end_perfetto_submit(struct kgsl_profiling *profiling,
                                   struct tu_queue *queue)
{
   struct tu_perfetto_clocks clocks = {};
   tu_perfetto_end_submit(queue, queue->device->submit_count,
                          profiling->start_ts, &clocks);
}
#endif

/* A submit that fails with EPROTO was queued: the error only reports that the
 * context faulted since the last check. The kernel does not copy the
 * timestamp back on error, so read the last queued one instead, which is
 * ours as submits on a context are serialized by submit_mutex.
 */
static int
kgsl_submit_eproto_timestamp(struct tu_queue *queue, uint32_t *timestamp)
{
   struct kgsl_cmdstream_readtimestamp_ctxtid read = {
      .context_id = queue->msm_queue_id,
      .type = KGSL_TIMESTAMP_QUEUED,
   };

   if (safe_ioctl(queue->device->fd, IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID, &read))
      return errno;

   mesa_logw("kgsl: draw context %u reported a GPU fault", queue->msm_queue_id);
   *timestamp = read.timestamp;
   return 0;
}

/* Moves the queue to a new draw context after KGSL invalidated the current
 * one following a GPU fault. Must be called with submit_mutex held.
 */
static bool
kgsl_queue_replace_context(struct tu_queue *queue)
{
   if (!kgsl_queue_can_replace_context(queue))
      return false;

   uint32_t old_id = queue->msm_queue_id, new_id;
   if (kgsl_drawctxt_create_ioctl(queue->device->physical_device->local_fd, &new_id))
      return false;

   mesa_logw("kgsl: draw context %u was invalidated after a GPU fault, "
             "continuing on draw context %u", old_id, new_id);

   queue->kgsl.old_context_ids[queue->kgsl.old_context_count++] = old_id;
   p_atomic_set(&queue->msm_queue_id, new_id);

   /* The last submit's timestamp belongs to the old context, where it counts
    * as signaled. Nothing has been submitted to the new one yet.
    */
   p_atomic_set(&queue->fence, -1);
   return true;
}

static VkResult
kgsl_queue_submit_syncobj(struct tu_queue *queue, void *_submit,
                          struct vk_sync_wait *waits, uint32_t wait_count,
                          struct vk_sync_signal *signals, uint32_t signal_count,
                          struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_kgsl_queue_submit *submit =
      static_cast<struct tu_kgsl_queue_submit *>(_submit);

   struct kgsl_profiling profiling = {};
#if HAVE_PERFETTO
   if (u_trace_submission_data)
      profiling.start_ts = tu_perfetto_begin_submit();
#endif

   if (submit->commands.size == 0 && submit->bind_cmds.size == 0) {
      /* This handles the case where we have a wait and no commands to submit.
       * It is necessary to handle this case separately as the kernel will not
       * advance the GPU timeline if a submit with no commands is made, even
       * though it will return an incremented fence timestamp (which will
       * never be signaled).
       */
      const struct kgsl_syncobj *wait_semaphores[wait_count + 1];
      for (uint32_t i = 0; i < wait_count; i++) {
         wait_semaphores[i] = &container_of(waits[i].sync,
                                            struct vk_kgsl_syncobj, vk)
                                  ->syncobj;
      }

      struct kgsl_syncobj last_submit_sync;
      if (queue->fence >= 0)
         last_submit_sync = (struct kgsl_syncobj) {
            .state = KGSL_SYNCOBJ_STATE_TS,
            .queue = queue,
            .context_id = queue->msm_queue_id,
            .timestamp = (uint32_t) queue->fence,
         };
      else
         last_submit_sync = (struct kgsl_syncobj) {
            .state = KGSL_SYNCOBJ_STATE_SIGNALED,
         };

      wait_semaphores[wait_count] = &last_submit_sync;

      struct kgsl_syncobj wait_sync;
      VkResult result = kgsl_syncobj_merge(queue->device, wait_semaphores, wait_count + 1, &wait_sync);
      if (result != VK_SUCCESS)
         return result;
      assert(wait_sync.state !=
             KGSL_SYNCOBJ_STATE_UNSIGNALED); // Would wait forever

      if (signal_count == 1) {
         /* Move instead of duplicating the syncobj, as we don't need to
          * keep the original one around.
          */
         struct kgsl_syncobj *signal_sync =
            &container_of(signals[0].sync, struct vk_kgsl_syncobj, vk)
                ->syncobj;

         kgsl_syncobj_reset(signal_sync);
         *signal_sync = wait_sync;
      } else {
         struct kgsl_syncobj copies[signal_count];
         for (uint32_t i = 0; i < signal_count; i++) {
            result = kgsl_syncobj_dup(queue->device, &wait_sync, &copies[i]);
            if (result != VK_SUCCESS) {
               for (uint32_t j = 0; j < i; j++)
                  kgsl_syncobj_destroy(&copies[j]);
               kgsl_syncobj_destroy(&wait_sync);
               return result;
            }
         }
         for (uint32_t i = 0; i < signal_count; i++) {
            struct kgsl_syncobj *signal_sync =
               &container_of(signals[i].sync, struct vk_kgsl_syncobj, vk)
                   ->syncobj;
            kgsl_syncobj_reset(signal_sync);
            *signal_sync = copies[i];
         }
         kgsl_syncobj_destroy(&wait_sync);
      }

      kgsl_syncobj_destroy(&last_submit_sync);

      return VK_SUCCESS;
   }

   VkResult result = VK_SUCCESS;
   bool profiling_submitted = false;

   if (submit->bind_cmds.size != 0)
      kgsl_bind_finalize(submit);

   /* Neither survives moving to a new draw context, so a context that ran
    * them is not replaced:
    * - Invalidation drops the commands still queued on the context,
    *   including binds already reported as submitted, which would leave the
    *   application with sparse bindings that silently never happened.
    * - Trace results are later waited on by (queue, fence) alone, which
    *   would be checked against the wrong context.
    */
   if (submit->bind_cmds.size != 0 || u_trace_submission_data)
      queue->kgsl.context_unrecoverable = true;

   const struct kgsl_syncobj *wait_semaphores[wait_count];
   for (uint32_t i = 0; i < wait_count; i++) {
      wait_semaphores[i] = &container_of(waits[i].sync, struct vk_kgsl_syncobj, vk)->syncobj;
   }

   struct kgsl_syncobj wait_sync;
   result = kgsl_syncobj_merge(queue->device, wait_semaphores, wait_count, &wait_sync);
   if (result != VK_SUCCESS)
      return result;
   assert(wait_sync.state != KGSL_SYNCOBJ_STATE_UNSIGNALED); // Would wait forever

   if (u_trace_submission_data) {
      result = kgsl_profiling_alloc(&profiling, queue, u_trace_submission_data);
      if (result != VK_SUCCESS) {
         kgsl_syncobj_destroy(&wait_sync);
         return result;
      }
   }

   struct kgsl_cmd_syncpoint_timestamp ts;
   struct kgsl_cmd_syncpoint_fence fn;
   struct kgsl_command_syncpoint sync = { 0 };
   bool has_sync = false;
   switch (wait_sync.state) {
   case KGSL_SYNCOBJ_STATE_SIGNALED:
      break;

   case KGSL_SYNCOBJ_STATE_TS:
      ts.context_id = wait_sync.context_id;
      ts.timestamp = wait_sync.timestamp;

      has_sync = true;
      sync.type = KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP;
      sync.priv = reinterpret_cast<uintptr_t>(&ts);
      sync.size = sizeof(ts);
      break;

   case KGSL_SYNCOBJ_STATE_FD:
      fn.fd = wait_sync.fd;

      has_sync = true;
      sync.type = KGSL_CMD_SYNCPOINT_TYPE_FENCE;
      sync.priv = reinterpret_cast<uintptr_t>(&fn);
      sync.size = sizeof(fn);
      break;

   default:
      UNREACHABLE("invalid syncobj state");
   }

   int ret;
   uint32_t timestamp = 0;

   if (u_trace_submission_data) {
      struct timespec realtime = {};
      clock_gettime(CLOCK_REALTIME, &realtime);

      struct timespec boottime = {};
      clock_gettime(CLOCK_BOOTTIME, &boottime);

      u_trace_submission_data->kgsl.submit = {
         .realtime_ns = timespec_to_nsec(&realtime),
         .boottime_ns = timespec_to_nsec(&boottime),
      };
   }

   if (submit->bind_cmds.size == 0) {
      struct kgsl_gpu_command req = {
         .flags = KGSL_CMDBATCH_SUBMIT_IB_LIST,
         .cmdlist = reinterpret_cast<uintptr_t>(submit->commands.data),
         .cmdsize = sizeof(struct kgsl_command_object),
         .numcmds = util_dynarray_num_elements(&submit->commands,
                                               struct kgsl_command_object),
         .synclist = reinterpret_cast<uintptr_t>(&sync),
         .syncsize = sizeof(sync),
         .numsyncs = has_sync != 0 ? 1 : 0,
         .context_id = queue->msm_queue_id,
      };

      if (profiling.cmd_obj.size) {
         req.flags |= KGSL_CMDBATCH_PROFILING;
         req.objlist = reinterpret_cast<uintptr_t>(&profiling.cmd_obj);
         req.objsize = sizeof(struct kgsl_command_object);
         req.numobjs = 1;
      }

      int error;
      for (unsigned attempt = 0;; attempt++) {
         ret = safe_ioctl(queue->device->physical_device->local_fd,
                          IOCTL_KGSL_GPU_COMMAND, &req);

         error = ret ? errno : 0;
         /* EPROTO - Device faulted since the last check. */
         profiling_submitted = profiling.cmd_obj.size && (ret == 0 || error == EPROTO);
         if (ret && error == EPROTO && queue->kgsl.fault_recovery) {
            error = kgsl_submit_eproto_timestamp(queue, &req.timestamp);
            ret = error ? -1 : 0;
         }

         /* EDEADLK - the context was invalidated after a GPU fault, ENOENT -
          * it is gone. Nothing was queued: retry once on a new context.
          */
         if (ret && attempt == 0 && (error == EDEADLK || error == ENOENT)) {
            const uint32_t old_id = queue->msm_queue_id;
            if (kgsl_queue_replace_context(queue)) {
               req.context_id = queue->msm_queue_id;
               /* Everything on the old context counts as signaled. */
               if (has_sync && sync.type == KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP &&
                   ts.context_id == old_id)
                  req.numsyncs = 0;
               continue;
            }
         }
         break;
      }

      if (ret) {
         kgsl_syncobj_destroy(&wait_sync);
         result = vk_device_set_lost(&queue->device->vk, "submit failed: %s\n", strerror(error));
         goto fail_submit;
      }
      timestamp = req.timestamp;
   } else {
      /* kgsl doesn't support multiple bind commands at once */
      uint32_t i = 0;
      util_dynarray_foreach(&submit->bind_cmds,
                            struct kgsl_gpu_aux_command_bind, bind) {
         bool do_sync = has_sync && i == 0;

         struct kgsl_gpu_aux_command_generic aux = {
            .priv = reinterpret_cast<uintptr_t>(bind),
            .size = sizeof(*bind),
            .type = KGSL_GPU_AUX_COMMAND_BIND,
         };

         uint32_t flags = KGSL_GPU_AUX_COMMAND_BIND;
         if (do_sync)
            flags |= KGSL_GPU_AUX_COMMAND_SYNC;

         struct kgsl_gpu_aux_command req = {
            .flags = flags,
            .cmdlist = reinterpret_cast<uintptr_t>(&aux),
            .cmdsize = sizeof(aux),
            .numcmds = 1,
            .synclist = reinterpret_cast<uintptr_t>(&sync),
            .syncsize = sizeof(sync),
            .numsyncs = do_sync ? 1 : 0,
            .context_id = queue->msm_queue_id,
         };
         ret = safe_ioctl(queue->device->physical_device->local_fd,
                          IOCTL_KGSL_GPU_AUX_COMMAND, &req);

         int error = ret ? errno : 0;
         if (ret && error == EPROTO && queue->kgsl.fault_recovery) {
            error = kgsl_submit_eproto_timestamp(queue, &req.timestamp);
            ret = error ? -1 : 0;
         }

         if (ret) {
            kgsl_syncobj_destroy(&wait_sync);
            result = vk_device_set_lost(&queue->device->vk, "bind submit failed: %s\n", strerror(error));
            goto fail_submit;
         }

         timestamp = req.timestamp;
         i++;
      }
   }

#if HAVE_PERFETTO
   if (u_trace_submission_data)
      kgsl_profiling_end_perfetto_submit(&profiling, queue);
#endif

   kgsl_syncobj_destroy(&wait_sync);

   p_atomic_set(&queue->fence, timestamp);

   for (uint32_t i = 0; i < signal_count; i++) {
      struct kgsl_syncobj *signal_sync =
         &container_of(signals[i].sync, struct vk_kgsl_syncobj, vk)
             ->syncobj;

      kgsl_syncobj_reset(signal_sync);
      signal_sync->state = KGSL_SYNCOBJ_STATE_TS;
      signal_sync->queue = queue;
      signal_sync->context_id = queue->msm_queue_id;
      signal_sync->timestamp = timestamp;
   }

fail_submit:
   if (result != VK_SUCCESS && u_trace_submission_data && !profiling_submitted)
      kgsl_profiling_free(&profiling, queue, u_trace_submission_data);

   return result;
}

struct kgsl_queue_submit_timeline_state {
   void *mem_ctx { NULL };

   template<typename elem_type, size_t num_stack_elements>
   struct stack_array {
      elem_type stack_data[num_stack_elements];
      elem_type *data;
   };

   template<typename elem_type, size_t num_stack_elements>
   void init_stack_array(stack_array<elem_type, num_stack_elements>* array,
                         size_t num_elements)
   {
      if (num_elements > num_stack_elements) {
         if (!mem_ctx)
            mem_ctx = ralloc_context(NULL);
         array->data = rzalloc_array(mem_ctx, elem_type, num_elements);
      } else {
         array->data = array->stack_data;
      }
   }

   uint32_t num_wait_timelines { 0 };
   stack_array<struct kgsl_timeline_val, 8> wait_timeline_vals;

   struct {
      int fd { -1 };
      bool owned { false };
   } wait_sync_files;

   uint32_t num_signal_timelines { 0 };
   stack_array<struct kgsl_timeline_val, 8> signal_timeline_vals;

   uint32_t num_signal_sync_files { 0 };
   stack_array<struct vk_kgsl_sync_file *, 2> signal_sync_files;

   uint32_t num_cmd_syncpoints { 0 };
   stack_array<struct kgsl_command_syncpoint, 2> cmd_syncpoints;
};

static void
kgsl_queue_submit_timeline_state_finish(struct kgsl_queue_submit_timeline_state *state)
{
   if (state->wait_sync_files.owned)
      close(state->wait_sync_files.fd);

   ralloc_free(state->mem_ctx);
}

static VkResult
kgsl_queue_submit_timeline_handle_signals(struct kgsl_queue_submit_timeline_state *state,
                                          struct tu_queue *queue,
                                          uint32_t timestamp)
{
   if (state->num_signal_timelines) {
      struct kgsl_cmd_syncpoint_timestamp cmd_queue_syncpoint_timestamp = {
         .context_id = queue->msm_queue_id,
         .timestamp = timestamp,
      };

      struct kgsl_command_syncpoint cmd_queue_syncpoint = {
         .priv = reinterpret_cast<uintptr_t>(&cmd_queue_syncpoint_timestamp),
         .size = sizeof(struct kgsl_cmd_syncpoint_timestamp),
         .type = KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP,
      };

      struct kgsl_gpu_aux_command_timeline aux_cmd_timeline = {
         .timelines = reinterpret_cast<uintptr_t>(state->signal_timeline_vals.data),
         .count = state->num_signal_timelines,
         .timelines_size = sizeof(struct kgsl_timeline_val),
      };

      struct kgsl_gpu_aux_command_generic aux_cmd_generic_timeline = {
         .priv = reinterpret_cast<uintptr_t>(&aux_cmd_timeline),
         .size = sizeof(struct kgsl_gpu_aux_command_timeline),
         .type = KGSL_GPU_AUX_COMMAND_TIMELINE,
      };

      struct kgsl_gpu_aux_command aux_cmd = {
         .flags = KGSL_GPU_AUX_COMMAND_TIMELINE | KGSL_GPU_AUX_COMMAND_SYNC,
         .cmdlist = reinterpret_cast<uintptr_t>(&aux_cmd_generic_timeline),
         .cmdsize = sizeof(struct kgsl_gpu_aux_command_generic),
         .numcmds = 1,
         .synclist = reinterpret_cast<uintptr_t>(&cmd_queue_syncpoint),
         .syncsize = sizeof(struct kgsl_command_syncpoint),
         .numsyncs = 1,
         .context_id = queue->kgsl.aux_queue_id,
      };

      int ret = safe_ioctl(queue->device->physical_device->local_fd,
                           IOCTL_KGSL_GPU_AUX_COMMAND, &aux_cmd);
      if (ret)
         return vk_device_set_lost(&queue->device->vk, "submit failed: %m");
   }

   for (uint32_t i = 0; i < state->num_signal_sync_files; ++i) {
      struct kgsl_timestamp_event_fence ts_event_fence = { .fence_fd = -1 };
      struct kgsl_timestamp_event ts_event = {
         .type = KGSL_TIMESTAMP_EVENT_FENCE,
         .timestamp = timestamp,
         .context_id = queue->msm_queue_id,
         .priv = &ts_event_fence,
         .len = sizeof(struct kgsl_timestamp_event_fence),
      };

      int ret = safe_ioctl(queue->device->physical_device->local_fd,
                           IOCTL_KGSL_TIMESTAMP_EVENT, &ts_event);
      if (ret)
         return vk_device_set_lost(&queue->device->vk, "submit failed: %m");

      vk_kgsl_sync_file_set_state(state->signal_sync_files.data[i],
                                  VK_KGSL_SYNC_FILE_STATE_FD, ts_event_fence.fence_fd);
   }

   return VK_SUCCESS;
}

static VkResult
kgsl_queue_submit_timeline(struct tu_queue *queue, void *_submit,
                           struct vk_sync_wait *waits, uint32_t wait_count,
                           struct vk_sync_signal *signals, uint32_t signal_count,
                           struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_kgsl_queue_submit *submit =
      (struct tu_kgsl_queue_submit *)_submit;

   struct kgsl_profiling profiling = { 0 };
   if (u_trace_submission_data) {
#if HAVE_PERFETTO
      profiling.start_ts = tu_perfetto_begin_submit();
#endif
   }

   struct kgsl_queue_submit_timeline_state state = { 0 };
   int ret = 0;

   for (uint32_t i = 0; i < wait_count; ++i) {
      switch (vk_kgsl_get_sync_type(waits[i].sync)) {
      case VK_KGSL_SYNC_TYPE_TIMELINE:
         ++state.num_wait_timelines;
         break;
      case VK_KGSL_SYNC_TYPE_SYNC_FILE:
      {
         struct vk_kgsl_sync_file *sync_file = vk_kgsl_get_sync_file(waits[i].sync);
         switch (sync_file->state) {
         case VK_KGSL_SYNC_FILE_STATE_UNSIGNALED:
            assert(!"invalid state for a wait vk_kgsl_sync_file");
            break;
         case VK_KGSL_SYNC_FILE_STATE_SIGNALED:
            break;
         case VK_KGSL_SYNC_FILE_STATE_FD:
            if (state.wait_sync_files.fd != -1) {
               int fd = sync_merge("tu_knl_kgsl", state.wait_sync_files.fd, sync_file->fd);
               if (fd >= 0) {
                  if (state.wait_sync_files.owned)
                     close(state.wait_sync_files.fd);
                  state.wait_sync_files = { .fd = fd, .owned = true };
               } else {
                  ret = -errno;
               }
            } else {
               state.wait_sync_files.fd = sync_file->fd;
            }
            break;
         }
         break;
      }
      }

      if (ret)
         break;
   }

   if (ret) {
      kgsl_queue_submit_timeline_state_finish(&state);
      return vk_errorf(&queue->device->vk, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "wait sync_file handling failed");
   }

   state.init_stack_array(&state.wait_timeline_vals, state.num_wait_timelines);
   {
      uint32_t wait_timeline_vals_idx = 0;

      for (uint32_t i = 0; i < wait_count; ++i) {
         if (vk_kgsl_get_sync_type(waits[i].sync) != VK_KGSL_SYNC_TYPE_TIMELINE)
            continue;

         struct vk_kgsl_timeline *timeline = vk_kgsl_get_timeline(waits[i].sync);
         state.wait_timeline_vals.data[wait_timeline_vals_idx++] = {
            .seqno = waits[i].wait_value,
            .timeline = timeline->id,
         };
      }

      assert(wait_timeline_vals_idx == state.num_wait_timelines);
   }

   struct kgsl_cmd_syncpoint_timeline cmd_syncpoint_wait_timeline_vals = {
      .timelines = reinterpret_cast<uintptr_t>(state.wait_timeline_vals.data),
      .count = state.num_wait_timelines,
      .timelines_size = sizeof(struct kgsl_timeline_val),
   };

   struct kgsl_cmd_syncpoint_fence cmd_syncpoint_fence = {
      .fd = state.wait_sync_files.fd,
   };

   if (state.num_wait_timelines)
      ++state.num_cmd_syncpoints;
   if (cmd_syncpoint_fence.fd >= 0)
      ++state.num_cmd_syncpoints;

   state.init_stack_array(&state.cmd_syncpoints, state.num_cmd_syncpoints);
   {
      uint32_t cmd_syncpoints_idx = 0;

      if (state.num_wait_timelines) {
         state.cmd_syncpoints.data[cmd_syncpoints_idx++] = {
            .priv = reinterpret_cast<uintptr_t>(&cmd_syncpoint_wait_timeline_vals),
            .size = sizeof(struct kgsl_cmd_syncpoint_timeline),
            .type = KGSL_CMD_SYNCPOINT_TYPE_TIMELINE,
         };
      }

      if (cmd_syncpoint_fence.fd >= 0) {
         state.cmd_syncpoints.data[cmd_syncpoints_idx++] = {
            .priv = reinterpret_cast<uintptr_t>(&cmd_syncpoint_fence),
            .size = sizeof(struct kgsl_cmd_syncpoint_fence),
            .type = KGSL_CMD_SYNCPOINT_TYPE_FENCE,
         };
      }

      assert(cmd_syncpoints_idx == state.num_cmd_syncpoints);
   }

   for (uint32_t i = 0; i < signal_count; ++i) {
      switch (vk_kgsl_get_sync_type(signals[i].sync)) {
      case VK_KGSL_SYNC_TYPE_TIMELINE:
         ++state.num_signal_timelines;
         break;
      case VK_KGSL_SYNC_TYPE_SYNC_FILE:
         ++state.num_signal_sync_files;
         break;
      }
   }

   state.init_stack_array(&state.signal_timeline_vals, state.num_signal_timelines);
   state.init_stack_array(&state.signal_sync_files, state.num_signal_sync_files);
   {
      uint32_t signal_timeline_vals_idx = 0;
      uint32_t signal_sync_files_idx = 0;

      for (uint32_t i = 0; i < signal_count; ++i) {
         switch (vk_kgsl_get_sync_type(signals[i].sync)) {
         case VK_KGSL_SYNC_TYPE_TIMELINE:
         {
            struct vk_kgsl_timeline *timeline = vk_kgsl_get_timeline(signals[i].sync);
            state.signal_timeline_vals.data[signal_timeline_vals_idx++] = {
               .seqno = signals[i].signal_value,
               .timeline = timeline->id
            };
            break;
         }
         case VK_KGSL_SYNC_TYPE_SYNC_FILE:
            state.signal_sync_files.data[signal_sync_files_idx++] = vk_kgsl_get_sync_file(signals[i].sync);
            break;
         }
      }

      assert(signal_timeline_vals_idx == state.num_signal_timelines);
      assert(signal_sync_files_idx == state.num_signal_sync_files);
   }

   if (submit->commands.size == 0 && submit->bind_cmds.size == 0) {
      VkResult result = VK_SUCCESS;

      if (!state.num_cmd_syncpoints && !state.num_signal_timelines && !state.num_signal_sync_files) {
         kgsl_queue_submit_timeline_state_finish(&state);
         return result;
      }

      if (state.num_cmd_syncpoints) {
         struct kgsl_gpu_command req = {
            .flags = KGSL_CMDBATCH_SYNC,
            .synclist = reinterpret_cast<uintptr_t>(state.cmd_syncpoints.data),
            .syncsize = sizeof(struct kgsl_command_syncpoint),
            .numsyncs = state.num_cmd_syncpoints,
            .context_id = queue->msm_queue_id,
         };

         ret = safe_ioctl(queue->device->physical_device->local_fd,
                          IOCTL_KGSL_GPU_COMMAND, &req);
         if (ret) {
            result = vk_device_set_lost(&queue->device->vk, "submit failed: %m");
            goto fail_empty_submit;
         }
      }

      if (state.num_signal_timelines || state.num_signal_sync_files) {
         struct kgsl_gpu_command req = {
            .flags = KGSL_CMDBATCH_MARKER,
            .context_id = queue->msm_queue_id,
         };

         ret = safe_ioctl(queue->device->physical_device->local_fd,
                          IOCTL_KGSL_GPU_COMMAND, &req);
         if (ret) {
            result = vk_device_set_lost(&queue->device->vk, "submit failed: %m");
            goto fail_empty_submit;
         }

         result = kgsl_queue_submit_timeline_handle_signals(&state, queue, req.timestamp);
         if (result != VK_SUCCESS)
            goto fail_empty_submit;

         p_atomic_set(&queue->fence, req.timestamp);
      }

fail_empty_submit:
      kgsl_queue_submit_timeline_state_finish(&state);
      return result;
   }

   /* For sanity: we're either dealing with commands or binds. In either case,
    * the first dispatched command should wait on the specified timelines.
    * An additional aux command will take care of timeline signals.
    */
   assert((submit->commands.size == 0) ^ (submit->bind_cmds.size == 0));

   if (u_trace_submission_data) {
      VkResult result = kgsl_profiling_alloc(&profiling, queue, u_trace_submission_data);
      if (result != VK_SUCCESS) {
         kgsl_queue_submit_timeline_state_finish(&state);
         return result;
      }
   }

   uint32_t timestamp = 0;
   VkResult result = VK_SUCCESS;
   bool profiling_submitted = false;

   if (u_trace_submission_data) {
      struct timespec realtime = {};
      clock_gettime(CLOCK_REALTIME, &realtime);

      struct timespec boottime = {};
      clock_gettime(CLOCK_BOOTTIME, &boottime);

      u_trace_submission_data->kgsl.submit = {
         .realtime_ns = timespec_to_nsec(&realtime),
         .boottime_ns = timespec_to_nsec(&boottime),
      };
   }

   if (submit->commands.size != 0) {
      struct kgsl_gpu_command req = {
         .flags = KGSL_CMDBATCH_SUBMIT_IB_LIST,
         .cmdlist = (uint64_t)(uintptr_t) submit->commands.data,
         .cmdsize = sizeof(struct kgsl_command_object),
         .numcmds = util_dynarray_num_elements(&submit->commands,
                                               struct kgsl_command_object),
         .context_id = queue->msm_queue_id,
      };

      if (state.num_cmd_syncpoints) {
         req.synclist = reinterpret_cast<uintptr_t>(state.cmd_syncpoints.data);
         req.syncsize = sizeof(struct kgsl_command_syncpoint);
         req.numsyncs = state.num_cmd_syncpoints;
      }

      if (profiling.cmd_obj.size) {
         req.flags |= KGSL_CMDBATCH_PROFILING;
         req.objlist = (uintptr_t) &profiling.cmd_obj;
         req.objsize = sizeof(struct kgsl_command_object);
         req.numobjs = 1;
      }

      ret = safe_ioctl(queue->device->physical_device->local_fd,
                       IOCTL_KGSL_GPU_COMMAND, &req);

      /* EPROTO - Device faulted since the last check. */
      profiling_submitted = profiling.cmd_obj.size && (ret == 0 || errno == EPROTO);
      if (ret) {
         result = vk_device_set_lost(&queue->device->vk, "submit failed: %m");
         goto fail_submit;
      }

      timestamp = req.timestamp;
   }

   if (submit->bind_cmds.size != 0) {
      kgsl_bind_finalize(submit);

      uint32_t i = 0;
      util_dynarray_foreach(&submit->bind_cmds,
                            struct kgsl_gpu_aux_command_bind, bind) {
         struct kgsl_gpu_aux_command_generic aux_cmd_generic = {
            .priv = reinterpret_cast<uintptr_t>(bind),
            .size = sizeof(struct kgsl_gpu_aux_command_bind),
            .type = KGSL_GPU_AUX_COMMAND_BIND,
         };

         struct kgsl_gpu_aux_command aux_cmd = {
            .flags = KGSL_GPU_AUX_COMMAND_BIND,
            .cmdlist = reinterpret_cast<uintptr_t>(&aux_cmd_generic),
            .cmdsize = sizeof(struct kgsl_gpu_aux_command_generic),
            .numcmds = 1,
            .context_id = queue->msm_queue_id,
         };

         if (i == 0 && state.num_cmd_syncpoints) {
            aux_cmd.flags |= KGSL_GPU_AUX_COMMAND_SYNC;
            aux_cmd.synclist = reinterpret_cast<uintptr_t>(state.cmd_syncpoints.data);
            aux_cmd.syncsize = sizeof(struct kgsl_command_syncpoint);
            aux_cmd.numsyncs = state.num_cmd_syncpoints;
         }

         ret = safe_ioctl(queue->device->physical_device->local_fd,
                          IOCTL_KGSL_GPU_AUX_COMMAND, &aux_cmd);
         if (ret) {
            result = vk_device_set_lost(&queue->device->vk, "submit failed: %m");
            goto fail_submit;
         }

         timestamp = aux_cmd.timestamp;
         ++i;
      }
   }

#if HAVE_PERFETTO
   if (u_trace_submission_data)
      kgsl_profiling_end_perfetto_submit(&profiling, queue);
#endif

   result = kgsl_queue_submit_timeline_handle_signals(&state, queue, timestamp);
   if (result != VK_SUCCESS)
      goto fail_submit;

   p_atomic_set(&queue->fence, timestamp);

fail_submit:
   if (result != VK_SUCCESS && u_trace_submission_data && !profiling_submitted)
      kgsl_profiling_free(&profiling, queue, u_trace_submission_data);

   kgsl_queue_submit_timeline_state_finish(&state);
   return result;
}

static VkResult
kgsl_queue_submit(struct tu_queue *queue, void *submit,
                  struct vk_sync_wait *waits, uint32_t wait_count,
                  struct vk_sync_signal *signals, uint32_t signal_count,
                  struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_kgsl_queue_submit *kgsl_submit =
      static_cast<struct tu_kgsl_queue_submit *>(submit);
   if (kgsl_submit->bind_result != VK_SUCCESS)
      return vk_error(queue, kgsl_submit->bind_result);

   switch (queue->device->physical_device->kgsl_sync_impl_type) {
   case TU_KGSL_SYNC_IMPL_TYPE_SYNCOBJ:
      return kgsl_queue_submit_syncobj(queue, submit,
                                       waits, wait_count,
                                       signals, signal_count,
                                       u_trace_submission_data);
   case TU_KGSL_SYNC_IMPL_TYPE_TIMELINE:
      return kgsl_queue_submit_timeline(queue, submit,
                                        waits, wait_count,
                                        signals, signal_count,
                                        u_trace_submission_data);
   }

   return VK_ERROR_UNKNOWN;
}

static int
kgsl_read_calibrated_ts(int fd, uint64_t *ts)
{
   uint32_t source = KGSL_CALIBRATED_TIME_DOMAIN_DEVICE;
   struct kgsl_read_calibrated_timestamps req = {
      .sources = (uint64_t) (uintptr_t) &source,
      .ts = (uint64_t) (uintptr_t) ts,
      .count = 1,
   };

   if (safe_ioctl(fd, IOCTL_KGSL_READ_CALIBRATED_TIMESTAMPS, &req))
      return -errno;

   return 0;
}

static bool
kgsl_time_domain(VkTimeDomainKHR domain, uint32_t *source)
{
   switch (domain) {
   case VK_TIME_DOMAIN_DEVICE_KHR:
      *source = KGSL_CALIBRATED_TIME_DOMAIN_DEVICE;
      return true;
   case VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR:
      *source = KGSL_CALIBRATED_TIME_DOMAIN_MONOTONIC;
      return true;
   case VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR:
      *source = KGSL_CALIBRATED_TIME_DOMAIN_MONOTONIC_RAW;
      return true;
   default:
      return false;
   }
}

/* KGSL samples all of the requested domains together in the kernel. */
static VkResult
kgsl_device_get_calibrated_timestamps(struct tu_device *dev,
                                      uint32_t count,
                                      const VkCalibratedTimestampInfoKHR *infos,
                                      uint64_t *ts,
                                      uint64_t *max_deviation)
{
   uint32_t sources[KGSL_CALIBRATED_TIME_DOMAIN_MAX];
   uint64_t source_ts[KGSL_CALIBRATED_TIME_DOMAIN_MAX];
   uint32_t source_idx[KGSL_CALIBRATED_TIME_DOMAIN_MAX];
   uint32_t source_count = 0;

   for (uint32_t i = 0; i < KGSL_CALIBRATED_TIME_DOMAIN_MAX; i++)
      source_idx[i] = UINT32_MAX;

   /* Sample each domain only once even if it is requested multiple times. */
   for (uint32_t i = 0; i < count; i++) {
      uint32_t source;
      if (!kgsl_time_domain(infos[i].timeDomain, &source))
         return VK_ERROR_FEATURE_NOT_PRESENT;

      if (source_idx[source] == UINT32_MAX) {
         source_idx[source] = source_count;
         sources[source_count++] = source;
      }
   }

   struct kgsl_read_calibrated_timestamps req = {
      .sources = (uint64_t) (uintptr_t) sources,
      .ts = (uint64_t) (uintptr_t) source_ts,
      .count = source_count,
   };

   /* This may fail after system suspend until the GPU is woken up and KGSL reseeds the CX timer.
    * It's rather awkward since Vulkan doesn't expect the call to fail for such reason,
    * so while misleading, we return the only allowed error.
    */
   if (safe_ioctl(dev->fd, IOCTL_KGSL_READ_CALIBRATED_TIMESTAMPS, &req))
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   for (uint32_t i = 0; i < count; i++) {
      uint32_t source;
      kgsl_time_domain(infos[i].timeDomain, &source);
      ts[i] = source_ts[source_idx[source]];
   }

   /* See vk_time_max_deviation(). */
   uint64_t max_clock_period =
      source_idx[KGSL_CALIBRATED_TIME_DOMAIN_DEVICE] != UINT32_MAX ? dev->vk.device_time_domain_period : 1;
   *max_deviation = req.deviation + max_clock_period;

   return VK_SUCCESS;
}

static VkResult
kgsl_device_init(struct tu_device *dev)
{
   dev->fd = dev->physical_device->local_fd;
   mtx_init(&dev->sparse_unbind_bo_mutex, mtx_plain);
   return VK_SUCCESS;
}

static void
kgsl_device_finish(struct tu_device *dev)
{
   if (dev->sparse_unbind_bo)
      kgsl_bo_finish(dev, dev->sparse_unbind_bo);
   mtx_destroy(&dev->sparse_unbind_bo_mutex);
}

static int
kgsl_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   return kgsl_read_calibrated_ts(dev->fd, ts);
}

static int
kgsl_device_get_suspend_count(struct tu_device *dev, uint64_t *suspend_count)
{
   /* kgsl doesn't have a way to get it */
   *suspend_count = 0;
   return 0;
}

static VkResult
kgsl_device_check_status(struct tu_device *device)
{
   for (unsigned i = 0; i < TU_MAX_QUEUE_FAMILIES; i++) {
      for (unsigned q = 0; q < device->queue_count[i]; q++) {
         /* Emulated queues share the real queue's context and have no
          * kernel submitqueue of their own, so skip them.
          */
         if (vk_queue_is_emulated(&device->queues[i][q].vk))
            continue;

         /* KGSL's KGSL_PROP_GPU_RESET_STAT takes the u32 msm_queue_id and returns a
         * KGSL_CTX_STAT_* for the worst reset that happened since the last time it
         * was queried on that queue.
         */
         struct tu_queue *queue = &device->queues[i][q];
         uint32_t context_id = p_atomic_read(&queue->msm_queue_id);
         uint32_t value = context_id;
         VkResult status = get_kgsl_prop(device->fd, KGSL_PROP_GPU_RESET_STAT,
                                       &value, sizeof(value));
         if (status != VK_SUCCESS)
            return vk_device_set_lost(&device->vk, "Failed to get GPU reset status");

         /* KGSL marks a context guilty when it invalidates it after a fault.
          * If the queue will move to a new context on its next submit, the
          * device is not lost. This runs outside submit_mutex, so it may
          * race with a submit that makes the context unrecoverable; that
          * submit then loses the device itself.
          */
         if (value == KGSL_CTX_STAT_GUILTY_CONTEXT_RESET_EXT &&
             kgsl_queue_can_replace_context(queue)) {
            mesa_logw("kgsl: draw context %u faulted and will be replaced",
                      context_id);
            continue;
         }

         if (value != KGSL_CTX_STAT_NO_ERROR &&
            value != KGSL_CTX_STAT_INNOCENT_CONTEXT_RESET_EXT) {
            return vk_device_set_lost(&device->vk, "GPU faulted or hung");
         }
      }
   }

   return VK_SUCCESS;
}

static void
kgsl_device_trace_submission_complete(struct tu_device *device,
                                      struct tu_u_trace_submission_data *u_trace_submission_data)
{
#if HAVE_PERFETTO
   struct tu_suballoc_bo *bo = &u_trace_submission_data->kgsl.timestamp_bo;
   struct kgsl_cmdbatch_profiling_buffer *profiling_buffer =
      static_cast<struct kgsl_cmdbatch_profiling_buffer *>(tu_suballoc_bo_map(bo));

   /* Initially use the current GPU timestamp offset, in case we bail early. */
   u_trace_submission_data->gpu_ts_offset = device->perfetto.kgsl_clocks.gpu_ts_offset;

   /* Bail if somehow no gpu tick data was set. */
   if (!profiling_buffer->gpu_ticks_queued)
      return;

   /* We have submit-time samples of realtime and boottime clocks. We do another
    * sampling here, calculate the drift, and bail if it's larger than 100us.
    */
   struct timespec realtime = {};
   clock_gettime(CLOCK_REALTIME, &realtime);

   struct timespec boottime = {};
   clock_gettime(CLOCK_BOOTTIME, &boottime);

   int64_t drift_ns = ((int64_t) timespec_to_nsec(&realtime) - (int64_t) timespec_to_nsec(&boottime)) -
      ((int64_t) u_trace_submission_data->kgsl.submit.realtime_ns - (int64_t) u_trace_submission_data->kgsl.submit.boottime_ns);
   if (std::abs(drift_ns) > 100000)
      return;

   /* The profiling buffer will contain wall-time of when the submit was queued onto
    * the ring buffer. This value should slot between the wall-times taken just before
    * the submission and after its completion above. Bail if it's outside of that range.
    */
   uint64_t queued_walltime_ns = profiling_buffer->wall_clock_s * NSEC_PER_SEC +
      profiling_buffer->wall_clock_ns;
   if (queued_walltime_ns < u_trace_submission_data->kgsl.submit.realtime_ns ||
       queued_walltime_ns > timespec_to_nsec(&realtime))
      return;

   uint64_t cpu_ns = u_trace_submission_data->kgsl.submit.boottime_ns +
      (queued_walltime_ns - u_trace_submission_data->kgsl.submit.realtime_ns);
   if (cpu_ns > device->perfetto.kgsl_clocks.cpu) {
      struct tu_perfetto_clocks clocks = {
         .cpu = cpu_ns,
         .gpu_ts = tu_device_ticks_to_ns(device, profiling_buffer->gpu_ticks_queued),
         .gpu_ts_offset = device->perfetto.kgsl_clocks.gpu_ts_offset,
      };

      /* Throttle clock syncs by default. But also always emit if a GPU reset
       * requires an updated timestamp offset.
       */
      bool emit_clock_sync = clocks.cpu >= device->perfetto.next_clock_sync_ns;

      /* If the GPU timestamp went backwards, let's set up a timestamp offset that
       * will project the current and all future GPU timestamps to where we would expect
       * them to be given the boot-time delta.
       */
      if (clocks.gpu_ts < device->perfetto.kgsl_clocks.gpu_ts) {
         clocks.gpu_ts_offset = device->perfetto.kgsl_clocks.gpu_ts_offset + device->perfetto.kgsl_clocks.gpu_ts +
            (clocks.cpu - device->perfetto.kgsl_clocks.cpu) - clocks.gpu_ts;
         emit_clock_sync = true;
      }

      device->perfetto.kgsl_clocks = clocks;
      u_trace_submission_data->gpu_ts_offset = clocks.gpu_ts_offset;

      if (emit_clock_sync) {
         tu_perfetto_emit_clock_sync(&clocks);
         device->perfetto.next_clock_sync_ns = clocks.cpu + 30000000;
      }
   }

   /* TODO: The profiling buffer has useful timestamps that we can use to display
    * timespans of when the submission was pending and then executing on the
    * ring buffer.
    */
#endif
}

static const struct tu_knl kgsl_knl_funcs = {
      .name = "kgsl",

      .device_init = kgsl_device_init,
      .device_finish = kgsl_device_finish,
      .device_get_gpu_timestamp = kgsl_device_get_gpu_timestamp,
      .device_get_calibrated_timestamps = kgsl_device_get_calibrated_timestamps,
      .device_get_suspend_count = kgsl_device_get_suspend_count,
      .device_check_status = kgsl_device_check_status,
      .device_trace_submission_complete = kgsl_device_trace_submission_complete,
      .submitqueue_new = kgsl_submitqueue_new,
      .submitqueue_close = kgsl_submitqueue_close,
      .bo_init = kgsl_bo_init,
      .bo_init_dmabuf = kgsl_bo_init_dmabuf,
      .bo_init_host_ptr = kgsl_bo_init_host_ptr,
      .bo_export_dmabuf = kgsl_bo_export_dmabuf,
      .bo_map = kgsl_bo_map,
      .bo_allow_dump = kgsl_bo_allow_dump,
      .bo_finish = kgsl_bo_finish,
      .submit_create = kgsl_submit_create,
      .submit_finish = kgsl_submit_finish,
      .submit_add_entries = kgsl_submit_add_entries,
      .submit_add_bind = kgsl_submit_add_bind,
      .queue_submit = kgsl_queue_submit,
      .queue_wait_fence = kgsl_queue_wait_fence,
      .sparse_vma_init = kgsl_sparse_vma_init,
      .sparse_vma_finish = kgsl_sparse_vma_finish,
};

static bool
tu_kgsl_get_bool_prop(int fd, unsigned prop)
{
   uint32_t value;
   int ret = get_kgsl_prop(fd, prop, &value, sizeof(value));
   if (ret)
      return false;

   return value;
}

static bool
tu_kgsl_get_raytracing(int fd)
{
   return tu_kgsl_get_bool_prop(fd, KGSL_PROP_IS_RAYTRACING_ENABLED);
}

/* Kernels that predate KGSL_PROP_IS_AQE_ENABLED do not report the AQE at
 * all; only an explicit "disabled" rules it out.
 */
static bool
tu_kgsl_get_aqe(int fd)
{
   uint32_t value;
   if (get_kgsl_prop(fd, KGSL_PROP_IS_AQE_ENABLED, &value, sizeof(value)) != VK_SUCCESS)
      return true;

   return value;
}

VkResult
tu_knl_kgsl_load(struct tu_instance *instance, int fd)
{
   if (instance->vk.enabled_extensions.KHR_display) {
      return vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED,
                       "I can't KHR_display");
   }

   struct tu_physical_device *device = static_cast<struct tu_physical_device *>(
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE));
   if (!device)
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);

   static const char dma_heap_path[] = "/dev/dma_heap/system";
   static const char ion_path[] = "/dev/ion";
   int dma_fd;
   uint32_t dummy_timeline_id = 0;

   dma_fd = open(dma_heap_path, O_RDONLY);
   if (dma_fd >= 0) {
      device->kgsl_dma_type = TU_KGSL_DMA_TYPE_DMAHEAP;
   } else {
      dma_fd = open(ion_path, O_RDONLY);
      if (dma_fd >= 0) {
         /* ION_IOC_FREE available only for legacy ION */
         struct ion_handle_data free = { .handle = 0 };
         if (safe_ioctl(dma_fd, ION_IOC_FREE, &free) >= 0 || errno != ENOTTY)
            device->kgsl_dma_type = TU_KGSL_DMA_TYPE_ION_LEGACY;
         else
            device->kgsl_dma_type = TU_KGSL_DMA_TYPE_ION;
      } else {
         mesa_logw(
            "Unable to open neither %s nor %s, VK_KHR_external_memory_fd would be "
            "unavailable: %s",
            dma_heap_path, ion_path, strerror(errno));
      }
   }

   VkResult result = VK_ERROR_INITIALIZATION_FAILED;

   struct kgsl_devinfo info;
   if (get_kgsl_prop(fd, KGSL_PROP_DEVICE_INFO, &info, sizeof(info)))
      goto fail;

   uint64_t gmem_iova;
   if (get_kgsl_prop(fd, KGSL_PROP_UCHE_GMEM_VADDR, &gmem_iova, sizeof(gmem_iova)))
      goto fail;

   uint32_t highest_bank_bit;
   if (get_kgsl_prop(fd, KGSL_PROP_HIGHEST_BANK_BIT, &highest_bank_bit,
                     sizeof(highest_bank_bit)))
      goto fail;

   uint32_t ubwc_version;
   if (get_kgsl_prop(fd, KGSL_PROP_UBWC_MODE, &ubwc_version,
                     sizeof(ubwc_version)))
      goto fail;

   if (get_kgsl_prop(fd, KGSL_PROP_UCHE_TRAP_BASE, &device->uche_trap_base,
                     sizeof(device->uche_trap_base))) {
      /* It is known to be hardcoded to */
      device->uche_trap_base = 0x1fffffffff000ull;
   }

   /* kgsl version check? */

   device->instance = instance;
   device->master_fd = -1;
   device->local_fd = fd;
   device->kgsl_dma_fd = dma_fd;

   device->dev_id.gpu_id =
      ((info.chip_id >> 24) & 0xff) * 100 +
      ((info.chip_id >> 16) & 0xff) * 10 +
      ((info.chip_id >>  8) & 0xff);
   device->dev_id.chip_id = info.chip_id;
   fd_dev_check_gmem_size(&device->dev_id, info.gmem_sizebytes);
   device->gmem_size = debug_get_num_option("TU_GMEM", info.gmem_sizebytes);
   device->gmem_base = gmem_iova;

   device->has_raytracing = tu_kgsl_get_raytracing(fd);
   device->has_aqe = tu_kgsl_get_aqe(fd);

   uint64_t ts;
   device->has_gpu_timestamp = kgsl_read_calibrated_ts(fd, &ts) == 0;

   device->submitqueue_priority_count = 1;

   /* Timeline-based sync and submission is opt-in through
    * TU_DEBUG=timelinesync: the kernel can retire the signal before the
    * command stream it covers has drained, which faulted games on A8XX.
    */
   if (TU_DEBUG(TIMELINE_SYNC) && !TU_DEBUG(NO_TIMELINE_SYNC) &&
       kgsl_timeline_create_ioctl(fd, 0, &dummy_timeline_id) == 0) {
      kgsl_timeline_destroy_ioctl(fd, dummy_timeline_id);
      device->kgsl_sync_impl_type = TU_KGSL_SYNC_IMPL_TYPE_TIMELINE;
   } else {
      device->kgsl_sync_impl_type = TU_KGSL_SYNC_IMPL_TYPE_SYNCOBJ;
   }

   switch (device->kgsl_sync_impl_type) {
   case TU_KGSL_SYNC_IMPL_TYPE_SYNCOBJ:
      device->timeline_type = vk_sync_timeline_get_type(&vk_kgsl_sync_type);
      device->sync_types[0] = &vk_kgsl_sync_type;
      device->sync_types[1] = &device->timeline_type.sync;
      device->sync_types[2] = device->sync_types[3] = NULL;
      break;
   case TU_KGSL_SYNC_IMPL_TYPE_TIMELINE:
      device->binary_type = vk_sync_binary_get_type(&vk_kgsl_timeline_type);
      device->binary_type.sync.import_sync_file = NULL;
      device->binary_type.sync.export_sync_file = NULL;

      device->sync_types[0] = &vk_kgsl_timeline_type;
      device->sync_types[1] = &device->binary_type.sync;
      device->sync_types[2] = &vk_kgsl_sync_file_type;
      device->sync_types[3] = NULL;
      break;
   }

   device->heap.size = tu_get_system_heap_size(device);
   device->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

   device->has_set_iova = kgsl_is_memory_type_supported(
      fd, KGSL_MEMFLAGS_USE_CPU_MAP);

   device->has_iova_align = true;

   /* Even if kernel is new enough, the GPU itself may not support it. */
   device->has_cached_coherent_memory = kgsl_is_memory_type_supported(
      fd, KGSL_MEMFLAGS_IOCOHERENT |
             (KGSL_CACHEMODE_WRITEBACK << KGSL_CACHEMODE_SHIFT));

   os_get_page_size(&os_page_size);
   device->has_host_ptr_import = device->has_cached_coherent_memory &&
      kgsl_is_host_ptr_import_supported(fd);

   device->has_sparse = kgsl_is_virtual_bo_supported(fd);
   device->has_sparse_prr = device->has_sparse;
   device->has_lazy_bos = device->has_sparse;
   if (get_kgsl_prop(fd, KGSL_PROP_GPU_VA64_SIZE, &device->va_size, sizeof(device->va_size)) != VK_SUCCESS &&
       device->has_sparse) {
      /* Kernels with virtual BOs but without KGSL_PROP_GPU_VA64_SIZE (e.g.
       * 5.10 on A725) place virtual BOs in the same 256 GiB region
       * (0x4000000000-0x8000000000) that newer kernels report. Leaving
       * va_size at 0 would advertise sparseAddressSpaceSize = 0.
       */
      device->va_size = 0x4000000000ull;
   }
   /* We don't actually use the VMA, but set a fake offset so that it doesn't
    * think we're trying to allocate 0 and assert.
    */
   device->va_start = 0x100000000;


   /* preemption is always supported on kgsl */
   device->has_preemption = true;

   /* KGSL doesn't allow writing the perf counter selector as the expectation is to use the uAPI provided for this. */
   device->is_perf_cntr_selectable = false;

   device->ubwc_config.highest_bank_bit = highest_bank_bit;

   /* The other config values can be partially inferred from the UBWC version,
    * but kgsl also hardcodes overrides for specific a6xx versions that we
    * have to follow here. Yuck.
    */
   switch (ubwc_version) {
   case KGSL_UBWC_1_0:
      device->ubwc_config.bank_swizzle_levels = 0x7;
      device->ubwc_config.macrotile_mode = FDL_MACROTILE_4_CHANNEL;
      break;
   case KGSL_UBWC_2_0:
      device->ubwc_config.bank_swizzle_levels = 0x6;
      device->ubwc_config.macrotile_mode = FDL_MACROTILE_4_CHANNEL;
      break;
   case KGSL_UBWC_3_0:
      device->ubwc_config.bank_swizzle_levels = 0x6;
      device->ubwc_config.macrotile_mode = FDL_MACROTILE_4_CHANNEL;
      break;
   case KGSL_UBWC_4_0:
   case KGSL_UBWC_5_0:
   case KGSL_UBWC_6_0:
      device->ubwc_config.bank_swizzle_levels = 0x6;
      device->ubwc_config.macrotile_mode = FDL_MACROTILE_8_CHANNEL;
      break;
   default:
      result = vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED, "unknown UBWC version 0x%x", ubwc_version);
      goto fail;
   }

   /* kgsl unfortunately hardcodes some settings for certain GPUs and doesn't
    * expose them in the uAPI so hardcode them here to match.
    */
   if (device->dev_id.gpu_id == 635 || device->dev_id.gpu_id == 663 || device->dev_id.gpu_id == 680) {
      device->ubwc_config.macrotile_mode = FDL_MACROTILE_8_CHANNEL;
   }
   if (device->dev_id.gpu_id == 663) {
      /* level2_swizzling_dis = 1 */
      device->ubwc_config.bank_swizzle_levels = 0x4;
   }

   instance->knl = &kgsl_knl_funcs;

   result = tu_physical_device_init(device, instance);
   if (result != VK_SUCCESS)
      goto fail;

   list_addtail(&device->vk.link, &instance->vk.physical_devices.list);

   return VK_SUCCESS;

fail:
   vk_free(&instance->vk.alloc, device);
   if (dma_fd >= 0)
      close(dma_fd);
   return result;
}
