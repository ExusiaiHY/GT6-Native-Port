/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan by dlopen, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL2 + swapchain; a present blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4) -- the stage names in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Deliberately synchronous: every clear, draw and present is one one-shot
 * command buffer, submitted and waited on. Slow and trivially correct; it is
 * what lets the engine's submit_and_wait and staging reuse cost nothing, and
 * batching is the first thing to change once correctness is settled.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces.
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "rsx_vulkan_backend.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "ps3emu/ps3_perf.h"
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"

#ifndef _WIN32
/* SDL2 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
typedef pthread_mutex_t vk_mutex_t;
static inline void vk_mutex_init(vk_mutex_t* m)    { pthread_mutex_init(m, NULL); }
static inline void vk_mutex_destroy(vk_mutex_t* m) { pthread_mutex_destroy(m); }
static inline void vk_mutex_lock(vk_mutex_t* m)    { pthread_mutex_lock(m); }
static inline void vk_mutex_unlock(vk_mutex_t* m)  { pthread_mutex_unlock(m); }
#else
typedef CRITICAL_SECTION vk_mutex_t;
static inline void vk_mutex_init(vk_mutex_t* m)    { InitializeCriticalSection(m); }
static inline void vk_mutex_destroy(vk_mutex_t* m) { DeleteCriticalSection(m); }
static inline void vk_mutex_lock(vk_mutex_t* m)    { EnterCriticalSection(m); }
static inline void vk_mutex_unlock(vk_mutex_t* m)  { LeaveCriticalSection(m); }
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core + optional 1.3 / NVIDIA RTX)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) X(vkFlushMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdClearAttachments) \
    X(vkCmdCopyBuffer) X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBounds) \
    X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) \
    X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage)
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
static PFN_vkEnumerateInstanceVersion pvkEnumerateInstanceVersion;
static PFN_vkCmdSetPrimitiveTopology pvkCmdSetPrimitiveTopology;
#ifdef _WIN32
static PFN_vkCreateWin32SurfaceKHR pvkCreateWin32SurfaceKHR;
#endif
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
    int            slab;              /* >= 0 if sub-allocated from vk_vram_pool */
    VkDeviceSize   slab_off, slab_size;
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
    int            slab;              /* >= 0 if sub-allocated from vk_vram_pool */
    VkDeviceSize   slab_off, slab_size;
} vk_image;

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */

typedef struct vk_state {
#ifdef _WIN32
    HMODULE          lib;
    HWND             hwnd;
    HINSTANCE        hinst;
    int              win_quit;
    int              win_resized;
    int              win_fullscreen;
    int              title_stats;
    RECT             win_saved_rect;
    DWORD            win_saved_style;
    char             win_title[128];
#else
    void*            lib;
    SDL_Window*      window;
#endif
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;
    VkDeviceSize     buf_img_gran;
    u32              api_version;     /* negotiated instance/device API version */
    int              is_nvidia;       /* vendorID == 0x10DE */
    int              dyn_topo_ok;     /* Vulkan 1.3 / EXT_extended_dynamic_state */
    int              depth_bias_clamp_ok;
    int              aniso_ok;
    float            max_aniso;
    char             gpu_name[256];

    VkPipelineCache  pipe_cache;
    char             pipe_cache_path[1024];
    u32              pipes_built;
    u32              unlock60_hits;
    u64              fps_t0_ns;
    u32              fps_frames;
    float            fps_last;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT_S8_UINT or fallback */
    VkFormat         depth_format;
    VkImageAspectFlags depth_aspect;  /* DEPTH, plus STENCIL if it has one  */

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    VkCommandPool    present_pool;
    VkCommandBuffer  present_cmd;
    VkFence          present_fence;   /* the copy out of the presented surface */
    VkFence          window_fence;    /* the blit into the swapchain image     */
    int              present_inflight;/* copy submitted, not yet finished      */
    int              present_split;   /* inside rsx_vulkan_backend_present_begin */
    int              present_order;   /* the walker's next command buffer waits */
    vk_mutex_t       queue_mu;
    vk_mutex_t       present_mu;

    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              depth_bounds_ok; /* depthBounds enabled                */
    int              indep_blend_ok;  /* independentBlend: per-target MRT state */
    u32              max_dim;         /* maxImageDimension2D of the device  */
    int              windowed;
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    u32              sc_count;
    VkImage          sc_images[8];
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;

    u32              last_present_surf;
    u32              last_present_w, last_present_h;

    const rsx_state* state;           /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
    u32              dump_every;       /* write every nth presented frame */
} vk_state;

static vk_state s_vk;

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
static int vk_load_library(void)
{
#ifdef _WIN32
    s_vk.lib = LoadLibraryA("vulkan-1.dll");
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (LoadLibraryA vulkan-1.dll failed, err=%lu)\n",
               (unsigned long)GetLastError());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(s_vk.lib, "vkGetInstanceProcAddr");
#else
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen libvulkan.so.1: %s)\n", dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
#endif
    if (!pvkGetInstanceProcAddr) { VK_LOG("Vulkan loader has no vkGetInstanceProcAddr\n"); return -1; }
    pvkEnumerateInstanceVersion =
        (PFN_vkEnumerateInstanceVersion)pvkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
#ifdef _WIN32
    pvkCreateWin32SurfaceKHR =
        (PFN_vkCreateWin32SurfaceKHR)pvkGetInstanceProcAddr(s_vk.instance, "vkCreateWin32SurfaceKHR");
    if (!pvkCreateWin32SurfaceKHR) { VK_LOG("missing vkCreateWin32SurfaceKHR\n"); return -1; }
#endif
    return 0;
}

static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    pvkCmdSetPrimitiveTopology =
        (PFN_vkCmdSetPrimitiveTopology)pvkGetDeviceProcAddr(s_vk.device, "vkCmdSetPrimitiveTopology");
    if (!pvkCmdSetPrimitiveTopology)
        pvkCmdSetPrimitiveTopology =
            (PFN_vkCmdSetPrimitiveTopology)pvkGetDeviceProcAddr(s_vk.device, "vkCmdSetPrimitiveTopologyEXT");
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else NVIDIA discrete GPU first
 * (vendorID 0x10DE), else any discrete GPU, else integrated, else virtual/CPU.
 * -------------------------------------------------------------------------*/
static int vk_device_rank(const VkPhysicalDeviceProperties* p)
{
    int base = 1;
    switch (p->deviceType) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   base = 4; break;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: base = 3; break;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    base = 2; break;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            base = 0; break;
    default:                                     base = 1; break;
    }
    /* Strongly prefer NVIDIA RTX / GeForce discrete GPUs on hybrid systems. */
    if (p->vendorID == 0x10DEu && p->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
        base += 10;
    else if (p->vendorID == 0x10DEu)
        base += 5;
    return base;
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        if (forced) {
            if ((u32)atoi(forced) == i) { best = (int)i; break; }
            continue;
        }
        int rank = vk_device_rank(&p);
        if (rank > best_rank) { best = (int)i; best_rank = rank; }
    }
    if (best < 0) {
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device\n", forced);
        else        VK_LOG("no device with a graphics queue\n");
        return -1;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_vk.is_nvidia = (p.vendorID == 0x10DEu) ? 1 : 0;
    s_vk.buf_img_gran = p.limits.bufferImageGranularity ? p.limits.bufferImageGranularity : 4096u;
    s_vk.max_aniso = p.limits.maxSamplerAnisotropy > 1.0f ? p.limits.maxSamplerAnisotropy : 1.0f;
    snprintf(s_vk.gpu_name, sizeof s_vk.gpu_name, "%s", p.deviceName);
    /* Vulkan guarantees 4096; the engine's targets and textures may use what
     * the device really has (a title's 4608-wide target on RADV / NVIDIA 32768). */
    s_vk.max_dim = p.limits.maxImageDimension2D >= 4096u ? p.limits.maxImageDimension2D : 4096u;
    VK_LOG("using device %d: %s (vendor 0x%04X%s, api %u.%u.%u, maxAlloc=%u, maxDim=%u)\n",
           best, p.deviceName, p.vendorID, s_vk.is_nvidia ? " NVIDIA" : "",
           VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
           VK_API_VERSION_PATCH(p.apiVersion), p.limits.maxMemoryAllocationCount, s_vk.max_dim);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device-local VRAM sub-allocator (avoids NVIDIA's 4096 maxMemoryAllocationCount
 * limit across GT6's 2,000+ cached textures, targets, snapshots & static geo)
 * -------------------------------------------------------------------------*/
#define VK_VRAM_SLAB_BYTES   (64u << 20)   /* 64 MB per slab */
#define VK_VRAM_MAX_SLABS    128           /* up to 8 GB sub-allocated VRAM */
#define VK_VRAM_SUB_MAX      (32u << 20)   /* >= 32 MB allocates dedicated */
#define VK_VRAM_MAX_FREE     1024

typedef struct vk_vram_span {
    VkDeviceSize off, size;
} vk_vram_span;

typedef struct vk_vram_slab {
    VkDeviceMemory mem;
    u32            type;
    VkDeviceSize   size;
    vk_vram_span   free_list[VK_VRAM_MAX_FREE];
    u32            free_n;
    u32            live_allocs;
} vk_vram_slab;

static vk_vram_slab s_vram_slabs[VK_VRAM_MAX_SLABS];
static u32          s_vram_slab_n;

static VkDeviceSize vk_align_up(VkDeviceSize v, VkDeviceSize a)
{
    if (a <= 1) return v;
    return (v + a - 1u) / a * a;
}

static int vk_vram_alloc(u32 type, VkDeviceSize size, VkDeviceSize align,
                         VkDeviceMemory* out_mem, VkDeviceSize* out_off,
                         int* out_slab, VkDeviceSize* out_slab_size)
{
    /* Respect bufferImageGranularity so buffers and optimal images may safely
     * coexist inside the same 64 MB device-local slab on NVIDIA hardware. */
    if (s_vk.buf_img_gran > align) align = s_vk.buf_img_gran;
    if (align < 256u) align = 256u;
    const VkDeviceSize need = vk_align_up(size, 256u);

    if (need < VK_VRAM_SUB_MAX) {
        for (u32 s = 0; s < s_vram_slab_n; s++) {
            vk_vram_slab* sl = &s_vram_slabs[s];
            if (!sl->mem || sl->type != type) continue;
            for (u32 i = 0; i < sl->free_n; i++) {
                const VkDeviceSize base = sl->free_list[i].off;
                const VkDeviceSize end  = base + sl->free_list[i].size;
                const VkDeviceSize aligned = vk_align_up(base, align);
                if (aligned + need > end) continue;
                const VkDeviceSize lead  = aligned - base;
                const VkDeviceSize trail = end - (aligned + need);
                if (lead && trail && sl->free_n < VK_VRAM_MAX_FREE) {
                    sl->free_list[i].size = lead;
                    memmove(&sl->free_list[i + 2], &sl->free_list[i + 1],
                            (sl->free_n - i - 1u) * sizeof(vk_vram_span));
                    sl->free_list[i + 1] = (vk_vram_span){ aligned + need, trail };
                    sl->free_n++;
                } else if (lead) {
                    sl->free_list[i].size = lead;
                } else if (trail) {
                    sl->free_list[i].off  = aligned + need;
                    sl->free_list[i].size = trail;
                } else {
                    memmove(&sl->free_list[i], &sl->free_list[i + 1],
                            (sl->free_n - i - 1u) * sizeof(vk_vram_span));
                    sl->free_n--;
                }
                sl->live_allocs++;
                *out_mem = sl->mem; *out_off = aligned;
                *out_slab = (int)s; *out_slab_size = need;
                return 0;
            }
        }
        /* Open a new 64 MB slab if slots remain. */
        if (s_vram_slab_n < VK_VRAM_MAX_SLABS) {
            VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                         .allocationSize = VK_VRAM_SLAB_BYTES,
                                         .memoryTypeIndex = type };
            VkDeviceMemory mem = VK_NULL_HANDLE;
            if (pvkAllocateMemory(s_vk.device, &mai, NULL, &mem) == VK_SUCCESS) {
                vk_vram_slab* sl = &s_vram_slabs[s_vram_slab_n];
                memset(sl, 0, sizeof *sl);
                sl->mem = mem; sl->type = type; sl->size = VK_VRAM_SLAB_BYTES;
                const VkDeviceSize aligned = 0;
                sl->free_list[0] = (vk_vram_span){ need, VK_VRAM_SLAB_BYTES - need };
                sl->free_n = (need < VK_VRAM_SLAB_BYTES) ? 1u : 0u;
                sl->live_allocs = 1u;
                *out_mem = mem; *out_off = aligned;
                *out_slab = (int)s_vram_slab_n++; *out_slab_size = need;
                return 0;
            }
        }
    }
    /* Fallback or oversized allocation: dedicated VkDeviceMemory. */
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, out_mem), "vkAllocateMemory(dedicated)");
    *out_off = 0; *out_slab = -1; *out_slab_size = size;
    return 0;
}

static void vk_vram_free(VkDeviceMemory mem, int slab, VkDeviceSize off, VkDeviceSize size)
{
    if (slab < 0) {
        if (mem) pvkFreeMemory(s_vk.device, mem, NULL);
        return;
    }
    if ((u32)slab >= s_vram_slab_n) return;
    vk_vram_slab* sl = &s_vram_slabs[slab];
    if (!sl->mem || !size) return;
    if (sl->live_allocs > 0) sl->live_allocs--;
    if (sl->live_allocs == 0) {
        sl->free_list[0] = (vk_vram_span){ 0, sl->size };
        sl->free_n = 1;
        return;
    }
    /* Insert sorted by offset and coalesce adjacent spans. */
    u32 pos = 0;
    while (pos < sl->free_n && sl->free_list[pos].off < off) pos++;
    if (pos > 0 && sl->free_list[pos - 1].off + sl->free_list[pos - 1].size == off) {
        sl->free_list[pos - 1].size += size;
        if (pos < sl->free_n &&
            sl->free_list[pos - 1].off + sl->free_list[pos - 1].size == sl->free_list[pos].off) {
            sl->free_list[pos - 1].size += sl->free_list[pos].size;
            memmove(&sl->free_list[pos], &sl->free_list[pos + 1],
                    (sl->free_n - pos - 1u) * sizeof(vk_vram_span));
            sl->free_n--;
        }
        return;
    }
    if (pos < sl->free_n && off + size == sl->free_list[pos].off) {
        sl->free_list[pos].off   = off;
        sl->free_list[pos].size += size;
        return;
    }
    if (sl->free_n < VK_VRAM_MAX_FREE) {
        memmove(&sl->free_list[pos + 1], &sl->free_list[pos],
                (sl->free_n - pos) * sizeof(vk_vram_span));
        sl->free_list[pos] = (vk_vram_span){ off, size };
        sl->free_n++;
    }
}

static void vk_vram_pool_shutdown(void)
{
    for (u32 s = 0; s < s_vram_slab_n; s++) {
        if (s_vram_slabs[s].mem) pvkFreeMemory(s_vk.device, s_vram_slabs[s].mem, NULL);
    }
    memset(s_vram_slabs, 0, sizeof s_vram_slabs);
    s_vram_slab_n = 0;
}

/* ---------------------------------------------------------------------------
 * Persistent VkPipelineCache (caches compiled NVIDIA SASS microcode on disk)
 * -------------------------------------------------------------------------*/
static void vk_pipeline_cache_init(void)
{
    s_vk.pipe_cache_path[0] = 0;
    const char* explicit_path = getenv("PS3RECOMP_VK_PIPELINE_CACHE");
    if (explicit_path && *explicit_path) {
        snprintf(s_vk.pipe_cache_path, sizeof s_vk.pipe_cache_path, "%s", explicit_path);
    } else {
        const char* spv_dir = getenv("PS3RECOMP_SPIRV_CACHE");
        if (spv_dir && *spv_dir)
            snprintf(s_vk.pipe_cache_path, sizeof s_vk.pipe_cache_path,
                     "%s/vk_nvidia_pipelines.bin", spv_dir);
    }
    void* init_data = NULL;
    size_t init_size = 0;
    if (s_vk.pipe_cache_path[0]) {
        FILE* f = fopen(s_vk.pipe_cache_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0 && sz < (256L << 20)) {
                init_data = malloc((size_t)sz);
                if (init_data && fread(init_data, 1, (size_t)sz, f) == (size_t)sz)
                    init_size = (size_t)sz;
                else { free(init_data); init_data = NULL; }
            }
            fclose(f);
        }
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = init_size,
        .pInitialData = init_data,
    };
    if (pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_vk.pipe_cache) == VK_SUCCESS) {
        VK_LOG("pipeline cache: %s (%zu KB loaded)\n",
               s_vk.pipe_cache_path[0] ? s_vk.pipe_cache_path : "(in-memory)",
               init_size >> 10);
    }
    free(init_data);
}

