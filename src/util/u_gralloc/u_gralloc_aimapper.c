/*
 * Mesa 3-D graphics library
 * SPDX-License-Identifier: MIT
 */

/*
 * IMapper 5 stable-C backend, loaded as a same-process HAL.
 *
 * The libui based backends need dep_android_ui or dep_android_mapper4, which
 * an NDK build with -Dandroid-stub=true does not have. The vendor mapper
 * exports the plain C entry point AIMapper_loadIMapper(), which
 * android_load_sphal_library() can resolve from an app process, so this
 * backend needs only dlopen/dlsym.
 */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "util/log.h"
#include "util/macros.h"
#include "util/u_memory.h"

#include "u_gralloc_internal.h"

/* Mirrors AIMapperV5 from AOSP's stable-c IMapper.h. Member order is ABI. */
typedef struct AIMapperV5 {
   void *importBuffer;
   void *freeBuffer;
   void *getTransportSize;
   void *lock;
   void *unlock;
   void *flushLockedBuffer;
   void *rereadLockedBuffer;
   void *getMetadata;
   int32_t (*getStandardMetadata)(const native_handle_t *buffer,
                                  int64_t standardMetadataType,
                                  void *destBuffer, size_t destBufferSize);
   void *setMetadata;
   void *setStandardMetadata;
   void *listSupportedMetadataTypes;
   void *dumpBuffer;
   void *dumpAllBuffers;
   void *getReservedRegion;
} AIMapperV5;

typedef struct AIMapper {
   alignas(alignof(max_align_t)) uint32_t version;
   AIMapperV5 v5;
} AIMapper;

typedef int32_t (*load_imapper_fn)(AIMapper **outImplementation);
typedef void *(*sphal_load_fn)(const char *name, int flag);

#define AIMAPPER_VERSION_5 5

/* StandardMetadataType.aidl */
#define SMT_LAYER_COUNT           5
#define SMT_PIXEL_FORMAT_FOURCC   7
#define SMT_PIXEL_FORMAT_MODIFIER 8
#define SMT_ALLOCATION_SIZE       10
#define SMT_COMPRESSION           12
#define SMT_CHROMA_SITING         14
#define SMT_PLANE_LAYOUTS         15
#define SMT_DATASPACE             17

/* Dataspace.aidl */
#define DS_STANDARD_MASK      (63u << 16)
#define DS_STANDARD_BT709     (1u << 16)
#define DS_STANDARD_BT2020    (6u << 16)
#define DS_STANDARD_BT2020_CL (7u << 16)
#define DS_RANGE_MASK         (7u << 27)
#define DS_RANGE_FULL         (1u << 27)

/* ChromaSiting.aidl */
#define CHROMA_SITING_COSITED_HORIZONTAL 3
#define CHROMA_SITING_COSITED_VERTICAL   4
#define CHROMA_SITING_COSITED_BOTH       5

#define MAX_PLANE_LAYOUTS_SIZE (64 * 1024)

#define SMT_NAME "android.hardware.graphics.common.StandardMetadataType"

struct aimapper_gralloc {
   struct u_gralloc base;
   AIMapper *mapper;
   struct u_gralloc *fallback_gralloc;
};

/*
 * Values use the MetadataWriter encoding of AOSP's stable-c
 * IMapperMetadataTypes.h: a header (type name string, int64 type id)
 * followed by the payload. Strings are an int64 length and unterminated
 * bytes. Nothing is aligned, so every read goes through memcpy. Anything
 * that does not match exactly is rejected and the buffer goes to the
 * fallback backend.
 */
struct md_reader {
   const uint8_t *p;
   const uint8_t *end;
   bool ok;
};

static void
md_take(struct md_reader *r, void *dst, size_t n)
{
   if (!r->ok || (size_t)(r->end - r->p) < n) {
      r->ok = false;
      return;
   }
   if (dst)
      memcpy(dst, r->p, n);
   r->p += n;
}

static int64_t
md_i64(struct md_reader *r)
{
   int64_t v = 0;
   md_take(r, &v, sizeof(v));
   return r->ok ? v : 0;
}

static void
md_skip_str(struct md_reader *r)
{
   int64_t len = md_i64(r);
   if (!r->ok || len < 0 || len > r->end - r->p) {
      r->ok = false;
      return;
   }
   md_take(r, NULL, (size_t)len);
}

