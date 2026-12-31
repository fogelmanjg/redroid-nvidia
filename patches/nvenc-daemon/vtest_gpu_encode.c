/* See vtest_gpu_encode.h. Vulkan, CUDA and NVENC are all loaded lazily via
 * dlopen so the vtest server keeps working (minus this command) on hosts
 * without an NVIDIA driver - same philosophy as vtest_gpu_alloc.c. */

#include "vtest_gpu_encode.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

/* Minimal CUDA driver API surface - just enough for external-memory interop,
 * mirroring what ffnvcodec's dynlink_cuda.h declares (not depended on here
 * to avoid a hard build-time requirement on that project's headers). */
typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef void *CUexternalMemory;
typedef void *CUmipmappedArray;
typedef void *CUarray;
#define CUDA_SUCCESS 0
#define CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD 1
#define CU_AD_FORMAT_UNSIGNED_INT8 0x01
#define CUDA_ARRAY3D_SURFACE_LDST 0x02
#define CUDA_ARRAY3D_VIDEO_ENCODE_DECODE 0x100

typedef struct {
   int type;
   union {
      int fd;
      struct { void *handle; const void *name; } win32;
   } handle;
   unsigned long long size;
   unsigned int flags;
   unsigned int reserved[16];
} cuda_ext_mem_handle_desc;

typedef struct {
   size_t Width, Height, Depth;
   int Format;
   unsigned int NumChannels;
   unsigned int Flags;
} cuda_array3d_descriptor;

typedef struct {
   unsigned long long offset;
   cuda_array3d_descriptor arrayDesc;
   unsigned int numLevels;
   unsigned int reserved[16];
} cuda_ext_mem_mipmap_desc;

/* NVENC's own struct/function surface is much larger; rather than duplicate
 * it here too, this module treats it as fully opaque and reaches it only
 * through nvEncodeAPI.h at build time IF present (checked by meson), same
 * spirit as the CUDA subset above but too large to hand-roll safely. */
#include <ffnvcodec/nvEncodeAPI.h>

#define ENCODE_W_MAX 3840
#define ENCODE_H_MAX 2160
#define BITSTREAM_BUF_SIZE (8 * 1024 * 1024)

struct encode_state {
   /* Vulkan: a private device, deliberately independent from
    * vtest_gpu_alloc.c's alloc_vk - see the "spike 2 vs spike 3" story in
    * redroid-nvidia's DEVLOG for why a shared/re-exported allocation across
    * devices doesn't work but an imported-then-copied one does. */
   void *vk_lib;
   PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
   VkInstance instance;
   VkPhysicalDevice phys;
   VkDevice dev;
   VkPhysicalDeviceMemoryProperties mem_props;
   VkQueue queue;
   VkCommandPool pool;
   VkCommandBuffer cmd;

   PFN_vkCreateImage CreateImage;
   PFN_vkDestroyImage DestroyImage;
   PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
   PFN_vkGetImageSubresourceLayout GetImageSubresourceLayout;
   PFN_vkAllocateMemory AllocateMemory;
   PFN_vkFreeMemory FreeMemory;
   PFN_vkBindImageMemory BindImageMemory;
   PFN_vkGetMemoryFdKHR GetMemoryFdKHR;
   PFN_vkCreateCommandPool CreateCommandPool;
   PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
   PFN_vkBeginCommandBuffer BeginCommandBuffer;
   PFN_vkEndCommandBuffer EndCommandBuffer;
   PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
   PFN_vkCmdCopyImage CmdCopyImage;
   PFN_vkQueueSubmit QueueSubmit;
   PFN_vkQueueWaitIdle QueueWaitIdle;
   PFN_vkGetDeviceQueue GetDeviceQueue;
   PFN_vkResetCommandBuffer ResetCommandBuffer;
   /* Staging-buffer path (31/10/2026): a real GraphicBufferSource capture buffer on redroid's
    * OWN gralloc (gralloc.redroid.so, the one gpuMode=guest -- this module's whole reason to
    * exist on NVIDIA -- actually uses) is backed by a plain memfd, confirmed via readlink on
    * the received fd ("/memfd:gralloc-buffer (deleted)"), NOT a real dma-buf/GEM allocation.
    * The imported_image path below (VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) is for a
    * driver-backed dma-buf (what cros_gralloc/minigbm would hand over on a real GPU, gpuMode=
    * host) and fails outright (AllocateMemory -EIO) on a memfd -- there is no GPU-side object
    * behind it to import. A memfd is plain CPU-visible shared memory instead: mmap() it
    * directly and upload via an ordinary host-visible staging buffer + vkCmdCopyBufferToImage,
    * the same way any CPU-side pixel source reaches a GPU image. */
   PFN_vkCreateBuffer CreateBuffer;
   PFN_vkDestroyBuffer DestroyBuffer;
   PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
   PFN_vkBindBufferMemory BindBufferMemory;
   PFN_vkMapMemory MapMemory;
   PFN_vkUnmapMemory UnmapMemory;
   PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;

   /* CUDA */
   void *cuda_lib;
   CUresult (*cuInit)(unsigned int);
   CUresult (*cuDeviceGet)(CUdevice *, int);
   CUresult (*cuCtxCreate_v2)(CUcontext *, unsigned int, CUdevice);
   CUresult (*cuCtxPopCurrent_v2)(CUcontext *);
   CUresult (*cuCtxSetCurrent)(CUcontext);
   CUresult (*cuImportExternalMemory)(CUexternalMemory *, const cuda_ext_mem_handle_desc *);
   CUresult (*cuExternalMemoryGetMappedMipmappedArray)(CUmipmappedArray *, CUexternalMemory, const cuda_ext_mem_mipmap_desc *);
   CUresult (*cuMipmappedArrayGetLevel)(CUarray *, CUmipmappedArray, unsigned int);
   CUresult (*cuMipmappedArrayDestroy)(CUmipmappedArray);
   CUresult (*cuDestroyExternalMemory)(CUexternalMemory);
   CUresult (*cuGetErrorString)(CUresult, const char **);
   CUcontext cuctx;

   /* NVENC */
   void *nvenc_lib;
   NVENCSTATUS (NVENCAPI *NvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST *);
   NVENCSTATUS (NVENCAPI *NvEncodeAPIGetMaxSupportedVersion)(uint32_t *);
   NV_ENCODE_API_FUNCTION_LIST fn;
   uint32_t drv_api_version;

   bool ready;
   uint8_t bitstream_out[BITSTREAM_BUF_SIZE];
};

/* One of these per video stream, i.e. per running encoder inside an instance (31/12/2026). There
 * used to be a single one for the whole host: with two streams at a time (two viewers of the same
 * instance, or two instances) every P frame was coded against the previous frame of whichever
 * stream came last, so both pictures broke. A stream is identified by the process that sends it
 * (one per instance) plus the id its component picks when it starts; components older than that
 * field send 0, which still keeps instances apart. */
struct encode_stream {
   bool in_use;
   pid_t pid;
   uint32_t id;
   int64_t last_used_ms;
   bool refused; /* already logged */

   void *encoder;
   CUexternalMemory extmem;
   CUmipmappedArray mip;
   VkFormat cur_format;