static void vk_pipeline_cache_save(void)
{
    if (!s_vk.pipe_cache || !s_vk.pipe_cache_path[0]) return;
    size_t sz = 0;
    if (pvkGetPipelineCacheData(s_vk.device, s_vk.pipe_cache, &sz, NULL) != VK_SUCCESS || !sz)
        return;
    void* buf = malloc(sz);
    if (!buf) return;
    if (pvkGetPipelineCacheData(s_vk.device, s_vk.pipe_cache, &sz, buf) == VK_SUCCESS) {
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s.tmp", s_vk.pipe_cache_path);
        FILE* f = fopen(tmp, "wb");
        if (f) {
            int ok = (fwrite(buf, 1, sz, f) == sz);
            ok = (fclose(f) == 0) && ok;
            if (ok) {
#ifdef _WIN32
                MoveFileExA(tmp, s_vk.pipe_cache_path, MOVEFILE_REPLACE_EXISTING);
#else
                rename(tmp, s_vk.pipe_cache_path);
#endif
                VK_LOG("pipeline cache: saved %zu KB to %s\n", sz >> 10, s_vk.pipe_cache_path);
            } else {
                remove(tmp);
            }
        }
    }
    free(buf);
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    im->slab = -1; im->slab_off = 0; im->slab_size = 0;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    if (vk_vram_alloc(type, req.size, req.alignment, &im->mem, &im->slab_off,
                      &im->slab, &im->slab_size))
        return -1;
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, im->slab_off), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    return 0;
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static void vk_present_wait_gpu(void);

/* VK_DRAW_BATCH (vk_eng_draw): draws recorded into active slot cmd and not yet
 * submitted. Anything that records synchronous work, destroys an object or reads
 * results flushes/syncs first. */
static u32 s_eb_pending;
static void vk_eng_flush(void);
static void vk_eng_wait_all(void);
static void vk_eb_end_rp(void);
static int  vk_eb_active(void);       /* batching decided on and on */
static void vk_eb_recorded(void);     /* one more command in the open batch */
static void vk_eb_release(void);      /* engine shutdown: rings and pool */
static VkCommandBuffer vk_eb_cmd(void);
static int  vk_eb_defer_image(const vk_image* im);
static int  vk_eb_defer_buffer(const vk_buffer* b);
static int  vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                         u32 rows, u32 row_bytes);   /* -2: not batched, do it the old way */

static void vk_destroy_image_now(vk_image* im)
{
    if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
    if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
    if (im->mem)  vk_vram_free(im->mem, im->slab, im->slab_off, im->slab_size);
    memset(im, 0, sizeof *im);
    im->slab = -1;
}

static void vk_destroy_image(vk_image* im)
{
    if (!im->img && !im->view && !im->mem) return;
    if (vk_eb_defer_image(im)) {
        memset(im, 0, sizeof *im);
        im->slab = -1;
        return;
    }
    vk_eng_wait_all();
    /* Never under a present's copy that may still read it. */
    if (im->img) vk_present_wait_gpu();
    vk_destroy_image_now(im);
}

static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    b->slab = -1; b->slab_off = 0; b->slab_size = 0;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags cached = vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const int readback = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (readback && vk_find_memory_type(req.memoryTypeBits, cached | coh, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer only the GPU touches (copies through it stay in VRAM). */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    b->slab = -1; b->slab_off = 0; b->slab_size = 0;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) { VK_LOG("no memory for a device buffer\n"); return -1; }
    if (vk_vram_alloc(type, req.size, req.alignment, &b->mem, &b->slab_off,
                      &b->slab, &b->slab_size))
        return -1;
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, b->slab_off), "vkBindBufferMemory");
    b->ptr = NULL; b->coherent = 0; b->size = size;
    return 0;
}

static void vk_destroy_buffer_now(vk_buffer* b)
{
    if (b->ptr && b->slab < 0) pvkUnmapMemory(s_vk.device, b->mem);
    if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
    if (b->mem) vk_vram_free(b->mem, b->slab, b->slab_off, b->slab_size);
    memset(b, 0, sizeof *b);
    b->slab = -1;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    if (!b->buf && !b->mem) return;
    if (vk_eb_defer_buffer(b)) {
        memset(b, 0, sizeof *b);
        b->slab = -1;
        return;
    }
    vk_eng_wait_all();
    vk_destroy_buffer_now(b);
}

static void vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * One-shot command submission
 * -------------------------------------------------------------------------*/
static VkResult vk_queue_submit(const VkSubmitInfo* si, VkFence fence)
{
    vk_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueueSubmit(s_vk.queue, 1, si, fence);
    vk_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static VkResult vk_queue_present(const VkPresentInfoKHR* pi)
{
    vk_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, pi);
    vk_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static void vk_device_idle(void)
{
    if (!s_vk.device || !pvkDeviceWaitIdle) return;
    vk_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    vk_mutex_unlock(&s_vk.queue_mu);
}

/* A full execution and memory dependency on everything submitted before
 * this command buffer, the present's copy included. */
static void vk_cmd_after_everything(VkCommandBuffer cb)
{
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static int vk_begin(void)
{
    if (s_eb_pending) vk_eng_flush();
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    if (s_vk.present_order) { vk_cmd_after_everything(s_vk.cmd); s_vk.present_order = 0; }
    return 0;
}

static int vk_submit_and_wait(void)
{
    VK_CHECK(pvkEndCommandBuffer(s_vk.cmd), "vkEndCommandBuffer");
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &s_vk.cmd };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &s_vk.fence), "vkResetFences");
    VK_CHECK(vk_queue_submit(&si, s_vk.fence), "vkQueueSubmit");
    VK_CHECK(pvkWaitForFences(s_vk.device, 1, &s_vk.fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    return 0;
}

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image_on(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout old_layout)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    vk_barrier_image_on(s_vk.cmd, img, aspect, old_layout);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias (FILTER [12:0]) is not applied, as in Metal.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    const u64 key  = (u64)minf | ((u64)magf << 3)
                   | ((u64)(t->address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    /* With stencil first -- titles use it for shadows, reflections and UI
     * masks -- and D32 first within each group: a D32 depth aspect copies out
     * as 32-bit floats, which is what depth snapshots are built from. */
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
chosen:
    s_vk.depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
        s_vk.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
        s_vk.depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return 0;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,     /* ignored without stencil */
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    if (!rsx_hlsl_to_spirv_available()) return 0;
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
#ifdef _WIN32
    /* On Windows + NVIDIA RTX, guest programs + draw engine are ON by default. */
    if (!v || !v[0]) return 1;
#endif
    return v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    u32 n = 0;
    if (rsx_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                          s_g.log, sizeof s_g.log) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[4] = {
        { RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL },
        { RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL },
        { RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES,
          VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, s_g.ps_off, fp_len },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                             0, 1, &s_g.set, 0, NULL);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL2 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

#ifdef _WIN32
static void vk_win32_toggle_fullscreen(void)
{
    if (!s_vk.hwnd) return;
    if (!s_vk.win_fullscreen) {
        s_vk.win_saved_style = (DWORD)GetWindowLongPtrA(s_vk.hwnd, GWL_STYLE);
        GetWindowRect(s_vk.hwnd, &s_vk.win_saved_rect);
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof(mi);
        GetMonitorInfoA(MonitorFromWindow(s_vk.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrA(s_vk.hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(s_vk.hwnd, HWND_TOP,
                     mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        s_vk.win_fullscreen = 1;
    } else {
        SetWindowLongPtrA(s_vk.hwnd, GWL_STYLE, s_vk.win_saved_style);
        SetWindowPos(s_vk.hwnd, HWND_NOTOPMOST,
                     s_vk.win_saved_rect.left, s_vk.win_saved_rect.top,
                     s_vk.win_saved_rect.right - s_vk.win_saved_rect.left,
                     s_vk.win_saved_rect.bottom - s_vk.win_saved_rect.top,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        s_vk.win_fullscreen = 0;
    }
    s_vk.win_resized = 1;
}

static LRESULT CALLBACK vk_win32_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
    case WM_DESTROY:
        s_vk.win_quit = 1;
        return 0;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) s_vk.win_resized = 1;
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29))) {
            vk_win32_toggle_fullscreen();
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && vk_env_on("PS3RECOMP_VK_ESC_QUIT")) {
            s_vk.win_quit = 1;
            return 0;
        } else if (wp == VK_F11) {
            vk_win32_toggle_fullscreen();
            return 0;
        } else if (wp == VK_F3) {
            s_vk.title_stats = !s_vk.title_stats;
            if (!s_vk.title_stats) SetWindowTextA(hwnd, s_vk.win_title);
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void vk_win32_update_title(void)
{
    if (!s_vk.hwnd || !s_vk.title_stats) return;
    const u64 now = ps3_perf_now();
    s_vk.fps_frames++;
    if (!s_vk.fps_t0_ns) { s_vk.fps_t0_ns = now; return; }
    const u64 dt_ns = now - s_vk.fps_t0_ns;
    if (dt_ns < 500000000ull) return;
    s_vk.fps_last = (float)((double)s_vk.fps_frames * 1e9 / (double)dt_ns);
    s_vk.fps_frames = 0;
    s_vk.fps_t0_ns = now;
    char title[384];
    snprintf(title, sizeof title,
             "%s  |  %.1f FPS  |  Vulkan %u.%u (%s)  |  %ux%u  |  Pipes: %u  |  Slabs: %u",
             s_vk.win_title, s_vk.fps_last,
             VK_API_VERSION_MAJOR(s_vk.api_version), VK_API_VERSION_MINOR(s_vk.api_version),
             s_vk.gpu_name[0] ? s_vk.gpu_name : "GPU",
             s_vk.sc_extent.width, s_vk.sc_extent.height,
             s_vk.pipes_built, s_vram_slab_n);
    SetWindowTextA(s_vk.hwnd, title);
}
#endif

static void vk_window_drop(const char* why)
{
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        vk_device_idle();
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        if (s_vk.sem_acquire) pvkDestroySemaphore(s_vk.device, s_vk.sem_acquire, NULL);
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
#ifdef _WIN32
    if (s_vk.hwnd) {
        DestroyWindow(s_vk.hwnd);
        s_vk.hwnd = NULL;
    }
#else
    if (s_vk.window) {
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    s_vk.window = NULL;
#endif
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}

static void vk_window_open(const char* title)
{
#ifdef _WIN32
    if (vk_env_on("PS3RECOMP_VK_HEADLESS")) return;
    {
        const char* w = getenv("PS3RECOMP_VK_WINDOW");
        if (w && w[0] == '0') return;
    }
    s_vk.hinst = GetModuleHandleA(NULL);
    snprintf(s_vk.win_title, sizeof s_vk.win_title, "%s",
             (title && title[0]) ? title : "Gran Turismo 6");
    {
        const char* ts = getenv("PS3RECOMP_VK_TITLE_STATS");
        s_vk.title_stats = (!ts || !ts[0] || ts[0] != '0') ? 1 : 0;
    }
    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize        = sizeof wc;
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc   = vk_win32_wndproc;
    wc.hInstance     = s_vk.hinst;
    wc.hCursor       = LoadCursorA(NULL, IDC_ARROW);
    wc.lpszClassName = "GT6VulkanWindowClass";
    RegisterClassExA(&wc);

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    RECT rc = { 0, 0, (LONG)s_vk.width, (LONG)s_vk.height };
    AdjustWindowRect(&rc, style, FALSE);
    const int win_w = rc.right - rc.left;
    const int win_h = rc.bottom - rc.top;
    const int scr_w = GetSystemMetrics(SM_CXSCREEN);
    const int scr_h = GetSystemMetrics(SM_CYSCREEN);
    const int x = (scr_w > win_w) ? (scr_w - win_w) / 2 : CW_USEDEFAULT;
    const int y = (scr_h > win_h) ? (scr_h - win_h) / 2 : CW_USEDEFAULT;

    s_vk.hwnd = CreateWindowExA(0, wc.lpszClassName, s_vk.win_title, style,
                                x, y, win_w, win_h, NULL, NULL, s_vk.hinst, NULL);
    if (!s_vk.hwnd) {
        VK_LOG("window disabled: CreateWindowExA failed (err=%lu)\n", (unsigned long)GetLastError());
        return;
    }
    ShowWindow(s_vk.hwnd, SW_SHOW);
    UpdateWindow(s_vk.hwnd);
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) vk_win32_toggle_fullscreen();
    s_vk.inst_exts[0]   = VK_KHR_SURFACE_EXTENSION_NAME;
    s_vk.inst_exts[1]   = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
    s_vk.inst_ext_count = 2;
    s_vk.windowed       = 1;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: Win32 native HWND %ux%u (Alt+Enter/F11 fullscreen, F3 HUD stats)\n",
           s_vk.width, s_vk.height);
#else
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN;
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    s_vk.window = SDL_CreateWindow(title && title[0] ? title : "ps3recomp",
                                   SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   (int)s_vk.width, (int)s_vk.height, flags);
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    unsigned n = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, NULL) || n == 0 || n > 16 ||
        !SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, s_vk.inst_exts)) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_vk.inst_ext_count = n;
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
#endif
}

static VkPresentModeKHR vk_pick_present_mode(void)
{
    u32 n = 0;
    VkPresentModeKHR modes[16];
    if (!pvkGetPhysicalDeviceSurfacePresentModesKHR ||
        pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &n, NULL) != VK_SUCCESS ||
        n == 0)
        return VK_PRESENT_MODE_FIFO_KHR;
    if (n > 16) n = 16;
    if (pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &n, modes) != VK_SUCCESS)
        return VK_PRESENT_MODE_FIFO_KHR;

    const char* env = getenv("PS3RECOMP_VK_PRESENT_MODE");
    /* Default on NVIDIA RTX: MAILBOX (tear-free, low-latency fast-sync; never
     * stalls the 60 Hz frame clock behind DWM VBlank), fallback to FIFO. */
    VkPresentModeKHR want = s_vk.is_nvidia ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    if (env && *env) {
        if (strcmp(env, "fifo") == 0)           want = VK_PRESENT_MODE_FIFO_KHR;
        else if (strcmp(env, "mailbox") == 0)   want = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (strcmp(env, "immediate") == 0) want = VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    for (u32 i = 0; i < n; i++)
        if (modes[i] == want) return want;
    return VK_PRESENT_MODE_FIFO_KHR;
}

static int vk_create_swapchain(void)
{
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    u32 nf = 0;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    if (nf > 64) nf = 64;
    VkSurfaceFormatKHR fmts[64];
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (size_t k = 0; k < 2 && !found; k++)
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].format == pref[k]) { fmt = fmts[i]; found = 1; break; }
    }
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
#ifdef _WIN32
        RECT cr; GetClientRect(s_vk.hwnd, &cr);
        ext.width  = (u32)(cr.right > cr.left ? cr.right - cr.left : 0);
        ext.height = (u32)(cr.bottom > cr.top ? cr.bottom - cr.top : 0);
#else
        int w = 0, hh = 0;
        SDL_Vulkan_GetDrawableSize(s_vk.window, &w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
#endif
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) return 1; /* minimized: skip until restored */

    u32 count = caps.minImageCount + 1;
    if (count < 3u) count = 3u;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    const VkPresentModeKHR pmode = vk_pick_present_mode();
    VkSwapchainKHR old = s_vk.swapchain;
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = alpha,
        .presentMode = pmode,
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_count = n;
#ifdef _WIN32
    s_vk.win_resized = 0;
#endif
    VK_LOG("window swapchain %ux%u, %u images, format %d, presentMode=%d\n",
           ext.width, ext.height, n, (int)fmt.format, (int)pmode);
    return 0;
}

static void vk_swapchain_lost(void)
{
    vk_device_idle();
    int rc = vk_create_swapchain();
    if (rc < 0) vk_window_drop("the swapchain could not be recreated");
}

/* Compute aspect-ratio-preserving destination blit rect in the swapchain. */
static void vk_compute_present_dst(u32 sw, u32 sh, u32 dw, u32 dh,
                                   int32_t* dx0, int32_t* dy0, int32_t* dx1, int32_t* dy1)
{
    if (!sw || !sh || !dw || !dh) { *dx0 = 0; *dy0 = 0; *dx1 = (int32_t)dw; *dy1 = (int32_t)dh; return; }
    const double s_aspect = (double)sw / (double)sh;
    const double d_aspect = (double)dw / (double)dh;
    if (s_aspect > d_aspect * 1.002) {
        int32_t h = (int32_t)((double)dw / s_aspect + 0.5);
        int32_t y = ((int32_t)dh - h) / 2;
        *dx0 = 0; *dx1 = (int32_t)dw; *dy0 = y; *dy1 = y + h;
    } else if (d_aspect > s_aspect * 1.002) {
        int32_t w = (int32_t)((double)dh * s_aspect + 0.5);
        int32_t x = ((int32_t)dw - w) / 2;
        *dx0 = x; *dx1 = x + w; *dy0 = 0; *dy1 = (int32_t)dh;
    } else {
        *dx0 = 0; *dy0 = 0; *dx1 = (int32_t)dw; *dy1 = (int32_t)dh;
    }
}

