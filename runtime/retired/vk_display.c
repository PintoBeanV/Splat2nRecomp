/* SPDX-License-Identifier: GPL-3.0-or-later
 * The game window and its Vulkan swapchain (game-agnostic). Milestone G1 of the graphics port: a Win32 window on its own
 * thread, a Vulkan 1.3 device (discrete GPU preferred), a swapchain that is cleared and presented on each
 * nvnQueuePresentTexture. Structure after OpenSmash-Ultimate/ssbu-recomp runtime/nvn_vk.c (GPL-3.0); written anew for
 * this runtime. The NVN draw back end (G2) will hand its window texture to vkdisp_present instead of the clear colour.
 *
 * Environment:
 *   SPLAT_HEADLESS=1     no window, no Vulkan (presents are paced only)
 *   SPLAT_SHOT=<n>       save presented frame n as logs\run\frame_<n>.bmp (SPLAT_SHOT_EVERY=<k>: also every k frames after)
 *   SPLAT_VK_DEVICE=<i>  take physical device i instead of the preferred one
 * Log lines go to gfx.log ("vk: ..."). Vulkan declarations: Khronos Vulkan-Headers (deps\Vulkan-Headers, see
 * tools\16_fetch_gfx_deps.ps1); the loader is the driver's vulkan-1.dll, loaded at run time. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "hostrt.h"
#include "vk_display.h"

#define VKF(X) \
    X(vkEnumerateInstanceExtensionProperties) X(vkCreateInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateWin32SurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkCreateDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkQueueSubmit) \
    X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdCopyImageToBuffer) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCreateFence) \
    X(vkWaitForFences) X(vkResetFences) X(vkCreateBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkBindBufferMemory) \
    X(vkMapMemory) X(vkEnumerateDeviceExtensionProperties)
#define X(n) static PFN_##n n;
VKF(X)
#undef X
static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;

static struct {
    HWND hwnd; HANDLE ready;
    int state;                                            /* 0 not started, 1 up, -1 unavailable (headless) */
    VkInstance instance; VkPhysicalDevice gpu; VkPhysicalDeviceProperties props; uint32_t family;
    VkDevice device; VkQueue queue; VkSurfaceKHR surface;
    VkSwapchainKHR swapchain; VkSurfaceFormatKHR format; VkPresentModeKHR mode; VkExtent2D extent;
    VkImage images[16]; uint32_t image_count;
    VkCommandPool pool; VkCommandBuffer cmd; VkSemaphore acquired[16], rendered[16]; uint32_t sem_i; VkFence fence;
    VkBuffer shot_buf; VkDeviceMemory shot_mem; void *shot_map; VkDeviceSize shot_size;
    long long frames; volatile LONG resized;
} V;

static void vk_fail(const char *what, VkResult r) {
    rt_warn("gfx", "vk: %s failed (VkResult %d): window off, presents are only paced", what, (int)r);
    V.state = -1;
}
#define VKTRY(call, what) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { vk_fail(what, r_); return 0; } } while (0)

/* ---------------------------------------------------------------- the window (own thread: message pump) */
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CLOSE: rt_log("gfx", "vk: window closed by the user"); report_and_exit(0); return 0;
    case WM_SIZE: InterlockedExchange(&V.resized, 1); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static DWORD WINAPI window_thread(void *arg) {
    (void)arg;
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(NULL); wc.lpszClassName = L"Splat2nRecomp";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassW(&wc);
    RECT r = {0, 0, 1280, 720};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    V.hwnd = CreateWindowW(L"Splat2nRecomp", L"Splat2nRecomp", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    SetEvent(V.ready);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}

/* ---------------------------------------------------------------- Vulkan */
static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(V.gpu, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return 0;
}
static int make_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    VKTRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.gpu, V.surface, &caps), "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    VkExtent2D e = caps.currentExtent;
    if (e.width == 0xffffffffu) { e.width = 1280; e.height = 720; }
    if (!e.width || !e.height) return 0;                  /* minimized: skip frames until it has a size */
    VkSwapchainKHR old = V.swapchain;
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = V.surface;
    ci.minImageCount = caps.minImageCount + 1 > 3 ? caps.minImageCount + 1 : 3;
    if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) ci.minImageCount = caps.maxImageCount;
    ci.imageFormat = V.format.format; ci.imageColorSpace = V.format.colorSpace; ci.imageExtent = e; ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR; ci.presentMode = V.mode; ci.clipped = VK_TRUE; ci.oldSwapchain = old;
    VKTRY(vkCreateSwapchainKHR(V.device, &ci, NULL, &V.swapchain), "vkCreateSwapchainKHR");
    if (old) { vkDeviceWaitIdle(V.device); vkDestroySwapchainKHR(V.device, old, NULL); }
    V.image_count = 16;
    VKTRY(vkGetSwapchainImagesKHR(V.device, V.swapchain, &V.image_count, V.images), "vkGetSwapchainImagesKHR");
    V.extent = e;
    rt_log("gfx", "vk: swapchain %ux%u, %u images, format %d, present mode %d", e.width, e.height, V.image_count, (int)V.format.format, (int)V.mode);
    return 1;
}
static int vk_init(void) {
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib) { rt_warn("gfx", "vk: vulkan-1.dll not found: no window"); V.state = -1; return 0; }
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)(void *)vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Splat2nRecomp"; app.pEngineName = "splatrt"; app.apiVersion = VK_API_VERSION_1_3;
    const char *iext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app; ici.enabledExtensionCount = 2; ici.ppEnabledExtensionNames = iext;
    VKTRY(vkCreateInstance(&ici, NULL, &V.instance), "vkCreateInstance");