static bool
md_header(struct md_reader *r, int64_t expect_type)
{
   int64_t len = md_i64(r);
   if (!r->ok || len != (int64_t)strlen(SMT_NAME) ||
       len > r->end - r->p || memcmp(r->p, SMT_NAME, (size_t)len) != 0)
      return false;
   md_take(r, NULL, (size_t)len);
   int64_t type = md_i64(r);
   return r->ok && type == expect_type;
}

static bool
md_done(const struct md_reader *r)
{
   return r->ok && r->p == r->end;
}

static int32_t
md_fetch(struct aimapper_gralloc *gr, const native_handle_t *handle,
         int64_t type, void *buf, size_t buf_size)
{
   int32_t n = gr->mapper->v5.getStandardMetadata(handle, type, buf, buf_size);
   if (n < 0 || (size_t)n > buf_size)
      return -1;
   return n;
}

static bool
md_scalar(struct aimapper_gralloc *gr, const native_handle_t *handle,
          int64_t type, void *out, size_t out_size)
{
   uint8_t buf[160];
   int32_t n = md_fetch(gr, handle, type, buf, sizeof(buf));
   if (n < 0)
      return false;

   struct md_reader r = {buf, buf + n, true};
   if (!md_header(&r, type))
      return false;

   md_take(&r, out, out_size);
   return md_done(&r);
}

/* Reads an ExtendableType value (name string, int64 value), skipping the
 * name.
 */
static bool
md_extendable_value(struct aimapper_gralloc *gr, const native_handle_t *handle,
                    int64_t type, int64_t *value)
{
   uint8_t buf[256];
   int32_t n = md_fetch(gr, handle, type, buf, sizeof(buf));
   if (n < 0)
      return false;

   struct md_reader r = {buf, buf + n, true};
   if (!md_header(&r, type))
      return false;

   md_skip_str(&r);
   int64_t v = md_i64(&r);
   if (!md_done(&r))
      return false;
   *value = v;
   return true;
}

static bool
to_int(int64_t v, int *out)
{
   if (v < 0 || v > INT_MAX)
      return false;
   *out = (int)v;
   return true;
}

static int
aimapper_parse_basic_info(struct u_gralloc *gralloc,
                          struct u_gralloc_buffer_handle *hnd,
                          struct u_gralloc_buffer_basic_info *out)
{
   struct aimapper_gralloc *gr = (struct aimapper_gralloc *)gralloc;

   if (!hnd->handle || hnd->handle->numFds <= 0)
      return -EINVAL;

   uint32_t fourcc = 0;
   if (!md_scalar(gr, hnd->handle, SMT_PIXEL_FORMAT_FOURCC, &fourcc,
                  sizeof(fourcc)))
      return -EINVAL;

   /* Some vendor mappers answer 0 for buffers they allocated themselves. */
   if (fourcc == 0) {
      int derived = get_fourcc_from_hal_format(hnd->hal_format);
      if (derived == -1)
         return -EINVAL;
      fourcc = (uint32_t)derived;
   }

   uint64_t modifier = DRM_FORMAT_MOD_INVALID;
   if (!md_scalar(gr, hnd->handle, SMT_PIXEL_FORMAT_MODIFIER, &modifier,
                  sizeof(modifier)))
      modifier = DRM_FORMAT_MOD_INVALID;

   int32_t need = gr->mapper->v5.getStandardMetadata(hnd->handle,
                                                     SMT_PLANE_LAYOUTS, NULL, 0);
   if (need <= 0 || need > MAX_PLANE_LAYOUTS_SIZE)
      return -EINVAL;

   uint8_t *buf = MALLOC(need);
   if (!buf)
      return -ENOMEM;

   int ret = -EINVAL;
   int num_planes = 0;
   int offsets[4] = {0};
   int strides[4] = {0};

   int32_t got = md_fetch(gr, hnd->handle, SMT_PLANE_LAYOUTS, buf, need);
   if (got < 0)
      goto out_free;

   struct md_reader r = {buf, buf + got, true};
   if (!md_header(&r, SMT_PLANE_LAYOUTS))
      goto out_free;

   int64_t planes = md_i64(&r);
   if (!r.ok || planes <= 0 || planes > ARRAY_SIZE(offsets))
      goto out_free;
   num_planes = (int)planes;