/* Blit (src_img, 0..src_w, 0..src_h) straight into the next swapchain image and
 * present. Used both for zero-readback live NVIDIA window presents and fallback. */
static void vk_present_window_src(VkImage src_img, u32 src_w, u32 src_h)
{
    if (!s_vk.windowed) return;
#ifdef _WIN32
    if (s_vk.win_resized || !s_vk.swapchain) {
        vk_swapchain_lost();
        if (!s_vk.swapchain) return;
    }
#endif
    if (!s_vk.swapchain) return;

    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                        s_vk.sem_acquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    VkCommandBuffer cb = s_vk.present_cmd;
    pvkWaitForFences(s_vk.device, 1, &s_vk.window_fence, VK_TRUE, UINT64_MAX);
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) { VK_LOG("vkResetCommandBuffer (window) failed\n"); return; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { VK_LOG("vkBeginCommandBuffer (window) failed\n"); return; }
    vk_cmd_after_everything(cb);
    vk_barrier_image_on(cb, src_img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    int32_t dx0, dy0, dx1, dy1;
    vk_compute_present_dst(src_w, src_h, s_vk.sc_extent.width, s_vk.sc_extent.height,
                           &dx0, &dy0, &dx1, &dy1);
    if (dx0 > 0 || dy0 > 0 || dx1 < (int32_t)s_vk.sc_extent.width || dy1 < (int32_t)s_vk.sc_extent.height) {
        VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
        VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        pvkCmdClearColorImage(cb, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              &black, 1, &cr);
    }
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)src_w, (int32_t)src_h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { dx0, dy0, 0 }, { dx1, dy1, 1 } },
    };
    const VkFilter filt = (src_w == (u32)(dx1 - dx0) && src_h == (u32)(dy1 - dy0))
                        ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    pvkCmdBlitImage(cb, src_img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, filt);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sem_acquire,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    pvkResetFences(s_vk.device, 1, &s_vk.window_fence);
    if (vk_queue_submit(&si, s_vk.window_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed\n"); return;
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) vk_swapchain_lost();
    else if (r != VK_SUCCESS) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
#ifdef _WIN32
    vk_win32_update_title();
#endif
}

static void vk_present_window(void)
{
    vk_present_window_src(s_vk.color.img, s_vk.width, s_vk.height);
}

static void vk_dump_ppm(const unsigned char* rgba)
{
    FILE* f = fopen(s_vk.dump_path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", s_vk.dump_path); return; }
    fprintf(f, "P6\n%u %u\n255\n", s_vk.width, s_vk.height);
    for (size_t i = 0; i < (size_t)s_vk.width * s_vk.height; i++)
        fwrite(rgba + i * 4, 1, 3, f);
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Present
 *
 * In two halves. The first records, on the present's own command buffer,
 * whatever puts the frame into the offscreen target (the engine's blit of
 * the flipped surface) and the copy of that target into `readback`, and
 * submits it without waiting. The second waits for it, reads the centre
 * pixel and the frame dump back, and blits the target into the window.
 *
 * The first half reads the frame, so it must not run while the walker is
 * recording; the second touches only the target, `readback` and the
 * present's own objects, none of which the engine path draws into, so a host
 * can run it on a thread of its own beside the walker
 * (rsx_vulkan_backend_present_begin / _finish). On the fixed-function path
 * the walker draws into the target itself, so there the second half always
 * follows the first at once.
 * -------------------------------------------------------------------------*/

/* Wait until the GPU is done with a present's copy. Safe from any thread:
 * present_fence is reset only when a present starts, which never runs
 * alongside the walker. */
static void vk_present_wait_gpu(void)
{
    if (__atomic_load_n(&s_vk.present_inflight, __ATOMIC_ACQUIRE) && s_vk.present_fence)
        pvkWaitForFences(s_vk.device, 1, &s_vk.present_fence, VK_TRUE, UINT64_MAX);
}

/* present_mu held. */
static void vk_present_complete_locked(void)
{
    if (!s_vk.present_inflight) return;
    pvkWaitForFences(s_vk.device, 1, &s_vk.present_fence, VK_TRUE, UINT64_MAX);
    __atomic_store_n(&s_vk.present_inflight, 0, __ATOMIC_RELEASE);

    vk_invalidate(&s_vk.readback);
    const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
    size_t c = ((size_t)(s_vk.height / 2) * s_vk.width + s_vk.width / 2) * 4;
    s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
    s_vk.presented++;
    if (s_vk.dump_path && (s_vk.presented % s_vk.dump_every) == 0) vk_dump_ppm(px);
    vk_present_window();
}

/* present_mu held: a previous present finished, the present's command
 * buffer begun and ordered after everything submitted so far. */
static VkCommandBuffer vk_present_record_begin(void)
{
    vk_present_complete_locked();
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_cmd_after_everything(cb);
    return cb;
}

/* present_mu held: copy the target out, submit, and finish at once unless a
 * host asked for the halves separately on the engine path. */
static void vk_present_record_end(VkCommandBuffer cb)
{
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { s_vk.width, s_vk.height, 1 },
    };
    pvkCmdCopyImageToBuffer(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.readback.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer (present) failed\n"); return; }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (present) failed\n"); return;
    }
    __atomic_store_n(&s_vk.present_inflight, 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    if (!(s_vk.present_split && s_vk.eng_active)) vk_present_complete_locked();
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_vk.device) return;
    vk_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) vk_present_record_end(cb);
    vk_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
#define VK_ENG_MAX_OBJ 16384         /* matches Metal ENG_MAX_OBJECTS for GT6 */

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h, d;                /* d > 1 for 3D textures            */
    vk_image im;                     /* a VIEW owns only im.view         */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC  */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of       */
    u8       cube;                   /* TEXTURE/COLOR: six layers, CUBE  */
    u8       is_3d;                  /* TEXTURE: VK_IMAGE_TYPE_3D        */
    u8       snapshot;               /* COLOR: a feedback copy, never RT */
    u32      mips;                   /* TEXTURE: mip levels              */
} vk_eng_obj;

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];

/* Defined with the E2 pipeline state further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);
static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n);
static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n,
                                        VkImageView dview, u32 dkey, u32 w, u32 h);
static VkImageView vk_eng_scratch_depth(u32 w, u32 h);

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* All 9 non-compressed colour attachment formats used by GT6 (matches Metal). */
#define VK_ENG_RT_FORMATS 9
static int vk_eng_rt_index(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:       return 0;
    case VK_FORMAT_R16G16B16A16_SFLOAT:  return 1;
    case VK_FORMAT_R8_UNORM:             return 2;
    case VK_FORMAT_R8G8_UNORM:           return 3;
    case VK_FORMAT_R16_UNORM:            return 4;
    case VK_FORMAT_R16G16_UNORM:         return 5;
    case VK_FORMAT_R16G16_SFLOAT:        return 6;
    case VK_FORMAT_R32_SFLOAT:           return 7;
    case VK_FORMAT_R32G32B32A32_SFLOAT:  return 8;
    default:                             return -1;
    }
}

/* The largest image side the engine creates: the device's own limit once a
 * device is picked, the 4096 Vulkan guarantees before. */
static u32 vk_max_dim(void) { return s_vk.max_dim ? s_vk.max_dim : 4096u; }

static u32 vk_eng_alloc(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_FREE) return i;
    VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ);
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Host staging kept across readbacks and uploads. One buffer allocated,
 * mapped and freed per call is three driver round trips, and on Windows
 * those took from tens of milliseconds to seconds each under load. Each
 * grows to the largest request and is reused after its submission
 * completes; every user waits for that before returning. */
static vk_buffer s_rb_stage, s_up_stage;
static vk_buffer* vk_stage_get(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return b;
    if (b->buf) vk_destroy_buffer(b);
    VkDeviceSize cap = (VkDeviceSize)1 << 20;
    while (cap < size) cap *= 2u;
    if (vk_create_host_buffer(b, cap, usage)) { vk_destroy_buffer(b); return NULL; }
    return b;
}

/* Copy `rows` rows of `w` texels from host memory into a w x h rectangle at
 * (x, y) of one level / layer of an image that is in GENERAL. */
static int vk_eng_upload_region(VkImage img, u32 layer, u32 mip, u32 x, u32 y,
                                u32 w, u32 h, size_t tight, u32 rows,
                                const void* src, u32 row_bytes)
{
    if (tight > row_bytes) tight = row_bytes;
    {   /* VK_DRAW_BATCH: staged in a ring and recorded into the open batch. */
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        const int b = vk_eb_upload(img, &region, src, tight, rows, row_bytes);
        if (b != -2) return b;
    }
    /* Unbatched: #552's reused upload staging rather than a buffer created and
     * destroyed per region. */
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    return rc;
}

/* The same into the whole of a level, from its origin. */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes)
{
    return vk_eng_upload_region(img, layer, mip, 0, 0, w, h, tight, rows, src, row_bytes);
}

static int vk_eng_upload(VkImage img, u32 layer, u32 mip, u32 w, u32 h, u32 bpp,
                         const void* src, u32 row_bytes)
{
    return vk_eng_upload_rows(img, layer, mip, w, h, (size_t)w * bpp, h, src, row_bytes);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, VkComponentMapping map,
                            int view_kind, VkImageView* out)
{
    /* view_kind: 0 = 2D, 1 = CUBE, 2 = 3D */
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = (view_kind == 1) ? VK_IMAGE_VIEW_TYPE_CUBE
                  : (view_kind == 2) ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0,
                              (view_kind == 1) ? 6u : 1u },
    };
    return pvkCreateImageView(s_vk.device, &vci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

static int vk_eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    return s_vk.device ? 0 : -1;
}

static void vk_eng_snapshot_recycle(vk_eng_obj* o);

static void vk_eng_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    if (s_eobj[handle].kind == VK_ENG_COLOR)
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
            if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle) {
                vk_destroy_image(&s_eobj[i].im);
                memset(&s_eobj[i], 0, sizeof s_eobj[i]);
            }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].surface) {
        const u32 snap = s_eobj[handle].surface;
        s_eobj[handle].surface = 0;
        if (vk_eng_get(snap, VK_ENG_TEXTURE)) vk_eng_release(user, snap);
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot) {
        /* Never an attachment, so no framebuffer names it; the image goes
         * back to the pool for the next feedback draw. */
        vk_eng_snapshot_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH)
        vk_eng_drop_framebuffers();
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

static void vk_eng_snapshot_pool_drain(void);

static void vk_eng_shutdown(void* user)
{
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_eng_snapshot_pool_drain();
    vk_eb_release();
    vk_destroy_buffer(&s_rb_stage);
    vk_destroy_buffer(&s_up_stage);
}

static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    (void)user; (void)reason;
    vk_eng_wait_all();
}

static int vk_eng_cmd_open(VkCommandBuffer* out_cb)
{
    if (vk_eb_active()) {
        vk_eb_end_rp();
        VkCommandBuffer cb = vk_eb_cmd();
        if (!cb) return -1;
        *out_cb = cb;
        return 1;   /* batched */
    }
    if (vk_begin()) return -1;
    *out_cb = s_vk.cmd;
    return 0;       /* synchronous */
}

static int vk_eng_cmd_close(int batched)
{
    if (batched) { vk_eb_recorded(); return 0; }
    return vk_submit_and_wait();
}

static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    if (vk_eng_rt_index(vf) < 0 || !w || !h || w > vk_max_dim() || h > vk_max_dim()) {
        VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, vf, w, h,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h; o->d = 1; o->mips = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes)
        vk_eng_upload(o->im.img, 0, 0, w, h, bpp, seed, seed_row_bytes);
    return hd;
}

static u32 vk_eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!w || !h || w > vk_max_dim() || h > vk_max_dim()) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                        s_vk.depth_aspect)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h; o->d = 1; o->mips = 1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return;
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearColorImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    vk_eng_cmd_close(batched);
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return;
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
    vk_barrier_image_on(cb, o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearDepthStencilImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    vk_eng_cmd_close(batched);
}

static void vk_eng_clear_color_rect(void* user, u32 surface, const float rgba[4],
                                    u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !w || !h || x >= o->w || y >= o->h) return;
    if (x + w > o->w) w = o->w - x;
    if (y + h > o->h) h = o->h - y;
    if (x == 0 && y == 0 && w == o->w && h == o->h) {
        vk_eng_clear_color(user, surface, rgba);
        return;
    }
    VkRenderPass rp = vk_eng_render_pass(o->fmt, 1);
    VkImageView dview = vk_eng_scratch_depth(o->w, o->h);
    if (!rp || !dview) { vk_eng_clear_color(user, surface, rgba); return; }
    u32 rt1[1] = { surface };
    VkFramebuffer fb = vk_eng_framebuffer(rp, rt1, 1, dview, 0xFFFFFFFFu, o->w, o->h);
    if (!fb) { vk_eng_clear_color(user, surface, rgba); return; }
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return;
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = fb,
                                  .renderArea = { { (int32_t)x, (int32_t)y }, { w, h } } };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    VkClearAttachment ca = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0 };
    memcpy(ca.clearValue.color.float32, rgba, sizeof ca.clearValue.color.float32);
    VkClearRect cr = { .rect = { { (int32_t)x, (int32_t)y }, { w, h } }, .baseArrayLayer = 0, .layerCount = 1 };
    pvkCmdClearAttachments(cb, 1, &ca, 1, &cr);
    pvkCmdEndRenderPass(cb);
    vk_eng_cmd_close(batched);
}

static void vk_eng_clear_depth_stencil_rect(void* user, u32 depth, u32 flags,
                                            float depth_value, u8 stencil,
                                            u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH)   aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!z || !aspect || !w || !h || x >= z->w || y >= z->h) return;
    if (x + w > z->w) w = z->w - x;
    if (y + h > z->h) h = z->h - y;
    if (x == 0 && y == 0 && w == z->w && h == z->h) {
        vk_eng_clear_depth_stencil(user, depth, flags, depth_value, stencil);
        return;
    }
    /* Find a compatible bound colour attachment to host a depth-clear render pass. */
    u32 col = s_eng_bound.nrt ? s_eng_bound.rt[0] : 0;
    vk_eng_obj* co = vk_eng_get(col, VK_ENG_COLOR);
    if (!co || co->w < x + w || co->h < y + h) {
        vk_eng_clear_depth_stencil(user, depth, flags, depth_value, stencil);
        return;
    }
    VkRenderPass rp = vk_eng_render_pass(co->fmt, 1);
    u32 rt1[1] = { col };
    VkFramebuffer fb = rp ? vk_eng_framebuffer(rp, rt1, 1, z->im.view, depth, co->w, co->h) : VK_NULL_HANDLE;
    if (!fb) { vk_eng_clear_depth_stencil(user, depth, flags, depth_value, stencil); return; }
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return;
    vk_barrier_image_on(cb, z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = rp, .framebuffer = fb,
                                  .renderArea = { { (int32_t)x, (int32_t)y }, { w, h } } };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    VkClearAttachment ca = { .aspectMask = aspect };
    ca.clearValue.depthStencil = (VkClearDepthStencilValue){ depth_value, stencil };
    VkClearRect cr = { .rect = { { (int32_t)x, (int32_t)y }, { w, h } }, .baseArrayLayer = 0, .layerCount = 1 };
    pvkCmdClearAttachments(cb, 1, &ca, 1, &cr);
    pvkCmdEndRenderPass(cb);
    vk_eng_cmd_close(batched);
}

/* Present top-left w x h of `surface` (or full surface if w/h == 0). On live
 * NVIDIA Windows sessions without PPM dump, blits straight to the swapchain
 * with zero GPU->CPU readback stall! */
static void vk_eng_present_rect(void* user, u32 surface, u32 w, u32 h)
{
    (void)user;
    if (!s_vk.device) return;
    if (s_eb_pending) vk_eng_flush();   /* submits active async ring slot without blocking */
    if (!surface) {
        surface = s_vk.last_present_surf;
        if (!w) w = s_vk.last_present_w;
        if (!h) h = s_vk.last_present_h;
    }
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    u32 pw = o ? (w && w <= o->w ? w : o->w) : s_vk.width;
    u32 ph = o ? (h && h <= o->h ? h : o->h) : s_vk.height;
    if (o) {
        s_vk.last_present_surf = surface;
        s_vk.last_present_w = pw;
        s_vk.last_present_h = ph;
    }
    /* Fast zero-readback live NVIDIA path: direct GPU blit to swapchain! */
    if (s_vk.windowed && !s_vk.dump_path && !vk_env_on("PS3RECOMP_VK_READBACK_PRESENT")) {
        vk_mutex_lock(&s_vk.present_mu);
        vk_present_window_src(o ? o->im.img : s_vk.color.img, pw, ph);
        s_vk.presented++;
        vk_mutex_unlock(&s_vk.present_mu);
        s_g.last_draws = s_g.draws;
        s_g.draws = 0;
        return;
    }
    vk_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) {
        if (o) {
            vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)pw, (int32_t)ph, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
            };
            pvkCmdBlitImage(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                            (pw == s_vk.width && ph == s_vk.height) ? VK_FILTER_NEAREST
                                                                    : VK_FILTER_LINEAR);
        }
        vk_present_record_end(cb);
    }
    vk_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

