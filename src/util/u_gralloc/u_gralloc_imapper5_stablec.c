/*
 * Mesa 3-D graphics library
 *
 * Copyright (C) 2026 GameNative contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * Buffer queries through the vendor IMapper 5 "stable-C" HAL, for builds
 * that cannot link libui (for example -Dandroid-stub=true NDK builds).
 *
 * The vendor mapper library is loaded into the SP-HAL linker namespace with
 * libvndksupport and queried with the standard metadata types.  Anything the
 * metadata does not describe in a way Mesa can express is answered by a
 * private instance of the fallback gralloc, per buffer.
 */

#include <assert.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "drm-uapi/drm_fourcc.h"
#include "util/log.h"
#include "util/macros.h"
#include "util/u_memory.h"

#include "u_gralloc_internal.h"

/*
 * Minimal declarations mirroring the AOSP IMapper stable-C ABI
 * (hardware/interfaces/graphics/mapper/stable-c, Apache-2.0) and the
 * graphics common AIDL enums it encodes.  Only what this file uses.
 */
#define SC_MAPPER_VERSION_5 5
#define SC_MAPPER_ERROR_NONE 0

typedef void (*sc_unused_fn)(void);

struct sc_mapper_v5 {
   /* importBuffer, freeBuffer, getTransportSize, lock, unlock,
    * flushLockedBuffer, rereadLockedBuffer, getMetadata: not called here,
    * kept only so the next entry lands at the right offset.
    */
   sc_unused_fn unused[8];
   int32_t (*get_standard_metadata)(const native_handle_t *buffer,
                                    int64_t type, void *dst, size_t dst_size);
   /* Further entries exist but are never touched. */
};

struct sc_mapper {
   _Alignas(max_align_t) uint32_t version;
   struct sc_mapper_v5 v5;
};

static_assert(offsetof(struct sc_mapper, v5.get_standard_metadata) ==
                 ALIGN_POT(sizeof(uint32_t), _Alignof(void *)) +
                    8 * sizeof(void *),
              "stable-C mapper table layout");

typedef int32_t (*sc_load_mapper_fn)(struct sc_mapper **out);
typedef void *(*sc_sphal_load_fn)(const char *name, int flags);
typedef int (*sc_sphal_unload_fn)(void *handle);

/* StandardMetadataType values */
enum {
   SC_MD_LAYER_COUNT = 5,
   SC_MD_PIXEL_FORMAT_FOURCC = 7,
   SC_MD_PIXEL_FORMAT_MODIFIER = 8,
   SC_MD_ALLOCATION_SIZE = 10,
   SC_MD_COMPRESSION = 12,
   SC_MD_CHROMA_SITING = 14,
   SC_MD_PLANE_LAYOUTS = 15,
   SC_MD_DATASPACE = 17,
};

static const char sc_std_metadata_name[] =
   "android.hardware.graphics.common.StandardMetadataType";
static const char sc_compression_name[] =
   "android.hardware.graphics.common.Compression";
static const char sc_chroma_siting_name[] =
   "android.hardware.graphics.common.ChromaSiting";
static const char sc_component_name[] =
   "android.hardware.graphics.common.PlaneLayoutComponentType";

/* PlaneLayoutComponentType bits */
#define SC_COMP_Y  (1ll << 0)
#define SC_COMP_CB (1ll << 1)
#define SC_COMP_CR (1ll << 2)
#define SC_COMP_R  (1ll << 10)
#define SC_COMP_G  (1ll << 11)
#define SC_COMP_B  (1ll << 12)
#define SC_COMP_A  (1ll << 30)
#define SC_COMP_RGBA (SC_COMP_R | SC_COMP_G | SC_COMP_B | SC_COMP_A)
#define SC_COMP_COLOR (SC_COMP_RGBA | SC_COMP_Y | SC_COMP_CB | SC_COMP_CR)