   /* Persistent per-resolution state: the copy target image/memory NVENC is
    * registered against, and the encoder session itself. Torn down and
    * recreated whenever the requested width/height changes. */
   uint32_t cur_w, cur_h;
   VkImage copy_image;
   VkDeviceMemory copy_memory;
   /* Whether copy_image already holds a previous frame's content (i.e. is in
    * VK_IMAGE_LAYOUT_GENERAL, where the end of Step 3 below always leaves it) - cleared
    * whenever it's (re)created in encode_reconfigure_locked(). Using VK_IMAGE_LAYOUT_UNDEFINED
    * as oldLayout on every call regardless (the previous, buggy version of this barrier) is a
    * real correctness issue, not just a validation nag: it told the driver the image's
    * existing content/layout state is unknown/to be discarded even on the SECOND+ call, when
    * it is actually GENERAL from the end of the call before - confirmed as the actual cause of
    * a real VK_ERROR_DEVICE_LOST on every QueueSubmit() after the first, 31/10/2026. */
   bool copy_image_has_content;
   NV_ENC_REGISTERED_PTR registered;
   void *mapped;
   void *bitstream_buf;
};

/* A stream without frames for this long gives its session back (the next frame starts a new one,
 * with an IDR). */
#define STREAM_IDLE_MS 30000
/* GeForce drivers allow few sessions at a time (8 to 12). At the limit, a new stream takes over the
 * one that has been quiet the longest, if that is at least this long. If all of them are busy the
 * new one is refused: taking a session from a live stream only makes them steal it from each other
 * on every frame, and everybody drops to a couple of frames per second. */
#define STREAM_QUIET_MS 2000
#define MAX_STREAMS 16

static struct encode_state enc;
static struct encode_stream streams[MAX_STREAMS];
static pthread_mutex_t enc_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool enc_failed;

#define MKVER(structver) (enc.drv_api_version | ((uint32_t)(structver) << 16) | (0x7u << 28))

static VkFormat
drm_format_to_vk(uint32_t drm_format)
{
   /* mirrors vtest_gpu_alloc.c's drm_format_to_vk - kept local since these
    * two modules are independent and neither should depend on the other's
    * internals for something this small. */
   switch (drm_format) {
   case 0x20203852: return VK_FORMAT_R8_UNORM;             /* R8   */
   case 0x36314752: return VK_FORMAT_R5G6B5_UNORM_PACK16;  /* RG16 */
   case 0x34325258:                                        /* XR24 */
   case 0x34325241: return VK_FORMAT_B8G8R8A8_UNORM;       /* AR24 */
   case 0x34324258:                                        /* XB24 */
   case 0x34324241: return VK_FORMAT_R8G8B8A8_UNORM;       /* AB24 */
   case 0x30334241: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; /* AB30 */
   case 0x48344241: return VK_FORMAT_R16G16B16A16_SFLOAT;  /* AB4H */
   default: return VK_FORMAT_UNDEFINED;
   }
}

static uint32_t
drm_format_bpp(uint32_t drm_format)
{
   switch (drm_format) {
   case 0x20203852: return 1;               /* R8   */
   case 0x36314752: return 2;               /* RG16 */
   case 0x48344241: return 8;               /* AB4H */
   default: return 4;                       /* AR24/XR24/AB24/XB24/AB30 */
   }
}

static int
encode_vk_init_locked(void)
{
   enc.vk_lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!enc.vk_lib)
      return -ENODEV;
   *(void **)&enc.GetInstanceProcAddr = dlsym(enc.vk_lib, "vkGetInstanceProcAddr");
   if (!enc.GetInstanceProcAddr)
      return -ENODEV;

#define GET_GLOBAL(name) PFN_vk##name name = (PFN_vk##name)enc.GetInstanceProcAddr(NULL, "vk" #name)
#define GET_INST(name) PFN_vk##name name = (PFN_vk##name)enc.GetInstanceProcAddr(enc.instance, "vk" #name)

   GET_GLOBAL(CreateInstance);
   if (!CreateInstance)
      return -ENODEV;

   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "vtest-gpu-encode",
      .apiVersion = VK_API_VERSION_1_1,
   };
   const VkInstanceCreateInfo inst_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   if (CreateInstance(&inst_info, NULL, &enc.instance) != VK_SUCCESS)
      return -ENODEV;

   GET_INST(EnumeratePhysicalDevices);
   GET_INST(GetPhysicalDeviceProperties);
   GET_INST(EnumerateDeviceExtensionProperties);
   GET_INST(GetPhysicalDeviceMemoryProperties);
   GET_INST(CreateDevice);
   GET_INST(GetDeviceProcAddr);

   VkPhysicalDevice devices[16];
   uint32_t count = 16;
   if (EnumeratePhysicalDevices(enc.instance, &count, devices) < 0 || !count)
      return -ENODEV;

   const char *want = getenv("VTEST_ALLOC_GPU");
   VkPhysicalDevice best = VK_NULL_HANDLE;
   int best_score = -1;
   for (uint32_t i = 0; i < count; i++) {
      VkPhysicalDeviceProperties props;
      GetPhysicalDeviceProperties(devices[i], &props);

      bool has_dma_buf = false, has_modifier = false;
      VkExtensionProperties exts[512];
      uint32_t ext_count = 512;
      EnumerateDeviceExtensionProperties(devices[i], NULL, &ext_count, exts);
      for (uint32_t j = 0; j < ext_count; j++) {
         if (!strcmp(exts[j].extensionName, "VK_EXT_external_memory_dma_buf"))
            has_dma_buf = true;
         if (!strcmp(exts[j].extensionName, "VK_EXT_image_drm_format_modifier"))
            has_modifier = true;
      }
      if (!has_dma_buf || !has_modifier)
         continue;

      int score = 0;
      if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
         score += 2;
      if (want && strstr(props.deviceName, want))
         score += 10;
      if (score > best_score) {
         best_score = score;
         best = devices[i];
      }
   }
   if (best == VK_NULL_HANDLE)
      return -ENODEV;
   enc.phys = best;
   GetPhysicalDeviceMemoryProperties(best, &enc.mem_props);

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio,
   };
   const char *dev_exts[] = {
      "VK_KHR_external_memory_fd",
      "VK_EXT_external_memory_dma_buf",
      "VK_EXT_image_drm_format_modifier",
      "VK_KHR_image_format_list", /* required by VK_EXT_image_drm_format_modifier itself */
   };
   const VkDeviceCreateInfo dev_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 4, .ppEnabledExtensionNames = dev_exts,
   };
   if (CreateDevice(best, &dev_info, NULL, &enc.dev) != VK_SUCCESS)
      return -ENODEV;

#define GET_DEV(name) enc.name = (PFN_vk##name)GetDeviceProcAddr(enc.dev, "vk" #name)
   GET_DEV(CreateImage);
   GET_DEV(DestroyImage);
   GET_DEV(GetImageMemoryRequirements);
   GET_DEV(GetImageSubresourceLayout);
   GET_DEV(AllocateMemory);
   GET_DEV(FreeMemory);
   GET_DEV(BindImageMemory);
   GET_DEV(GetMemoryFdKHR);
   GET_DEV(CreateCommandPool);
   GET_DEV(AllocateCommandBuffers);
   GET_DEV(BeginCommandBuffer);
   GET_DEV(EndCommandBuffer);
   GET_DEV(CmdPipelineBarrier);
   GET_DEV(CmdCopyImage);
   GET_DEV(QueueSubmit);
   GET_DEV(QueueWaitIdle);
   GET_DEV(GetDeviceQueue);
   GET_DEV(ResetCommandBuffer);
   GET_DEV(CreateBuffer);
   GET_DEV(DestroyBuffer);
   GET_DEV(GetBufferMemoryRequirements);
   GET_DEV(BindBufferMemory);
   GET_DEV(MapMemory);
   GET_DEV(UnmapMemory);
   GET_DEV(CmdCopyBufferToImage);