   for (int i = 0; i < num_planes; i++) {
      int64_t num_components = md_i64(&r);
      if (!r.ok || num_components < 0 || num_components > 16)
         goto out_free;

      for (int64_t j = 0; j < num_components; j++) {
         md_skip_str(&r); /* type.name */
         md_i64(&r);      /* type.value */
         md_i64(&r);      /* offsetInBits */
         md_i64(&r);      /* sizeInBits */
      }

      int64_t offset = md_i64(&r);
      md_i64(&r); /* sampleIncrementInBits */
      int64_t stride = md_i64(&r);
      md_i64(&r); /* widthInSamples */
      md_i64(&r); /* heightInSamples */
      md_i64(&r); /* totalSizeInBytes */
      md_i64(&r); /* horizontalSubsampling */
      md_i64(&r); /* verticalSubsampling */

      if (!r.ok || !to_int(offset, &offsets[i]) || !to_int(stride, &strides[i]))
         goto out_free;
   }

   if (!md_done(&r))
      goto out_free;

#ifdef HAS_FREEDRENO
   /* Qualcomm's mapper describes a UBWC buffer as two planes, the UBWC
    * metadata first at offset 0 and the pixel data after it, and may still
    * report a linear modifier. Turnip lays out a compressed image itself from
    * a single plane at offset 0, which is what the legacy backends produced.
    */
   int64_t compression = 0;
   bool compressed =
      md_extendable_value(gr, hnd->handle, SMT_COMPRESSION, &compression) &&
      compression != 0;
   bool ubwc_layout = num_planes == 2 && offsets[1] == 0 && offsets[0] > 0 &&
                      strides[1] < strides[0];

   if (ubwc_layout || (compressed && num_planes == 1) ||
       modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED) {
      if (num_planes != 1 && !ubwc_layout) {
         mesa_logw("aimapper: unsupported compressed layout with %d planes",
                   num_planes);
         goto out_free;
      }
      num_planes = 1;
      offsets[0] = 0;
      modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
   } else if (compressed) {
      mesa_logw("aimapper: unsupported compressed layout with %d planes",
                num_planes);
      goto out_free;
   }
#endif

   int fd_index = 0;
   for (int i = 0; i < num_planes; i++) {
      /* An offset of 0 past the first plane means a separate dma-buf. */
      if (i > 0 && offsets[i] == 0)
         fd_index++;
      if (fd_index >= hnd->handle->numFds)
         goto out_free;
      out->fds[i] = hnd->handle->data[fd_index];
      out->offsets[i] = offsets[i];
      out->strides[i] = strides[i];
   }

   out->drm_fourcc = fourcc;
   out->modifier = modifier;
   out->num_planes = num_planes;

   uint64_t layer_count = 0;
   if (md_scalar(gr, hnd->handle, SMT_LAYER_COUNT, &layer_count,
                 sizeof(layer_count)))
      out->layer_count = layer_count;

   uint64_t alloc_size = 0;
   if (md_scalar(gr, hnd->handle, SMT_ALLOCATION_SIZE, &alloc_size,
                 sizeof(alloc_size)))
      out->alloc_size = alloc_size;

   ret = 0;

out_free:
   FREE(buf);
   return ret;
}

static int
aimapper_get_buffer_basic_info(struct u_gralloc *gralloc,
                               struct u_gralloc_buffer_handle *hnd,
                               struct u_gralloc_buffer_basic_info *out)
{
   struct aimapper_gralloc *gr = (struct aimapper_gralloc *)gralloc;

   int ret = aimapper_parse_basic_info(gralloc, hnd, out);
   if (ret == 0 || ret == -ENOMEM || !gr->fallback_gralloc)
      return ret;

   mesa_logd("aimapper: metadata rejected (%d), using the fallback backend",
             ret);
   return u_gralloc_get_buffer_basic_info(gr->fallback_gralloc, hnd, out);
}

static int
aimapper_get_buffer_color_info(struct u_gralloc *gralloc,
                               struct u_gralloc_buffer_handle *hnd,
                               struct u_gralloc_buffer_color_info *out)
{
   struct aimapper_gralloc *gr = (struct aimapper_gralloc *)gralloc;

   if (!hnd->handle)
      return -EINVAL;

   out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC601;
   out->sample_range = __DRI_YUV_NARROW_RANGE;
   out->horizontal_siting = __DRI_YUV_CHROMA_SITING_0_5;
   out->vertical_siting = __DRI_YUV_CHROMA_SITING_0_5;

   int32_t dataspace = 0;
   if (md_scalar(gr, hnd->handle, SMT_DATASPACE, &dataspace,
                 sizeof(dataspace))) {
      switch ((uint32_t)dataspace & DS_STANDARD_MASK) {
      case DS_STANDARD_BT709:
         out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC709;
         break;
      case DS_STANDARD_BT2020:
      case DS_STANDARD_BT2020_CL:
         out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC2020;
         break;
      default:
         break;
      }

      if (((uint32_t)dataspace & DS_RANGE_MASK) == DS_RANGE_FULL)
         out->sample_range = __DRI_YUV_FULL_RANGE;
   }