/* ChromaSiting values */
enum {
   SC_SITED_INTERSTITIAL = 2,
   SC_COSITED_HORIZONTAL = 3,
   SC_COSITED_VERTICAL = 4,
   SC_COSITED_BOTH = 5,
};

/* Dataspace fields */
#define SC_DS_STANDARD_MASK (63 << 16)
#define SC_DS_STANDARD_BT709 (1 << 16)
#define SC_DS_STANDARD_BT2020 (6 << 16)
#define SC_DS_STANDARD_BT2020_CL (7 << 16)
#define SC_DS_RANGE_MASK (7 << 27)
#define SC_DS_RANGE_FULL (1 << 27)

/* BufferUsage::FRONT_BUFFER */
#define SC_USAGE_FRONT_BUFFER (1ull << 32)

#define SC_MAX_PLANES 4
#define SC_MAX_COMPONENTS 16
#define SC_METADATA_BUF_SIZE 4096

/*
 * Metadata decoding.  Every value is a little-endian byte stream: a header
 * made of an i64 length, that many name bytes and an i64 type, followed by
 * the payload.  Strings and extendable types use the same length-prefixed
 * form.  The reader never trusts a length before checking it against what
 * is left.
 */
struct sc_reader {
   const uint8_t *p;
   size_t left;
   bool ok;
};

static void
sc_read_bytes(struct sc_reader *r, void *dst, size_t n)
{
   if (!r->ok || n > r->left) {
      r->ok = false;
      memset(dst, 0, n);
      return;
   }
   memcpy(dst, r->p, n);
   r->p += n;
   r->left -= n;
}

static int64_t
sc_read_i64(struct sc_reader *r)
{
   int64_t v;
   sc_read_bytes(r, &v, sizeof(v));
   return v;
}

/* Reads a length-prefixed string and compares it with expected. */
static bool
sc_read_name_is(struct sc_reader *r, const char *expected)
{
   int64_t len = sc_read_i64(r);
   if (!r->ok || len < 0 || (uint64_t)len > r->left) {
      r->ok = false;
      return false;
   }

   bool match = (size_t)len == strlen(expected) &&
                memcmp(r->p, expected, (size_t)len) == 0;
   r->p += len;
   r->left -= len;
   return match;
}

static bool
sc_read_header(struct sc_reader *r, int64_t type)
{
   bool name_ok = sc_read_name_is(r, sc_std_metadata_name);
   int64_t value = sc_read_i64(r);
   if (!name_ok || value != type)
      r->ok = false;
   return r->ok;
}

/* Decodes a value whose payload is a fixed-size scalar of size n. */
static bool
sc_decode_scalar(const void *buf, size_t size, int64_t type, void *out,
                 size_t n)
{
   struct sc_reader r = {buf, size, true};
   sc_read_header(&r, type);
   sc_read_bytes(&r, out, n);
   return r.ok && r.left == 0;
}

static bool
sc_decode_extendable(const void *buf, size_t size, int64_t type,
                     const char *expected_name, bool *name_matches,
                     int64_t *value)
{
   struct sc_reader r = {buf, size, true};
   sc_read_header(&r, type);
   *name_matches = sc_read_name_is(&r, expected_name);
   *value = sc_read_i64(&r);
   return r.ok && r.left == 0;
}

struct sc_plane {
   int64_t offset;
   int64_t stride;
   int64_t components; /* standard PlaneLayoutComponentType bits */
};

static bool
sc_decode_plane_layouts(const void *buf, size_t size,
                        struct sc_plane planes[SC_MAX_PLANES], int *count)
{
   struct sc_reader r = {buf, size, true};
   sc_read_header(&r, SC_MD_PLANE_LAYOUTS);

   int64_t n = sc_read_i64(&r);
   if (!r.ok || n < 1 || n > SC_MAX_PLANES)
      return false;

