/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Venus' way to the renderer in liberoxs (docs/gpu.md): the device \\.\LxGpu
 * (overlay ntos/io/liberoxs/lxgpu.c). It takes the place of Venus' vtest
 * backend, whose structure this file follows (Mesa's
 * src/virtio/vulkan/vn_renderer_vtest.c, Copyright 2021 Google LLC, MIT).
 *
 * Fences: each submission that has something to signal gets a number on its
 * ring, and the host writes the last finished number of each ring into a page
 * that we can read (struct lxgpu_status). A sync is a value and a list of the
 * numbers that will raise it, so most questions need no call at all.
 */
#include "vn_common.h"
#include "vn_instance.h"
#include "vn_renderer.h"
#include "vn_renderer_internal.h"
#include "virtio-gpu/venus_hw.h"
#include "lxgpu.h"
#include <windows.h>

#define LX_BLOB_MAPPABLE 1
#define LX_BLOB_SHAREABLE 2
#define LX_BLOB_CROSS_DEVICE 4

struct lx_pending {
   uint32_t ring;
   uint64_t fence, value;
};

struct lx_sync {
   struct vn_renderer_sync base;
   uint64_t value;
   uint32_t count, room;
   struct lx_pending *pending;
};

struct lx {
   struct vn_renderer base;
   struct vn_instance *instance;
   HANDLE device;
   const struct lxgpu_status *status;
   simple_mtx_t submit_lock; /* fences' numbers go out in order */
   uint64_t last[LXGPU_RINGS];
   simple_mtx_t sync_lock;
   struct util_sparse_array shmem_array, bo_array;
   struct vn_renderer_shmem_cache shmem_cache;
};

/* The handle is open for overlapped use, so that one thread's wait does not
 * hold up the others; the device itself always answers at once. */
static bool
lx_call(struct lx *lx, DWORD code, void *in, DWORD in_size, void *out, DWORD out_size)
{
   OVERLAPPED o = { 0 };
   DWORD got;
   return DeviceIoControl(lx->device, code, in, in_size, out, out_size, &got, &o);
}

/* ---- syncs ---- */

/* with sync_lock */
static uint64_t
lx_sync_now(struct lx *lx, struct lx_sync *s)
{
   uint32_t left = 0;
   for (uint32_t i = 0; i < s->count; i++) {
      const struct lx_pending p = s->pending[i];
      if (__atomic_load_n(&lx->status->retired[p.ring], __ATOMIC_ACQUIRE) >= p.fence)
         s->value = MAX2(s->value, p.value);
      else
         s->pending[left++] = p;
   }
   s->count = left;
   return s->value;
}

static VkResult
lx_sync_create(struct vn_renderer *renderer, uint64_t initial_val, struct vn_renderer_sync **out_sync)
{
   struct lx_sync *s = calloc(1, sizeof(*s));
   if (!s)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   s->value = initial_val;
   *out_sync = &s->base;
   return VK_SUCCESS;
}

static void
lx_sync_destroy(struct vn_renderer *renderer, struct vn_renderer_sync *sync)
{
   struct lx_sync *s = (struct lx_sync *)sync;
   free(s->pending);
   free(s);
}

static VkResult
lx_sync_read(struct vn_renderer *renderer, struct vn_renderer_sync *sync, uint64_t *val)
{
   struct lx *lx = (struct lx *)renderer;
   simple_mtx_lock(&lx->sync_lock);
   *val = lx_sync_now(lx, (struct lx_sync *)sync);
   simple_mtx_unlock(&lx->sync_lock);
   return VK_SUCCESS;
}

static VkResult
lx_sync_write(struct vn_renderer *renderer, struct vn_renderer_sync *sync, uint64_t val)
{
   struct lx *lx = (struct lx *)renderer;
   struct lx_sync *s = (struct lx_sync *)sync;
   simple_mtx_lock(&lx->sync_lock);
   s->value = val;
   if (!val)
      s->count = 0;
   simple_mtx_unlock(&lx->sync_lock);
   lx_call(lx, LXGPU_WAKE, NULL, 0, NULL, 0);
   return VK_SUCCESS;
}