static void vk_eng_present(void* user, u32 surface)
{
    vk_eng_present_rect(user, surface, 0, 0);
}

/* Pixels a 2D transfer put into guest memory, pushed into the colour target
 * that rectangle belongs to. */
static void vk_eng_color_target_write(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, const void* rows, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;   /* rows are R,G,B,A */
    if (!rows || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_eng_upload_region(o->im.img, 0, 0, x, y, w, h, (size_t)w * o->bpp, h, rows, row_bytes);
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_eng_wait_all();
    const size_t tight = (size_t)w * o->bpp;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)tight * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return;
    if (!vk_begin()) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st->ptr + (size_t)row * tight, tight);
        }
    }
}

static void vk_eng_readback_after_flush(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                                        void* out, u32 out_pitch)
{
    vk_eng_readback(user, surface, x, y, w, h, out, out_pitch);
}

/* ---- E3: textures (2D, Cube, and 3D Volume) ------------------------------- */
static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > vk_max_dim() || h > vk_max_dim() ||
        (bc && !s_vk.bc_ok))
        return 0;
    const int cube = (faces == 6);
    if ((faces != 1 && !cube) || (cube && w != h)) return 0;   /* cube faces are square */
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    o->im.slab = -1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, .imageType = VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = cube ? 6u : 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    if (vk_vram_alloc(type, req.size, req.alignment, &o->im.mem, &o->im.slab_off,
                      &o->im.slab, &o->im.slab_size) ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, o->im.slab_off) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), cube ? 1 : 0, &o->im.view))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->d = 1;
    o->cube = (u8)cube; o->is_3d = 0; o->mips = mips;
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        const int batched = vk_eng_cmd_open(&cb);
        if (batched < 0) goto fail;
        vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_eng_cmd_close(batched)) goto fail;
    }
    return hd;
fail:
    vk_destroy_image_now(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static u32 vk_eng_texture_create_3d(void* user, rsx_be_format fmt, u32 w, u32 h,
                                    u32 depth, u32 mips, u32 remap, u32 rsx_fmt)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || !depth || w > 2048u || h > 2048u || depth > 2048u ||
        (bc && !s_vk.bc_ok))
        return 0;
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    o->im.slab = -1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
        .format = vf, .extent = { w, h, depth }, .mipLevels = mips, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    if (vk_vram_alloc(type, req.size, req.alignment, &o->im.mem, &o->im.slab_off,
                      &o->im.slab, &o->im.slab_size) ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, o->im.slab_off) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), 2, &o->im.view))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->d = depth;
    o->cube = 0; o->is_3d = 1; o->mips = mips;
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        const int batched = vk_eng_cmd_open(&cb);
        if (batched < 0) goto fail;
        vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_eng_cmd_close(batched)) goto fail;
    }
    return hd;
fail:
    vk_destroy_image_now(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static void vk_eng_texture_upload_3d(void* user, u32 texture, u32 z, u32 mip,
                                     u32 w, u32 h, const void* src, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !o->is_3d || !src || !row_bytes || mip >= o->mips) return;
    u32 md = o->d >> mip; if (!md) md = 1;
    if (z >= md) return;
    const u32 rows = o->block ? (h + 3u) / 4u : h;
    size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    if (tight > row_bytes) tight = row_bytes;
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1 },
        .imageOffset = { 0, 0, (int32_t)z },
        .imageExtent = { w, h, 1 },
    };
    const int b = vk_eb_upload(o->im.img, &region, src, tight, rows, row_bytes);
    if (b != -2) return;
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if (!vk_begin()) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        vk_submit_and_wait();
    }
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || face >= (o->cube ? 6u : 1u) || mip >= o->mips) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes);
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == surface &&
            s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
            return i;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, t->mips ? t->mips : 1,
                         vk_remap(remap, rsx_format), t->cube ? 1 : 0, &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h; o->d = 1;
    o->cube = t->cube; o->mips = t->mips;
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    return hd;
}

#define VK_SNAP_POOL 32
static struct { vk_image im; VkFormat fmt; u32 w, h, mips; u8 cube; } s_snap_pool[VK_SNAP_POOL];
static u32 s_snap_pool_n;
static vk_buffer s_snap_st;         /* depth snapshot bounce buffer (vk_eng_depth_snapshot) */

static void vk_eng_snapshot_recycle(vk_eng_obj* o)
{
    /* Only recycle simple 1-mip 2D snapshots (cube/mip snapshots defer-destroy). */
    if (!o->cube && o->mips <= 1 && s_snap_pool_n < VK_SNAP_POOL && o->im.img) {
        s_snap_pool[s_snap_pool_n].im = o->im;
        s_snap_pool[s_snap_pool_n].fmt = o->fmt;
        s_snap_pool[s_snap_pool_n].w = o->w;
        s_snap_pool[s_snap_pool_n].h = o->h;
        s_snap_pool[s_snap_pool_n].mips = 1;
        s_snap_pool[s_snap_pool_n].cube = 0;
        s_snap_pool_n++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static void vk_eng_snapshot_pool_drain(void)
{
    for (u32 i = 0; i < s_snap_pool_n; i++) vk_destroy_image(&s_snap_pool[i].im);
    s_snap_pool_n = 0;
    vk_destroy_buffer(&s_snap_st);
}

static u32 vk_eng_color_snapshot_region(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                                        u32 full_w, u32 full_h)
{
    (void)user;
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot || !w || !h) return 0;
    u32 sx = x, sy = y, sw = w, sh = h;
    if (full_w && full_h && (full_w != t->w || full_h != t->h)) {
        sx = (u32)((u64)x * t->w / full_w);
        sy = (u32)((u64)y * t->h / full_h);
        sw = (u32)((u64)w * t->w / full_w);
        sh = (u32)((u64)h * t->h / full_h);
        if (!sw) sw = 1;
        if (!sh) sh = 1;
    }
    if (sx >= t->w || sy >= t->h) return 0;
    if (sx + sw > t->w) sw = t->w - sx;
    if (sy + sh > t->h) sh = t->h - sy;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++)
        if (!s_snap_pool[i].cube && s_snap_pool[i].fmt == t->fmt &&
            s_snap_pool[i].w == sw && s_snap_pool[i].h == sh) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, t->fmt, sw, sh,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image_now(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1; o->mips = 1; o->d = 1;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = sw; o->h = sh;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                        reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffset = { (int32_t)sx, (int32_t)sy, 0 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { sw, sh, 1 },
    };
    pvkCmdCopyImage(cb, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot) return 0;
    return vk_eng_color_snapshot_region(user, surface, 0, 0, t->w, t->h, t->w, t->h);
}

static u32 vk_eng_color_snapshot_rect(void* user, u32 surface, u32 w, u32 h, u32 full_w, u32 full_h)
{
    return vk_eng_color_snapshot_region(user, surface, 0, 0, w, h, full_w, full_h);
}

static int vk_eng_color_target_copy(void* user, u32 dst, u32 dst_x, u32 dst_y,
                                    u32 src, u32 src_x, u32 src_y, u32 w, u32 h,
                                    u32 dst_full_w, u32 dst_full_h,
                                    u32 src_full_w, u32 src_full_h)
{
    (void)user;
    vk_eng_obj* d = vk_eng_get(dst, VK_ENG_COLOR);
    vk_eng_obj* s = vk_eng_get(src, VK_ENG_COLOR);
    if (!d || !s || d->fmt != s->fmt || !w || !h) return 0;
    u32 sx = src_x, sy = src_y, dx = dst_x, dy = dst_y, sw = w, sh = h, dw = w, dh = h;
    if (src_full_w && src_full_h && (src_full_w != s->w || src_full_h != s->h)) {
        sx = (u32)((u64)src_x * s->w / src_full_w); sy = (u32)((u64)src_y * s->h / src_full_h);
        sw = (u32)((u64)w * s->w / src_full_w);     sh = (u32)((u64)h * s->h / src_full_h);
    }
    if (dst_full_w && dst_full_h && (dst_full_w != d->w || dst_full_h != d->h)) {
        dx = (u32)((u64)dst_x * d->w / dst_full_w); dy = (u32)((u64)dst_y * d->h / dst_full_h);
        dw = (u32)((u64)w * d->w / dst_full_w);     dh = (u32)((u64)h * d->h / dst_full_h);
    }
    if (sx >= s->w || sy >= s->h || dx >= d->w || dy >= d->h || !sw || !sh || !dw || !dh) return 0;
    if (sx + sw > s->w) sw = s->w - sx;
    if (sy + sh > s->h) sh = s->h - sy;
    if (dx + dw > d->w) dw = d->w - dx;
    if (dy + dh > d->h) dh = d->h - dy;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return 0;
    vk_barrier_image_on(cb, s->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (d->im.img != s->im.img)
        vk_barrier_image_on(cb, d->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (sw == dw && sh == dh) {
        VkImageCopy c = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffset = { (int32_t)sx, (int32_t)sy, 0 },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffset = { (int32_t)dx, (int32_t)dy, 0 },
            .extent = { sw, sh, 1 },
        };
        pvkCmdCopyImage(cb, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    } else {
        VkImageBlit bl = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { (int32_t)sx, (int32_t)sy, 0 }, { (int32_t)(sx + sw), (int32_t)(sy + sh), 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { (int32_t)dx, (int32_t)dy, 0 }, { (int32_t)(dx + dw), (int32_t)(dy + dh), 1 } },
        };
        pvkCmdBlitImage(cb, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL,
                        1, &bl, VK_FILTER_LINEAR);
    }
    vk_barrier_image_on(cb, d->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    return vk_eng_cmd_close(batched) == 0 ? 1 : 0;
}

static int vk_eng_color_target_blit(void* user, u32 dst, u32 dx, u32 dy, u32 dw, u32 dh,
                                    u32 src, float sx, float sy, float sw, float sh,
                                    u32 dst_full_w, u32 dst_full_h,
                                    u32 src_full_w, u32 src_full_h, int linear_filter)
{
    (void)user;
    vk_eng_obj* d = vk_eng_get(dst, VK_ENG_COLOR);
    vk_eng_obj* s = vk_eng_get(src, VK_ENG_COLOR);
    if (!d || !s || !dw || !dh || sw <= 0.0f || sh <= 0.0f) return 0;
    const float sx_scale = (src_full_w && src_full_w != s->w) ? ((float)s->w / (float)src_full_w) : 1.0f;
    const float sy_scale = (src_full_h && src_full_h != s->h) ? ((float)s->h / (float)src_full_h) : 1.0f;
    const float dx_scale = (dst_full_w && dst_full_w != d->w) ? ((float)d->w / (float)dst_full_w) : 1.0f;
    const float dy_scale = (dst_full_h && dst_full_h != d->h) ? ((float)d->h / (float)dst_full_h) : 1.0f;
    int32_t sx0 = (int32_t)(sx * sx_scale + 0.5f), sy0 = (int32_t)(sy * sy_scale + 0.5f);
    int32_t sx1 = (int32_t)((sx + sw) * sx_scale + 0.5f), sy1 = (int32_t)((sy + sh) * sy_scale + 0.5f);
    int32_t dx0 = (int32_t)(dx * dx_scale + 0.5f), dy0 = (int32_t)(dy * dy_scale + 0.5f);
    int32_t dx1 = (int32_t)((dx + dw) * dx_scale + 0.5f), dy1 = (int32_t)((dy + dh) * dy_scale + 0.5f);
    if (sx0 < 0) sx0 = 0; if (sy0 < 0) sy0 = 0;
    if (sx1 > (int32_t)s->w) sx1 = (int32_t)s->w; if (sy1 > (int32_t)s->h) sy1 = (int32_t)s->h;
    if (dx0 < 0) dx0 = 0; if (dy0 < 0) dy0 = 0;
    if (dx1 > (int32_t)d->w) dx1 = (int32_t)d->w; if (dy1 > (int32_t)d->h) dy1 = (int32_t)d->h;
    if (sx1 <= sx0 || sy1 <= sy0 || dx1 <= dx0 || dy1 <= dy0) return 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) return 0;
    vk_barrier_image_on(cb, s->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (d->im.img != s->im.img)
        vk_barrier_image_on(cb, d->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageBlit bl = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { sx0, sy0, 0 }, { sx1, sy1, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { dx0, dy0, 0 }, { dx1, dy1, 1 } },
    };
    pvkCmdBlitImage(cb, s->im.img, VK_IMAGE_LAYOUT_GENERAL, d->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    1, &bl, linear_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    vk_barrier_image_on(cb, d->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    return vk_eng_cmd_close(batched) == 0 ? 1 : 0;
}

static u32 vk_eng_color_snapshot_mips(void* user, u32 surface, u32 levels,
                                      const u32 (*rects)[4], u32 full_w, u32 full_h)
{
    (void)user;
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot || !levels || !rects || !rects[0][2] || !rects[0][3]) return 0;
    const u32 w0 = rects[0][2], h0 = rects[0][3];
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image_levels(&o->im, t->fmt, w0, h0, levels,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image_now(&o->im); memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1; o->mips = levels; o->d = 1;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = w0; o->h = h0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    for (u32 k = 0; k < levels; k++) {
        u32 mw = w0 >> k; if (!mw) mw = 1;
        u32 mh = h0 >> k; if (!mh) mh = 1;
        u32 sx = rects[k][0], sy = rects[k][1], sw = rects[k][2], sh = rects[k][3];
        if (full_w && full_h && (full_w != t->w || full_h != t->h)) {
            sx = (u32)((u64)sx * t->w / full_w); sy = (u32)((u64)sy * t->h / full_h);
            sw = (u32)((u64)sw * t->w / full_w); sh = (u32)((u64)sh * t->h / full_h);
        }
        if (sx >= t->w || sy >= t->h || !sw || !sh) continue;
        if (sx + sw > t->w) sw = t->w - sx;
        if (sy + sh > t->h) sh = t->h - sy;
        if (sw == mw && sh == mh) {
            VkImageCopy c = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffset = { (int32_t)sx, (int32_t)sy, 0 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1 },
                .extent = { mw, mh, 1 },
            };
            pvkCmdCopyImage(cb, t->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        } else {
            VkImageBlit bl = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { (int32_t)sx, (int32_t)sy, 0 }, { (int32_t)(sx + sw), (int32_t)(sy + sh), 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, k, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)mw, (int32_t)mh, 1 } },
            };
            pvkCmdBlitImage(cb, t->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            1, &bl, VK_FILTER_LINEAR);
        }
    }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static u32 vk_eng_alloc_cube_snapshot(VkFormat vf, u32 bpp, u32 side, u32 levels)
{
    if (!side || side > vk_max_dim()) return 0;
    if (!levels) levels = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    o->im.slab = -1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, .imageType = VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { side, side, 1 }, .mipLevels = levels, .arrayLayers = 6,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    VkComponentMapping id_map = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                  VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    if (vk_vram_alloc(type, req.size, req.alignment, &o->im.mem, &o->im.slab_off,
                      &o->im.slab, &o->im.slab_size) ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, o->im.slab_off) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, levels, id_map, 1, &o->im.view))
        goto fail;
    o->kind = VK_ENG_COLOR; o->snapshot = 1; o->cube = 1; o->mips = levels; o->d = 1;
    o->fmt = vf; o->bpp = bpp; o->w = side; o->h = side;
    return hd;
fail:
    vk_destroy_image_now(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static u32 vk_eng_color_snapshot_cube(void* user, const u32 faces[6], u32 w, u32 h,
                                      u32 full_w, u32 full_h)
{
    if (!faces || !w || w != h) return 0;
    const vk_eng_obj* f0 = vk_eng_get(faces[0], VK_ENG_COLOR);
    if (!f0) return 0;
    for (u32 f = 1; f < 6; f++) {
        const vk_eng_obj* fi = vk_eng_get(faces[f], VK_ENG_COLOR);
        if (!fi || fi->fmt != f0->fmt) return 0;
    }
    const u32 hd = vk_eng_alloc_cube_snapshot(f0->fmt, f0->bpp, w, 1);
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    for (u32 f = 0; f < 6; f++) {
        const vk_eng_obj* fi = vk_eng_get(faces[f], VK_ENG_COLOR);
        vk_barrier_image_on(cb, fi->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        u32 sw = w, sh = h;
        if (full_w && full_h && (full_w != fi->w || full_h != fi->h)) {
            sw = (u32)((u64)w * fi->w / full_w); sh = (u32)((u64)h * fi->h / full_h);
        }
        if (sw > fi->w) sw = fi->w; if (sh > fi->h) sh = fi->h;
        if (sw == w && sh == h) {
            VkImageCopy c = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, f, 1 },
                .extent = { w, h, 1 },
            };
            pvkCmdCopyImage(cb, fi->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        } else if (sw && sh) {
            VkImageBlit bl = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)sw, (int32_t)sh, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, f, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } },
            };
            pvkCmdBlitImage(cb, fi->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            1, &bl, VK_FILTER_LINEAR);
        }
    }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static u32 vk_eng_color_snapshot_cube_mips(void* user, u32 surface, u32 levels,
                                           const u32 (*rects)[4], u32 full_w, u32 full_h)
{
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot || !levels || !rects || !rects[0][2] || rects[0][2] != rects[0][3]) return 0;
    const u32 side = rects[0][2];
    const u32 hd = vk_eng_alloc_cube_snapshot(t->fmt, t->bpp, side, levels);
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batched = vk_eng_cmd_open(&cb);
    if (batched < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    for (u32 f = 0; f < 6; f++) {
        for (u32 k = 0; k < levels; k++) {
            const u32* rc = rects[f * levels + k];
            u32 ms = side >> k; if (!ms) ms = 1;
            u32 sx = rc[0], sy = rc[1], sw = rc[2], sh = rc[3];
            if (full_w && full_h && (full_w != t->w || full_h != t->h)) {
                sx = (u32)((u64)sx * t->w / full_w); sy = (u32)((u64)sy * t->h / full_h);
                sw = (u32)((u64)sw * t->w / full_w); sh = (u32)((u64)sh * t->h / full_h);
            }
            if (sx >= t->w || sy >= t->h || !sw || !sh) continue;
            if (sx + sw > t->w) sw = t->w - sx;
            if (sy + sh > t->h) sh = t->h - sy;
            if (sw == ms && sh == ms) {
                VkImageCopy c = {
                    .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                    .srcOffset = { (int32_t)sx, (int32_t)sy, 0 },
                    .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, k, f, 1 },
                    .extent = { ms, ms, 1 },
                };
                pvkCmdCopyImage(cb, t->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            } else {
                VkImageBlit bl = {
                    .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                    .srcOffsets = { { (int32_t)sx, (int32_t)sy, 0 }, { (int32_t)(sx + sw), (int32_t)(sy + sh), 1 } },
                    .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, k, f, 1 },
                    .dstOffsets = { { 0, 0, 0 }, { (int32_t)ms, (int32_t)ms, 1 } },
                };
                pvkCmdBlitImage(cb, t->im.img, VK_IMAGE_LAYOUT_GENERAL, o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                                1, &bl, VK_FILTER_LINEAR);
            }
        }
    }
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_eng_cmd_close(batched)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Each depth target keeps ONE snapshot texture (its handle in `surface`),
 * refilled on every request, so nothing accumulates however often the engine
 * invalidates and asks again; it goes when the depth target goes. */