#define X(n) if (!n) n = (PFN_##n)(void *)vkGetInstanceProcAddr(V.instance, #n);
    VKF(X)
#undef X
    VkPhysicalDevice gpus[8]; uint32_t ng = 8;
    VKTRY(vkEnumeratePhysicalDevices(V.instance, &ng, gpus), "vkEnumeratePhysicalDevices");
    if (!ng) { vk_fail("no Vulkan device", VK_ERROR_INITIALIZATION_FAILED); return 0; }
    int pick = 0;
    for (uint32_t i = 0; i < ng; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(gpus[i], &p);
        rt_log("gfx", "vk: device %u: %s (type %d, API %u.%u.%u)", i, p.deviceName, (int)p.deviceType,
               VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) pick = (int)i;
    }
    if (getenv("SPLAT_VK_DEVICE")) pick = atoi(getenv("SPLAT_VK_DEVICE")) % (int)ng;
    V.gpu = gpus[pick]; vkGetPhysicalDeviceProperties(V.gpu, &V.props);

    VkWin32SurfaceCreateInfoKHR sci = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    sci.hinstance = GetModuleHandleW(NULL); sci.hwnd = V.hwnd;
    VKTRY(vkCreateWin32SurfaceKHR(V.instance, &sci, NULL, &V.surface), "vkCreateWin32SurfaceKHR");
    VkQueueFamilyProperties qf[16]; uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(V.gpu, &nq, qf);
    V.family = ~0u;
    for (uint32_t i = 0; i < nq && V.family == ~0u; i++) {
        VkBool32 pres = 0; vkGetPhysicalDeviceSurfaceSupportKHR(V.gpu, i, V.surface, &pres);
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) V.family = i;
    }
    if (V.family == ~0u) { vk_fail("no graphics+present queue", VK_ERROR_INITIALIZATION_FAILED); return 0; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = V.family; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char *dext[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci; dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = dext;
    VKTRY(vkCreateDevice(V.gpu, &dci, NULL, &V.device), "vkCreateDevice");
    vkGetDeviceQueue(V.device, V.family, 0, &V.queue);

    VkSurfaceFormatKHR fmts[64]; uint32_t nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(V.gpu, V.surface, &nf, fmts);
    V.format = fmts[0];
    for (uint32_t i = 0; i < nf; i++) if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) { V.format = fmts[i]; break; }
    VkPresentModeKHR modes[8]; uint32_t nm = 8;
    vkGetPhysicalDeviceSurfacePresentModesKHR(V.gpu, V.surface, &nm, modes);
    V.mode = VK_PRESENT_MODE_FIFO_KHR;                    /* the pacing is ours (nvnQueuePresentTexture): prefer not to block twice */
    for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) V.mode = modes[i];
    if (V.mode == VK_PRESENT_MODE_FIFO_KHR) for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) V.mode = modes[i];
    if (!make_swapchain()) return V.state != -1;

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = V.family;
    VKTRY(vkCreateCommandPool(V.device, &pci, NULL, &V.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = V.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
    VKTRY(vkAllocateCommandBuffers(V.device, &cai, &V.cmd), "vkAllocateCommandBuffers");
    VkSemaphoreCreateInfo semi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (int i = 0; i < 16; i++) { vkCreateSemaphore(V.device, &semi, NULL, &V.acquired[i]); vkCreateSemaphore(V.device, &semi, NULL, &V.rendered[i]); }
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}; fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VKTRY(vkCreateFence(V.device, &fci, NULL, &V.fence), "vkCreateFence");
    rt_log("gfx", "vk: up on %s", V.props.deviceName);
    printf("Vulkan: %s\n", V.props.deviceName);
    return 1;
}