#undef GET_DEV
#undef GET_INST
#undef GET_GLOBAL

   if (!enc.GetMemoryFdKHR || !enc.CmdCopyImage)
      return -ENODEV;

   enc.GetDeviceQueue(enc.dev, 0, 0, &enc.queue);

   const VkCommandPoolCreateInfo poolinfo = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0,
      /* Without this, vkResetCommandBuffer() (called on every single encode_dmabuf() call,
       * i.e. every call after the first) is undefined behavior per spec - confirmed as a real
       * cause of the VK_ERROR_DEVICE_LOST hit on every QueueSubmit() after the first real
       * encode, 31/10/2026 (caught via VK_LAYER_KHRONOS_validation, not visible without it). */
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
   };
   if (enc.CreateCommandPool(enc.dev, &poolinfo, NULL, &enc.pool) != VK_SUCCESS)
      return -ENODEV;
   const VkCommandBufferAllocateInfo cbinfo = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = enc.pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
   };
   if (enc.AllocateCommandBuffers(enc.dev, &cbinfo, &enc.cmd) != VK_SUCCESS)
      return -ENODEV;

   return 0;
}

static int
encode_cuda_nvenc_init_locked(void)
{
   enc.cuda_lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!enc.cuda_lib)
      return -ENODEV;
#define GET_CU(name) *(void **)&enc.name = dlsym(enc.cuda_lib, #name)
   GET_CU(cuInit);
   GET_CU(cuDeviceGet);
   GET_CU(cuCtxCreate_v2);
   GET_CU(cuCtxPopCurrent_v2);
   GET_CU(cuCtxSetCurrent);
   GET_CU(cuImportExternalMemory);
   GET_CU(cuExternalMemoryGetMappedMipmappedArray);
   GET_CU(cuMipmappedArrayGetLevel);
   GET_CU(cuMipmappedArrayDestroy);
   GET_CU(cuDestroyExternalMemory);
   GET_CU(cuGetErrorString);
#undef GET_CU
   if (!enc.cuInit || !enc.cuImportExternalMemory || !enc.cuMipmappedArrayDestroy ||
       !enc.cuDestroyExternalMemory)
      return -ENODEV;

   if (enc.cuInit(0) != CUDA_SUCCESS)
      return -ENODEV;
   CUdevice cudev;
   if (enc.cuDeviceGet(&cudev, 0) != CUDA_SUCCESS)
      return -ENODEV;
   if (enc.cuCtxCreate_v2(&enc.cuctx, 0, cudev) != CUDA_SUCCESS)
      return -ENODEV;

   enc.nvenc_lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!enc.nvenc_lib)
      return -ENODEV;
   *(void **)&enc.NvEncodeAPICreateInstance = dlsym(enc.nvenc_lib, "NvEncodeAPICreateInstance");
   *(void **)&enc.NvEncodeAPIGetMaxSupportedVersion = dlsym(enc.nvenc_lib, "NvEncodeAPIGetMaxSupportedVersion");
   if (!enc.NvEncodeAPICreateInstance || !enc.NvEncodeAPIGetMaxSupportedVersion)
      return -ENODEV;

   uint32_t max_supported = 0;
   if (enc.NvEncodeAPIGetMaxSupportedVersion(&max_supported) != NV_ENC_SUCCESS)
      return -ENODEV;
   /* NV_ENC_*_VER macros bake in this header's own major.minor at compile
    * time; rebuild every version tag from what the installed driver's
    * libnvidia-encode actually reports instead - see redroid-nvidia's
    * DEVLOG (2026-09-25) for the NV_ENC_ERR_INVALID_VERSION this avoids. */
   enc.drv_api_version = (max_supported >> 4) | ((max_supported & 0xF) << 24);

   /* NVENC pushes/pops the CUDA context itself and rejects one left current
    * on the calling thread - see the same DEVLOG entry. */
   CUcontext popped;
   enc.cuCtxPopCurrent_v2(&popped);

   memset(&enc.fn, 0, sizeof(enc.fn));
   enc.fn.version = MKVER(2);
   if (enc.NvEncodeAPICreateInstance(&enc.fn) != NV_ENC_SUCCESS)
      return -ENODEV;

   return 0;
}

static int
encode_init_locked(void)
{
   if (enc.ready)
      return 0;
   if (enc_failed)
      return -ENODEV;
   enc_failed = true;

   int ret = encode_vk_init_locked();
   if (ret)
      return ret;
   ret = encode_cuda_nvenc_init_locked();
   if (ret)
      return ret;

   enc_failed = false;
   enc.ready = true;
   return 0;
}

static int64_t
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Frees everything a stream holds on the GPU. The stream keeps its slot: its next frame opens a new
 * session, which always starts with an IDR carrying SPS/PPS. */
static void
stream_teardown_locked(struct encode_stream *st)
{
   if (st->registered) {
      if (st->mapped)
         enc.fn.nvEncUnmapInputResource(st->encoder, st->mapped);
      enc.fn.nvEncUnregisterResource(st->encoder, st->registered);
   }
   if (st->bitstream_buf)
      enc.fn.nvEncDestroyBitstreamBuffer(st->encoder, st->bitstream_buf);
   if (st->encoder)
      enc.fn.nvEncDestroyEncoder(st->encoder);
   st->registered = NULL;
   st->mapped = NULL;
   st->bitstream_buf = NULL;
   st->encoder = NULL;

   if (st->mip || st->extmem) {
      CUcontext popped;
      enc.cuCtxSetCurrent(enc.cuctx);
      if (st->mip)
         enc.cuMipmappedArrayDestroy(st->mip);
      if (st->extmem)
         enc.cuDestroyExternalMemory(st->extmem);
      enc.cuCtxPopCurrent_v2(&popped);
      st->mip = NULL;
      st->extmem = NULL;
   }
   if (st->copy_image)
      enc.DestroyImage(enc.dev, st->copy_image, NULL);
   if (st->copy_memory)
      enc.FreeMemory(enc.dev, st->copy_memory, NULL);
   st->copy_image = VK_NULL_HANDLE;
   st->copy_memory = VK_NULL_HANDLE;
   st->copy_image_has_content = false;
   st->cur_w = 0;
   st->cur_h = 0;
}

static void
stream_release_locked(struct encode_stream *st, const char *why)
{
   stream_teardown_locked(st);
   fprintf(stderr, "stream pid %d id %08x: released (%s)\n", (int)st->pid, st->id, why);
   memset(st, 0, sizeof(*st));
}

/* The stream that has been quiet the longest, if any has for STREAM_QUIET_MS. With `with_session`,
 * only among those that hold an NVENC session. */
static struct encode_stream *
stream_quiet_locked(bool with_session)
{
   struct encode_stream *oldest = NULL;
   const int64_t limit = now_ms() - STREAM_QUIET_MS;
   for (int i = 0; i < MAX_STREAMS; i++) {
      struct encode_stream *s = &streams[i];
      if (!s->in_use || s->last_used_ms > limit || (with_session && !s->encoder))
         continue;
      if (!oldest || s->last_used_ms < oldest->last_used_ms)
         oldest = s;
   }
   return oldest;
}