static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return 0;
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        static int warned_fmt;
        if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                                  (int)s_vk.depth_format); warned_fmt = 1; }
        return 0;
    }
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!w || !h) return 0;

    u32 snap = z->surface;
    vk_eng_obj* t = vk_eng_get(snap, VK_ENG_TEXTURE);
    if (!t || t->w != w || t->h != h) {
        if (t) vk_eng_release(user, snap);
        z->surface = 0;
        snap = vk_eng_alloc();
        if (!snap) return 0;
        t = &s_eobj[snap];
        if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, w, h,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
        }
        t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h; t->d = 1; t->mips = 1;
        z = vk_eng_get(depth, VK_ENG_DEPTH);          /* same slot; reload for clarity */
        z->surface = snap;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        const int b0 = vk_eng_cmd_open(&cb);
        if (b0 < 0) return 0;
        vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_eng_cmd_close(b0)) return 0;
    }

    const VkDeviceSize need = (VkDeviceSize)w * h * 4u;
    if (s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    vk_buffer st = s_snap_st;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    const int batch = vk_eng_cmd_open(&cb);
    if (batch < 0) return 0;
    vk_barrier_image_on(cb, z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                              .imageExtent = { w, h, 1 } };
    pvkCmdCopyImageToBuffer(cb, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
    VkBufferMemoryBarrier bb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 1, &bb, 0, NULL);
    VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { w, h, 1 } };
    pvkCmdCopyBufferToImage(cb, st.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
    vk_barrier_image_on(cb, t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    return vk_eng_cmd_close(batch) ? 0 : snap;
}
/* The depth aspect of a D32_SFLOAT target copies out as 32-bit floats, which
 * is what the engine asks for; other depth formats report failure. */
static int vk_eng_depth_readback(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                                 float* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !out || !w || !h || x + w > z->w || y + h > z->h ||
        out_pitch < w * 4u || (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
                                  s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
        return -1;
    vk_eng_wait_all();
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)w * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return -1;
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        rc = vk_submit_and_wait();
        if (!rc) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch,
                       (const u8*)st->ptr + (size_t)row * w * 4u, (size_t)w * 4u);
        }
    }
    return rc ? -1 : 0;
}
/* ---- E2: pipelines, dynamic state, vertex/3D textures, and draws ---------- */
#define VK_ENG_MAX_PIPE   16384
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_FB_CACHE   256
#define VK_ENG_MAX_GEO    8192

typedef struct vk_eng_pipe {
    int                 used;
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    VkFormat            rt_fmt;          /* picks the render pass it is built against */
    u32                 cube_mask;       /* TextureCube units */
    u32                 vol_mask;        /* Texture3D units */
    u32                 vtex_mask;       /* Vertex texture units (0..3) */
    int                 use_split;       /* 1 if cube_mask || vol_mask || vtex_mask */
    VkPipeline          variant[VK_ENG_TOPOLOGIES];
} vk_eng_pipe;

typedef struct vk_eng_geo {
    int       used;
    vk_buffer vb;
    vk_buffer ib;
    u32       vb_bytes, ib_bytes;
} vk_eng_geo;

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];
static vk_eng_geo  s_egeo[VK_ENG_MAX_GEO];

static struct {
    VkRenderPass rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1]; /* by format, colour count */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    u64          vs_gen;
    u8*          ucpu;                /* the constants, in the shared UBO's layout */
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    u32          vtex[RSX_MAX_VERTEX_TEXTURES];
    rsx_be_sampler_desc vsamp[RSX_MAX_VERTEX_TEXTURES];
    u32          vtex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          stencil_ref;
    float        depth_bounds[2];     /* min, max for the next draw */
    float        depth_bias_const, depth_bias_slope;
    float        blend_color[4];
    vk_buffer    indices;
    u32          warned;
    /* Extended split set layout: per-unit 2D/Cube/3D fragment textures +
     * 4 vertex textures (bindings 32..35) + 4 vertex samplers (bindings 64..67). */
    VkDescriptorSetLayout split_layout;
    VkDescriptorPool      split_pool;
    VkDescriptorSet       split_set;
    VkPipelineLayout      split_pipe_layout;
    u32                   dummy_cube;
    u32                   dummy_3d;
} s_e2;

#define VK_ENG_SAMP_CACHE 256
static struct { u64 key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;

static void vk_eng_drop_framebuffers(void)
{
    vk_eng_wait_all();
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) pvkDestroyFramebuffer(s_vk.device, s_e2.fb[i].fb, NULL);
    s_e2.fb_count = 0;
}

static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    if (s_e2.rp[fi][n]) return s_e2.rp[fi][n];
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i <= n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? cf : s_vk.depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n + 1, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_e2.rp[fi][n]) != VK_SUCCESS)
        s_e2.rp[fi][n] = VK_NULL_HANDLE;
    return s_e2.rp[fi][n];
}

static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;                  /* FUNC_ADD 0x8006 */
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out)
{
    u32 words = 0;
    if (rsx_hlsl_to_spirv(hlsl, stage, s_g.spv, VK_SPV_WORDS, &words, s_g.log, sizeof s_g.log) || !words) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", s_g.log);
        return -1;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = s_g.spv };
    return pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

/* Split layout: individual bindings for fragment t0..t15 (supports Texture2D,
 * TextureCube, and Texture3D per unit) PLUS vertex textures t16..t19 (bindings
 * 32..35) and vertex samplers s0..s3 shifted to RSX_SPIRV_VSAMPLER_BINDING (64..67). */
static VkPipelineLayout vk_eng_split_layout(void)
{
    if (s_e2.split_pipe_layout) return s_e2.split_pipe_layout;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutBinding b[3 + RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES * 2];
    u32 nb = 0;
    b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER,
                                              RSX_MAX_TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                  VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + 16u + u,
                                                  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                  VK_SHADER_STAGE_VERTEX_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        b[nb++] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VSAMPLER_BINDING + u,
                                                  VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                                  VK_SHADER_STAGE_VERTEX_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = nb, .pBindings = b };
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_e2.split_layout) != VK_SUCCESS ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_e2.split_pool) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_e2.split_pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_e2.split_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_e2.split_set) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_e2.split_pipe_layout) != VK_SUCCESS) {
        s_e2.split_pipe_layout = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    return s_e2.split_pipe_layout;
}

static u32 vk_eng_cube_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

static u32 vk_eng_vol_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[48];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "Texture3D   rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) { mask |= 1u << u; continue; }
        snprintf(decl, sizeof decl, "Texture3D rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

static u32 vk_eng_vtex_units(const char* vs_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "Texture2D rsx_vtex%u ", u);
        if (strstr(vs_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout || !vertex_stride) return 0;
    u32 rt_bpp;
    const VkFormat cf = vk_eng_format(rt_fmt, &rt_bpp);
    if (vk_eng_rt_index(cf) < 0) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    u32 slot = VK_ENG_MAX_PIPE;
    for (u32 i = 0; i < VK_ENG_MAX_PIPE; i++) if (!s_epipe[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_PIPE) {
        if (!(s_e2.warned & 128u)) {
            VK_LOG("engine: pipeline table full (%u), draws will drop\n", (unsigned)VK_ENG_MAX_PIPE);
            s_e2.warned |= 128u;
        }
        return 0;
    }
    const u64 t0 = ps3_perf_now();
    vk_eng_pipe* P = &s_epipe[slot];
    memset(P, 0, sizeof *P);
    if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs)) return 0;
    if (vk_eng_translate(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs)) {
        pvkDestroyShaderModule(s_vk.device, P->vs, NULL); memset(P, 0, sizeof *P); return 0;
    }
    P->rs = *rs;
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    P->rt_fmt = cf;
    P->cube_mask = vk_eng_cube_units(ps_hlsl);
    P->vol_mask  = vk_eng_vol_units(ps_hlsl);
    P->vtex_mask = vk_eng_vtex_units(vs_hlsl);
    P->use_split = (P->cube_mask || P->vol_mask || P->vtex_mask) ? 1 : 0;
    P->used = 1;
    ps3_perf_pipeline(ps3_perf_now() - t0, 0, 0);
    return slot + 1u;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    vk_eng_wait_all();
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)
        if (P->variant[t]) pvkDestroyPipeline(s_vk.device, P->variant[t], NULL);
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
}

static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    /* On Vulkan 1.3 / EXT_extended_dynamic_state, primitive topology is dynamic
     * within its topology class (POINT / LINE / TRIANGLE), so LINE_LIST+LINE_STRIP
     * and TRIANGLE_LIST+TRIANGLE_STRIP share one PSO each with zero VUID issues. */
    static const u32 kDynSlot[VK_ENG_TOPOLOGIES] = { 0u, 1u, 1u, 3u, 3u };
    const u32 slot = s_vk.dyn_topo_ok ? kDynSlot[topo_idx] : topo_idx;
    if (P->variant[slot]) return P->variant[slot];
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, P->rt_count);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    const VkPipelineLayout layout = P->use_split ? vk_eng_split_layout() : s_g.pipe_layout;
    if (!layout) return VK_NULL_HANDLE;
    const rsx_be_render_state* rs = &P->rs;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = P->vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = P->fs, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, P->stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < P->nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = P->nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[slot] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .depthBiasEnable = VK_TRUE,   /* dynamic via vkCmdSetDepthBias (0,0 = off) */
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .stencilTestEnable = rs->stencil_enable ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        .depthBoundsTestEnable = (rs->depth_bounds_test && s_vk.depth_bounds_ok) ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    if (rs->depth_bounds_test && !s_vk.depth_bounds_ok && !(s_e2.warned & 64u)) {
        VK_LOG("engine: the device has no depthBounds; the depth bounds test is ignored\n");
        s_e2.warned |= 64u;
    }
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    static int mrt_mode = -1;
    if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_VK_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 r = 0; r < P->rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode != 0 && s_vk.indep_blend_ok) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4u)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = 0;
                if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
                if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
                if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
                if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = P->rt_count, .pAttachments = cba };
    VkDynamicState dyn[8];
    u32 ndyn = 0;
    dyn[ndyn++] = VK_DYNAMIC_STATE_VIEWPORT;
    dyn[ndyn++] = VK_DYNAMIC_STATE_SCISSOR;
    dyn[ndyn++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    dyn[ndyn++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    if (s_vk.depth_bounds_ok) dyn[ndyn++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS;
    if (s_vk.dyn_topo_ok)     dyn[ndyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ndyn, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = layout, .renderPass = rp, .subpass = 0 };
    const u64 t0 = ps3_perf_now();
    if (pvkCreateGraphicsPipelines(s_vk.device, s_vk.pipe_cache, 1, &gci, NULL,
                                   &P->variant[slot]) != VK_SUCCESS) {
        VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        P->variant[slot] = VK_NULL_HANDLE;
    } else {
        s_vk.pipes_built++;
        ps3_perf_pipeline(0, 0, ps3_perf_now() - t0);
    }
    return P->variant[slot];
}

static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_e2.pipeline = pipeline; }

static void vk_eng_geo_release(void* user, u32 geo);

static void vk_eng2_shutdown(void* user)
{
    vk_eng_wait_all();
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    for (u32 i = 1; i <= VK_ENG_MAX_GEO; i++)  vk_eng_geo_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            if (s_e2.rp[f][n]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[f][n], NULL);
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    if (s_e2.split_pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_e2.split_pipe_layout, NULL);
    if (s_e2.split_pool)        pvkDestroyDescriptorPool(s_vk.device, s_e2.split_pool, NULL);
    if (s_e2.split_layout)      pvkDestroyDescriptorSetLayout(s_vk.device, s_e2.split_layout, NULL);
    free(s_e2.ucpu);
    memset(&s_e2, 0, sizeof s_e2);
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
}

/* Constants are kept in ordinary memory laid out like the shared UBO (vertex
 * at 0, pixel at ps_off) and copied to the GPU per draw: into the draw's ring
 * slice when batched, into the shared UBO otherwise (every such draw is waited
 * on, so overwriting it is safe). Writing them straight into the UBO meant a
 * batched draw read them back out of it, and that memory is host-coherent,
 * i.e. write-combined and uncached on most drivers. */
static u8* vk_eng_ucpu(void)
{
    if (!s_e2.ucpu && s_g.ubo.size) s_e2.ucpu = (u8*)calloc(1, (size_t)s_g.ubo.size);
    return s_e2.ucpu;
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.vs_bytes = 0; s_e2.vs_gen = 0; return; }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    memcpy(s_e2.ucpu, data, bytes);
    s_e2.vs_bytes = bytes;
    s_e2.vs_gen = 0;
}
static void vk_eng_bind_vs_constants_gen(void* user, const void* data, u32 bytes, u64 gen)
{
    vk_eng_bind_vs_constants(user, data, bytes);
    s_e2.vs_gen = gen;
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.ps_bytes = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    memcpy(s_e2.ucpu + s_g.ps_off, data, bytes);
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.tex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.samp[u] = samplers[u];
    }
    s_e2.tex_mask = mask;
}
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.vtex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.vsamp[u] = samplers[u];
    }
    s_e2.vtex_mask = mask;
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_e2.stencil_ref = ref; }

static void vk_eng_set_depth_bias(void* user, float slope, float units, u32 depth_bits)
{
    (void)user;
    s_e2.depth_bias_slope = slope;
    /* Vulkan D24/D32 depth buffers step at ~2^-24, so Z16 units scale by 256x
     * (matches rsx_metal_backend.m:eng_set_depth_bias for GT6 decals/shadows). */
    s_e2.depth_bias_const = (depth_bits == 16u) ? (units * 256.0f) : units;
}