static VkResult
lx_sync_reset(struct vn_renderer *renderer, struct vn_renderer_sync *sync)
{
   return lx_sync_write(renderer, sync, 0);
}

static VkResult
lx_wait(struct vn_renderer *renderer, const struct vn_renderer_wait *wait)
{
   struct lx *lx = (struct lx *)renderer;
   const uint64_t end = os_time_get_absolute_timeout(wait->timeout);
   while (1) {
      const uint32_t seen = __atomic_load_n(&lx->status->count, __ATOMIC_ACQUIRE);
      uint32_t done = 0;
      simple_mtx_lock(&lx->sync_lock);
      for (uint32_t i = 0; i < wait->sync_count; i++)
         done += lx_sync_now(lx, (struct lx_sync *)wait->syncs[i]) >= wait->sync_values[i];
      simple_mtx_unlock(&lx->sync_lock);
      if (done == wait->sync_count || (done && wait->wait_any))
         return VK_SUCCESS;
      if (lx->status->dead)
         return VK_ERROR_DEVICE_LOST;
      struct lxgpu_wait w = { .seen = seen, .timeout = -1 };
      if (end != OS_TIMEOUT_INFINITE) {
         const int64_t left = (int64_t)end - os_time_get_nano();
         if (left <= 0)
            return VK_TIMEOUT;
         w.timeout = left / 100 + 1;
      }
      lx_call(lx, LXGPU_WAIT, &w, sizeof(w), NULL, 0);
   }
}

/* ---- commands ---- */

static VkResult
lx_submit(struct vn_renderer *renderer, const struct vn_renderer_submit_batch *batch)
{
   struct lx *lx = (struct lx *)renderer;
   char small[1024];
   if (batch->ring_idx >= LXGPU_RINGS)
      return VK_ERROR_DEVICE_LOST;
   if (!batch->cs_size && !batch->sync_count)
      return VK_SUCCESS;
   const size_t size = sizeof(struct lxgpu_submit) + batch->cs_size;
   struct lxgpu_submit *s = size <= sizeof(small) ? (void *)small : malloc(size);
   if (!s)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   *s = (struct lxgpu_submit){ .ring = batch->ring_idx };
   if (batch->cs_size)
      memcpy(s + 1, batch->cs_data, batch->cs_size);

   simple_mtx_lock(&lx->submit_lock);
   if (batch->sync_count) {
      s->fence = ++lx->last[batch->ring_idx];
      simple_mtx_lock(&lx->sync_lock);
      for (uint32_t i = 0; i < batch->sync_count; i++) {
         struct lx_sync *y = (struct lx_sync *)batch->syncs[i];
         lx_sync_now(lx, y);
         if (y->count == y->room) {
            const uint32_t room = y->room ? y->room * 2 : 4;
            void *p = realloc(y->pending, room * sizeof(*y->pending));
            if (!p)
               abort();
            y->pending = p;
            y->room = room;
         }
         y->pending[y->count++] = (struct lx_pending){ batch->ring_idx, s->fence, batch->sync_values[i] };
      }
      simple_mtx_unlock(&lx->sync_lock);
   }
   const bool ok = lx_call(lx, LXGPU_SUBMIT, s, size, NULL, 0);
   simple_mtx_unlock(&lx->submit_lock);
   if ((void *)s != small)
      free(s);
   return ok ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
}

/* ---- memory ---- */

static uint32_t
lx_blob(struct lx *lx, uint64_t blob, uint64_t size, uint32_t flags, void **at)
{
   union {
      struct lxgpu_create in;
      struct lxgpu_created out;
   } a = { .in = { .blob = blob, .size = size, .flags = flags, .map = !!(flags & LX_BLOB_MAPPABLE) } };
   if (!lx_call(lx, LXGPU_CREATE, &a, sizeof(a.in), &a, sizeof(a.out)))
      return 0;
   *at = (void *)(uintptr_t)a.out.address;
   return a.out.resource;
}