   for (int64_t i = 0; i < n; i++) {
      struct sc_plane *pl = &planes[i];
      pl->components = 0;

      int64_t ncomp = sc_read_i64(&r);
      if (!r.ok || ncomp < 0 || ncomp > SC_MAX_COMPONENTS)
         return false;

      for (int64_t c = 0; c < ncomp; c++) {
         bool standard = sc_read_name_is(&r, sc_component_name);
         int64_t comp_type = sc_read_i64(&r);
         sc_read_i64(&r); /* offsetInBits */
         sc_read_i64(&r); /* sizeInBits */
         if (standard)
            pl->components |= comp_type;
      }

      pl->offset = sc_read_i64(&r);
      sc_read_i64(&r); /* sampleIncrementInBits */
      pl->stride = sc_read_i64(&r);
      sc_read_i64(&r); /* widthInSamples */
      sc_read_i64(&r); /* heightInSamples */
      sc_read_i64(&r); /* totalSizeInBytes */
      sc_read_i64(&r); /* horizontalSubsampling */
      sc_read_i64(&r); /* verticalSubsampling */

      if (!r.ok)
         return false;
   }

   if (r.left != 0)
      return false;

   *count = (int)n;
   return true;
}

/*
 * Process-wide loader state.  Vendor mapper libraries are not written to be
 * unloaded, so once a mapper has been handed out its libraries stay loaded
 * for the life of the process and later backend instances reuse it.
 * Creation is serialized by the u_gralloc mutex.
 */
static struct {
   void *vndksupport;
   void *mapper_lib;
   struct sc_mapper *mapper;
} sc_loaded;

struct sc_gralloc {
   struct u_gralloc base;
   struct sc_mapper *mapper;
   struct u_gralloc *fallback;
};

/* Fetches one standard metadata value into buf; returns its size or -1. */
static int32_t
sc_get(struct sc_gralloc *gr, const native_handle_t *handle, int64_t type,
       uint8_t *buf, size_t buf_size)
{
   int32_t ret =
      gr->mapper->v5.get_standard_metadata(handle, type, buf, buf_size);
   if (ret < 0 || (size_t)ret > buf_size)
      return -1;
   return ret;
}

static bool
sc_get_scalar(struct sc_gralloc *gr, const native_handle_t *handle,
              int64_t type, void *out, size_t n)
{
   uint8_t buf[256];
   int32_t size = sc_get(gr, handle, type, buf, sizeof(buf));
   return size >= 0 && sc_decode_scalar(buf, size, type, out, n);
}

static bool
sc_is_compressed(struct sc_gralloc *gr, const native_handle_t *handle,
                 bool *compressed)
{
   uint8_t buf[256];
   bool standard;
   int64_t value;

   int32_t size = sc_get(gr, handle, SC_MD_COMPRESSION, buf, sizeof(buf));
   if (size < 0 ||
       !sc_decode_extendable(buf, size, SC_MD_COMPRESSION,
                             sc_compression_name, &standard, &value))
      return false;

   /* Compression::NONE is 0; any vendor type counts as compressed. */
   *compressed = !(standard && value == 0);
   return true;
}

static bool
sc_plane_fits(const struct sc_plane *pl)
{
   return pl->offset >= 0 && pl->offset <= INT_MAX &&
          pl->stride > 0 && pl->stride <= INT_MAX;
}

/*
 * Fills out from the mapper metadata.  Returns NULL on success, otherwise a
 * short reason string.  *compressed is set as soon as the buffer is known to
 * be compressed, so the caller can tell an unreadable buffer from a
 * compressed one whose layout cannot be expressed.
 */
static const char *
sc_query_basic_info(struct sc_gralloc *gr, struct u_gralloc_buffer_handle *hnd,
                    struct u_gralloc_buffer_basic_info *out, bool *compressed)
{
   const native_handle_t *handle = hnd->handle;
   uint32_t fourcc;
   uint64_t modifier;

   *compressed = false;