static void vk_eng_set_blend_color(void* user, float r, float g, float b, float a)
{
    (void)user;
    s_e2.blend_color[0] = r; s_e2.blend_color[1] = g;
    s_e2.blend_color[2] = b; s_e2.blend_color[3] = a;
}

/* Vulkan wants the bounds inside [0, 1] without VK_EXT_depth_range_unrestricted;
 * a NaN clamps to the open end so a garbage register cannot reject a draw. */
static float vk_depth_bound(float v, float open)
{
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void vk_eng_set_depth_bounds(void* user, float min, float max)
{
    (void)user;
    s_e2.depth_bounds[0] = vk_depth_bound(min, 0.0f);
    s_e2.depth_bounds[1] = vk_depth_bound(max, 1.0f);
}

static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i];
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (!memcmp(s_e2.fb[i].key, key, sizeof key)) return s_e2.fb[i].fb;
    if (s_e2.fb_count >= VK_ENG_FB_CACHE) vk_eng_drop_framebuffers();
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = s_eobj[rt[i]].im.view;
    views[n] = dview;
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + 1, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    return fb;
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        s_vk.depth_aspect) || vk_begin())
        return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_submit_and_wait()) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates. */
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    u32 lo, hi;
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    const u64 key = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
                  | ((u64)d->mip_present << 3) | ((u64)(d->wrap_s & 0xF) << 4)
                  | ((u64)(d->wrap_t & 0xF) << 8) | ((u64)(d->wrap_r & 0xF) << 12)
                  | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32);
    for (u32 i = 0; i < s_esamp_count; i++) if (s_esamp[i].key == key) return s_esamp[i].s;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) return s_vk.sampler;
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    static float aniso_cap = -1.0f;
    if (aniso_cap < 0.0f) {
        const char* ae = getenv("PS3_ANISO");
        int v = (ae && ae[0]) ? atoi(ae) : 16;
        if (v < 1) v = 1;
        if ((float)v > s_vk.max_aniso) v = (int)s_vk.max_aniso;
        aniso_cap = (float)v;
    }
    const VkBool32 use_aniso = (s_vk.aniso_ok && aniso_cap > 1.0f &&
                                d->min_linear && d->mip_present) ? VK_TRUE : VK_FALSE;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(d->wrap_s), .addressModeV = vk_gcm_wrap(d->wrap_t),
        .addressModeW = vk_gcm_wrap(d->wrap_r),
        .anisotropyEnable = use_aniso,
        .maxAnisotropy = use_aniso ? aniso_cap : 1.0f,
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return s_vk.sampler;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count++].s = smp;
    return smp;
}

/* want_kind: 0 = 2D, 1 = CUBE, 2 = 3D */
static VkImageView vk_eng_sample_view(u32 handle, int want_kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind != VK_ENG_TEXTURE && o->kind != VK_ENG_COLOR && o->kind != VK_ENG_VIEW)
        return VK_NULL_HANDLE;
    const int obj_kind = o->is_3d ? 2 : (o->cube ? 1 : 0);
    return (obj_kind == want_kind) ? o->im.view : VK_NULL_HANDLE;
}

static VkImageView vk_eng_dummy_cube_view(void)
{
    if (!vk_eng_get(s_e2.dummy_cube, VK_ENG_TEXTURE)) {
        static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
        s_e2.dummy_cube = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 6,
                                                0xAAE4u, 0x85u);
        if (!s_e2.dummy_cube) return VK_NULL_HANDLE;
        for (u32 f = 0; f < 6; f++)
            vk_eng_texture_upload(NULL, s_e2.dummy_cube, f, 0, 1, 1, magenta, 4, 1);
    }
    return s_eobj[s_e2.dummy_cube].im.view;
}

static VkImageView vk_eng_dummy_3d_view(void)
{
    if (!vk_eng_get(s_e2.dummy_3d, VK_ENG_TEXTURE)) {
        static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
        s_e2.dummy_3d = vk_eng_texture_create_3d(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 1,
                                                 0xAAE4u, 0x85u);
        if (!s_e2.dummy_3d) return VK_NULL_HANDLE;
        vk_eng_texture_upload_3d(NULL, s_e2.dummy_3d, 0, 0, 1, 1, magenta, 4);
    }
    return s_eobj[s_e2.dummy_3d].im.view;
}

/* ---------------------------------------------------------------------------
 * NVIDIA RTX 60 FPS Async 3-Slot Frame Ring + Coalesced RenderPass Engine
 *
 * Three independent command/ring/descriptor slots run in parallel with the
 * NVIDIA GPU so the CPU FIFO walker never stalls waiting on the current frame.
 * Within each open render pass, consecutive draws sharing the same (rt[], depth)
 * stay inside ONE render pass without barriers or restarts (~30 passes/frame
 * instead of ~1,500). Released images/buffers go into the active slot's trash
 * list and are freed automatically when that slot's fence completes 2 frames
 * later -- zero mid-frame GPU stalls!
 * -------------------------------------------------------------------------*/
#define VK_EB_SLOTS      3u
#define VK_EB_VB_BYTES   (32u << 20)
#define VK_EB_IB_BYTES   (8u  << 20)
#define VK_EB_UB_BYTES   (16u << 20)
#define VK_EB_SB_BYTES   (32u << 20)   /* texture upload staging per slot */
#define VK_EB_MAX_SETS   4096u
#define VK_EB_MAX_TRASH  512u

typedef struct vk_eb_slot {
    VkCommandPool    cmd_pool;
    VkCommandBuffer  cmd;
    VkFence          fence;
    int              inflight;
    int              recording;
    vk_buffer        vb, ib, ub, sb;
    VkDeviceSize     vb_head, ib_head, ub_head, sb_head;
    VkDescriptorPool pool;
    u32              sets;
    /* Cached VS constant slice in current slot for bind_vs_constants_gen. */
    u64              last_vs_gen;
    VkDeviceSize     last_vs_off;
    u32              last_vs_bytes;
    /* Deferred destruction lists drained once `fence` signals. */
    vk_image         trash_im[VK_EB_MAX_TRASH];
    u32              trash_im_n;
    vk_buffer        trash_buf[VK_EB_MAX_TRASH];
    u32              trash_buf_n;
} vk_eb_slot;

static struct {
    int              on;            /* -1 undecided, 0 off, 1 on */
    u32              max_draws;
    VkDeviceSize     ub_align;
    vk_eb_slot       slots[VK_EB_SLOTS];
    u32              cur;
    /* Open coalesced render pass tracking inside slots[cur].cmd. */
    int              rp_open;
    VkFramebuffer    rp_fb;
    VkRenderPass     rp_handle;
    u32              rp_w, rp_h;
    /* Direct-to-staging draw_stage_begin / color_target_write_begin state. */
    u32              write_slot;
    VkDeviceSize     write_off;
    u32              write_bytes;
    unsigned long long draws, flushes, coalesced_draws;
} s_eb = { .on = -1 };

static void vk_eb_drain_trash(vk_eb_slot* sl)
{
    for (u32 i = 0; i < sl->trash_im_n; i++)  vk_destroy_image_now(&sl->trash_im[i]);
    sl->trash_im_n = 0;
    for (u32 i = 0; i < sl->trash_buf_n; i++) vk_destroy_buffer_now(&sl->trash_buf[i]);
    sl->trash_buf_n = 0;
}

static void vk_eb_wait_slot(vk_eb_slot* sl)
{
    if (sl->inflight) {
        pvkWaitForFences(s_vk.device, 1, &sl->fence, VK_TRUE, UINT64_MAX);
        sl->inflight = 0;
    }
    vk_eb_drain_trash(sl);
    sl->vb_head = sl->ib_head = sl->ub_head = sl->sb_head = 0;
    sl->last_vs_gen = 0; sl->last_vs_bytes = 0;
    if (sl->sets) { pvkResetDescriptorPool(s_vk.device, sl->pool, 0); sl->sets = 0; }
}

static int vk_eb_on(void)
{
    if (s_eb.on >= 0) return s_eb.on;
    const char* e = getenv("VK_DRAW_BATCH");
    s_eb.on = 0;
#ifdef _WIN32
    /* On Windows + NVIDIA RTX, batched async 3-slot rendering is ON by default. */
    if ((e && e[0] == '0') || !s_g.on) return 0;
#else
    if (!e || *e != '1' || !s_g.on) return 0;
#endif
    const char* m = getenv("VK_DRAW_BATCH_MAX");
    s_eb.max_draws = m && atoi(m) > 0 ? (u32)atoi(m) : 2048u;
    if (s_eb.max_draws > VK_EB_MAX_SETS) s_eb.max_draws = VK_EB_MAX_SETS;
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_eb.ub_align = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, (RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES) * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLER,       (RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES) * VK_EB_MAX_SETS },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_EB_MAX_SETS, .poolSizeCount = 3, .pPoolSizes = ps };
    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                     .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                     .queueFamilyIndex = s_vk.queue_family };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    for (u32 k = 0; k < VK_EB_SLOTS; k++) {
        vk_eb_slot* sl = &s_eb.slots[k];
        if (pvkCreateCommandPool(s_vk.device, &cpci, NULL, &sl->cmd_pool) != VK_SUCCESS) goto fail;
        VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = sl->cmd_pool,
                                            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1 };
        if (pvkAllocateCommandBuffers(s_vk.device, &cai, &sl->cmd) != VK_SUCCESS ||
            pvkCreateFence(s_vk.device, &fci, NULL, &sl->fence) != VK_SUCCESS ||
            vk_create_host_buffer(&sl->vb, VK_EB_VB_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !sl->vb.coherent ||
            vk_create_host_buffer(&sl->ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !sl->ib.coherent ||
            vk_create_host_buffer(&sl->ub, VK_EB_UB_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !sl->ub.coherent ||
            vk_create_host_buffer(&sl->sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !sl->sb.coherent ||
            pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &sl->pool) != VK_SUCCESS)
            goto fail;
    }
    s_eb.cur = 0;
    VK_LOG("draw batching: ON (%u-slot async ring, coalesced RP, up to %u draws/batch)\n",
           VK_EB_SLOTS, s_eb.max_draws);
    s_eb.on = 1;
    return 1;
fail:
    VK_LOG("draw batching: ring allocation failed, staying off\n");
    vk_eb_release();
    s_eb.on = 0;
    return 0;
}

static void vk_eb_end_rp(void)
{
    if (!s_eb.rp_open) return;
    pvkCmdEndRenderPass(s_eb.slots[s_eb.cur].cmd);
    s_eb.rp_open = 0;
    s_eb.rp_fb = VK_NULL_HANDLE;
    s_eb.rp_handle = VK_NULL_HANDLE;
}

static VkCommandBuffer vk_eb_cmd(void)
{
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording) {
        vk_eb_wait_slot(sl);
        if (pvkResetCommandBuffer(sl->cmd, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        if (pvkBeginCommandBuffer(sl->cmd, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
        if (s_vk.present_order) { vk_cmd_after_everything(sl->cmd); s_vk.present_order = 0; }
        sl->recording = 1;
    }
    return sl->cmd;
}

static int vk_eb_defer_image(const vk_image* im)
{
    if (s_eb.on != 1) return 0;
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording && !sl->inflight) {
        int any = 0;
        for (u32 k = 0; k < VK_EB_SLOTS; k++) if (s_eb.slots[k].inflight) any = 1;
        if (!any) return 0;
    }
    if (sl->trash_im_n >= VK_EB_MAX_TRASH) return 0;
    sl->trash_im[sl->trash_im_n++] = *im;
    return 1;
}

static int vk_eb_defer_buffer(const vk_buffer* b)
{
    if (s_eb.on != 1) return 0;
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording && !sl->inflight) {
        int any = 0;
        for (u32 k = 0; k < VK_EB_SLOTS; k++) if (s_eb.slots[k].inflight) any = 1;
        if (!any) return 0;
    }
    if (sl->trash_buf_n >= VK_EB_MAX_TRASH) return 0;
    sl->trash_buf[sl->trash_buf_n++] = *b;
    return 1;
}

static void vk_eng_flush(void)
{
    if (s_eb.on != 1) return;
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording && !s_eb_pending) return;
    vk_eb_end_rp();
    s_eb_pending = 0;
    if (sl->recording) {
        sl->recording = 0;
        if (pvkEndCommandBuffer(sl->cmd) == VK_SUCCESS) {
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                .commandBufferCount = 1, .pCommandBuffers = &sl->cmd };
            pvkResetFences(s_vk.device, 1, &sl->fence);
            if (vk_queue_submit(&si, sl->fence) == VK_SUCCESS)
                sl->inflight = 1;
        }
    }
    s_eb.cur = (s_eb.cur + 1u) % VK_EB_SLOTS;
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws (%llu coalesced) in %llu async submits\n",
               s_eb.draws, s_eb.coalesced_draws, s_eb.flushes);
}

static void vk_eng_wait_all(void)
{
    if (s_eb.on != 1) return;
    if (s_eb_pending || s_eb.slots[s_eb.cur].recording) vk_eng_flush();
    for (u32 k = 0; k < VK_EB_SLOTS; k++)
        vk_eb_wait_slot(&s_eb.slots[k]);
}

static void vk_eb_release(void)
{
    if (s_eb.on == 1) vk_eng_wait_all();
    for (u32 k = 0; k < VK_EB_SLOTS; k++) {
        vk_eb_slot* sl = &s_eb.slots[k];
        vk_eb_drain_trash(sl);
        vk_destroy_buffer_now(&sl->vb);
        vk_destroy_buffer_now(&sl->ib);
        vk_destroy_buffer_now(&sl->ub);
        vk_destroy_buffer_now(&sl->sb);
        if (sl->pool)     pvkDestroyDescriptorPool(s_vk.device, sl->pool, NULL);
        if (sl->fence)    pvkDestroyFence(s_vk.device, sl->fence, NULL);
        if (sl->cmd_pool) pvkDestroyCommandPool(s_vk.device, sl->cmd_pool, NULL);
    }
    memset(&s_eb, 0, sizeof s_eb);
    s_eb.on = -1;
}

static int vk_eb_active(void) { return vk_eb_on() == 1; }
static void vk_eb_recorded(void) { if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush(); }

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align)
{
    const VkDeviceSize at = (*head + align - 1u) / align * align;
    if (at + bytes > cap) return (VkDeviceSize)-1;
    *head = at + bytes;
    return at;
}

static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes)
{
    if (!vk_eb_active()) return -2;
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!bytes || bytes > VK_EB_SB_BYTES) return -2;
    vk_eb_end_rp();
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording) vk_eb_cmd();
    VkDeviceSize off = vk_eb_take(&sl->sb_head, VK_EB_SB_BYTES, bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_flush();
        sl = &s_eb.slots[s_eb.cur];
        if (!vk_eb_cmd()) return -1;
        off = vk_eb_take(&sl->sb_head, VK_EB_SB_BYTES, bytes, 16u);
        if (off == (VkDeviceSize)-1) return -2;
    }
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)sl->sb.ptr + off + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    VkCommandBuffer cb = vk_eb_cmd();
    if (!cb) return -1;
    vk_cmd_after_everything(cb);
    region->bufferOffset = off;
    pvkCmdCopyBufferToImage(cb, sl->sb.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, region);
    vk_barrier_image_on(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
    return 0;
}

static u8* vk_eng_color_target_write_begin(void* user, u32 surface, u32 x, u32 y,
                                           u32 w, u32 h, u32* out_stride)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM || !w || !h || x + w > o->w || y + h > o->h)
        return NULL;
    if (!vk_eb_active()) return NULL;
    const u32 stride = w * o->bpp;
    const VkDeviceSize bytes = (VkDeviceSize)stride * h;
    if (bytes > VK_EB_SB_BYTES) return NULL;
    vk_eb_end_rp();
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    if (!sl->recording && !vk_eb_cmd()) return NULL;
    VkDeviceSize off = vk_eb_take(&sl->sb_head, VK_EB_SB_BYTES, bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_flush();
        sl = &s_eb.slots[s_eb.cur];
        if (!vk_eb_cmd()) return NULL;
        off = vk_eb_take(&sl->sb_head, VK_EB_SB_BYTES, bytes, 16u);
        if (off == (VkDeviceSize)-1) return NULL;
    }
    s_eb.write_slot = s_eb.cur;
    s_eb.write_off  = off;
    s_eb.write_bytes = (u32)bytes;
    if (out_stride) *out_stride = stride;
    return (u8*)sl->sb.ptr + off;
}