static struct encode_stream *
stream_get_locked(pid_t pid, uint32_t id)
{
   struct encode_stream *free_slot = NULL;
   for (int i = 0; i < MAX_STREAMS; i++) {
      struct encode_stream *s = &streams[i];
      if (s->in_use && s->pid == pid && s->id == id) {
         s->last_used_ms = now_ms();
         return s;
      }
      if (!s->in_use && !free_slot)
         free_slot = s;
   }
   if (!free_slot) {
      free_slot = stream_quiet_locked(false);
      if (!free_slot)
         return NULL;
      stream_release_locked(free_slot, "every slot was taken");
   }
   free_slot->in_use = true;
   free_slot->pid = pid;
   free_slot->id = id;
   free_slot->last_used_ms = now_ms();
   fprintf(stderr, "stream pid %d id %08x: new\n", (int)pid, id);
   return free_slot;
}

void
vtest_gpu_encode_release_idle(void)
{
   pthread_mutex_lock(&enc_mutex);
   for (int i = 0; i < MAX_STREAMS; i++)
      if (streams[i].in_use && now_ms() - streams[i].last_used_ms > STREAM_IDLE_MS)
         stream_release_locked(&streams[i], "no frames");
   pthread_mutex_unlock(&enc_mutex);
}

static int
stream_open_session_locked(struct encode_stream *st)
{
   for (;;) {
      NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sess;
      memset(&sess, 0, sizeof(sess));
      sess.version = MKVER(1);
      sess.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
      sess.device = enc.cuctx;
      sess.apiVersion = enc.drv_api_version;
      NVENCSTATUS nvst = enc.fn.nvEncOpenEncodeSessionEx(&sess, &st->encoder);
      if (nvst == NV_ENC_SUCCESS)
         return 0;
      /* The API asks for the destroy call even after a failed open. */
      if (st->encoder)
         enc.fn.nvEncDestroyEncoder(st->encoder);
      st->encoder = NULL;
      /* INCOMPATIBLE_CLIENT_KEY is what GeForce drivers answer at their session limit. */
      const bool full = nvst == NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY || nvst == NV_ENC_ERR_OUT_OF_MEMORY;
      struct encode_stream *oldest = full ? stream_quiet_locked(true) : NULL;
      if (!oldest) {
         if (!st->refused)
            fprintf(stderr, "stream pid %d id %08x: refused, %s (%d)\n", (int)st->pid, st->id,
                    full ? "the card has no free encoder session" : "could not open a session", (int)nvst);
         st->refused = true;
         return -EBUSY;
      }
      stream_release_locked(oldest, "out of NVENC sessions");
   }
}

/* (Re)creates a stream's session, copy target and NVENC registration for a new resolution or a
 * fresh start. */