static void shot_write(long long n) {                    /* the mapped readback (B8G8R8A8 or R8G8B8A8) -> 32-bit BMP */
    char path[MAX_PATH]; snprintf(path, sizeof path, "logs\\run\\frame_%lld.bmp", n);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint32_t w = V.extent.width, h = V.extent.height, sz = w * h * 4;
    BITMAPFILEHEADER fh = {0x4d42, (DWORD)(sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) + sz), 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
    BITMAPINFOHEADER ih = {sizeof ih, (LONG)w, -(LONG)h, 1, 32, BI_RGB, sz, 0, 0, 0, 0};
    fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f);
    const uint8_t *p = V.shot_map;
    int rgba = V.format.format == VK_FORMAT_R8G8B8A8_UNORM || V.format.format == VK_FORMAT_R8G8B8A8_SRGB;
    uint8_t *row = malloc((size_t)w * 4);
    for (uint32_t y = 0; y < h; y++) {
        memcpy(row, p + (size_t)y * w * 4, (size_t)w * 4);
        if (rgba) for (uint32_t x = 0; x < w; x++) { uint8_t t = row[4 * x]; row[4 * x] = row[4 * x + 2]; row[4 * x + 2] = t; }
        fwrite(row, 1, (size_t)w * 4, f);
    }
    free(row); fclose(f);
    rt_log("gfx", "vk: saved %s", path);
}
static int shot_wanted(long long n) {
    static long long first = -2, every;
    if (first == -2) { const char *s = getenv("SPLAT_SHOT"); first = s ? atoll(s) : -1; every = getenv("SPLAT_SHOT_EVERY") ? atoll(getenv("SPLAT_SHOT_EVERY")) : 0; }
    return first >= 0 && (n == first || (every > 0 && n > first && (n - first) % every == 0));
}
static int shot_buffer(void) {
    VkDeviceSize need = (VkDeviceSize)V.extent.width * V.extent.height * 4;
    if (V.shot_buf && V.shot_size >= need) return 1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = need; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(V.device, &bi, NULL, &V.shot_buf)) return 0;
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(V.device, V.shot_buf, &mr);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size; ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (vkAllocateMemory(V.device, &ai, NULL, &V.shot_mem) || vkBindBufferMemory(V.device, V.shot_buf, V.shot_mem, 0) ||
        vkMapMemory(V.device, V.shot_mem, 0, need, 0, &V.shot_map)) return 0;
    V.shot_size = need;
    return 1;
}

static void barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = from; b.newLayout = to; b.srcAccessMask = src; b.dstAccessMask = dst;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(V.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void start(void) {
    if (V.state) return;
    const char *h = getenv("SPLAT_HEADLESS");
    if (h && h[0] == '1') { V.state = -1; return; }
    V.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    CloseHandle(CreateThread(NULL, 0, window_thread, NULL, 0, NULL));
    WaitForSingleObject(V.ready, 5000);
    V.state = V.hwnd && vk_init() ? 1 : -1;
}

/* One presented frame: called on the thread that calls nvnQueuePresentTexture (after the pacing). rgba = clear colour. */
void vkdisp_present(const float rgba[4]) {
    start();
    if (V.state != 1) return;
    if (InterlockedExchange(&V.resized, 0) && !make_swapchain()) return;
    vkWaitForFences(V.device, 1, &V.fence, VK_TRUE, UINT64_MAX);
    uint32_t si = V.sem_i++ % 16, idx;
    VkResult r = vkAcquireNextImageKHR(V.device, V.swapchain, 1000000000ull, V.acquired[si], VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { make_swapchain(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
    vkResetFences(V.device, 1, &V.fence);
    long long n = ++V.frames;
    int shot = shot_wanted(n) && shot_buffer();
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResetCommandBuffer(V.cmd, 0);
    vkBeginCommandBuffer(V.cmd, &bi);
    VkImage img = V.images[idx];
    barrier(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue cc; memcpy(cc.float32, rgba, 16);
    VkImageSubresourceRange rr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(V.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rr);
    if (shot) {
        barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy cp = {0};
        cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cp.imageSubresource.layerCount = 1;
        cp.imageExtent.width = V.extent.width; cp.imageExtent.height = V.extent.height; cp.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(V.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.shot_buf, 1, &cp);
        barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0);
    } else barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    vkEndCommandBuffer(V.cmd);
    VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    sub.waitSemaphoreCount = 1; sub.pWaitSemaphores = &V.acquired[si]; sub.pWaitDstStageMask = &ws;
    sub.commandBufferCount = 1; sub.pCommandBuffers = &V.cmd; sub.signalSemaphoreCount = 1; sub.pSignalSemaphores = &V.rendered[si];
    if (vkQueueSubmit(V.queue, 1, &sub, V.fence)) return;
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &V.rendered[si]; pi.swapchainCount = 1; pi.pSwapchains = &V.swapchain; pi.pImageIndices = &idx;
    r = vkQueuePresentKHR(V.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) InterlockedExchange(&V.resized, 1);
    if (shot) { vkWaitForFences(V.device, 1, &V.fence, VK_TRUE, UINT64_MAX); shot_write(n); }
}
HWND vkdisp_window(void) { return V.hwnd; }