static void vk_eng_color_target_write_commit(void* user, u32 surface, u32 x, u32 y,
                                             u32 w, u32 h, u32 stride)
{
    (void)user; (void)stride;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !s_eb.write_bytes) return;
    vk_eb_slot* sl = &s_eb.slots[s_eb.write_slot];
    VkCommandBuffer cb = vk_eb_cmd();
    if (!cb) { s_eb.write_bytes = 0; return; }
    vk_cmd_after_everything(cb);
    VkBufferImageCopy region = {
        .bufferOffset = s_eb.write_off,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 },
        .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyBufferToImage(cb, sl->sb.buf, o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    s_eb.write_bytes = 0;
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off);

static VkDescriptorSet vk_eng_write_descriptors(const vk_eng_pipe* P)
{
    const VkDescriptorSet set = P->use_split ? s_e2.split_set : s_g.set;
    return vk_eng_write_descriptors_to(P, set, s_g.ubo.buf, 0, s_g.ps_off);
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off)
{
    const int split = P->use_split;
    if (!set) return VK_NULL_HANDLE;
    const VkImageView dummy_cube = P->cube_mask ? vk_eng_dummy_cube_view() : VK_NULL_HANDLE;
    const VkImageView dummy_3d   = P->vol_mask  ? vk_eng_dummy_3d_view()   : VK_NULL_HANDLE;
    if (P->cube_mask && !dummy_cube) return VK_NULL_HANDLE;
    if (P->vol_mask  && !dummy_3d)   return VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi[2] = {
        { ubo, vs_off, s_e2.vs_bytes ? s_e2.vs_bytes : 16u },
        { ubo, ps_off, s_e2.ps_bytes ? s_e2.ps_bytes : 16u },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const int want = ((P->vol_mask >> u) & 1u) ? 2 : (((P->cube_mask >> u) & 1u) ? 1 : 0);
        VkImageView v = ((s_e2.tex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.tex[u], want)
                                                     : VK_NULL_HANDLE;
        VkSampler smp = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        VkImageView fb = (want == 2) ? dummy_3d : (want == 1) ? dummy_cube : s_vk.dummy.view;
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v ? v : fb, VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkDescriptorImageInfo vii[RSX_MAX_VERTEX_TEXTURES], vsi[RSX_MAX_VERTEX_TEXTURES];
    if (split) {
        for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++) {
            VkImageView v = ((s_e2.vtex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.vtex[u], 0)
                                                          : VK_NULL_HANDLE;
            VkSampler smp = v ? vk_eng_sampler(&s_e2.vsamp[u]) : s_vk.sampler;
            vii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, v ? v : s_vk.dummy.view, VK_IMAGE_LAYOUT_GENERAL };
            vsi[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        }
    }
    VkWriteDescriptorSet w[3 + RSX_MAX_TEXTURES + RSX_MAX_VERTEX_TEXTURES * 2];
    u32 n = 0;
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[1] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si };
    if (split) {
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[u] };
        for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + 16u + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &vii[u] };
        for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_VSAMPLER_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &vsi[u] };
    } else {
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
              .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, w, 0, NULL);
    return set;
}

/* Shared draw issuer: records into coalesced render pass inside active async
 * ring slot when `batched`, else synchronous fallback. */
static void vk_eng_emit_draw(const vk_eng_pipe* P, VkPipeline pipe, VkRenderPass rp,
                             VkFramebuffer fb, u32 w, u32 h, rsx_topology topology,
                             VkBuffer vbuf, VkDeviceSize voff, u32 vertex_count,
                             VkBuffer ibuf, VkDeviceSize ioff, u32 index_count,
                             VkDescriptorSet set, int batched)
{
    static const VkPrimitiveTopology kTopo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkCommandBuffer cb = batched ? vk_eb_cmd() : s_vk.cmd;
    if (!cb) return;

    if (batched) {
        if (s_eb.rp_open && s_eb.rp_fb == fb && s_eb.rp_handle == rp) {
            s_eb.coalesced_draws++;
        } else {
            vk_eb_end_rp();
            vk_cmd_after_everything(cb);
            VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                          .renderPass = rp, .framebuffer = fb,
                                          .renderArea = { { 0, 0 }, { w, h } } };
            pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            s_eb.rp_open = 1; s_eb.rp_fb = fb; s_eb.rp_handle = rp; s_eb.rp_w = w; s_eb.rp_h = h;
        }
    } else {
        for (u32 i = 0; i < P->rt_count; i++)
            vk_barrier_image(s_eobj[s_eng_bound.rt[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = { { 0, 0 }, { w, h } } };
        pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    }

    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    if (s_vk.dyn_topo_ok && pvkCmdSetPrimitiveTopology)
        pvkCmdSetPrimitiveTopology(cb, kTopo[(u32)topology - 1u]);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        vp.x = s_e2.vp[0]; vp.y = s_e2.vp[1]; vp.width = s_e2.vp[2]; vp.height = s_e2.vp[3];
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {
        u32 x0 = s_e2.sc[0] < w ? s_e2.sc[0] : w, y0 = s_e2.sc[1] < h ? s_e2.sc[1] : h;
        u32 x1 = s_e2.sc[0] + s_e2.sc[2], y1 = s_e2.sc[1] + s_e2.sc[3];
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    pvkCmdSetViewport(cb, 0, 1, &vp);
    pvkCmdSetScissor(cb, 0, 1, &sc);
    pvkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, s_e2.stencil_ref & 0xFFu);
    pvkCmdSetDepthBias(cb, s_e2.depth_bias_const, 0.0f, s_e2.depth_bias_slope);
    pvkCmdSetBlendConstants(cb, s_e2.blend_color);
    if (s_vk.depth_bounds_ok)
        pvkCmdSetDepthBounds(cb, s_e2.depth_bounds[0], s_e2.depth_bounds[1]);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             P->use_split ? s_e2.split_pipe_layout : s_g.pipe_layout,
                             0, 1, &set, 0, NULL);
    pvkCmdBindVertexBuffers(cb, 0, 1, &vbuf, &voff);
    if (index_count) {
        pvkCmdBindIndexBuffer(cb, ibuf, ioff, VK_INDEX_TYPE_UINT32);
        pvkCmdDrawIndexed(cb, index_count, 1, 0, 0, 0);
    } else {
        pvkCmdDraw(cb, vertex_count, 1, 0, 0);
    }
    if (!batched) {
        pvkCmdEndRenderPass(cb);
        vk_submit_and_wait();
        return;
    }
    s_eb.draws++;
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
}

static int vk_eng_alloc_batched_desc(const vk_eng_pipe* P, VkDescriptorSet* out_set)
{
    const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u;
    const u32 psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    for (int tries = 0; tries < 2; tries++) {
        vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
        if (!sl->recording && !vk_eb_cmd()) return 0;
        VkDeviceSize uh = sl->ub_head;
        VkDeviceSize uvs;
        int reuse_vs = (s_e2.vs_gen && s_e2.vs_gen == sl->last_vs_gen && vsb == sl->last_vs_bytes);
        if (reuse_vs) {
            uvs = sl->last_vs_off;
        } else {
            uvs = vk_eb_take(&uh, VK_EB_UB_BYTES, vsb, s_eb.ub_align);
        }
        const VkDeviceSize ups = (uvs == (VkDeviceSize)-1)
                               ? uvs : vk_eb_take(&uh, VK_EB_UB_BYTES, psb, s_eb.ub_align);
        if (ups != (VkDeviceSize)-1 && sl->sets < VK_EB_MAX_SETS) {
            VkDescriptorSetLayout lay = P->use_split ? s_e2.split_layout : s_g.set_layout;
            VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                .descriptorPool = sl->pool, .descriptorSetCount = 1,
                                                .pSetLayouts = &lay };
            VkDescriptorSet set = VK_NULL_HANDLE;
            if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) == VK_SUCCESS) {
                sl->sets++;
                sl->ub_head = uh;
                if (!reuse_vs) {
                    memcpy((u8*)sl->ub.ptr + uvs, vk_eng_ucpu(), vsb);
                    sl->last_vs_gen = s_e2.vs_gen;
                    sl->last_vs_off = uvs;
                    sl->last_vs_bytes = vsb;
                }
                memcpy((u8*)sl->ub.ptr + ups, vk_eng_ucpu() + s_g.ps_off, psb);
                if (!vk_eng_write_descriptors_to(P, set, sl->ub.buf, uvs, ups)) return 0;
                *out_set = set;
                return 1;
            }
        }
        if (tries || !s_eb_pending) return 0;
        vk_eng_flush();
    }
    return 0;
}

static int vk_eng_prepare_draw(rsx_topology topology, u32 stride,
                               vk_eng_pipe** out_P, VkPipeline* out_pipe,
                               VkRenderPass* out_rp, VkFramebuffer* out_fb,
                               u32* out_w, u32* out_h)
{
    if (!s_e2.pipeline || !stride) return 0;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return 0;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != P->stride) return 0;
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return 0;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return 0;
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return 0;
    if (rt0->fmt != P->rt_fmt) {
        if (!(s_e2.warned & 32u)) { VK_LOG("engine: draw into colour format %d with a pipeline built for %d skipped\n", (int)rt0->fmt, (int)P->rt_fmt); s_e2.warned |= 32u; }
        return 0;
    }
    const u32 w = rt0->w, h = rt0->h;
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    VkImageView dview = (zo && zo->w >= w && zo->h >= h) ? zo->im.view : vk_eng_scratch_depth(w, h);
    if (!dview) return 0;
    const u32 dkey = (zo && dview == zo->im.view) ? s_eng_bound.depth : 0xFFFFFFFFu;
    VkPipeline pipe = vk_eng_variant(P, (u32)topology - 1u);
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, n);
    VkFramebuffer fb = vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, w, h);
    if (!pipe || !rp || !fb) return 0;
    if (P->cube_mask && !vk_eng_dummy_cube_view()) return 0;
    if (P->vol_mask  && !vk_eng_dummy_3d_view())   return 0;
    *out_P = P; *out_pipe = pipe; *out_rp = rp; *out_fb = fb; *out_w = w; *out_h = h;
    return 1;
}

static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    if (!vertices || !vertex_count) return;
    vk_eng_pipe* P; VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb; u32 w, h;
    if (!vk_eng_prepare_draw(topology, stride, &P, &pipe, &rp, &fb, &w, &h)) return;

    const VkDeviceSize vbytes = (VkDeviceSize)vertex_count * stride;
    const VkDeviceSize ibytes = (indices && index_count) ? (VkDeviceSize)index_count * 4u : 0;
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int batched = vk_eb_on() && vbytes <= VK_EB_VB_BYTES && ibytes <= VK_EB_IB_BYTES;
    if (batched) {
        for (int tries = 0; tries < 2; tries++) {
            vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
            if (!sl->recording && !vk_eb_cmd()) { batched = 0; break; }
            VkDeviceSize vh = sl->vb_head, ih = sl->ib_head;
            voff = vk_eb_take(&vh, VK_EB_VB_BYTES, vbytes, 16u);
            ioff = ibytes ? vk_eb_take(&ih, VK_EB_IB_BYTES, ibytes, 16u) : 0;
            if (voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1) {
                sl->vb_head = vh; sl->ib_head = ih;
                if (vk_eng_alloc_batched_desc(P, &set)) {
                    /* Note: alloc_batched_desc may have flushed into the next slot;
                     * re-check active slot and copy VB/IB there if needed. */
                    if (sl != &s_eb.slots[s_eb.cur]) {
                        sl = &s_eb.slots[s_eb.cur];
                        voff = vk_eb_take(&sl->vb_head, VK_EB_VB_BYTES, vbytes, 16u);
                        ioff = ibytes ? vk_eb_take(&sl->ib_head, VK_EB_IB_BYTES, ibytes, 16u) : 0;
                    }
                    memcpy((u8*)sl->vb.ptr + voff, vertices, (size_t)vbytes);
                    if (ibytes) memcpy((u8*)sl->ib.ptr + ioff, indices, (size_t)ibytes);
                    vbuf = sl->vb.buf; ibuf = sl->ib.buf;
                    break;
                }
                set = VK_NULL_HANDLE;
                batched = 0;
                break;
            }
            if (tries || !s_eb_pending) { batched = 0; break; }
            vk_eng_flush();
        }
        if (batched && !set) batched = 0;
    }
    if (!batched) {
        vk_eng_wait_all();
        if (vk_ensure_vertex_buffer(vbytes)) return;
        memcpy(s_vk.vertices.ptr, vertices, (size_t)vbytes);
        if (ibytes) {
            if (vk_eng_ensure_indices(ibytes)) return;
            memcpy(s_e2.indices.ptr, indices, (size_t)ibytes);
        }
        vbuf = s_vk.vertices.buf; ibuf = s_e2.indices.buf; voff = ioff = 0;
        if (!vk_eng_ucpu()) return;
        const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
        memcpy(s_g.ubo.ptr, s_e2.ucpu, vsb);
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set) return;
        if (vk_begin()) return;
    }
    vk_eng_emit_draw(P, pipe, rp, fb, w, h, topology, vbuf, voff, vertex_count,
                     ibuf, ioff, ibytes ? index_count : 0, set, batched);
}

/* Zero-copy direct-to-staging ring draw (matches Metal draw_stage_begin/commit). */
static int vk_eng_draw_stage_begin(void* user, u32 vb_bytes, u32 ib_bytes,
                                   u8** out_vb, u32** out_ib,
                                   u32* out_vb_off, u32* out_ib_off)
{
    (void)user;
    if (!vk_eb_on() || !vb_bytes || vb_bytes > VK_EB_VB_BYTES || ib_bytes > VK_EB_IB_BYTES)
        return 0;
    for (int tries = 0; tries < 2; tries++) {
        vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
        if (!sl->recording && !vk_eb_cmd()) return 0;
        VkDeviceSize vh = sl->vb_head, ih = sl->ib_head;
        VkDeviceSize voff = vk_eb_take(&vh, VK_EB_VB_BYTES, vb_bytes, 16u);
        VkDeviceSize ioff = ib_bytes ? vk_eb_take(&ih, VK_EB_IB_BYTES, ib_bytes, 16u) : 0;
        /* Also ensure headroom for descriptors + UBO so commit never flushes the slot out from under us. */
        if (voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 &&
            sl->sets + 1u < VK_EB_MAX_SETS &&
            sl->ub_head + (u32)s_g.ubo.size + 512u <= VK_EB_UB_BYTES) {
            sl->vb_head = vh; sl->ib_head = ih;
            *out_vb = (u8*)sl->vb.ptr + voff;
            *out_vb_off = (u32)voff;
            if (out_ib) *out_ib = ib_bytes ? (u32*)((u8*)sl->ib.ptr + ioff) : NULL;
            if (out_ib_off) *out_ib_off = (u32)ioff;
            return 1;
        }
        if (tries || !s_eb_pending) return 0;
        vk_eng_flush();
    }
    return 0;
}

static void vk_eng_draw_stage_commit(void* user, rsx_topology topology,
                                     u32 vb_off, u32 vertex_count, u32 stride,
                                     u32 ib_off, u32 index_count)
{
    (void)user;
    if (!vertex_count) return;
    vk_eng_pipe* P; VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb; u32 w, h;
    if (!vk_eng_prepare_draw(topology, stride, &P, &pipe, &rp, &fb, &w, &h)) return;
    vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (!vk_eng_alloc_batched_desc(P, &set)) return;
    vk_eng_emit_draw(P, pipe, rp, fb, w, h, topology, sl->vb.buf, (VkDeviceSize)vb_off,
                     vertex_count, sl->ib.buf, (VkDeviceSize)ib_off, index_count, set, 1);
}

/* Upload a static GPU geometry buffer into sub-allocated DEVICE_LOCAL VRAM
 * (full GDDR6/GDDR6X bandwidth on NVIDIA RTX + zero extra VkDeviceMemory). */
static int vk_eng_upload_device_buf(vk_buffer* dst, const void* data, u32 bytes,
                                    VkBufferUsageFlags usage)
{
    if (vk_create_device_buffer(dst, bytes, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT))
        return -1;
    if (vk_eb_on() && bytes <= (VK_EB_SB_BYTES / 4u)) {
        vk_eb_end_rp();
        vk_eb_slot* sl = &s_eb.slots[s_eb.cur];
        VkDeviceSize off = vk_align_up(sl->sb_head, 16u);
        if (off + bytes > VK_EB_SB_BYTES) {
            vk_eng_flush();
            sl = &s_eb.slots[s_eb.cur];
            off = 0;
        }
        VkCommandBuffer cmd = vk_eb_cmd();
        if (cmd) {
            memcpy((u8*)sl->sb.ptr + off, data, bytes);
            sl->sb_head = off + bytes;
            VkBufferCopy cp = { .srcOffset = off, .dstOffset = 0, .size = bytes };
            pvkCmdCopyBuffer(cmd, sl->sb.buf, dst->buf, 1, &cp);
            VkMemoryBarrier mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT,
            };
            pvkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                                  0, 1, &mb, 0, NULL, 0, NULL);
            vk_eb_recorded();
            return 0;
        }
    }
    vk_eng_wait_all();
    vk_buffer st;
    memset(&st, 0, sizeof st);
    if (vk_create_host_buffer(&st, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
        vk_destroy_buffer_now(dst);
        return -1;
    }
    memcpy(st.ptr, data, bytes);
    if (!st.coherent) {
        VkMappedMemoryRange mr = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                                   .memory = st.mem, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkFlushMappedMemoryRanges(s_vk.device, 1, &mr);
    }
    int fail = vk_begin();
    if (!fail) {
        VkBufferCopy cp = { .srcOffset = 0, .dstOffset = 0, .size = bytes };
        pvkCmdCopyBuffer(s_vk.cmd, st.buf, dst->buf, 1, &cp);
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                              0, 1, &mb, 0, NULL, 0, NULL);
        fail = vk_submit_and_wait();
    }
    vk_destroy_buffer_now(&st);
    if (fail) {
        vk_destroy_buffer_now(dst);
        return -1;
    }
    return 0;
}