static int
encode_reconfigure_locked(struct encode_stream *st, uint32_t width, uint32_t height, VkFormat format,
                          uint64_t modifier, const uint64_t *mod_candidates, uint32_t mod_count)
{
   stream_teardown_locked(st);
   if (stream_open_session_locked(st))
      return -EBUSY;

   const VkExternalMemoryImageCreateInfo ext_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
   };
   const VkImageDrmFormatModifierListCreateInfoEXT modinfo = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
      .pNext = &ext_info, .drmFormatModifierCount = mod_count, .pDrmFormatModifiers = mod_candidates,
   };
   const VkImageCreateInfo imginfo = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &modinfo,
      .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = { width, height, 1 },
      .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VkResult rvr = enc.CreateImage(enc.dev, &imginfo, NULL, &st->copy_image);
   if (rvr != VK_SUCCESS)
      return -EINVAL;

   VkMemoryRequirements reqs;
   enc.GetImageMemoryRequirements(enc.dev, st->copy_image, &reqs);
   uint32_t mem_type = UINT32_MAX;
   for (uint32_t i = 0; i < enc.mem_props.memoryTypeCount; i++)
      if ((reqs.memoryTypeBits & (1u << i)) &&
          (enc.mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
         { mem_type = i; break; }
   if (mem_type == UINT32_MAX)
      mem_type = ffs(reqs.memoryTypeBits) - 1;

   const VkExportMemoryAllocateInfo exp_info = {
      .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
      .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
   };
   const VkMemoryDedicatedAllocateInfo ded_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &exp_info, .image = st->copy_image,
   };
   const VkMemoryAllocateInfo alloc_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded_info,
      .allocationSize = reqs.size, .memoryTypeIndex = mem_type,
   };
   rvr = enc.AllocateMemory(enc.dev, &alloc_info, NULL, &st->copy_memory);
   if (rvr != VK_SUCCESS)
      return -EINVAL;
   rvr = enc.BindImageMemory(enc.dev, st->copy_image, st->copy_memory, 0);
   if (rvr != VK_SUCCESS)
      return -EINVAL;

   const VkMemoryGetFdInfoKHR fdinfo = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = st->copy_memory,
      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT_KHR,
   };
   int opaque_fd = -1;
   rvr = enc.GetMemoryFdKHR(enc.dev, &fdinfo, &opaque_fd);
   if (rvr != VK_SUCCESS || opaque_fd < 0)
      return -EIO;

   /* The CUDA context was popped after encode_init_locked()'s one-time NVENC
    * session setup (NVENC needs it floating - see the DEVLOG entry on
    * NV_ENC_ERR_INVALID_ENCODERDEVICE); every later CUDA-side call in this
    * function needs it current on this thread again, or fails with
    * CUDA_ERROR_INVALID_CONTEXT (201). */
   enc.cuCtxSetCurrent(enc.cuctx);

   cuda_ext_mem_handle_desc memdesc;
   memset(&memdesc, 0, sizeof(memdesc));
   memdesc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
   memdesc.handle.fd = opaque_fd; /* CUDA owns it now */
   memdesc.size = reqs.size;
   CUresult cr = enc.cuImportExternalMemory(&st->extmem, &memdesc);
   if (cr != CUDA_SUCCESS)
      return -EIO;

   cuda_ext_mem_mipmap_desc arrdesc;
   memset(&arrdesc, 0, sizeof(arrdesc));
   arrdesc.arrayDesc.Width = width;
   arrdesc.arrayDesc.Height = height;
   arrdesc.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
   arrdesc.arrayDesc.NumChannels = 4;
   arrdesc.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST | CUDA_ARRAY3D_VIDEO_ENCODE_DECODE;
   arrdesc.numLevels = 1;
   cr = enc.cuExternalMemoryGetMappedMipmappedArray(&st->mip, st->extmem, &arrdesc);
   if (cr != CUDA_SUCCESS)
      return -EIO;
   CUarray cuarr;
   cr = enc.cuMipmappedArrayGetLevel(&cuarr, st->mip, 0);
   if (cr != CUDA_SUCCESS)
      return -EIO;

   /* Done with CUDA calls for this reconfigure - pop again before any NVENC
    * call, same reason as encode_cuda_nvenc_init_locked(). */
   {
      CUcontext popped;
      enc.cuCtxPopCurrent_v2(&popped);
   }

   NV_ENC_PRESET_CONFIG presetcfg;
   memset(&presetcfg, 0, sizeof(presetcfg));
   presetcfg.version = MKVER(5) | (1u << 31);
   presetcfg.presetCfg.version = MKVER(9) | (1u << 31);
   NVENCSTATUS nvst = enc.fn.nvEncGetEncodePresetConfigEx(st->encoder, NV_ENC_CODEC_H264_GUID,
                                           NV_ENC_PRESET_P3_GUID, NV_ENC_TUNING_INFO_LOW_LATENCY,
                                           &presetcfg);
   if (nvst != NV_ENC_SUCCESS)
      return -EIO;
   /* This module encodes one on-demand frame per VCMD_ENCODE_RESOURCE call,
    * not a real temporal sequence it controls the cadence of - force P-only
    * (no B-frame reordering) so every NvEncEncodePicture has an immediately
    * lockable bitstream, never NV_ENC_ERR_NEED_MORE_INPUT. */
   presetcfg.presetCfg.frameIntervalP = 1;
   /* NVENC's default (repeatSPSPPS=0) only emits SPS/PPS once, out-of-band,
    * retrievable separately via nvEncGetSequenceParams() - not useful here,
    * since each caller (VCMD_ENCODE_RESOURCE, the SCM_RIGHTS listener) reads
    * one self-contained Annex-B buffer per call with no shared decoder state
    * across calls. Force every IDR to carry its own SPS/PPS inline instead,
    * so each response is independently decodable - confirmed necessary: a
    * real client (scrcpy) rejected the very first response with "the first
    * video packet is not a config packet" until this was set. */
   presetcfg.presetCfg.encodeCodecConfig.h264Config.repeatSPSPPS = 1;

   NV_ENC_INITIALIZE_PARAMS init;
   memset(&init, 0, sizeof(init));
   init.version = MKVER(7) | (1u << 31);
   init.encodeGUID = NV_ENC_CODEC_H264_GUID;
   init.presetGUID = NV_ENC_PRESET_P3_GUID;
   init.encodeWidth = width;
   init.encodeHeight = height;
   init.darWidth = width;
   init.darHeight = height;
   init.frameRateNum = 30;
   init.frameRateDen = 1;
   init.enablePTD = 1;
   init.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
   init.encodeConfig = &presetcfg.presetCfg;
   nvst = enc.fn.nvEncInitializeEncoder(st->encoder, &init);
   if (nvst != NV_ENC_SUCCESS)
      return -EIO;

   /*
    * Real, load-bearing finding (2026-09-26): this field was hardcoded to
    * NV_ENC_BUFFER_FORMAT_ARGB (memory byte order B,G,R,A - matching the
    * copy_image format this function used to hardcode too,
    * VK_FORMAT_B8G8R8A8_UNORM) regardless of what format the SOURCE buffer
    * actually was. A real capture buffer on this stack is AB24/ABGR8888
    * (memory order R,G,B,A - VK_FORMAT_R8G8B8A8_UNORM, confirmed by
    * NvencEncComponent.cpp's own wrapper-parsing comment), which the fix
    * above now correctly carries through as this function's own `format`
    * parameter instead of silently discarding it. Mismatching NVENC's
    * bufferFormat against copy_image's real byte order doesn't fail or
    * corrupt structurally - vkCmdCopyImage happily does a raw byte copy
    * between same-sized formats - but every reader downstream (NVENC here,
    * any decoder after it) reinterprets the same R,G,B,A bytes as B,G,R,A,
    * swapping the R and B channels in the final picture. Deriving this
    * from the real `format` instead of hardcoding it fixes that for
    * whichever of the two layouts this project ever actually sees. */
   NV_ENC_REGISTER_RESOURCE reg;
   memset(&reg, 0, sizeof(reg));
   reg.version = MKVER(5);
   reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
   reg.width = width;
   reg.height = height;
   reg.pitch = width * 4;
   reg.resourceToRegister = cuarr;
   reg.bufferFormat = (format == VK_FORMAT_R8G8B8A8_UNORM) ? NV_ENC_BUFFER_FORMAT_ABGR
                                                           : NV_ENC_BUFFER_FORMAT_ARGB;
   reg.bufferUsage = NV_ENC_INPUT_IMAGE;
   nvst = enc.fn.nvEncRegisterResource(st->encoder, &reg);
   if (nvst != NV_ENC_SUCCESS)
      return -EIO;
   st->registered = reg.registeredResource;

   NV_ENC_CREATE_BITSTREAM_BUFFER bsbuf;
   memset(&bsbuf, 0, sizeof(bsbuf));
   bsbuf.version = MKVER(1);
   nvst = enc.fn.nvEncCreateBitstreamBuffer(st->encoder, &bsbuf);
   if (nvst != NV_ENC_SUCCESS)
      return -EIO;
   st->bitstream_buf = bsbuf.bitstreamBuffer;

   st->cur_w = width;
   st->cur_h = height;
   st->cur_format = format;
   (void)modifier;
   return 0;
}

/*
 * Discovers the driver's own real modifier for a format AND a specific
 * width/height - used for the SCM_RIGHTS path, where the sending side (a
 * Codec2 component reading an opaque, non-cros_gralloc native_handle_t it
 * can't fully decode) has no reliable way to report the buffer's true
 * modifier itself. Matches redroid-hwenc's own VA-API daemon philosophy:
 * let the host determine its own real modifier by asking its own driver,
 * rather than trust a value the sender can't actually know.
 *
 * Real, load-bearing finding (2026-09-26): this driver exposes *six* real
 * non-linear candidates per format on this GPU, not one - confirmed by
 * dumping the actual enumeration rather than assuming. They differ only in
 * NVIDIA's own low-nibble "block height" (GOB height) field of its public
 * BLOCK_LINEAR_2D modifier encoding - a real tiling parameter the driver
 * picks based on the image's actual height (shorter images get a smaller,
 * more efficient block height; taller ones get a larger one). Blindly
 * picking the first/largest candidate (this function's own earlier
 * version) produces exactly the checkerboard-block misalignment this
 * project's own Tier 5 investigation already characterized - not because
 * the buffer isn't tiled or the wrong modifier *family* was chosen, but
 * because the wrong *block height variant* was used to interpret bytes
 * that were actually laid out with a different one.
 *
 * Fixed by actually creating a throwaway image at the real width/height
 * with all real candidates offered via VkImageDrmFormatModifierListCreateInfoEXT
 * (the same shape vtest_gpu_alloc.c's own allocator already uses) and
 * reading back the modifier the driver *actually* assigned via
 * GetImageDrmFormatModifierPropertiesEXT - this is the same choice the
 * driver would make for a real allocation at this size, not a guess.
 */