   if (!sc_get_scalar(gr, handle, SC_MD_PIXEL_FORMAT_MODIFIER, &modifier,
                      sizeof(modifier)))
      return "modifier read failed";

   if (!sc_is_compressed(gr, handle, compressed))
      return "compression read failed";
   if (modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED)
      *compressed = true;

   if (!sc_get_scalar(gr, handle, SC_MD_PIXEL_FORMAT_FOURCC, &fourcc,
                      sizeof(fourcc)))
      return "fourcc read failed";
   if (fourcc == DRM_FORMAT_INVALID)
      return "no DRM fourcc";

   uint8_t buf[SC_METADATA_BUF_SIZE];
   struct sc_plane planes[SC_MAX_PLANES];
   int count;
   int32_t size = sc_get(gr, handle, SC_MD_PLANE_LAYOUTS, buf, sizeof(buf));
   if (size < 0)
      return "plane layout read failed";
   if (!sc_decode_plane_layouts(buf, size, planes, &count))
      return "unexpected plane layout";

   for (int i = 0; i < count; i++) {
      if (!sc_plane_fits(&planes[i]))
         return "plane offset or stride out of range";
   }

   if (handle->numFds < 1)
      return "no buffer fd";

   out->drm_fourcc = fourcc;
   out->modifier = modifier;

   if (*compressed) {
#ifdef HAS_FREEDRENO
      /*
       * Two Qualcomm UBWC color layouts are understood, both reported to
       * turnip as one QCOM_COMPRESSED plane:
       *
       * - one RGB(A) plane whose offset is the size of the UBWC metadata in
       *   front of it.  This is reported like u_gralloc_qcom does: offset 0
       *   (the start of the metadata, where turnip lays it out itself) and
       *   a stride of pixel_stride * bpp of the HAL format.
       * - two planes, the UBWC metadata (no color components) followed by
       *   the RGB(A) pixel data in the same dma-buf: offset of the metadata
       *   plane, row pitch of the pixel plane.
       */
      if (count == 1) {
         const struct sc_plane *pixels = &planes[0];
         if (!(pixels->components & SC_COMP_RGBA) ||
             (pixels->components & (SC_COMP_COLOR & ~SC_COMP_RGBA)))
            return "compressed single plane without RGB components";

         int stride =
            hnd->pixel_stride * get_hal_format_bpp(hnd->hal_format);
         if (stride <= 0)
            stride = (int)pixels->stride;

         out->offsets[0] = 0;
         out->strides[0] = stride;
      } else {
         const struct sc_plane *meta = &planes[0];
         const struct sc_plane *pixels = &planes[1];
         if (count != 2 || (meta->components & SC_COMP_COLOR) ||
             !(pixels->components & SC_COMP_RGBA) ||
             (pixels->components & (SC_COMP_COLOR & ~SC_COMP_RGBA)) ||
             meta->offset >= pixels->offset)
            return "compressed buffer with an unexpected plane layout";

         out->offsets[0] = (int)meta->offset;
         out->strides[0] = (int)pixels->stride;
      }

      out->modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
      out->num_planes = 1;
      out->fds[0] = handle->data[0];
#else
      return "compressed buffer";
#endif
   } else {
      /* Same rule as the libui IMapper backend: a plane after the first
       * with offset 0 starts the next dma-buf of the handle.
       */
      int fd_index = 0;
      for (int i = 0; i < count; i++) {
         if (i > 0 && planes[i].offset == 0)
            fd_index++;
         if (fd_index >= handle->numFds)
            return "more planes than buffer fds";

         out->fds[i] = handle->data[fd_index];
         out->offsets[i] = (int)planes[i].offset;
         out->strides[i] = (int)planes[i].stride;
      }
      out->num_planes = count;
   }