   int64_t siting = 0;
   if (md_extendable_value(gr, hnd->handle, SMT_CHROMA_SITING, &siting)) {
      switch (siting) {
      case CHROMA_SITING_COSITED_HORIZONTAL:
         out->horizontal_siting = __DRI_YUV_CHROMA_SITING_0;
         break;
      case CHROMA_SITING_COSITED_VERTICAL:
         out->vertical_siting = __DRI_YUV_CHROMA_SITING_0;
         break;
      case CHROMA_SITING_COSITED_BOTH:
         out->horizontal_siting = __DRI_YUV_CHROMA_SITING_0;
         out->vertical_siting = __DRI_YUV_CHROMA_SITING_0;
         break;
      default:
         break;
      }
   }

   return 0;
}

static int
destroy(struct u_gralloc *gralloc)
{
   struct aimapper_gralloc *gr = (struct aimapper_gralloc *)gralloc;

   /* The vendor mapper library stays loaded for the life of the process, as
    * libui keeps it: AIMapper_loadIMapper() hands out a process singleton.
    */
   if (gr->fallback_gralloc)
      gr->fallback_gralloc->ops.destroy(gr->fallback_gralloc);

   FREE(gr);
   return 0;
}

static void *
try_load_mapper(sphal_load_fn sphal, const char *name, load_imapper_fn *out)
{
   void *lib = sphal(name, RTLD_NOW | RTLD_LOCAL);
   if (!lib)
      return NULL;

   *out = (load_imapper_fn)dlsym(lib, "AIMapper_loadIMapper");
   if (!*out) {
      dlclose(lib);
      return NULL;
   }

   return lib;
}

/* The platform asks IAllocator for the mapper library suffix over binder.
 * Without binder, try the Qualcomm name, then any mapper.*.so in the vendor
 * HAL directory.
 */
static void *
load_vendor_mapper(sphal_load_fn sphal, load_imapper_fn *out)
{
   void *lib = try_load_mapper(sphal, "mapper.qti.so", out);
   if (lib)
      return lib;

   static const char *const dirs[] = {
#if defined(__LP64__)
      "/vendor/lib64/hw",
#else
      "/vendor/lib/hw",
#endif
   };

   for (unsigned d = 0; d < ARRAY_SIZE(dirs); d++) {
      DIR *dir = opendir(dirs[d]);
      if (!dir)
         continue;

      struct dirent *ent;
      while ((ent = readdir(dir))) {
         size_t len = strlen(ent->d_name);
         if (len <= 10 || strncmp(ent->d_name, "mapper.", 7) != 0 ||
             strcmp(ent->d_name + len - 3, ".so") != 0 ||
             strcmp(ent->d_name, "mapper.qti.so") == 0)
            continue;

         lib = try_load_mapper(sphal, ent->d_name, out);
         if (lib)
            break;
      }
      closedir(dir);

      if (lib)
         return lib;
   }

   return NULL;
}

struct u_gralloc *
u_gralloc_aimapper_create(void)
{
   void *vndk = dlopen("libvndksupport.so", RTLD_NOW | RTLD_LOCAL);
   if (!vndk)
      return NULL;

   sphal_load_fn sphal =
      (sphal_load_fn)dlsym(vndk, "android_load_sphal_library");
   if (!sphal) {
      dlclose(vndk);
      return NULL;
   }

   load_imapper_fn load = NULL;
   void *lib = load_vendor_mapper(sphal, &load);
   dlclose(vndk);
   if (!lib)
      return NULL;

   AIMapper *mapper = NULL;
   if (load(&mapper) != 0 || !mapper ||
       mapper->version < AIMAPPER_VERSION_5 ||
       !mapper->v5.getStandardMetadata)
      return NULL;

   struct aimapper_gralloc *gr = CALLOC_STRUCT(aimapper_gralloc);
   if (!gr)
      return NULL;

   gr->mapper = mapper;
   gr->base.ops.get_buffer_basic_info = aimapper_get_buffer_basic_info;
   gr->base.ops.get_buffer_color_info = aimapper_get_buffer_color_info;
   gr->base.ops.destroy = destroy;

   mesa_logi("Using IMapper v5 stable-C API via SP-HAL");

   gr->fallback_gralloc = u_gralloc_fallback_create();

   return &gr->base;
}