static uint64_t
discover_modifier_locked(VkFormat format, uint32_t width, uint32_t height,
                         VkImageUsageFlags usage)
{
   if (format == VK_FORMAT_UNDEFINED || !width || !height)
      return 0;

   int ret = encode_init_locked();
   if (ret)
      return 0;

#define GET_INST(name) PFN_vk##name name = (PFN_vk##name)enc.GetInstanceProcAddr(enc.instance, "vk" #name)
   GET_INST(GetPhysicalDeviceFormatProperties2);
   GET_INST(GetImageDrmFormatModifierPropertiesEXT);
#undef GET_INST
   uint64_t chosen = 0;
   if (GetPhysicalDeviceFormatProperties2 && GetImageDrmFormatModifierPropertiesEXT) {
      VkDrmFormatModifierPropertiesListEXT mod_list = {
         .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
      };
      VkFormatProperties2 fmt_props = {
         .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
         .pNext = &mod_list,
      };
      GetPhysicalDeviceFormatProperties2(enc.phys, format, &fmt_props);
      VkDrmFormatModifierPropertiesEXT props[64];
      mod_list.drmFormatModifierCount =
         mod_list.drmFormatModifierCount < 64 ? mod_list.drmFormatModifierCount : 64;
      mod_list.pDrmFormatModifierProperties = props;
      GetPhysicalDeviceFormatProperties2(enc.phys, format, &fmt_props);

      const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
      uint64_t candidates[64];
      uint32_t num_candidates = 0;
      for (uint32_t i = 0; i < mod_list.drmFormatModifierCount; i++) {
         if (props[i].drmFormatModifierPlaneCount == 1 &&
             (props[i].drmFormatModifierTilingFeatures & need) == need &&
             props[i].drmFormatModifier != 0) {
            candidates[num_candidates++] = props[i].drmFormatModifier;
         }
      }

      if (num_candidates > 0) {
         const VkImageDrmFormatModifierListCreateInfoEXT mod_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
            .drmFormatModifierCount = num_candidates,
            .pDrmFormatModifiers = candidates,
         };
         const VkImageCreateInfo image_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &mod_info,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = { width, height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage = usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         };
         VkImage probe = VK_NULL_HANDLE;
         if (enc.CreateImage(enc.dev, &image_info, NULL, &probe) == VK_SUCCESS) {
            VkImageDrmFormatModifierPropertiesEXT chosen_props = {
               .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
            };
            if (GetImageDrmFormatModifierPropertiesEXT(enc.dev, probe, &chosen_props) ==
                VK_SUCCESS)
               chosen = chosen_props.drmFormatModifier;
            enc.DestroyImage(enc.dev, probe, NULL);
         }
      }
   }
   return chosen;
}