   /* Informational; a mapper that cannot report them leaves them at 0. */
   if (!sc_get_scalar(gr, handle, SC_MD_LAYER_COUNT, &out->layer_count,
                      sizeof(out->layer_count)))
      out->layer_count = 0;
   if (!sc_get_scalar(gr, handle, SC_MD_ALLOCATION_SIZE, &out->alloc_size,
                      sizeof(out->alloc_size)))
      out->alloc_size = 0;

   return NULL;
}

static int
sc_get_buffer_basic_info(struct u_gralloc *gralloc,
                         struct u_gralloc_buffer_handle *hnd,
                         struct u_gralloc_buffer_basic_info *out)
{
   struct sc_gralloc *gr = (struct sc_gralloc *)gralloc;

   if (!hnd->handle)
      return -EINVAL;

   struct u_gralloc_buffer_basic_info info = {0};
   bool compressed;
   const char *reason =
      sc_query_basic_info(gr, hnd, &info, &compressed);
   if (!reason) {
      *out = info;
      return 0;
   }

   /* The fallback would describe a compressed buffer as a plain linear
    * plane and the import would render garbage, so fail it instead.
    */
   if (compressed) {
      mesa_logw_once("IMapper v5 stable-C: %s (compressed), import refused",
                     reason);
      return -ENOTSUP;
   }

   mesa_logw_once("IMapper v5 stable-C: %s, using the fallback gralloc",
                  reason);

   if (!gr->fallback)
      return -EINVAL;
   return gr->fallback->ops.get_buffer_basic_info(gr->fallback, hnd, out);
}

static int
sc_get_buffer_color_info(struct u_gralloc *gralloc,
                         struct u_gralloc_buffer_handle *hnd,
                         struct u_gralloc_buffer_color_info *out)
{
   struct sc_gralloc *gr = (struct sc_gralloc *)gralloc;
   uint8_t buf[256];
   int32_t dataspace;
   bool standard;
   int64_t siting;

   if (!hnd->handle)
      return -EINVAL;

   if (!sc_get_scalar(gr, hnd->handle, SC_MD_DATASPACE, &dataspace,
                      sizeof(dataspace))) {
      if (!gr->fallback)
         return -EINVAL;
      return u_gralloc_get_buffer_color_info(gr->fallback, hnd, out);
   }

   int32_t size = sc_get(gr, hnd->handle, SC_MD_CHROMA_SITING, buf,
                         sizeof(buf));
   if (size < 0 ||
       !sc_decode_extendable(buf, size, SC_MD_CHROMA_SITING,
                             sc_chroma_siting_name, &standard, &siting) ||
       !standard)
      siting = SC_SITED_INTERSTITIAL;

   switch (dataspace & SC_DS_STANDARD_MASK) {
   case SC_DS_STANDARD_BT709:
      out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC709;
      break;
   case SC_DS_STANDARD_BT2020:
   case SC_DS_STANDARD_BT2020_CL:
      out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC2020;
      break;
   default:
      out->yuv_color_space = __DRI_YUV_COLOR_SPACE_ITU_REC601;
      break;
   }

   out->sample_range = (dataspace & SC_DS_RANGE_MASK) == SC_DS_RANGE_FULL
                          ? __DRI_YUV_FULL_RANGE
                          : __DRI_YUV_NARROW_RANGE;

   bool h_cosited = siting == SC_COSITED_HORIZONTAL ||
                    siting == SC_COSITED_BOTH;
   bool v_cosited = siting == SC_COSITED_VERTICAL ||
                    siting == SC_COSITED_BOTH;
   out->horizontal_siting =
      h_cosited ? __DRI_YUV_CHROMA_SITING_0 : __DRI_YUV_CHROMA_SITING_0_5;
   out->vertical_siting =
      v_cosited ? __DRI_YUV_CHROMA_SITING_0 : __DRI_YUV_CHROMA_SITING_0_5;

   return 0;
}

static int
sc_get_front_rendering_usage(struct u_gralloc *gralloc, uint64_t *out_usage)
{
#if ANDROID_API_LEVEL >= 33
   *out_usage = SC_USAGE_FRONT_BUFFER;
   return 0;
#else
   return -ENOTSUP;
#endif
}