/* Persistent static GPU geometry buffers (track & car meshes in VRAM). */
static u32 vk_eng_geo_create(void* user, const void* vertices, u32 vb_bytes,
                             const u32* indices, u32 ib_bytes)
{
    (void)user;
    if (!vertices || !vb_bytes) return 0;
    u32 slot = VK_ENG_MAX_GEO;
    for (u32 i = 0; i < VK_ENG_MAX_GEO; i++) if (!s_egeo[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_GEO) return 0;
    vk_eng_geo* g = &s_egeo[slot];
    memset(g, 0, sizeof *g);
    g->vb.slab = -1;
    g->ib.slab = -1;
    if (vk_eng_upload_device_buf(&g->vb, vertices, vb_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
        return 0;
    g->vb_bytes = vb_bytes;
    if (indices && ib_bytes) {
        if (vk_eng_upload_device_buf(&g->ib, indices, ib_bytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) {
            vk_destroy_buffer(&g->vb);
            return 0;
        }
        g->ib_bytes = ib_bytes;
    }
    g->used = 1;
    return slot + 1u;
}

static void vk_eng_geo_release(void* user, u32 geo)
{
    (void)user;
    if (!geo || geo > VK_ENG_MAX_GEO || !s_egeo[geo - 1].used) return;
    vk_eng_geo* g = &s_egeo[geo - 1];
    vk_destroy_buffer(&g->vb);
    if (g->ib.buf) vk_destroy_buffer(&g->ib);
    memset(g, 0, sizeof *g);
}

static void vk_eng_draw_geo(void* user, rsx_topology topology, u32 geo,
                            u32 vertex_count, u32 stride, u32 index_count)
{
    (void)user;
    if (!geo || geo > VK_ENG_MAX_GEO || !s_egeo[geo - 1].used || !vertex_count) return;
    vk_eng_geo* g = &s_egeo[geo - 1];
    vk_eng_pipe* P; VkPipeline pipe; VkRenderPass rp; VkFramebuffer fb; u32 w, h;
    if (!vk_eng_prepare_draw(topology, stride, &P, &pipe, &rp, &fb, &w, &h)) return;
    VkDescriptorSet set = VK_NULL_HANDLE;
    int batched = vk_eb_on() && vk_eng_alloc_batched_desc(P, &set);
    if (!batched) {
        vk_eng_wait_all();
        if (!vk_eng_ucpu()) return;
        const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
        memcpy(s_g.ubo.ptr, s_e2.ucpu, vsb);
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set || vk_begin()) return;
    }
    vk_eng_emit_draw(P, pipe, rp, fb, w, h, topology, g->vb.buf, 0, vertex_count,
                     g->ib.buf, 0, (g->ib.buf && index_count) ? index_count : 0, set, batched);
}

static const rsx_draw_backend s_vk_engine_backend = {
    .user                       = NULL,
    .init                       = vk_eng_init,
    .shutdown                   = vk_eng_shutdown,
    .submit_and_wait            = vk_eng_submit_and_wait,
    .texture_create             = vk_eng_texture_create,
    .texture_upload             = vk_eng_texture_upload,
    .texture_release            = vk_eng_release,
    .texture_create_3d          = vk_eng_texture_create_3d,
    .texture_upload_3d          = vk_eng_texture_upload_3d,
    .color_target_create        = vk_eng_color_target_create,
    .color_target_release       = vk_eng_release,
    .color_target_write         = vk_eng_color_target_write,
    .color_target_write_begin   = vk_eng_color_target_write_begin,
    .color_target_write_commit  = vk_eng_color_target_write_commit,
    .surface_view               = vk_eng_surface_view,
    .depth_target_create        = vk_eng_depth_target_create,
    .depth_target_release       = vk_eng_release,
    .depth_snapshot             = vk_eng_depth_snapshot,
    .depth_readback             = vk_eng_depth_readback,
    .color_snapshot             = vk_eng_color_snapshot,
    .color_snapshot_rect        = vk_eng_color_snapshot_rect,
    .color_snapshot_region      = vk_eng_color_snapshot_region,
    .color_target_copy          = vk_eng_color_target_copy,
    .color_snapshot_mips        = vk_eng_color_snapshot_mips,
    .color_snapshot_cube        = vk_eng_color_snapshot_cube,
    .color_snapshot_cube_mips   = vk_eng_color_snapshot_cube_mips,
    .color_target_blit          = vk_eng_color_target_blit,
    .pipeline_create            = vk_eng_pipeline_create,
    .pipeline_release           = vk_eng_pipeline_release,
    .bind_targets               = vk_eng_bind_targets,
    .bind_pipeline              = vk_eng_bind_pipeline,
    .bind_vs_constants          = vk_eng_bind_vs_constants,
    .bind_vs_constants_gen      = vk_eng_bind_vs_constants_gen,
    .bind_ps_constants          = vk_eng_bind_ps_constants,
    .bind_textures              = vk_eng_bind_textures,
    .bind_vertex_textures       = vk_eng_bind_vertex_textures,
    .set_viewport               = vk_eng_set_viewport,
    .set_scissor                = vk_eng_set_scissor,
    .set_stencil_ref            = vk_eng_set_stencil_ref,
    .set_depth_bounds           = vk_eng_set_depth_bounds,
    .set_depth_bias             = vk_eng_set_depth_bias,
    .set_blend_color            = vk_eng_set_blend_color,
    .draw                       = vk_eng_draw,
    .clear_color                = vk_eng_clear_color,
    .clear_depth_stencil        = vk_eng_clear_depth_stencil,
    .clear_color_rect           = vk_eng_clear_color_rect,
    .clear_depth_stencil_rect   = vk_eng_clear_depth_stencil_rect,
    .present                    = vk_eng_present,
    .present_rect               = vk_eng_present_rect,
    .readback                   = vk_eng_readback,
    .readback_after_flush       = vk_eng_readback_after_flush,
    .geo_create                 = vk_eng_geo_create,
    .geo_release                = vk_eng_geo_release,
    .draw_geo                   = vk_eng_draw_geo,
    .draw_stage_begin           = vk_eng_draw_stage_begin,
    .draw_stage_commit          = vk_eng_draw_stage_commit,
    .texture_upload_ordered     = 1,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
static int vk_init_all(u32 width, u32 height, const char* title)
{
    vk_mutex_init(&s_vk.queue_mu);
    vk_mutex_init(&s_vk.present_mu);
    s_vk.width  = width  ? width  : 1280;
    s_vk.height = height ? height : 720;
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* Writing a full frame to disk on every present costs more than the
     * present itself and slows a title enough to change what it does; a
     * live title wants one now and then, not all of them. */
    { const char* e = getenv("PS3RECOMP_VK_DUMP_EVERY");
      s_vk.dump_every = (e && atoi(e) > 0) ? (u32)atoi(e) : 1; }

    vk_window_open(title);           /* Win32: windowed by default; POSIX: opt-in */
    if (vk_load_library()) return -1;

    /* Negotiate Vulkan 1.3 when the host loader supports it (NVIDIA RTX). */
    u32 loader_ver = VK_API_VERSION_1_0;
    if (pvkEnumerateInstanceVersion) {
        u32 v = VK_API_VERSION_1_0;
        if (pvkEnumerateInstanceVersion(&v) == VK_SUCCESS) loader_ver = v;
    }
#ifdef VK_API_VERSION_1_3
    const u32 req_api = (loader_ver >= VK_API_VERSION_1_3) ? VK_API_VERSION_1_3
                      : (loader_ver >= VK_API_VERSION_1_1) ? VK_API_VERSION_1_1
                      : VK_API_VERSION_1_0;
#else
    const u32 req_api = VK_API_VERSION_1_0;
#endif
    s_vk.api_version = req_api;

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "Gran Turismo 6",
                              .pEngineName = "ps3recomp RSX Vulkan",
                              .apiVersion = req_api };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    if (s_vk.windowed) {
        ci.enabledExtensionCount   = s_vk.inst_ext_count;
        ci.ppEnabledExtensionNames = s_vk.inst_exts;
    }
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else {
#ifdef _WIN32
            VkWin32SurfaceCreateInfoKHR sci = {
                .sType     = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                .hinstance = s_vk.hinst,
                .hwnd      = s_vk.hwnd,
            };
            VkResult sr = pvkCreateWin32SurfaceKHR(s_vk.instance, &sci, NULL, &s_vk.surface);
            if (sr != VK_SUCCESS) {
                char why[128];
                snprintf(why, sizeof why, "vkCreateWin32SurfaceKHR failed (VkResult %d)", (int)sr);
                vk_window_drop(why);
            }
#else
            if (!SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface)) {
                char why[256];
                snprintf(why, sizeof why, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
                vk_window_drop(why);
            }
#endif
        }
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = 1, .pQueuePriorities = &prio };
    const char* dev_exts[4];
    u32 dev_ext_n = 0;
    if (s_vk.windowed) dev_exts[dev_ext_n++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;

    /* Check Vulkan 1.3 core dynamic topology or VK_EXT_extended_dynamic_state. */
    VkPhysicalDeviceProperties dev_props;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &dev_props);
    int want_dyn_topo = 0;
    void* dev_pnext = NULL;
#ifdef VK_API_VERSION_1_3
    if (req_api >= VK_API_VERSION_1_3 && dev_props.apiVersion >= VK_API_VERSION_1_3) {
        want_dyn_topo = 1;
    }
#endif
#ifdef VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_feat = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
        .extendedDynamicState = VK_TRUE,
    };
    if (!want_dyn_topo &&
        vk_has_device_extension(s_vk.phys, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        dev_exts[dev_ext_n++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
        dev_pnext = &eds_feat;
        want_dyn_topo = 1;
    }
#endif

    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    /* The depth bounds test: a deferred renderer bounds its light pass to
     * the geometry and its sky to the far plane with it. */
    want.depthBounds = have.depthBounds;
    s_vk.depth_bounds_ok = have.depthBounds ? 1 : 0;
    /* Per-target colour mask and blend enable (MRT targets B..D). */
    want.independentBlend = have.independentBlend;
    s_vk.indep_blend_ok = have.independentBlend ? 1 : 0;
    /* Depth bias clamp & anisotropic filtering (NVIDIA RTX supports both). */
    want.depthBiasClamp = have.depthBiasClamp;
    s_vk.depth_bias_clamp_ok = have.depthBiasClamp ? 1 : 0;
    want.samplerAnisotropy = have.samplerAnisotropy;
    s_vk.aniso_ok = have.samplerAnisotropy ? 1 : 0;
    want.fillModeNonSolid = have.fillModeNonSolid;

    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .pNext = dev_pnext,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = dev_ext_n,
                               .ppEnabledExtensionNames = dev_ext_n ? dev_exts : NULL,
                               .pEnabledFeatures = &want };
    VK_CHECK(pvkCreateDevice(s_vk.phys, &dci, NULL, &s_vk.device), "vkCreateDevice");
    if (vk_load_device_functions()) return -1;
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);

    s_vk.dyn_topo_ok = (want_dyn_topo && pvkCmdSetPrimitiveTopology &&
                        !vk_env_on("PS3RECOMP_VK_NO_DYN_TOPO")) ? 1 : 0;
    VK_LOG("features: BC=%d depthBounds=%d indepBlend=%d aniso=%d(%.0fx) dynTopo=%d\n",
           s_vk.bc_ok, s_vk.depth_bounds_ok, s_vk.indep_blend_ok,
           s_vk.aniso_ok, (double)s_vk.max_aniso, s_vk.dyn_topo_ok);

    vk_pipeline_cache_init();

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFenceCreateInfo fci_sig = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                                  .flags = VK_FENCE_CREATE_SIGNALED_BIT };
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.fence), "vkCreateFence");
    /* The present's own (see vk_state). window_fence starts SIGNALED because
     * vk_present_window_src waits before reusing present_cmd rather than stalling
     * after vkQueueSubmit. */
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.present_pool), "vkCreateCommandPool");
    cai.commandPool = s_vk.present_pool;
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.present_cmd), "vkAllocateCommandBuffers");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.present_fence), "vkCreateFence");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci_sig, NULL, &s_vk.window_fence), "vkCreateFence");

    if (vk_pick_depth_format()) return -1;
    if (vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) return -1;
    if (vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)s_vk.width * s_vk.height * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing. */
    if (vk_begin()) return -1;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange dr = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sem_acquire) != VK_SUCCESS ||
            vk_create_swapchain())
            vk_window_drop("the swapchain could not be created");
    }
    return 0;
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        rsx_vulkan_backend_shutdown();
        return -1;
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows). */
    rsx_draw_engine_set_backend(&s_vk_engine_backend);
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(s_vk.width, s_vk.height) == 0)
        s_vk.eng_active = 1;
    else
        rsx_set_backend(&s_vulkan_backend);
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

void rsx_vulkan_backend_shutdown(void)
{
    rsx_vulkan_backend_present_finish();   /* a host that began one and quit */
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    rsx_draw_engine_set_backend(NULL);
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
#ifdef _WIN32
        const ULONGLONG end = GetTickCount64() + (ULONGLONG)(s_vk.hold_seconds * 1000.0);
        while (s_vk.windowed && GetTickCount64() < end) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();
        }
#else
        const Uint32 end = SDL_GetTicks() + (Uint32)(s_vk.hold_seconds * 1000.0);
        while (s_vk.windowed && !SDL_TICKS_PASSED(SDL_GetTicks(), end)) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
#endif
    }
#ifdef _WIN32
    if (s_vk.windowed || s_vk.hwnd) vk_window_drop(NULL);
#else
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
#endif
    if (s_vk.device) {
        vk_device_idle();
        vk_pipeline_cache_save();
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_cache)  pvkDestroyPipelineCache(s_vk.device, s_vk.pipe_cache, NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        if (s_vk.fence) pvkDestroyFence(s_vk.device, s_vk.fence, NULL);
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        if (s_vk.present_fence) pvkDestroyFence(s_vk.device, s_vk.present_fence, NULL);
        if (s_vk.window_fence)  pvkDestroyFence(s_vk.device, s_vk.window_fence, NULL);
        if (s_vk.present_pool)  pvkDestroyCommandPool(s_vk.device, s_vk.present_pool, NULL);
        vk_vram_pool_shutdown();
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
    if (s_vk.lib) {
#ifdef _WIN32
        FreeLibrary(s_vk.lib);
#else
        dlclose(s_vk.lib);
#endif
    }
    free(s_vk.cpu_verts);
    vk_mutex_destroy(&s_vk.queue_mu);
    vk_mutex_destroy(&s_vk.present_mu);
    memset(&s_vk, 0, sizeof s_vk);
}

int rsx_vulkan_backend_pump_messages(void)
{
    if (!s_vk.windowed) return 0;
#ifdef _WIN32
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            s_vk.win_quit = 1;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_vk.win_quit ? -1 : 0;
#else
    int quit = 0;
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) quit = 1;
        else if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE) quit = 1;
    }
    return quit ? -1 : 0;
#endif
}

void rsx_vulkan_backend_present(void)
{
    rsx_vulkan_backend_present_begin();
    rsx_vulkan_backend_present_finish();
}

void rsx_vulkan_backend_present_begin(void)
{
    if (!s_vk.device) return;
    s_vk.present_split = 1;
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    s_vk.present_split = 0;
}

void rsx_vulkan_backend_present_finish(void)
{
    if (!s_vk.device) return;
    vk_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    vk_mutex_unlock(&s_vk.present_mu);
}

void rsx_vulkan_note_unlock60(u32 hits)
{
    s_vk.unlock60_hits = hits;
}

u32 rsx_vulkan_backend_presented_center(void)
{
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_debug_color(void) { return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

int rsx_vulkan_backend_depth_bounds(void)
{
    return s_vk.eng_active && s_vk.depth_bounds_ok;
}