uint64_t
vtest_gpu_encode_discover_modifier(uint32_t drm_format, uint32_t width, uint32_t height)
{
   const VkFormat format = drm_format_to_vk(drm_format);
   pthread_mutex_lock(&enc_mutex);
   uint64_t chosen = discover_modifier_locked(format, width, height,
                                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                              VK_IMAGE_USAGE_SAMPLED_BIT |
                                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                              VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   pthread_mutex_unlock(&enc_mutex);
   return chosen;
}

int
vtest_gpu_encode_dmabuf(pid_t pid, uint32_t stream_id, bool force_idr,
                        int fd, uint32_t width, uint32_t height,
                        uint32_t drm_format, uint64_t modifier,
                        uint32_t stride, const uint8_t **out_buf, uint32_t *out_len)
{
   if (width == 0 || height == 0 || width > ENCODE_W_MAX || height > ENCODE_H_MAX) {
      close(fd);
      return -EINVAL;
   }
   const VkFormat format = drm_format_to_vk(drm_format);
   if (format == VK_FORMAT_UNDEFINED) {
      close(fd);
      return -EINVAL;
   }

   pthread_mutex_lock(&enc_mutex);
   int ret = encode_init_locked();
   if (ret) {
      pthread_mutex_unlock(&enc_mutex);
      close(fd);
      return ret;
   }
   struct encode_stream *st = stream_get_locked(pid, stream_id);
   if (!st) {
      pthread_mutex_unlock(&enc_mutex);
      close(fd);
      return -EBUSY;
   }

   /*
    * Real, load-bearing finding (2026-09-26): `width` is the DISPLAY size
    * (what Codec2/scrcpy asked for), but the real dma-buf's own allocated
    * width is often padded/aligned wider than that by whatever allocated
    * it (GPU/encoder row-alignment requirements) - `stride` (the sender's
    * plain gralloc byte stride) is the only signal this daemon has of the
    * buffer's REAL physical width. Confirmed on real hardware: a
    * 720-wide display size arrived with stride=3072 bytes - 768 pixels at
    * 4 bytes/px, not 720. Every previous version of this function created
    * the imported/probe images with extent.width=width (720), i.e. a
    * width that doesn't match the real memory the dma-buf actually
    * describes - producing a genuine, deterministic content mismatch
    * indistinguishable at a glance from a tiling/modifier bug (a
    * consistent horizontal smear/shear, worst near the corrupted region
    * and self-similar per test run since the same UI frame reproduces the
    * same result). The image that actually OWNS this memory (the
    * probe/import pair below) must be created at the buffer's REAL
    * (padded) width; only the final copy region into copy_image should
    * use the smaller DISPLAY width/height, cropping the visible window
    * out of the wider real buffer.
    */
   const uint32_t bpp = drm_format_bpp(drm_format);
   /* `stride` (the sender's plain gralloc stride) is in PIXELS, same convention as
    * ANativeWindowBuffer::stride - confirmed empirically (both measured samples had
    * stride == width exactly: 720 at width 720, 450 at width 450) and by the validation
    * layer rejecting an earlier version of this code that treated it as a byte count
    * (bufferRowLength must be in texels, and a /bpp there produced an impossible
    * bufferRowLength smaller than imageExtent.width). */
   const uint32_t rowPixels = stride ? stride : width;
   const uint32_t rowBytes = rowPixels * bpp;
   const size_t bufSize = (size_t)rowBytes * height;

   /*
    * venus3d (31/10/2026): tell a real dma-buf (from minigbm's cros_gralloc/
    * nvidia_venus.c, with venus3d active) apart from the plain memfd
    * redroid's own gralloc.redroid.so hands over without it - the same
    * readlink() signal the comment this replaces already used to diagnose
    * the split in the first place: a memfd's target always starts with
    * "/memfd:"; a real dma-buf's does not. NvencEncComponent.cpp's own
    * `looksLikeCrosGralloc` branch is what produces a real, non-zero
    * `modifier` and a BYTE (not pixel) `stride` for this second case -
    * confirmed by reading cros_gralloc_handle.h directly: `strides[]` is
    * documented there as the per-plane byte pitch, not pixels (unlike the
    * memfd wrapper's own stride, confirmed PIXELS by the comment below).
    */
   char fdlink_path[64];
   char fdlink_target[256] = { 0 };
   snprintf(fdlink_path, sizeof(fdlink_path), "/proc/self/fd/%d", fd);
   const ssize_t fdlink_len = readlink(fdlink_path, fdlink_target, sizeof(fdlink_target) - 1);
   const bool is_real_dmabuf = !(fdlink_len > 0 && strncmp(fdlink_target, "/memfd:", 7) == 0);

   VkBuffer staging_buf = VK_NULL_HANDLE;
   VkDeviceMemory staging_mem = VK_NULL_HANDLE;
   VkImage import_image = VK_NULL_HANDLE;
   VkDeviceMemory import_mem = VK_NULL_HANDLE;

   if (is_real_dmabuf) {
      /* Step 1 (real dma-buf, venus3d active): import the GEM object
       * directly as a Vulkan image at its own real modifier/byte-stride -
       * device memory behind a dma-buf is not generally CPU-mappable the
       * way a memfd is (confirmed below, the whole reason the memfd path
       * exists). `width`/`height` here are already the buffer's own real
       * allocation size (cros_gralloc_handle_t::width/height, read by the
       * caller directly, not a display-cropped value), so no cropping is
       * needed afterward, unlike the memfd case. The EXPLICIT (not LIST)
       * modifier variant is required for import: we must describe the
       * layout this memory ALREADY has, not let the driver pick a fresh
       * one the way a new allocation would. */
      const VkExternalMemoryImageCreateInfo import_ext = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
         .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
      };
      const VkSubresourceLayout import_plane = {
         .offset = 0, .size = 0, .rowPitch = stride, .arrayPitch = 0, .depthPitch = 0,
      };
      const VkImageDrmFormatModifierExplicitCreateInfoEXT import_explicit_mod = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
         .pNext = &import_ext, .drmFormatModifier = modifier,
         .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &import_plane,
      };
      const VkImageCreateInfo import_info = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &import_explicit_mod,
         .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = { width, height, 1 },
         .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
         .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      };
      VkResult vr = enc.CreateImage(enc.dev, &import_info, NULL, &import_image);
      if (vr != VK_SUCCESS) {
         close(fd);
         fprintf(stderr, "encode_dmabuf FAIL: CreateImage(import dma-buf, modifier=%llu) failed (vr=%d)\n",
                 (unsigned long long)modifier, vr);
         ret = -EINVAL;
         goto out;
      }

      VkMemoryRequirements import_reqs;
      enc.GetImageMemoryRequirements(enc.dev, import_image, &import_reqs);
      uint32_t import_mem_type = UINT32_MAX;
      for (uint32_t i = 0; i < enc.mem_props.memoryTypeCount; i++)
         if ((import_reqs.memoryTypeBits & (1u << i)) &&
             (enc.mem_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            { import_mem_type = i; break; }
      if (import_mem_type == UINT32_MAX)
         import_mem_type = ffs(import_reqs.memoryTypeBits) - 1;

      const VkImportMemoryFdInfoKHR import_fd_info = {
         .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
         .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = fd,
      };
      const VkMemoryDedicatedAllocateInfo import_ded = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
         .pNext = &import_fd_info, .image = import_image,
      };
      const VkMemoryAllocateInfo import_alloc = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import_ded,
         .allocationSize = import_reqs.size, .memoryTypeIndex = import_mem_type,
      };
      vr = enc.AllocateMemory(enc.dev, &import_alloc, NULL, &import_mem);
      if (vr != VK_SUCCESS) {
         /* Import failed: per the Vulkan spec, the driver only takes fd
          * ownership on SUCCESS - still ours to close here. */
         close(fd);
         fprintf(stderr, "encode_dmabuf FAIL: AllocateMemory(import dma-buf) failed (vr=%d)\n", vr);
         ret = -EIO;
         goto out;
      }
      /* Successful import: the driver now owns `fd` per spec - must not close it ourselves. */
      vr = enc.BindImageMemory(enc.dev, import_image, import_mem, 0);
      if (vr != VK_SUCCESS) {
         fprintf(stderr, "encode_dmabuf FAIL: BindImageMemory(import dma-buf) failed (vr=%d)\n", vr);
         ret = -EINVAL;
         goto out;
      }
   } else {
      /* Step 1 (plain memfd, no venus3d): this buffer is a plain memfd
       * (confirmed on real hardware, 31/10/2026, via the same readlink()
       * check above: "/memfd:gralloc-buffer (deleted)") - redroid's own
       * gralloc (gralloc.redroid.so, the one gpuMode=guest without venus3d
       * actually uses) allocates plain CPU shared memory here, not a real
       * dma-buf/GEM object the way cros_gralloc/minigbm would with venus3d
       * active. There is no GPU-side object behind a memfd to import via
       * VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT (confirmed: that
       * path's AllocateMemory fails outright, -EIO, every single call).
       * Treated instead as what it actually is - plain CPU-visible memory -
       * mmap()'d directly and uploaded through an ordinary host-visible
       * staging buffer. */
      void *src = mmap(NULL, bufSize, PROT_READ, MAP_SHARED, fd, 0);
      close(fd); /* mmap() took its own reference; the fd itself is no longer needed */
      ret = -EIO;
      if (src == MAP_FAILED) {
         fprintf(stderr, "encode_dmabuf: mmap(memfd, %zu) failed: %s\n", bufSize, strerror(errno));
         goto out;
      }

      const VkBufferCreateInfo staging_info = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bufSize,
         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      VkResult vr = enc.CreateBuffer(enc.dev, &staging_info, NULL, &staging_buf);
      if (vr != VK_SUCCESS) {
         munmap(src, bufSize);
         fprintf(stderr, "encode_dmabuf FAIL: CreateBuffer(staging) failed (vr=%d)\n", vr);
         goto out;
      }

      VkMemoryRequirements staging_reqs;
      enc.GetBufferMemoryRequirements(enc.dev, staging_buf, &staging_reqs);
      uint32_t staging_mem_type = UINT32_MAX;
      const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      for (uint32_t i = 0; i < enc.mem_props.memoryTypeCount; i++)
         if ((staging_reqs.memoryTypeBits & (1u << i)) &&
             (enc.mem_props.memoryTypes[i].propertyFlags & want) == want)
            { staging_mem_type = i; break; }
      if (staging_mem_type == UINT32_MAX) {
         munmap(src, bufSize);
         fprintf(stderr, "encode_dmabuf FAIL: no host-visible+coherent memory type for staging buffer\n");
         goto out;
      }
      const VkMemoryAllocateInfo staging_alloc = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = staging_reqs.size, .memoryTypeIndex = staging_mem_type,
      };
      vr = enc.AllocateMemory(enc.dev, &staging_alloc, NULL, &staging_mem);
      if (vr != VK_SUCCESS) {
         munmap(src, bufSize);
         fprintf(stderr, "encode_dmabuf FAIL: AllocateMemory(staging) failed (vr=%d)\n", vr);
         goto out;
      }
      vr = enc.BindBufferMemory(enc.dev, staging_buf, staging_mem, 0);
      if (vr != VK_SUCCESS) {
         munmap(src, bufSize);
         fprintf(stderr, "encode_dmabuf FAIL: BindBufferMemory(staging) failed (vr=%d)\n", vr);
         goto out;
      }
      void *dst = NULL;
      vr = enc.MapMemory(enc.dev, staging_mem, 0, bufSize, 0, &dst);
      if (vr != VK_SUCCESS) {
         munmap(src, bufSize);
         fprintf(stderr, "encode_dmabuf FAIL: MapMemory(staging) failed (vr=%d)\n", vr);
         goto out;
      }
      memcpy(dst, src, bufSize);
      enc.UnmapMemory(enc.dev, staging_mem);
      munmap(src, bufSize);
   }

   /*
    * Step 2: (re)configure the persistent copy target if the resolution
    * changed since the last call.
    *
    * Real, load-bearing finding (2026-09-26): copy_image's own modifier
    * must NOT be forced to match the source's - the two are independent
    * concerns. The source (`modifier`, above) describes memory this
    * daemon doesn't own and must import exactly as given (confirmed
    * DRM_FORMAT_MOD_LINEAR/0 for a real GraphicBufferSource capture
    * buffer on this stack). copy_image is a surface THIS module creates
    * fresh and hands to NVENC via CUDA-array interop (see
    * NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY below) - which wants whatever
    * layout the driver itself considers optimal for that purpose, almost
    * certainly non-linear, regardless of how the source happened to be
    * laid out. Forcing copy_image's own candidate list down to just the
    * source's modifier (this function's own earlier version) silently
    * forced copy_image to LINEAR too whenever the source was, producing
    * a real, distinct corruption downstream of the (already-fixed)
    * source-import bug. Discover copy_image's own modifier the same way
    * vtest_gpu_alloc.c's allocator would for a fresh renderable surface -
    * entirely independent of the source. */
   if (force_idr || width != st->cur_w || height != st->cur_h || format != st->cur_format) {
      const VkImageUsageFlags copy_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                           VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      /* copy_image must match the SOURCE's real channel order (`format`) -
       * previously hardcoded to VK_FORMAT_B8G8R8A8_UNORM regardless of the
       * source, which silently swapped R and B whenever the source was
       * actually R8G8B8A8_UNORM (AB24, confirmed the common case). See
       * encode_reconfigure_locked()'s own comment on reg.bufferFormat. */
      uint64_t copy_modifier = discover_modifier_locked(format, width, height, copy_usage);
      uint64_t mods[1] = { copy_modifier };
      ret = encode_reconfigure_locked(st, width, height, format, copy_modifier, mods, 1);
      if (ret) {
         fprintf(stderr, "encode_dmabuf FAIL: encode_reconfigure_locked failed (ret=%d)\n", ret);
         goto out;
      }
   }

   /* Step 3: upload the staged frame into copy_image - image -> image for a real dma-buf
    * (venus3d), buffer -> tiled image for a plain memfd (see Step 1's branch). */
   enc.ResetCommandBuffer(enc.cmd, 0);
   const VkCommandBufferBeginInfo begininfo = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   enc.BeginCommandBuffer(enc.cmd, &begininfo);

   VkImageMemoryBarrier copy_to_dst = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .oldLayout = st->copy_image_has_content ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = st->copy_image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      /* 0 either way: srcStageMask here is TOP_OF_PIPE, which can't carry SHADER_READ_BIT
       * (same validation rule as copy_to_general's own dstAccessMask below) - the actual
       * previous reader was CUDA/NVENC, outside Vulkan, already fenced by QueueWaitIdle(). */
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
   };

   if (is_real_dmabuf) {
      const VkImageMemoryBarrier import_to_src = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = import_image, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
         .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      };
      const VkImageMemoryBarrier pre_copy[2] = { import_to_src, copy_to_dst };
      enc.CmdPipelineBarrier(enc.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 2, pre_copy);

      const VkImageCopy region = {
         .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .srcOffset = { 0, 0, 0 },
         .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .dstOffset = { 0, 0, 0 },
         .extent = { width, height, 1 },
      };
      enc.CmdCopyImage(enc.cmd, import_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       st->copy_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
   } else {
      enc.CmdPipelineBarrier(enc.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &copy_to_dst);

      const VkBufferImageCopy region = {
         .bufferOffset = 0, .bufferRowLength = rowPixels, .bufferImageHeight = height,
         .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageOffset = { 0, 0, 0 },
         .imageExtent = { width, height, 1 },
      };
      enc.CmdCopyBufferToImage(enc.cmd, staging_buf, st->copy_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                1, &region);
   }

   VkImageMemoryBarrier copy_to_general = copy_to_dst;
   copy_to_general.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   copy_to_general.newLayout = VK_IMAGE_LAYOUT_GENERAL;
   copy_to_general.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   /* 0, not VK_ACCESS_SHADER_READ_BIT (rejected by the validation layer: SHADER_READ isn't a
    * valid access type for VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) - the actual reader is CUDA/
    * NVENC via the external-memory export below, entirely outside Vulkan's own pipeline;
    * synchronization with it is QueueWaitIdle() right after submit, not this access mask. */
   copy_to_general.dstAccessMask = 0;
   enc.CmdPipelineBarrier(enc.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &copy_to_general);
   enc.EndCommandBuffer(enc.cmd);

   const VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &enc.cmd };
   VkResult submit_vr = enc.QueueSubmit(enc.queue, 1, &submit, VK_NULL_HANDLE);
   if (submit_vr != VK_SUCCESS) {
      fprintf(stderr, "encode_dmabuf FAIL: QueueSubmit failed (vr=%d)\n", submit_vr);
      goto out;
   }
   enc.QueueWaitIdle(enc.queue);
   st->copy_image_has_content = true;

   /* Step 4: encode the (persistent, already-registered) copy target. */
   NV_ENC_MAP_INPUT_RESOURCE map;
   memset(&map, 0, sizeof(map));
   map.version = MKVER(4);
   map.registeredResource = st->registered;
   if (enc.fn.nvEncMapInputResource(st->encoder, &map) != NV_ENC_SUCCESS) {
      fprintf(stderr, "encode_dmabuf FAIL: nvEncMapInputResource failed\n");
      goto out;
   }
   st->mapped = map.mappedResource;

   NV_ENC_PIC_PARAMS pic;
   memset(&pic, 0, sizeof(pic));
   pic.version = MKVER(7) | (1u << 31);
   pic.inputWidth = width;
   pic.inputHeight = height;
   pic.inputPitch = width * 4;
   pic.inputBuffer = map.mappedResource;
   pic.outputBitstream = st->bitstream_buf;
   pic.bufferFmt = map.mappedBufferFmt;
   pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
   NVENCSTATUS enc_status = enc.fn.nvEncEncodePicture(st->encoder, &pic);
   if (enc_status != NV_ENC_SUCCESS && enc_status != NV_ENC_ERR_NEED_MORE_INPUT) {
      enc.fn.nvEncUnmapInputResource(st->encoder, st->mapped);
      st->mapped = NULL;
      fprintf(stderr, "encode_dmabuf FAIL: nvEncEncodePicture failed\n");
      goto out;
   }

   NV_ENC_LOCK_BITSTREAM lock;
   memset(&lock, 0, sizeof(lock));
   lock.version = MKVER(2) | (1u << 31);
   lock.outputBitstream = st->bitstream_buf;
   if (enc.fn.nvEncLockBitstream(st->encoder, &lock) != NV_ENC_SUCCESS) {
      enc.fn.nvEncUnmapInputResource(st->encoder, st->mapped);
      st->mapped = NULL;
      fprintf(stderr, "encode_dmabuf FAIL: nvEncLockBitstream failed\n");
      goto out;
   }
   uint32_t len = lock.bitstreamSizeInBytes;
   if (len > sizeof(enc.bitstream_out))
      len = sizeof(enc.bitstream_out);
   memcpy(enc.bitstream_out, lock.bitstreamBufferPtr, len);
   enc.fn.nvEncUnlockBitstream(st->encoder, st->bitstream_buf);
   enc.fn.nvEncUnmapInputResource(st->encoder, st->mapped);
   st->mapped = NULL;

   *out_buf = enc.bitstream_out;
   *out_len = len;
   ret = 0;

out:
   if (staging_buf)
      enc.DestroyBuffer(enc.dev, staging_buf, NULL);
   if (staging_mem)
      enc.FreeMemory(enc.dev, staging_mem, NULL);
   if (import_mem)
      enc.FreeMemory(enc.dev, import_mem, NULL);
   if (import_image)
      enc.DestroyImage(enc.dev, import_image, NULL);
   /* The next P frame would refer to a frame the client never got: start over with an IDR. */
   if (ret)
      stream_teardown_locked(st);
   pthread_mutex_unlock(&enc_mutex);
   return ret;
}