static int
sc_destroy(struct u_gralloc *gralloc)
{
   struct sc_gralloc *gr = (struct sc_gralloc *)gralloc;

   /* The mapper libraries stay loaded, see sc_loaded. */
   if (gr->fallback)
      gr->fallback->ops.destroy(gr->fallback);

   FREE(gr);
   return 0;
}

static void
sc_unload(sc_sphal_unload_fn unload, void *lib)
{
   if (unload)
      unload(lib);
   else
      dlclose(lib);
}

/* Loads one candidate mapper; keeps it only if it is usable. */
static bool
sc_try_mapper(sc_sphal_load_fn load, sc_sphal_unload_fn unload,
              const char *name)
{
   void *lib = load(name, RTLD_LOCAL | RTLD_NOW);
   if (!lib)
      return false;

   sc_load_mapper_fn load_mapper =
      (sc_load_mapper_fn)dlsym(lib, "AIMapper_loadIMapper");
   struct sc_mapper *mapper = NULL;

   if (load_mapper && load_mapper(&mapper) == SC_MAPPER_ERROR_NONE &&
       mapper && mapper->version >= SC_MAPPER_VERSION_5 &&
       mapper->v5.get_standard_metadata) {
      sc_loaded.mapper_lib = lib;
      sc_loaded.mapper = mapper;
      return true;
   }

   sc_unload(unload, lib);
   return false;
}

static bool
sc_load(void)
{
   if (sc_loaded.mapper)
      return true;

   void *vndk = dlopen("libvndksupport.so", RTLD_LOCAL | RTLD_NOW);
   if (!vndk)
      return false;

   sc_sphal_load_fn load =
      (sc_sphal_load_fn)dlsym(vndk, "android_load_sphal_library");
   sc_sphal_unload_fn unload =
      (sc_sphal_unload_fn)dlsym(vndk, "android_unload_sphal_library");
   if (!load) {
      dlclose(vndk);
      return false;
   }

   bool found = sc_try_mapper(load, unload, "mapper.qti.so");

#ifdef __LP64__
   static const char hw_dir[] = "/vendor/lib64/hw";
#else
   static const char hw_dir[] = "/vendor/lib/hw";
#endif

   DIR *dir = found ? NULL : opendir(hw_dir);
   if (dir) {
      struct dirent *ent;
      while (!found && (ent = readdir(dir))) {
         const char *n = ent->d_name;
         size_t len = strlen(n);
         if (len <= strlen("mapper.") + strlen(".so") ||
             strncmp(n, "mapper.", strlen("mapper.")) != 0 ||
             strcmp(n + len - strlen(".so"), ".so") != 0 ||
             strcmp(n, "mapper.qti.so") == 0)
            continue;
         found = sc_try_mapper(load, unload, n);
      }
      closedir(dir);
   }

   if (!found) {
      dlclose(vndk);
      return false;
   }

   sc_loaded.vndksupport = vndk;
   return true;
}

struct u_gralloc *
u_gralloc_imapper5_stablec_create(void)
{
   if (!sc_load())
      return NULL;

   struct sc_gralloc *gr = CALLOC_STRUCT(sc_gralloc);
   if (!gr)
      return NULL;

   gr->mapper = sc_loaded.mapper;
   gr->base.ops.get_buffer_basic_info = sc_get_buffer_basic_info;
   gr->base.ops.get_buffer_color_info = sc_get_buffer_color_info;
   gr->base.ops.get_front_rendering_usage = sc_get_front_rendering_usage;
   gr->base.ops.destroy = sc_destroy;

   mesa_logi("u_gralloc: vendor IMapper 5 stable-C mapper loaded through SP-HAL");

   gr->fallback = u_gralloc_fallback_create();

   return &gr->base;
}