static void
lx_unref(struct lx *lx, uint32_t res_id)
{
   lx_call(lx, LXGPU_UNREF, &res_id, sizeof(res_id), NULL, 0);
}

static VkResult
lx_bo_create_from_device_memory(struct vn_renderer *renderer,
                                struct vn_renderer_submit_batch *batch,
                                VkDeviceSize size,
                                vn_object_id mem_id,
                                VkMemoryPropertyFlags flags,
                                VkExternalMemoryHandleTypeFlags external_handles,
                                struct vn_renderer_bo **out_bo)
{
   struct lx *lx = (struct lx *)renderer;
   uint32_t blob_flags = 0;
   void *at = NULL;
   if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
      blob_flags |= LX_BLOB_MAPPABLE;
   if (external_handles)
      blob_flags |= LX_BLOB_SHAREABLE;
   if (external_handles & VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)
      blob_flags |= LX_BLOB_CROSS_DEVICE;
   if (batch) {
      VkResult result = lx_submit(renderer, batch);
      if (result != VK_SUCCESS)
         return result;
   }
   const uint32_t res_id = lx_blob(lx, mem_id, size, blob_flags, &at);
   if (!res_id)
      return lx->status->dead ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct vn_renderer_bo *bo = util_sparse_array_get(&lx->bo_array, res_id);
   *bo = (struct vn_renderer_bo){
      .refcount = VN_REFCOUNT_INIT(1),
      .res_id = res_id,
      .mmap_size = size,
      .mmap_ptr = at,
   };
   *out_bo = bo;
   return VK_SUCCESS;
}

static bool
lx_bo_destroy(struct vn_renderer *renderer, struct vn_renderer_bo *bo)
{
   lx_unref((struct lx *)renderer, bo->res_id);
   return true;
}

static int
lx_bo_export_dma_buf(struct vn_renderer *renderer, struct vn_renderer_bo *bo)
{
   return -1;
}

static int
lx_bo_export_sync_file(struct vn_renderer *renderer, struct vn_renderer_bo *bo)
{
   return -1;
}

static void *
lx_bo_map(struct vn_renderer *renderer, struct vn_renderer_bo *bo, void *placed_addr)
{
   return placed_addr ? NULL : bo->mmap_ptr;
}

/* the Mac's GPU and its processors see the same */
static void
lx_bo_same(struct vn_renderer *renderer, struct vn_renderer_bo *bo, VkDeviceSize offset, VkDeviceSize size)
{
}

static void
lx_shmem_destroy_now(struct vn_renderer *renderer, struct vn_renderer_shmem *shmem)
{
   lx_unref((struct lx *)renderer, shmem->res_id);
}

static void
lx_shmem_destroy(struct vn_renderer *renderer, struct vn_renderer_shmem *shmem)
{
   struct lx *lx = (struct lx *)renderer;
   if (!vn_renderer_shmem_cache_add(&lx->shmem_cache, shmem))
      lx_shmem_destroy_now(renderer, shmem);
}

static struct vn_renderer_shmem *
lx_shmem_create(struct vn_renderer *renderer, size_t size)
{
   struct lx *lx = (struct lx *)renderer;
   struct vn_renderer_shmem *shmem = vn_renderer_shmem_cache_get(&lx->shmem_cache, size);
   void *at;
   if (shmem) {
      shmem->refcount = VN_REFCOUNT_INIT(1);
      return shmem;
   }
   const uint32_t res_id = lx_blob(lx, 0, size, LX_BLOB_MAPPABLE, &at);
   if (!res_id)
      return NULL;
   shmem = util_sparse_array_get(&lx->shmem_array, res_id);
   *shmem = (struct vn_renderer_shmem){
      .refcount = VN_REFCOUNT_INIT(1),
      .res_id = res_id,
      .mmap_size = size,
      .mmap_ptr = at,
   };
   return shmem;
}

/* ---- the whole ---- */

static void
lx_destroy(struct vn_renderer *renderer, const VkAllocationCallbacks *alloc)
{
   struct lx *lx = (struct lx *)renderer;
   if (lx->shmem_cache.initialized)
      vn_renderer_shmem_cache_fini(&lx->shmem_cache);
   if (lx->device != INVALID_HANDLE_VALUE)
      CloseHandle(lx->device);
   simple_mtx_destroy(&lx->submit_lock);
   simple_mtx_destroy(&lx->sync_lock);
   util_sparse_array_finish(&lx->shmem_array);
   util_sparse_array_finish(&lx->bo_array);
   vk_free(alloc, lx);
}

VkResult
vn_renderer_create_vtest(struct vn_instance *instance,
                         const VkAllocationCallbacks *alloc,
                         struct vn_renderer **renderer)
{
   struct lx *lx = vk_zalloc(alloc, sizeof(*lx), VN_DEFAULT_ALIGN, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   struct virgl_renderer_capset_venus capset = { 0 };
   struct lxgpu_init init;
   if (!lx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   lx->instance = instance;
   simple_mtx_init(&lx->submit_lock, mtx_plain);
   simple_mtx_init(&lx->sync_lock, mtx_plain);
   util_sparse_array_init(&lx->shmem_array, sizeof(struct vn_renderer_shmem), 1024);
   util_sparse_array_init(&lx->bo_array, sizeof(struct vn_renderer_bo), 1024);
   lx->device = CreateFileA("\\\\.\\LxGpu", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
   if (lx->device == INVALID_HANDLE_VALUE || !lx_call(lx, LXGPU_INIT, NULL, 0, &init, sizeof(init))) {
      if (VN_DEBUG(INIT))
         vn_log(instance, "no renderer: %lu", GetLastError());
      lx_destroy(&lx->base, alloc);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   lx->status = (const struct lxgpu_status *)(uintptr_t)init.status;
   memcpy(&capset, init.capset, MIN2(init.capset_size, sizeof(capset)));

   struct vn_renderer_info *info = &lx->base.info;
   info->pci.vendor_id = 0x106b;
   info->has_timeline_sync = !VN_PERF(NO_TIMELINE_SYNC);
   info->has_external_sync = true;   /* gives no handles on Windows, but has the presenting thread keep the swap chain until the picture is shown: acquiring the next one waits for that */
   info->wire_format_version = capset.wire_format_version;
   info->vk_xml_version = capset.vk_xml_version;
   info->vk_ext_command_serialization_spec_version = capset.vk_ext_command_serialization_spec_version;
   info->vk_mesa_venus_protocol_spec_version = capset.vk_mesa_venus_protocol_spec_version;
   memcpy(info->vk_extension_mask, capset.vk_extension_mask1, sizeof(capset.vk_extension_mask1));
   info->max_timeline_count = LXGPU_RINGS;

   vn_renderer_shmem_cache_init(&lx->shmem_cache, &lx->base, lx_shmem_destroy_now);

   lx->base.ops.destroy = lx_destroy;
   lx->base.ops.submit = lx_submit;
   lx->base.ops.wait = lx_wait;
   lx->base.shmem_ops.create = lx_shmem_create;
   lx->base.shmem_ops.destroy = lx_shmem_destroy;
   lx->base.bo_ops.create_from_device_memory = lx_bo_create_from_device_memory;
   lx->base.bo_ops.destroy = lx_bo_destroy;
   lx->base.bo_ops.export_dma_buf = lx_bo_export_dma_buf;
   lx->base.bo_ops.export_sync_file = lx_bo_export_sync_file;
   lx->base.bo_ops.map = lx_bo_map;
   lx->base.bo_ops.flush = lx_bo_same;
   lx->base.bo_ops.invalidate = lx_bo_same;
   lx->base.sync_ops.create = lx_sync_create;
   lx->base.sync_ops.destroy = lx_sync_destroy;
   lx->base.sync_ops.reset = lx_sync_reset;
   lx->base.sync_ops.read = lx_sync_read;
   lx->base.sync_ops.write = lx_sync_write;
   *renderer = &lx->base;
   return VK_SUCCESS;
}
