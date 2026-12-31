/* NVN on Vulkan, the drawing part (session 2; design: plan\phases\V1_vulkan.md). Included at the end of nvn_vk.c: it uses
 * that file's device (V), loader functions and error helpers. Render thread only.
 *
 * What is here: device features, a block allocator, the stream ring (guest memory -> one mapped buffer, at most one copy
 * of a range per batch), images and views made at first use from the front end's texture source, samplers, translated
 * stages -> SPIR-V (ssbu_glslang.dll, cached in ..\cache\vk\spv) -> pipelines made synchronously, state tracking with
 * dynamic state, dynamic rendering, clears, draws, buffer->texture and texture->texture copies, present by blit, the
 * screenshot of the window texture, fences. Anything else stops with its name (nvn_vk_missing).
 *
 * Debug: SSBU_VK_DEBUG=1 turns on the checks that stand in for the validation layer that is not installed (image used
 * after destroy, barrier inside a pass, a view of an image in an unexpected layout) and prints every new pipeline. */
#include <stdarg.h>
#include <math.h>
#include "tex_decode.h"
#include <intrin.h>                                   /* __rdtsc: SPLAT_SECLOG render split */
#include "nvn_rw.h"                                 /* SPLAT_SECLOG render split: g_rw (nvn_gl.c) */
static int have_targets_live(void);

#define VKD(X) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetDepthBias) \
    X(vkCmdSetBlendConstants) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetLineWidth) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) \
    X(vkCmdSetPrimitiveTopology) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
    X(vkCmdSetDepthBiasEnable) X(vkCmdSetPrimitiveRestartEnable) X(vkCmdSetRasterizerDiscardEnable) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) \
    X(vkCmdClearAttachments) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdClearDepthStencilImage) X(vkGetFenceStatus) \
    X(vkCreateComputePipelines) X(vkCmdDispatch) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkCreatePipelineCache) X(vkGetPipelineCacheData) X(vkDestroyPipelineCache) X(vkCmdCopyBuffer)
#define X(n) static PFN_##n n;
VKD(X)
#undef X
static PFN_vkCmdSetVertexInputEXT vkCmdSetVertexInputEXT;
static PFN_vkCmdBindVertexBuffers2 vkCmdBindVertexBuffers2;  /* MAC2 / V_novids: the strides of the bindings without dynamic vertex input */
static PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSetKHR;
/* 2026-12-16 (OVERLAP_DESIGN.md steps 0-1, SPLAT_OVERLAP_CHECK=1): time and count of the replay's work that touches guest
 * memory (what the capture phase will do), and the guard: any of it done while g_ov_phase == 2 (the record phase, from
 * step 2 on) is counted as a miss. nvn_vk_overlap line every 300 frames. Off: nothing is timed. */
enum { OVK_RING, OVK_BIG, OVK_TEX, OVK_CB, OVK_CBSYNC, OVK_UBOCHK, OVK_COPYBT, OVK_OPS, OVK_N };
static const char *const g_ov_name[OVK_N] = {"ring copies", "big buffers", "textures (vt_get2, incl. image work)", "compute buffers", "compute syncs (GPU waits)", "ubo checks", "buffer->texture copies", "guest ops (copy/update/clear/report)"};
static LONG64 g_ov_tk[OVK_N], g_ov_n[OVK_N], g_ov_miss[OVK_N]; static int g_ov_on = -1; static __declspec(thread) int g_ov_phase;
static int ov_on(void) { if (g_ov_on < 0) g_ov_on = getenv("SPLAT_OVERLAP_CHECK") && atoi(getenv("SPLAT_OVERLAP_CHECK")); return g_ov_on; }
#define OV_BEGIN() LONG64 ov_t0_ = ov_on() ? tk() : 0
#define OV_END(k) do { if (ov_t0_) { g_ov_tk[k] += tk() - ov_t0_; g_ov_n[k]++; if (g_ov_phase == 2) g_ov_miss[k]++; } } while (0)
static PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2;
static PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties;
static PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
static PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;
#define VKC(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) vk_fatal(#call, r_); } while (0)
static void ckpt_op(const char *what, uint64_t obj, int a, int b, int c);      /* PR #32, device loss report: a marker before a command that is not a draw */
#define CKPT_OP(what, obj, a, b, c) do { if (D.has_ckpt) ckpt_op(what, (uint64_t)(uintptr_t)(obj), (int)(a), (int)(b), (int)(c)); } while (0)

static struct {
    VkPhysicalDeviceFeatures2 f2; VkPhysicalDeviceVulkan11Features f11; VkPhysicalDeviceVulkan12Features f12; VkPhysicalDeviceVulkan13Features f13;
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids; VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc; VkPhysicalDeviceProvokingVertexFeaturesEXT pv;
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT iu8; VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT plr; VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vad;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl;
    VkPhysicalDeviceFaultFeaturesEXT fault;
    VkPhysicalDeviceMaintenance5FeaturesKHR m5; VkPhysicalDevicePipelineBinaryFeaturesKHR pbin; int has_m5, has_pbin;      /* test only (SPLAT_PBIN_BENCH) */
#ifdef VK_KHR_portability_subset
    VkPhysicalDevicePortabilitySubsetFeaturesKHR port; int has_port;
#endif
    const char *exts[24]; uint32_t next;
    int has_vids, has_cbc, has_pv, has_iu8, has_plr, has_vad, has_push, has_eds3, debug;
    int has_gpl, ext_gpl, ext_so, has_fault, has_ckpt;
    VkPhysicalDeviceMemoryProperties mp;
} D;
/* V_novids (2026-10-21): a GPU without VK_EXT_vertex_input_dynamic_state keeps its own pipeline list: its keys name a
 * vertex layout (nvk_vl_*), those of the other GPUs do not (the layout of pipes.bin and its keys are unchanged there).
 * macOS keeps the layout inside the key (MAC2) and its pipes.bin. */
#ifdef __APPLE__
#define VK_PIPES_NOVI "pipes.bin"
#define VK_VL_FILE "the keys themselves"
#else
#define VK_PIPES_NOVI "pipes_novi.bin"
#define VK_VL_FILE "vi_layouts.bin"
#endif
#define VK_PIPES_BIN (D.has_vids ? "pipes.bin" : VK_PIPES_NOVI)
static PFN_vkGetDeviceFaultInfoEXT vkGetDeviceFaultInfoEXT;
static PFN_vkCmdSetCheckpointNV vkCmdSetCheckpointNV;
static PFN_vkGetQueueCheckpointDataNV vkGetQueueCheckpointDataNV;
static void vkd_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); char fm[600]; vsnprintf(fm, sizeof fm, fmt, ap); va_end(ap); printf("nvn_vk: FATAL: %s\n", fm); fflush(stdout);
    { void rt_warn(const char *chan, const char *fmt, ...); rt_warn("gfx", "FATAL: %s", fm); }      /* 2026-12-09: in summary.log too; report_and_exit drains the stdout pipe (ExitProcess lost the line: an Octo mission "vanished" with exit code 6 and no message) */
    { void report_and_exit(int code); report_and_exit(6); }
}
#define DBG_ASSERT(c, ...) do { if (D.debug && !(c)) vkd_fail(__VA_ARGS__); } while (0)
/* Session 11: the pipeline-library mode. SSBU_VK_GPL wins (0 = whole pipelines, the path before session 9; 1 = a library per
 * stage pair, a measurement mode; 2 = a library per stage + preparation + barrier); without it VK_GPL_DEFAULT. */
#ifndef VK_GPL_DEFAULT
#define VK_GPL_DEFAULT 2                           /* Splat2nRecomp 2026-11-25: stage libraries (each stage compiled once, kept in the pipeline cache). Whole pipelines (SSBU_VK_GPL=0) were worse on amdvlk: not kept in the cache, compiled per render state, 7-60 s each */
#define VK_GPL_DEFAULT_SSBU 2                           /* session 11: on by default where the driver has the extension (validation run s11v3 and the first-run table of V1_vulkan.md "Session 11"); -DVK_GPL_DEFAULT=0 or SSBU_VK_GPL=0 for the old path */
#endif
static int vk_gpl_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("SSBU_VK_GPL");
        m = e && e[0] ? atoi(e) : VK_GPL_DEFAULT;
        if (!(e && e[0]) && GetFileAttributesA("cache/vk/no_stage_libraries.txt") != INVALID_FILE_ATTRIBUTES) {     /* nvn_vk_m4.c stagelib_ensure: the driver refused one */
            m = 0;
            printf("nvn_vk: ../cache/vk/no_stage_libraries.txt: this driver refused a stage library in an earlier run: whole pipelines\n");
        }
    }
    return m;
}

/* ---------------------------------------------------------------- device features */
static void vkd_device_info(VkDeviceCreateInfo *di, const VkExtensionProperties *dext, uint32_t ndext) {
    void **tail;
    vkGetPhysicalDeviceFeatures2 = vk_sym("vkGetPhysicalDeviceFeatures2");
    vkGetPhysicalDeviceFormatProperties = vk_sym("vkGetPhysicalDeviceFormatProperties");
    vkGetPhysicalDeviceMemoryProperties = vk_sym("vkGetPhysicalDeviceMemoryProperties");
    vkGetDeviceProcAddr = vk_sym("vkGetDeviceProcAddr");
    D.debug = getenv("SSBU_VK_DEBUG") && atoi(getenv("SSBU_VK_DEBUG"));
    D.f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; D.f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    D.f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES; D.f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    D.f2.pNext = &D.f11; D.f11.pNext = &D.f12; D.f12.pNext = &D.f13; tail = &D.f13.pNext;
    D.exts[D.next++] = "VK_KHR_swapchain";
#define EXT(flag, name, st, stype) if (has_name(dext, ndext, name)) { D.flag = 1; D.exts[D.next++] = name; D.st.sType = stype; *tail = &D.st; tail = &D.st.pNext; }
    /* V_novids, TEST ONLY: SSBU_VK_TEST bit 512 = the device is taken as one without VK_EXT_vertex_input_dynamic_state
     * (an RX 550 / Polaris case on a GPU that has it): the extension is not enabled, the vertex layout goes into the key */
    if (getenv("SSBU_VK_TEST") && (atoi(getenv("SSBU_VK_TEST")) & 512)) printf("nvn_vk: TEST (SSBU_VK_TEST bit 512): VK_EXT_vertex_input_dynamic_state taken as missing\n");
    else { EXT(has_vids, "VK_EXT_vertex_input_dynamic_state", vids, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT) }
    EXT(has_cbc, "VK_EXT_custom_border_color", cbc, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT)
    EXT(has_pv, "VK_EXT_provoking_vertex", pv, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT)
    EXT(has_iu8, "VK_EXT_index_type_uint8", iu8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT)
    EXT(has_plr, "VK_EXT_primitive_topology_list_restart", plr, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT)
    EXT(has_vad, "VK_EXT_vertex_attribute_divisor", vad, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT)
    if (!(getenv("SSBU_VK_EDS3") && !atoi(getenv("SSBU_VK_EDS3")))) { EXT(has_eds3, "VK_EXT_extended_dynamic_state3", eds3, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT) }
    /* session 9: graphics pipeline libraries (nvn_vk_m4.c "graphics pipeline libraries"): the stage pair is compiled at loading
     * without the pass formats, a draw only LINKS. SSBU_VK_GPL=1 turns it on (needs extended dynamic state 3 as well). */
    D.ext_gpl = has_name(dext, ndext, "VK_EXT_graphics_pipeline_library") && has_name(dext, ndext, "VK_KHR_pipeline_library"); D.ext_so = has_name(dext, ndext, "VK_EXT_shader_object");
    if (D.ext_gpl && vk_gpl_mode()) { D.exts[D.next++] = "VK_KHR_pipeline_library"; EXT(has_gpl, "VK_EXT_graphics_pipeline_library", gpl, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT) }
    /* PR #32: a lost device says what it knows (vkd_lost_report): the fault (costs nothing until a loss) and, with
     * SSBU_VK_CHECKPOINTS=1, the last commands the GPU started and finished (a marker before most commands) */
    EXT(has_fault, "VK_EXT_device_fault", fault, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT)
    if (getenv("SPLAT_PBIN_BENCH") || getenv("SPLAT_PBIN_LOAD")) {      /* 2026-12-22 TEST: pipeline binaries vs the pipeline cache (pbin_bench, nvn_vk_m4.c) */
        EXT(has_m5, "VK_KHR_maintenance5", m5, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR)
        EXT(has_pbin, "VK_KHR_pipeline_binary", pbin, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR) }
#ifdef VK_KHR_portability_subset
    /* macOS (MoltenVK): a device that lists VK_KHR_portability_subset must have it enabled; its features (all the
     * supported ones enabled, as for the others) say what Metal cannot do. MAC4: the drawing code respects them. */
    EXT(has_port, "VK_KHR_portability_subset", port, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR)
#endif
#undef EXT
    if (getenv("SSBU_VK_CHECKPOINTS") && atoi(getenv("SSBU_VK_CHECKPOINTS")) && has_name(dext, ndext, "VK_NV_device_diagnostic_checkpoints")) { D.has_ckpt = 1; D.exts[D.next++] = "VK_NV_device_diagnostic_checkpoints"; }
    if (has_name(dext, ndext, "VK_KHR_push_descriptor") && !(getenv("SSBU_VK_PUSH") && !atoi(getenv("SSBU_VK_PUSH")))) { D.has_push = 1; D.exts[D.next++] = "VK_KHR_push_descriptor"; }
    vkGetPhysicalDeviceFeatures2(V.gpu, &D.f2);                    /* every supported feature of these structures is enabled */
    D.has_fault = D.has_fault && D.fault.deviceFault; D.fault.deviceFaultVendorBinary = VK_FALSE;
    D.has_pbin = D.has_pbin && D.has_m5 && D.pbin.pipelineBinaries && D.m5.maintenance5;
    /* Splat2nRecomp (2026-11-27, perf): robust buffer / image access add a bounds check to every shader read (costly on AMD);
     * emulators leave them off. SSBU_VK_ROBUST=0 turns both off (the game's host sets the default). */
    if (getenv("SSBU_VK_ROBUST") && !atoi(getenv("SSBU_VK_ROBUST"))) {
        D.f2.features.robustBufferAccess = VK_FALSE; D.f13.robustImageAccess = VK_FALSE;
        printf("nvn_vk: robust buffer and image access OFF (SSBU_VK_ROBUST=0)\n");
    }
    D.has_vids = D.has_vids && D.vids.vertexInputDynamicState; D.has_cbc = D.has_cbc && D.cbc.customBorderColors && D.cbc.customBorderColorWithoutFormat;
    D.has_pv = D.has_pv && D.pv.provokingVertexLast; D.has_iu8 = D.has_iu8 && D.iu8.indexTypeUint8; D.has_plr = D.has_plr && D.plr.primitiveTopologyListRestart;
    /* session 4: blend / mask / polygon / multisample state out of the pipeline key, only when the GPU has ALL of these (else all stay in the key) */
    D.has_eds3 = D.has_eds3 && D.eds3.extendedDynamicState3ColorBlendEnable && D.eds3.extendedDynamicState3ColorBlendEquation && D.eds3.extendedDynamicState3ColorWriteMask && D.eds3.extendedDynamicState3PolygonMode &&
                 D.eds3.extendedDynamicState3AlphaToCoverageEnable && D.eds3.extendedDynamicState3SampleMask && (D.eds3.extendedDynamicState3DepthClampEnable || !D.f2.features.depthClamp);
    printf("nvn_vk: extended dynamic state 3 (blend enable / equation / write mask, polygon mode, alpha to coverage, sample mask, depth clamp dynamic = not in the pipeline key): %s\n", D.has_eds3 ? "yes" : "no");
    D.has_gpl = D.has_gpl && D.gpl.graphicsPipelineLibrary && D.has_eds3 && D.has_vids;
    printf("nvn_vk: driver support for pipelines without a hold: VK_EXT_graphics_pipeline_library %s, VK_EXT_shader_object %s, extended dynamic state 3 (all seven states) %s, vertex input dynamic state %s | pipeline libraries in use: %s\n",
           D.ext_gpl ? "yes" : "NO", D.ext_so ? "yes" : "NO", D.has_eds3 ? "yes" : "NO", D.has_vids ? "yes" : "NO", D.has_gpl ? "YES" : "no");
    /* session 11: ONE line that says which path draws and why */
    {   const char *e = getenv("SSBU_VK_GPL");
        int m = vk_gpl_mode();
        printf("nvn_vk_path: %s: %s (SSBU_VK_GPL %s; default %d; SSBU_VK_GPL=0 is the switch back to whole pipelines)\n",
               D.has_gpl && m >= 2 ? "STAGE LIBRARIES + preparation + loading barrier (a draw links, nothing is compiled in a fight)" : D.has_gpl ? "PAIR LIBRARIES (SSBU_VK_GPL=1, a measurement mode)" : "WHOLE PIPELINES (made by the workers from the list of earlier runs; a first use can hold a frame)",
               !m ? (e ? "turned off by SSBU_VK_GPL=0" : "off by default in this build") : D.has_gpl ? (e ? "asked for by SSBU_VK_GPL" : "the default: the driver has VK_EXT_graphics_pipeline_library, extended dynamic state 3 and dynamic vertex input") :
               !D.ext_gpl ? "the driver has NO VK_EXT_graphics_pipeline_library: fallen back" : "the driver lacks extended dynamic state 3 or dynamic vertex input: fallen back", e ? e : "not set", VK_GPL_DEFAULT);
    }
#ifdef VK_KHR_portability_subset
    if (D.has_port)
        printf("nvn_vk: portability subset (MoltenVK): triangle fans %d, image view swizzle %d, format reinterpretation %d, events %d, point polygons %d, separate stencil ref %d, "
               "constant alpha blend %d, sampler LOD bias %d, mutable comparison samplers %d, 2D views of 3D images %d, vertex access beyond stride %d\n",
               (int)D.port.triangleFans, (int)D.port.imageViewFormatSwizzle, (int)D.port.imageViewFormatReinterpretation, (int)D.port.events, (int)D.port.pointPolygons,
               (int)D.port.separateStencilMaskRef, (int)D.port.constantAlphaColorBlendFactors, (int)D.port.samplerMipLodBias, (int)D.port.mutableComparisonSamplers,
               (int)D.port.imageView2DOn3DImage, (int)D.port.vertexAttributeAccessBeyondStride);
#endif
    if (!D.f13.dynamicRendering || !D.f13.synchronization2) vkd_fail("the device lacks dynamicRendering / synchronization2");
    /* MAC2 / V_novids (2026-10-21): every platform now draws without the extension (an RX 550 / Polaris on AMD's Windows
     * driver lacks it): the vertex layout is part of the pipeline (nvk_vi_pipe), the strides stay dynamic */
    if (!D.has_vids) printf("nvn_vk: no VK_EXT_vertex_input_dynamic_state: the vertex layout is part of the pipeline key, strides dynamic; instance divisors above 1: %s; "
                            "the pipeline list of this GPU is ../cache/vk/" VK_PIPES_NOVI " (layouts in " VK_VL_FILE ")\n",
                            D.has_vad && D.vad.vertexAttributeInstanceRateDivisor ? "yes (VK_EXT_vertex_attribute_divisor)" : "NO (a draw with one stops the game)");
    if (!D.f2.features.textureCompressionBC) nvn_vk_missing("a GPU without BC texture compression");
    di->enabledExtensionCount = D.next; di->ppEnabledExtensionNames = D.exts; di->pNext = &D.f2;
    printf("nvn_vk: features: vertex input dynamic %d, custom border colour %d, provoking vertex last %d, 8-bit indices %d, list restart %d, ASTC %d, depth clamp %d, wide lines %d, robust buffers %d\n",
           D.has_vids, D.has_cbc, D.has_pv, D.has_iu8, D.has_plr, (int)D.f2.features.textureCompressionASTC_LDR, (int)D.f2.features.depthClamp, (int)D.f2.features.wideLines, (int)D.f2.features.robustBufferAccess);
}

/* ---------------------------------------------------------------- memory: 64 MB blocks per memory type and class, first fit */
typedef struct { int block; uint64_t off, size; void *map; VkDeviceMemory mem; } VMem;
typedef struct { VkDeviceMemory mem; uint64_t size; void *map; uint32_t type; int cls, nfree, used; struct { uint64_t off, size; } fr[512]; } VBlock;
static VBlock *g_blk[2048];
static int g_nblk;
static LONG64 g_mem_total, g_mem_leak;
static LONG64 g_cls_live[5], g_cls_n[5];        /* Splat2nRecomp: live bytes / allocations per class (0 images, 1 buffers, 2 host CBs, 3 device CBs, 4 large) */
static LONG64 g_fmt_bytes[256], g_fmt_n[256];     /* Splat2nRecomp: texture image bytes made per NVN format (never decremented) */
static int cls_ix(int cls) { return cls >= 100 ? 4 : cls < 0 || cls > 3 ? 1 : cls; }
static void vmem_report(void) {
    static const char *nm[5] = {"images", "buffers", "host cbufs", "device cbufs", "large (own block)"};
    LONG64 blk[5] = {0}; int nb[5] = {0};
    for (int b = 0; b < g_nblk; b++) if (g_blk[b]) { int c = cls_ix(g_blk[b]->cls); blk[c] += (LONG64)g_blk[b]->size; nb[c]++; }
    for (int c = 0; c < 5; c++) printf("nvn_vk_mem: %-18s %4d blocks %6lld MB, %7lld live allocations %6lld MB\n", nm[c], nb[c], (long long)(blk[c] >> 20), (long long)g_cls_n[c], (long long)(g_cls_live[c] >> 20));
    {   int top[6] = {-1, -1, -1, -1, -1, -1};
        for (int f = 0; f < 256; f++) for (int k = 0; k < 6; k++) if (top[k] < 0 || g_fmt_bytes[f] > g_fmt_bytes[top[k]]) { for (int j = 5; j > k; j--) top[j] = top[j - 1]; top[k] = f; break; }
        printf("nvn_vk_mem: texture images made by NVN format (MB, count):");
        for (int k = 0; k < 6; k++) if (top[k] >= 0 && g_fmt_bytes[top[k]]) printf(" 0x%x %lld MB (%lld)", top[k], (long long)(g_fmt_bytes[top[k]] >> 20), (long long)g_fmt_n[top[k]]);
        printf("\n"); }
    {   extern LONG64 g_bigk_hit_x, g_bigk_miss_x; extern uint64_t g_bigk_bytes_x;
        printf("nvn_vk_mem: total %lld MB, lost to full free lists %lld MB; big blocks reused %lld, newly allocated %lld, kept now %lld MB\n", (long long)(g_mem_total >> 20), (long long)(g_mem_leak >> 20),
               g_bigk_hit_x, g_bigk_miss_x, (long long)(g_bigk_bytes_x >> 20)); }
    fflush(stdout);
}
static int g_e035_blk = -1; static uint64_t g_e035_off, g_e035_size;      /* E035: the wall-ink table image's memory (overlap check) */
static void e035_overlap(const char *what, int b, uint64_t off, uint64_t size) {
    if (b != g_e035_blk || off >= g_e035_off + g_e035_size || off + size <= g_e035_off) return;
    static volatile LONG n; if (InterlockedIncrement(&n) > 40) return;
    printf("splat_e035m: %s block %d +0x%llx size 0x%llx OVERLAPS the wall table image (+0x%llx size 0x%llx)%c", what, b, (unsigned long long)off, (unsigned long long)size,
           (unsigned long long)g_e035_off, (unsigned long long)g_e035_size, 10); fflush(stdout);
}
/* 2026-12-12 (A06: a 4096x4096 render target made at its use spent 59 ms in vkAllocateMemory; every big image has a block
 * of its own, freed with the image, so each station load paid again): freed big blocks are kept, up to 256 MB, and given
 * to the next big image of the same memory type that fits (up to 1.5x its size). SPLAT_BIGKEEP_MB=0: off. */
typedef struct { VkDeviceMemory mem; uint64_t size; uint32_t type; void *map; } BigKept;
static BigKept g_bigk[16]; static int g_nbigk;
#define g_bigk_hit g_bigk_hit_x
#define g_bigk_miss g_bigk_miss_x
#define g_bigk_bytes g_bigk_bytes_x
LONG64 g_bigk_hit_x, g_bigk_miss_x; uint64_t g_bigk_bytes_x;
static int g_vm_loading = 1;                       /* the last frame was a loading frame (tex_ahead sets it): big blocks made then are not noted */
static void bh_note(uint32_t type, uint64_t size);
static uint64_t bigkeep_cap(void) { static int64_t c = -1; if (c < 0) { const char *e = getenv("SPLAT_BIGKEEP_MB"); c = (int64_t)(e ? atoi(e) : 256) << 20; } return (uint64_t)c; }
/* MTREC step 2: the capture (images made at a draw) and the record thread (temporary / block images) both allocate */
static SRWLOCK g_vm_lock = SRWLOCK_INIT;
#define VTL_LOCK() AcquireSRWLockExclusive(&g_vm_lock)
#define VTL_UNLOCK() ReleaseSRWLockExclusive(&g_vm_lock)
static VMem vmem_alloc_(VkMemoryRequirements rq, VkFlags want, int cls) {
    VMem m = {-1, 0, 0, NULL, NULL};
    uint32_t type = 32;
    for (uint32_t i = 0; i < D.mp.memoryTypeCount && type == 32; i++) if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & want) == want) type = i;
    if (type == 32) vkd_fail("no memory type for flags 0x%x (bits 0x%x)", (unsigned)want, (unsigned)rq.memoryTypeBits);
    uint64_t al = rq.alignment < 256 ? 256 : rq.alignment;
    for (int pass = 0; pass < 2; pass++) {
        for (int b = 0; b < g_nblk; b++) {
            VBlock *k = g_blk[b];
            if (!k || k->type != type || k->cls != cls) continue;
            for (int i = 0; i < k->nfree; i++) {
                uint64_t start = (k->fr[i].off + al - 1) / al * al, end = k->fr[i].off + k->fr[i].size;
                if (start + rq.size > end) continue;
                uint64_t head = start - k->fr[i].off, tail = end - (start + rq.size);
                if (head && tail) { if (k->nfree == 512) continue; memmove(&k->fr[i + 2], &k->fr[i + 1], sizeof k->fr[0] * (size_t)(k->nfree - i - 1)); k->nfree++; k->fr[i].size = head; k->fr[i + 1].off = start + rq.size; k->fr[i + 1].size = tail; }
                else if (head) k->fr[i].size = head;
                else if (tail) { k->fr[i].off = start + rq.size; k->fr[i].size = tail; }
                else { memmove(&k->fr[i], &k->fr[i + 1], sizeof k->fr[0] * (size_t)(k->nfree - i - 1)); k->nfree--; }
                m.block = b; m.off = start; m.size = rq.size; m.mem = k->mem; m.map = k->map ? (uint8_t *)k->map + start : NULL; k->used++;
                e035_overlap("allocation", b, start, rq.size);
                g_cls_live[cls_ix(k->cls)] += (LONG64)rq.size; g_cls_n[cls_ix(k->cls)]++;
                return m;
            }
        }
        if (pass) break;
        int b = 0;
        while (b < g_nblk && g_blk[b]) b++;
        if (b == 2048) vkd_fail("out of memory blocks");
        VBlock *k = calloc(1, sizeof *k);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        k->size = rq.size > (16u << 20) ? rq.size : (64u << 20); k->type = type; k->cls = rq.size > (16u << 20) ? 100 + b : cls;      /* large: a block of its own */
        ai.allocationSize = k->size; ai.memoryTypeIndex = type;
        int kept = -1;
        if (k->cls >= 100) { for (int q = 0; q < g_nbigk; q++) if (g_bigk[q].type == type && g_bigk[q].size >= rq.size && g_bigk[q].size <= rq.size + rq.size / 2 && (kept < 0 || g_bigk[q].size < g_bigk[kept].size)) kept = q;
                             if (kept >= 0) g_bigk_hit++; else g_bigk_miss++; }
        VkResult r = VK_SUCCESS;
        if (kept >= 0) { k->mem = g_bigk[kept].mem; k->size = ai.allocationSize = g_bigk[kept].size; k->map = g_bigk[kept].map; g_bigk_bytes -= k->size; g_bigk[kept] = g_bigk[--g_nbigk]; g_mem_total -= (LONG64)k->size; }
        else { r = vkAllocateMemory(V.device, &ai, NULL, &k->mem); if (r == VK_SUCCESS && k->cls >= 100 && !g_vm_loading) bh_note(type, k->size); }
        if (r != VK_SUCCESS) vmem_report();
        if (r != VK_SUCCESS) vkd_fail("vkAllocateMemory of %llu MB (type %u): %s; %lld MB allocated so far", (unsigned long long)(k->size >> 20), type, vk_result_name(r), (long long)(g_mem_total >> 20));
        if (kept < 0 && (D.mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) VKC(vkMapMemory(V.device, k->mem, 0, VK_WHOLE_SIZE, 0, &k->map));
        k->nfree = 1; k->fr[0].off = 0; k->fr[0].size = k->size;
        g_blk[b] = k; if (b == g_nblk) g_nblk++;
        g_mem_total += (LONG64)k->size;
        cls = k->cls;
    }
    vkd_fail("allocation of %llu bytes failed in a fresh block", (unsigned long long)rq.size);
    return m;
}
static VMem vmem_alloc(VkMemoryRequirements rq, VkFlags want, int cls) { VTL_LOCK(); VMem m = vmem_alloc_(rq, want, cls); VTL_UNLOCK(); return m; }
static void vmem_free_(VMem m);
static void vmem_free(VMem m) { VTL_LOCK(); vmem_free_(m); VTL_UNLOCK(); }
static void vmem_free_(VMem m) {
    if (m.block < 0) return;
    VBlock *k = g_blk[m.block];
    if (m.block == g_e035_blk && m.off == g_e035_off && m.size == g_e035_size) { printf("splat_e035m: the wall table image's memory is FREED%c", 10); g_e035_blk = -1; }
    else e035_overlap("free", m.block, m.off, m.size);
    for (int j = 0; j < k->nfree; j++) if (m.off < k->fr[j].off + k->fr[j].size && m.off + m.size > k->fr[j].off) {      /* E035: a range freed twice is later given to two owners */
        static volatile LONG nd; if (InterlockedIncrement(&nd) <= 20) { printf("splat_vmem: DOUBLE FREE block %d +0x%llx size 0x%llx (already free: +0x%llx size 0x%llx)%c", m.block, (unsigned long long)m.off, (unsigned long long)m.size,
            (unsigned long long)k->fr[j].off, (unsigned long long)k->fr[j].size, 10); fflush(stdout); }
        return; }
    g_cls_live[cls_ix(k->cls)] -= (LONG64)m.size; g_cls_n[cls_ix(k->cls)]--;
    if (--k->used == 0 && k->cls >= 100) {
        if (g_nbigk < 16 && g_bigk_bytes + k->size <= bigkeep_cap()) { BigKept *bk = &g_bigk[g_nbigk++]; bk->mem = k->mem; bk->size = k->size; bk->type = k->type; bk->map = k->map; g_bigk_bytes += k->size; }      /* kept: still counted in g_mem_total */
        else { vkFreeMemory(V.device, k->mem, NULL); g_mem_total -= (LONG64)k->size; }
        free(k); g_blk[m.block] = NULL; return; }
    int i = 0;
    while (i < k->nfree && k->fr[i].off < m.off) i++;
    if (i > 0 && k->fr[i - 1].off + k->fr[i - 1].size == m.off) { k->fr[i - 1].size += m.size; if (i < k->nfree && k->fr[i].off == m.off + m.size) { k->fr[i - 1].size += k->fr[i].size; memmove(&k->fr[i], &k->fr[i + 1], sizeof k->fr[0] * (size_t)(k->nfree - i - 1)); k->nfree--; } return; }
    if (i < k->nfree && k->fr[i].off == m.off + m.size) { k->fr[i].off = m.off; k->fr[i].size += m.size; return; }
    if (k->nfree == 512) { g_mem_leak += (LONG64)m.size; return; }
    memmove(&k->fr[i + 1], &k->fr[i], sizeof k->fr[0] * (size_t)(k->nfree - i)); k->nfree++;
    k->fr[i].off = m.off; k->fr[i].size = m.size;
}
static VkBuffer vbuf_new(uint64_t size, VkFlags usage, VMem *mem) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    VkBuffer b;
    VkMemoryRequirements rq;
    bi.size = size; bi.usage = usage; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VKC(vkCreateBuffer(V.device, &bi, NULL, &b));
    vkGetBufferMemoryRequirements(V.device, b, &rq);
    VkFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    {   /* Round "four players" (P3): SSBU_VK_BUFMEM (default 1, 0 = off) puts the buffers the GPU reads vertices
         * from (the stream ring) into a memory type that is DEVICE_LOCAL as well as host visible, when the device has one
         * whose heap is at least 2 GB (the whole video memory mapped; a 256 MB window is not enough for the ring). Without
         * it the first host-visible type is taken, which on a discrete GPU is system memory the GPU reads over the bus at
         * every draw. Nothing but 4-byte words per compute dispatch is read back from the ring by the CPU. */
        static int mode = -1;
        if (mode < 0) { const char *e = getenv("SSBU_VK_BUFMEM"); mode = e ? atoi(e) : 1; }      /* default 1 since run p15t_ica_bufmem / ica_final (state hash identical, 0 flashes, GPU 12.5 -> 9.7 ms); =0: as before */
        if (mode == 1 && (usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
            VkFlags dl = want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++)
                if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & dl) == dl && D.mp.memoryHeaps[D.mp.memoryTypes[i].heapIndex].size >= (2ull << 30)) {
                    want = dl;
                    printf("nvn_vk: SSBU_VK_BUFMEM=1: a %llu MB buffer (usage 0x%x) in memory type %u (device local + host visible, heap %llu MB)\n", (unsigned long long)(size >> 20), (unsigned)usage, i,
                           (unsigned long long)(D.mp.memoryHeaps[D.mp.memoryTypes[i].heapIndex].size >> 20));
                    break;
                }
            if (want != dl) printf("nvn_vk: SSBU_VK_BUFMEM=1: no device-local host-visible memory type with a heap of 2 GB: a %llu MB buffer stays in system memory\n", (unsigned long long)(size >> 20));
        }
    }
    {   /* 2026-12-02 (mission 2 at 40 fps): a buffer only copied INTO by the GPU (usage TRANSFER_DST alone = read back by the
         * CPU, e.g. wb_record's linear render-target write-backs) goes into HOST_CACHED memory when the device has a cached +
         * coherent type: the CPU read of uncached memory was 43 % of the render thread (memcpy in wb_collect_slot).
         * SPLAT_RB_CACHED=0: as before. */
        static int rbc = -1;
        if (rbc < 0) { const char *e = getenv("SPLAT_RB_CACHED"); rbc = e ? atoi(e) : 1; }
        VkFlags cw = want | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        if (rbc && usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT)
            for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++)
                if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & cw) == cw) { want = cw; break; }
    }
    *mem = vmem_alloc(rq, want, 1);
    VKC(vkBindBufferMemory(V.device, b, mem->mem, mem->off));
    return b;
}

/* ---------------------------------------------------------------- command buffers in flight */
#define NSLOT 8
typedef struct { VkCommandBuffer cmd; VkFence fence; VkDescriptorPool pool[16]; int npool, ipool, pending; uint64_t serial; LONG64 ts_frame; } Slot;
typedef struct VTex VTex;
/* MTREC step 1 (2026-12-17): the NVN state block, one copy per walking thread: RN is the calling thread's copy (the render
 * thread and every other thread: g_rn_main; the record thread: g_rn_rec). Was part of R. */
typedef struct {
    /* NVN state as left by the commands executed so far */
    TexPool *tpool; SamplerPool *spool;
    Prog *prog[6];
    Range ubo[6][16], ssbo[6][32], vbuf[32];
    uint64_t nvn_tex[6][32], c2[6][112];
    uint32_t tex_int[6], tex_sint[6];
    uint32_t vattr[32]; int nattr;
    struct { uint32_t stride, divisor; } vstream[32];
    uint64_t ds; uint32_t chanmask, sample_mask;
    int sref[2], svmask[2], swmask[2];
    float alpha_ref; int alpha_func;
    uint8_t blend[8][8], blend_on, logic, poly[4], ms[24];
    float viewport[4], drange[2], blendc[4], point_size, line_width, polyoff[3];
    int scissor[4], have_viewport, have_scissor, rast_discard, depth_clamp, restart, render_off;
    int ncol; TargetRef col[8], depth; int have_targets;
    int64_t row_stride, image_stride;
} RNState;
static RNState g_rn_main, g_rn_rec;
static __declspec(thread) RNState *t_rn = &g_rn_main;
#define RN (*t_rn)
static struct {
    Slot slot[NSLOT]; int cur, recording; uint64_t serial, done;      /* serial: number of the last submission; done: every submission up to here has finished */
    VkCommandBuffer cmd;
    /* stream ring */
    VkBuffer ring; VMem ring_mem; uint64_t ring_pos, ring_size; uint32_t gen;
    struct { uint64_t addr, size, off; uint32_t gen; } acache[8192];
    VkBuffer zero; VMem zero_mem;
    /* pass */
    int in_pass, pass_w, pass_h;
    int pass_rs; float pass_sx, pass_sy;           /* track O: the pass draws into scaled images (pass_w, pass_h are the images'; sx, sy = image / game) */
    int dyn_dirty, vi_dirty, dyn3_dirty, dyn3_samples;      /* dyn3: the extended-dynamic-state-3 group (blend, masks, polygon mode, multisample) */
    void *pipe_bound;
    LONG64 frame_draws, frame_skipped, frame_clears, pipelines, modules, uploads, upload_bytes, images, images_live, views, ring_wraps, feedback, flushes, sets;
    LONG64 sets_reused, tset_collisions, dummy_kind;
    LONG64 dispatches, cb_bytes, cb_syncs, cb_draws, cb_made, cb_waits, cb_wait_ticks, cb_guest_words, cb_conflict_words, readbacks;
} R;

static void blk_flush(void);      /* E022: block images of this pass -> their compressed textures */
/* Splat2nRecomp 2026-11-28, E031 (squid cannot sink into ink): REAL samples-passed counters (NVN counter type 1). Splatoon
 * checks whose ink a character stands on with pixel counts (one test for ally ink, one for enemy ink: yuzu progress report
 * Aug 2023); the old fake (+0x10000 per report) made both tests pass. Every run of draws between two counter events gets
 * an occlusion query; the reports and resets are kept per command buffer in order and resolved when its fence has
 * signalled (oq_collect_upto: the game's fence wait, or the slot's reuse): running total += each query, a report writes
 * {total, timestamp} to its guest address, a reset sets the total to 0. SPLAT_REAL_COUNTERS=0: the old fake. */
#define OQ_MAX 2048
#define OQ_EV 8192
typedef struct { uint8_t kind; uint16_t q; uint64_t addr, ts; } OqEv;      /* kind 0 query, 1 report, 2 reset */
static int g_oq_on = -1, g_oq_active;              /* g_oq_active: 1 + the query open in the current command buffer */
static VkQueryPool g_oq_pool;
static struct { int nq, nev, collected; OqEv ev[OQ_EV]; } g_oq[NSLOT];
static uint64_t g_oq_total;
static LONG64 g_oq_nq, g_oq_nrep, g_oq_overflow, g_oq_nonzero;
static void oq_end(void) { if (g_oq_active) { vkCmdEndQuery(R.cmd, g_oq_pool, (uint32_t)R.cur * OQ_MAX + (uint32_t)(g_oq_active - 1)); g_oq_active = 0; } }
static void oq_draw(void) {                        /* after draw_prepare (inside a pass): the draw is counted */
    if (g_oq_on <= 0 || g_oq_active || !R.in_pass || !R.recording) return;
    int si = R.cur;
    if (g_oq[si].nq >= OQ_MAX || g_oq[si].nev >= OQ_EV) { g_oq_overflow++; return; }
    int q = g_oq[si].nq++;
    vkCmdBeginQuery(R.cmd, g_oq_pool, (uint32_t)si * OQ_MAX + (uint32_t)q, D.f2.features.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    OqEv *e = &g_oq[si].ev[g_oq[si].nev++]; e->kind = 0; e->q = (uint16_t)q; e->addr = 0; e->ts = 0;
    g_oq_active = q + 1; g_oq_nq++;
}
static int oq_event(int kind, uint64_t addr, uint64_t ts) {      /* 0 = not taken (the caller writes at once) */
    if (g_oq_on <= 0 || !R.recording) return 0;
    int si = R.cur;
    if (g_oq[si].nev >= OQ_EV) { g_oq_overflow++; return 0; }
    oq_end();
    OqEv *e = &g_oq[si].ev[g_oq[si].nev++]; e->kind = (uint8_t)kind; e->q = 0; e->addr = addr; e->ts = ts;
    return 1;
}
static void dsh_reset(void);                       /* the dynamic-state shadow (set_dynamic_state) */
static void wb_record(void); static void wb_collect_slot(int si);      /* E026: linear render targets written back to guest memory */
static Tex *g_wb_tgt[8]; static int g_wb_ntgt, g_wb_on = -1; static LONG64 g_wb_n, g_wb_bytes, g_wb_skip;
static int g_wb_split; static LONG64 g_wb_splits;      /* E055 (SPLAT_SYNC_LAG bit 32): a pass with write-backs ended: submit before the next pass */
int nvn_sync_lag_bits(void);
static int wb_bl_on(void);      /* E059: small block-linear targets (SPLAT_RTWB_BL=1) */
static int wb_on(void) { if (g_wb_on < 0) { const char *e = getenv("SPLAT_RTWB"); g_wb_on = !(e && !atoi(e)); } return g_wb_on; }
/* 2026-12-16 (Hero perf, SPLAT_PASSWHY=1): which call site ends small passes (w*h <= 16384), every 600 frames */
static LONG64 g_pw_line[8192]; static int g_pw_on = -1;
static void pass_end_(int line);
/* MTREC step 2: the capture thread must not record while the record thread walks a segment: such a call first waits
 * until the record thread has recorded every op published so far (it then waits for more), and is counted with its line */
static __declspec(thread) int t_cap_live;
static void mt_catchup(int line);
#define MT_GUARD() do { if (t_cap_live) mt_catchup(__LINE__); } while (0)
#define pass_end() pass_end_(__LINE__)
static void pass_end_(int line) { if (t_cap_live) mt_catchup(line); if (R.in_pass) { if (g_pw_on < 0) g_pw_on = getenv("SPLAT_PASSWHY") != NULL; if (g_pw_on && R.pass_w * R.pass_h <= 16384 && line < 8192) g_pw_line[line]++; oq_end(); vkCmdEndRendering(R.cmd); R.in_pass = 0; CKPT_OP("pass end (w, h)", 0, R.pass_w, R.pass_h, 0); blk_flush(); wb_record(); } }
static LONG64 g_tm[12];                          /* ticks: 0 wait for a submission, 1 copy-back, 2 dispatch, 3 batch replay, 4 present, 5 pipelines, 6 modules, 7 copy-back wait at batch start, 8 draw preparation */
static LONG64 tk(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static double tkf_uc(void) { static double f; if (!f) { LARGE_INTEGER q; QueryPerformanceFrequency(&q); f = (double)q.QuadPart; } return f; }
const char *nvn_label_get(uint64_t obj);       /* nvn_gl.c (the SPLAT_UNCOMPLOG line) */
/* Session 5, SSBU_VK_GPUTIME=1: two timestamp queries per command buffer (written at its first and after its last command),
 * read when the buffer has finished; "nvn_vk_gpu:" line every 300 frames. The span of a buffer includes the time the GPU
 * gave to other processes while it ran. */
static int g_ts_on = -1;
static VkQueryPool g_ts_pool;
static double g_ts_ns;
static LONG64 g_ts_n;
/* Session 9: the same per FRAME (the frame a buffer was recorded for), with the time between two presents and whether the frame
 * was a battle frame (compute dispatches and more than 120 draws): median / p99 of the battle frames at exit ("nvn_vk_gpu_fight:"). */
#define FRSTAT_N 40000
static float g_fr_gpu[FRSTAT_N], g_fr_wall[FRSTAT_N];
static uint8_t g_fr_fight[FRSTAT_N];
static LONG64 g_cur_frame, g_battle_frames;
/* Round 16 (P3 section 15), all test / switch code:
 * SSBU_VK_PASSTIME=1 (with SSBU_VK_GPUTIME=1): a timestamp at the start of every pass (and of every run of compute
 *   dispatches, and of the present blit); the time to the next mark of the same command buffer is that segment's GPU time.
 *   Summed per kind of pass over the frames with fighters: "nvn_vk_pass:" lines at exit.
 * SSBU_VK_SPLIT=<n>: the command buffer is given to the GPU at the first pass change after n draws instead of once per
 *   batch (the whole frame), so the GPU works on the frame's first passes while the render thread still records the rest.
 *   0 = one submission per batch as before. Default 150 since 2026-12-12 (needs the descriptor arenas, SPLAT_SET_ARENA).
 * "nvn_vk_timeline:" line (every 300 frames, frames with fighters): when, after the start of the batch replay, the first
 *   and the last submission of the frame were made, when the present job began, and the game's waits for a fence. */
#define PT_MAX 96
#define PT_KINDS 64
typedef struct { int w, h, ncol, cf, depth, win, what; } PtKind;      /* what: 0 pass, 1 compute dispatches, 2 present blit */
static int g_pt_on = -1, g_pt_nkind, g_split = -1;
static VkQueryPool g_pt_pool;
static PtKind g_pt_kind[PT_KINDS];
static double g_pt_ns[PT_KINDS];
static LONG64 g_pt_cnt[PT_KINDS], g_pt_draws[PT_KINDS], g_pt_frames, g_cmd_draws, g_splits;
static struct { int n, fight, last_what; uint8_t kind[PT_MAX]; LONG64 d0; } g_pt_slot[NSLOT];
/* Round 16, the owner's "something in our shaders": every frame with fighters in which a pipeline (a program pair in a
 * pass signature) is drawn for the FIRST time is counted with what that cost; SSBU_VK_FIRSTLOG=1 prints a line per such
 * frame ("nvn_vk_first:"); the sums are printed at exit in any case. linked = made at this draw by a link of ready stage
 * libraries; made = compiled at the draw or waited for; newsig = the pass signature (render-target formats) was new. */
static LONG64 g_fu_fr_n, g_fu_fr_linked, g_fu_fr_made, g_fu_fr_tk, g_fu_fr_newsig;
static LONG64 g_fu_frames, g_fu_total, g_fu_linked, g_fu_made, g_fu_newsig, g_fu_tk, g_fu_slow, g_fu_fight_frames, g_fu_fight_slow, g_fu_slow_tex;
#define VK_SPLIT_DEFAULT 150      /* 2026-12-12: on (Octo station 40.5 -> 52.9 fps with the descriptor arenas; Hero mission + Plaza unchanged) */
static LONG64 g_tl_t0, g_tl_first, g_tl_last, g_tl_sum[8], g_tl_n;      /* sums: 0 first submission, 1 last submission, 2 present job, 3 fence waits (count), 4 fence wait ticks, 5 end of a fence wait after the batch start */
static void oq_collect_upto(uint64_t serial) {   /* the fence of every submitted buffer up to serial has signalled */
    if (g_oq_on <= 0) return;
    for (;;) {
        int best = -1;
        for (int i = 0; i < NSLOT; i++)
            if (R.slot[i].pending && !g_oq[i].collected && R.slot[i].serial <= serial && (best < 0 || R.slot[i].serial < R.slot[best].serial)) best = i;
        if (best < 0) return;
        static uint64_t res[OQ_MAX];
        int n = g_oq[best].nq;
        if (n && vkGetQueryPoolResults(V.device, g_oq_pool, (uint32_t)best * OQ_MAX, (uint32_t)n, sizeof res[0] * (size_t)n, res, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
            memset(res, 0, sizeof res[0] * (size_t)n);
        for (int k = 0; k < g_oq[best].nev; k++) {
            OqEv *e = &g_oq[best].ev[k];
            if (e->kind == 0) { g_oq_total += res[e->q]; if (res[e->q]) g_oq_nonzero++; }
            else if (e->kind == 2) g_oq_total = 0;
            else { uint64_t d[2] = {g_oq_total, e->ts}; memcpy(P(e->addr), d, 16); g_oq_nrep++; }
        }
        g_oq[best].collected = 1;
    }
}
/* perf (2026-11-28): the fence waits of the render thread by the line that asked (printed with the nvn_vk_perf line) */
static struct { int line; LONG64 tk, n; } g_sw[24]; static int g_sw_n;
static void sw_note(int line, LONG64 d) {
    int i = 0; for (; i < g_sw_n && g_sw[i].line != line; i++) {}
    if (i == g_sw_n) { if (g_sw_n >= 24) return; g_sw[g_sw_n].line = line; g_sw[g_sw_n].tk = g_sw[g_sw_n].n = 0; g_sw_n++; }
    g_sw[i].tk += d; g_sw[i].n++;
}
static void slot_wait_(Slot *s, int line) {
    if (!s->pending) return;
    LONG64 t0 = tk();
    VkResult r = vkWaitForFences(V.device, 1, &s->fence, VK_TRUE, 20000000000ull);
    if (r == VK_SUCCESS) wb_collect_slot((int)(s - R.slot));
    g_tm[0] += tk() - t0; g_rw[RW_FENCE] += tk() - t0; sw_note(line, tk() - t0);
    if (r != VK_SUCCESS) vkd_fail("a submitted command buffer did not finish within 20 s (%s): the GPU is stuck or the device is lost", vk_result_name(r));
    VKC(vkResetFences(V.device, 1, &s->fence));
    if (g_ts_on > 0) {                             /* SSBU_VK_GPUTIME=1: the GPU's own clock at the first and the last command of this buffer */
        uint64_t ts[2] = {0, 0};
        if (vkGetQueryPoolResults(V.device, g_ts_pool, (uint32_t)(s - R.slot) * 2, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] >= ts[0]) { double ns = (double)(ts[1] - ts[0]) * (double)V.props.limits.timestampPeriod; g_ts_ns += ns; g_ts_n++; if (s->ts_frame >= 0 && s->ts_frame < FRSTAT_N) g_fr_gpu[s->ts_frame] += (float)(ns / 1e6); }
        int si = (int)(s - R.slot);
        if (g_pt_on > 0 && g_pt_slot[si].n) {      /* SSBU_VK_PASSTIME: the segments of this command buffer */
            static uint64_t pt[PT_MAX];
            int n = g_pt_slot[si].n;
            if (ts[1] && vkGetQueryPoolResults(V.device, g_pt_pool, (uint32_t)si * PT_MAX, (uint32_t)n, sizeof pt[0] * (size_t)n, pt, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && g_pt_slot[si].fight)
                for (int i = 0; i < n; i++) {
                    uint64_t end = i + 1 < n ? pt[i + 1] : ts[1];
                    if (end >= pt[i]) { g_pt_ns[g_pt_slot[si].kind[i]] += (double)(end - pt[i]) * (double)V.props.limits.timestampPeriod; g_pt_cnt[g_pt_slot[si].kind[i]]++; }
                }
            g_pt_slot[si].n = 0;
        }
    }
    oq_collect_upto(s->serial);
    s->pending = 0;
    if (s->serial > R.done) R.done = s->serial;
}
#define slot_wait(s) slot_wait_((s), __LINE__)
static void garbage_collect(void);
static uint32_t g_rsm_gen = 1;                    /* resolve_sampler's memo generation (an image dropped: vt_destroy) */
static uint32_t g_tset_gen = 1;                   /* the texture-set cache's generation: cached sets are reused while it stays */
static int g_tset_used, g_tset_list_used;
/* 2026-12-12 (Octo A04 frame rate): descriptor sets come from ARENAS that live a whole frame (not one command buffer), so
 * a frame split into several submissions (SSBU_VK_SPLIT: the GPU starts while the rest is still recorded) keeps its
 * cached texture sets. An arena is left at the first command buffer of a new frame (or when it grows big) and reset only
 * when every command buffer that used it has finished on the GPU (last_serial). The cache is also dropped whenever an
 * image is destroyed (vt_destroy: a new view may get the old handle). SPLAT_SET_ARENA=0: the old per-buffer pools. */
#define NARENA 4
#define ARENA_POOLS 64
typedef struct { VkDescriptorPool pool[ARENA_POOLS]; int npool, ipool; uint64_t last_serial; LONG64 frame; } Arena;
static Arena g_ar[NARENA]; static int g_ar_cur = -1, g_ar_on = -1; static unsigned g_ar_touched;
static LONG64 g_ar_waits, g_ar_advances, g_ar_vtdrop, g_ar_full, g_tset_miss_kind[4];
static void arena_wait_serial(uint64_t serial) {      /* every slot whose buffer is at or before serial has finished */
    for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial <= serial) { slot_wait(&R.slot[i]); g_ar_waits++; }
}
static void arena_next(void) {
    g_ar_cur = (g_ar_cur + 1) % NARENA;
    Arena *a = &g_ar[g_ar_cur];
    if (a->last_serial) arena_wait_serial(a->last_serial);
    for (int i = 0; i < a->npool; i++) VKC(vkResetDescriptorPool(V.device, a->pool[i], 0));
    a->ipool = 0; a->frame = g_cur_frame; a->last_serial = 0;
    g_tset_gen++; g_tset_used = 0; g_tset_list_used = 0; g_ar_advances++;
}
static void cmd_begin(void);
/* 2026-12-12: a barrier with no command buffer open (seen once with SSBU_VK_SPLIT in a Hero mission: the loader's
 * "vkCmdPipelineBarrier: Invalid commandBuffer", then the process ended): opens one and says where */
static VkCommandBuffer cmd_live(int line) {
    if (t_cap_live) mt_catchup(line);
    if (!R.recording) { static int n; if (n++ < 20) { printf("nvn_vk_split: barrier at line %d with no command buffer open (opened one)\n", line); fflush(stdout); } cmd_begin(); }
    return R.cmd;
}
static void cmd_begin(void) {
    MT_GUARD();
    if (R.recording) return;
    if (g_ar_on < 0) { const char *e = getenv("SPLAT_SET_ARENA"); g_ar_on = !(e && *e == '0'); }
    R.cur = (R.cur + 1) % NSLOT;
    Slot *s = &R.slot[R.cur];
    slot_wait(s);
    if (g_ar_on) {
        if (g_ar_cur < 0 || g_ar[g_ar_cur].frame != g_cur_frame || g_ar[g_ar_cur].ipool >= ARENA_POOLS / 4) arena_next();
        g_ar_touched = 1u << g_ar_cur;
        /* the texture-set CACHE still starts empty in every command buffer (only the pools live the frame): kept across
         * buffers it made A04 over-bright without the split (2026-12-12, user + replay A/B; cause not found yet).
         * SPLAT_TSET_FRAME=1: keep it the whole frame (test only) */
        { static int keep = -1; if (keep < 0) { const char *e = getenv("SPLAT_TSET_FRAME"); keep = e && *e == '1'; }
          if (!keep) { g_tset_gen++; g_tset_used = 0; g_tset_list_used = 0; } }
    } else {
        g_tset_gen++; g_tset_used = 0; g_tset_list_used = 0;
        for (int i = 0; i < s->npool; i++) VKC(vkResetDescriptorPool(V.device, s->pool[i], 0));
        s->ipool = 0;
    }
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VKC(vkResetCommandBuffer(s->cmd, 0));
    VKC(vkBeginCommandBuffer(s->cmd, &bi));
    dsh_reset();
    R.cmd = s->cmd; R.recording = 1; R.in_pass = 0; R.pipe_bound = NULL; R.dyn_dirty = R.vi_dirty = 1;
    if (g_ts_on < 0) {
        g_ts_on = getenv("SSBU_VK_GPUTIME") && atoi(getenv("SSBU_VK_GPUTIME")) && V.props.limits.timestampComputeAndGraphics;
        if (g_ts_on) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = NSLOT * 2; VKC(vkCreateQueryPool(V.device, &qi, NULL, &g_ts_pool)); }
    }
    s->ts_frame = g_cur_frame;
    if (g_ts_on > 0) { vkCmdResetQueryPool(s->cmd, g_ts_pool, (uint32_t)R.cur * 2, 2); vkCmdWriteTimestamp(s->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_ts_pool, (uint32_t)R.cur * 2); }
    if (g_pt_on < 0) {
        g_pt_on = g_ts_on > 0 && getenv("SSBU_VK_PASSTIME") && atoi(getenv("SSBU_VK_PASSTIME"));
        if (g_pt_on) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = NSLOT * PT_MAX; VKC(vkCreateQueryPool(V.device, &qi, NULL, &g_pt_pool)); }
    }
    if (g_pt_on > 0) { vkCmdResetQueryPool(s->cmd, g_pt_pool, (uint32_t)R.cur * PT_MAX, PT_MAX); g_pt_slot[R.cur].n = 0; g_pt_slot[R.cur].last_what = -1; }
    if (g_oq_on < 0) {
        const char *e = getenv("SPLAT_REAL_COUNTERS"); g_oq_on = !(e && !atoi(e));
        if (g_oq_on) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qi.queryType = VK_QUERY_TYPE_OCCLUSION; qi.queryCount = NSLOT * OQ_MAX;
                       if (vkCreateQueryPool(V.device, &qi, NULL, &g_oq_pool) != VK_SUCCESS) g_oq_on = 0; }
        printf("nvn_vk: samples-passed counters %s\n", g_oq_on ? (D.f2.features.occlusionQueryPrecise ? "REAL (occlusion queries, precise)" : "REAL (occlusion queries, not precise)") : "faked (SPLAT_REAL_COUNTERS=0)"); fflush(stdout);
    }
    if (g_oq_on > 0) { vkCmdResetQueryPool(s->cmd, g_oq_pool, (uint32_t)R.cur * OQ_MAX, OQ_MAX); g_oq[R.cur].nq = g_oq[R.cur].nev = g_oq[R.cur].collected = 0; g_oq_active = 0; }
    g_cmd_draws = 0;
    garbage_collect();
}
static volatile LONG g_in_fight;
/* Splat2nRecomp (2026-11-27, perf): SPLAT_DRAWTIME=<frame>: a GPU timestamp after every draw of that one frame (and at every
 * pass start); a draw's cost = its timestamp minus the one before. Report: logs/drawtime.txt (every draw, then the costliest
 * fragment / vertex stages), summary on stdout. TEST aid, game-agnostic. */
#define DTM_MAX 8192
static int g_dtm_state;                            /* 0 waiting, 1 recording this frame, 2 waiting for the GPU, 3 done */
static long long g_dtm_frame = -2, g_dtm_read_at;
static int g_dtm_key;                              /* 2026-12-01: SPLAT_DRAWTIME=key: F10 times the next frame (again and again); logs/drawtime_<frame>.txt */
static VkQueryPool g_dtm_pool;
static int g_dtm_n, g_dtm_reset_pending, g_dtm_pass;
static uint64_t g_dtm_vs, g_dtm_fs;
static struct { uint64_t vs, fs; uint32_t cnt, inst, w, h; int pass; } g_dtm_info[DTM_MAX];
static void dtm_ts(uint64_t vs, uint64_t fs, uint32_t cnt, uint32_t inst, int w, int h) {
    if (g_dtm_state != 1 || !R.recording || g_dtm_n >= DTM_MAX) return;
    vkCmdWriteTimestamp(R.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_dtm_pool, (uint32_t)g_dtm_n);
    g_dtm_info[g_dtm_n].vs = vs; g_dtm_info[g_dtm_n].fs = fs; g_dtm_info[g_dtm_n].cnt = cnt; g_dtm_info[g_dtm_n].inst = inst;
    g_dtm_info[g_dtm_n].w = (uint32_t)w; g_dtm_info[g_dtm_n].h = (uint32_t)h; g_dtm_info[g_dtm_n].pass = g_dtm_pass;
    g_dtm_n++;
}
static void dtm_pass_begin(int w, int h) {         /* outside the render pass: the pool reset is recorded here */
    if (g_dtm_state != 1 || !R.recording) return;
    if (g_dtm_reset_pending) { vkCmdResetQueryPool(R.cmd, g_dtm_pool, 0, DTM_MAX); g_dtm_reset_pending = 0; }
    g_dtm_pass++;
    dtm_ts(0, 0, 0, 0, w, h);
}
static void dtm_draw(uint32_t cnt, uint32_t inst) { if (g_dtm_state == 1 && !g_dtm_reset_pending) dtm_ts(g_dtm_vs, g_dtm_fs, cnt, inst, R.pass_w, R.pass_h); }
typedef struct { uint64_t h; double ns; int n; } DtmSum;
static int dtm_cmp(const void *a, const void *b) { double x = ((const DtmSum *)a)->ns, y = ((const DtmSum *)b)->ns; return x < y ? 1 : x > y ? -1 : 0; }
static void dtm_frame_end(void) {
    long long f = nvn_front_frame_next();
    if (g_dtm_frame == -2) { const char *e = getenv("SPLAT_DRAWTIME"); g_dtm_key = e && !_stricmp(e, "key"); g_dtm_frame = e && !g_dtm_key ? atoll(e) : -1;
                             if (g_dtm_key) { printf("splat_drawtime: F10 = GPU time of every draw of the next frame%c", 10); fflush(stdout); } }
    if (g_dtm_key && (g_dtm_state == 0 || g_dtm_state == 3) && (GetAsyncKeyState(VK_F10) & 0x8000) && (g_dtm_state == 0 || f > g_dtm_read_at + 30)) {
        g_dtm_frame = f + 1; g_dtm_state = 0; Beep(660, 80);
    }
    if (g_dtm_frame < 0 || g_dtm_state == 3) return;
    if (g_dtm_state == 0 && f + 1 >= g_dtm_frame) {
        if (!g_dtm_pool) { VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO}; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = DTM_MAX; if (vkCreateQueryPool(V.device, &qi, NULL, &g_dtm_pool) != VK_SUCCESS) { g_dtm_state = 3; return; } }
        g_dtm_n = 0; g_dtm_pass = 0; g_dtm_reset_pending = 1; g_dtm_state = 1; return;
    }
    if (g_dtm_state == 1) { g_dtm_state = 2; g_dtm_read_at = f + 4; return; }
    if (g_dtm_state != 2 || f < g_dtm_read_at) return;
    g_dtm_state = 3;
    static uint64_t ts[DTM_MAX];
    int n = g_dtm_n;
    if (n < 2 || vkGetQueryPoolResults(V.device, g_dtm_pool, 0, (uint32_t)n, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) { printf("splat_drawtime: no results\n"); return; }
    double per = (double)V.props.limits.timestampPeriod, tot = 0;
    static DtmSum fsum[DTM_MAX], vsum[DTM_MAX], psum[1024];
    int nf = 0, nv = 0, np = 0, ndraw = 0;
    char dpath[80]; if (g_dtm_key) snprintf(dpath, sizeof dpath, "logs/drawtime_%lld.txt", g_dtm_frame); else snprintf(dpath, sizeof dpath, "logs/drawtime.txt");
    FILE *o = fopen(dpath, "w");
    if (o) fprintf(o, "frame %lld: %d timestamps; per draw: index, pass, target, GPU us since the previous mark, count x instances, vertex spv, fragment spv\n", g_dtm_frame, n);
    for (int i = 1; i < n; i++) {
        double ns = ts[i] >= ts[i - 1] ? (double)(ts[i] - ts[i - 1]) * per : 0.0;
        if (!g_dtm_info[i].cnt) continue;                     /* a pass start: the gap before it is not a draw */
        ndraw++; tot += ns;
        if (o) fprintf(o, "%5d pass %3d %4ux%-4u %9.1f us %7u x %-4u vs %016llx fs %016llx\n", i, g_dtm_info[i].pass, g_dtm_info[i].w, g_dtm_info[i].h, ns / 1000.0, g_dtm_info[i].cnt, g_dtm_info[i].inst, (unsigned long long)g_dtm_info[i].vs, (unsigned long long)g_dtm_info[i].fs);
        DtmSum *t[3] = {fsum, vsum, psum}; int *c[3] = {&nf, &nv, &np}; uint64_t key[3] = {g_dtm_info[i].fs, g_dtm_info[i].vs, (uint64_t)g_dtm_info[i].pass};
        for (int k = 0; k < 3; k++) { int j; for (j = 0; j < *c[k] && t[k][j].h != key[k]; j++) {} if (j == *c[k]) { if (j >= (k == 2 ? 1024 : DTM_MAX)) continue; t[k][j].h = key[k]; t[k][j].ns = 0; t[k][j].n = 0; (*c[k])++; } t[k][j].ns += ns; t[k][j].n++; }
    }
    qsort(fsum, (size_t)nf, sizeof *fsum, dtm_cmp); qsort(vsum, (size_t)nv, sizeof *vsum, dtm_cmp); qsort(psum, (size_t)np, sizeof *psum, dtm_cmp);
    printf("splat_drawtime: frame %lld: %d draws, %.2f ms of GPU time in draws; full list %s; costliest fragment stages:\n", g_dtm_frame, ndraw, tot / 1e6, dpath);
    for (int k = 0; k < 3; k++) {
        DtmSum *t = k == 0 ? fsum : k == 1 ? vsum : psum; int cnt = k == 0 ? nf : k == 1 ? nv : np;
        if (o) fprintf(o, "\n=== costliest %s ===\n", k == 0 ? "fragment stages" : k == 1 ? "vertex stages" : "passes");
        for (int j = 0; j < cnt && j < 25; j++) {
            if (o) fprintf(o, "%016llx %8.3f ms (%4.1f %%) in %d draws\n", (unsigned long long)t[j].h, t[j].ns / 1e6, tot > 0 ? 100.0 * t[j].ns / tot : 0.0, t[j].n);
            if (k == 0 && j < 10) printf("splat_drawtime:   fs %016llx %7.3f ms (%4.1f %%) in %d draws\n", (unsigned long long)t[j].h, t[j].ns / 1e6, tot > 0 ? 100.0 * t[j].ns / tot : 0.0, t[j].n);
        }
    }
    if (o) fclose(o);
}
/* SSBU_VK_PASSTIME: a mark in the command buffer being recorded (see the comment at PT_MAX). */
static void pt_mark(int w, int h, int ncol, int cf, int depth, int win, int what) {
    if (g_pt_on <= 0 || !R.recording) return;
    int si = R.cur, k;
    if (g_pt_slot[si].n) g_pt_draws[g_pt_slot[si].kind[g_pt_slot[si].n - 1]] += g_cmd_draws - g_pt_slot[si].d0;
    g_pt_slot[si].d0 = g_cmd_draws;
    if (g_pt_slot[si].n == PT_MAX) return;
    for (k = 0; k < g_pt_nkind; k++) { PtKind *q = &g_pt_kind[k]; if (q->w == w && q->h == h && q->ncol == ncol && q->cf == cf && q->depth == depth && q->win == win && q->what == what) break; }
    if (k == g_pt_nkind) { if (k == PT_KINDS) k = PT_KINDS - 1; else { PtKind q = {w, h, ncol, cf, depth, win, what}; g_pt_kind[k] = q; g_pt_nkind++; } }
    vkCmdWriteTimestamp(R.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pt_pool, (uint32_t)(si * PT_MAX + g_pt_slot[si].n));
    g_pt_slot[si].kind[g_pt_slot[si].n++] = (uint8_t)k; g_pt_slot[si].fight = g_in_fight; g_pt_slot[si].last_what = what;
}
static long long g_sub_frame[256];                 /* game frame of each submission (by serial), for splat_swait */
/* Ends the command buffer being recorded and gives it to the queue. Returns its number (the last one when nothing was recorded). */
static uint64_t cmd_submit(VkSemaphore wait, VkSemaphore signal) {
    MT_GUARD();
    if (!R.recording) { if (!wait && !signal) return R.serial; cmd_begin(); }
    pass_end();
    Slot *s = &R.slot[R.cur];
    if (g_ts_on > 0) vkCmdWriteTimestamp(s->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts_pool, (uint32_t)R.cur * 2 + 1);
    if (g_pt_on > 0 && g_pt_slot[R.cur].n) g_pt_draws[g_pt_slot[R.cur].kind[g_pt_slot[R.cur].n - 1]] += g_cmd_draws - g_pt_slot[R.cur].d0;
    if (g_tl_t0) { LONG64 now = tk(); if (!g_tl_first) g_tl_first = now; g_tl_last = now; }
    CKPT_OP("end of the command buffer (submission)", 0, (int)(R.serial + 1), 0, 0);
    VKC(vkEndCommandBuffer(s->cmd));
    VkFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo sb = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (wait) { sb.waitSemaphoreCount = 1; sb.pWaitSemaphores = &wait; sb.pWaitDstStageMask = &stage; }
    if (signal) { sb.signalSemaphoreCount = 1; sb.pSignalSemaphores = &signal; }
    sb.commandBufferCount = 1; sb.pCommandBuffers = &s->cmd;
    { LONG64 tq = tk(); VKC(vkQueueSubmit(V.queue, 1, &sb, s->fence)); g_rw[RW_QSUBMIT] += tk() - tq; }
    s->pending = 1; s->serial = ++R.serial;
    if (g_ar_on > 0) for (int i = 0; i < NARENA; i++) if (g_ar_touched >> i & 1) g_ar[i].last_serial = R.serial;
    g_ar_touched = 0;
    g_sub_frame[R.serial & 255] = nvn_front_frame_next();
    R.recording = 0; R.cmd = NULL; R.flushes++;
    return R.serial;
}
static void cmd_wait_all_(int line) { cmd_submit(NULL, NULL); for (int i = 0; i < NSLOT; i++) slot_wait_(&R.slot[i], line); R.done = R.serial; }
#define cmd_wait_all() cmd_wait_all_(__LINE__)

/* ---------------------------------------------------------------- stream ring */
#define RING_ALIGN 256
/* 2026-11-29 (SPLAT_SECLOG splat_ring line): what the stream ring copies, by kind of range (set by the caller of ring_put) */
enum { RK_UBO, RK_SSBO, RK_VB, RK_IB, RK_CONST, RK_OTHER, RK_N };
static __declspec(thread) int g_rk = RK_OTHER;
static LONG64 g_rk_bytes[RK_N], g_rk_n[RK_N], g_rk_hit[RK_N], g_rk_hitb[RK_N], g_rk_max[RK_N], g_rk_whit[RK_N], g_rk_whitb[RK_N];
/* 2026-11-29, SPLAT_RING_WW (default 0 = as before; 1 = on, parked for the late perf pass): R.gen goes up at every batch and at every in-command memory write, so
 * the cache in ring_put forgot every range each batch and unchanged vertex buffers were copied again (title: 9.8 MB of
 * vertex data a frame; ~35% of the render thread in memcpy in a mission). This second cache keeps a range across batches
 * while none of its heap pages has been written (write-watch stamps, nvn_front_mem_refresh at each batch start) and the
 * ring has not wrapped. Memory outside the watched heap: the first cache only, as before. */
int nvn_front_mem_refresh(void); uint64_t nvn_front_mem_stamp(const void *p, size_t n); uint64_t nvn_front_mem_stamp_now(void);
static int g_rww = -1, g_rww_ok, g_rww_need = 1; static long long g_rww_frame = -1; static LONG64 g_rww_ref_tk, g_rww_stamp_tk;      /* time in the refresh / the stamp lookups */                   /* on; this batch's refresh worked */
/* 2026-12-01: guest memory written by the render thread inside a batch. A known range: its pages get a new stamp (cached
 * ranges over it are copied again). An unknown one (compute landings, texel reads): no cross-batch cache for the rest of
 * this batch, and the next batch refreshes even in once-a-frame mode (SPLAT_RING_WW=2). */
void nvn_front_mem_touch(const void *p, size_t n);
static void rww_wrote(uint64_t addr, uint64_t size) { if (g_rww_ok && addr && size) nvn_front_mem_touch(P(addr), (size_t)size); }
static void rww_unknown(void) { g_rww_ok = 0; g_rww_need = 1; }
#define WC_N 32768
static struct { uint64_t addr, size, off, stamp; LONG64 wrap; } g_wc[WC_N];
static void cb_ring_wrap(void);
static void up_flush(void); static void up_flush_upto(LONG64 lim); static volatile int g_upq_n; static __declspec(thread) int g_ov_phase, g_ov_op; static __declspec(thread) LONG64 g_ov_cur;
static void ov_flush_to(LONG64 hi); static LONG64 g_ovs_flush[5];      /* OVERLAP 4: segment ends by cause: wrap, cb_sync, cb_assemble, op, record-walk wrap */
static LONG64 g_rr_tk, g_rr_b;      /* 5b: time and bytes of the ring memcpy */
/* 2026-12-17 (MTREC 5b): the ring is write-combined GPU memory; streaming stores (16 bytes, SSE2, every x64 CPU) skip
 * the read-for-ownership a plain copy may do. dst is RING_ALIGN-aligned. SPLAT_RING_NT=0: plain memcpy. */
#include <emmintrin.h>
static int g_ring_nt = -1;
static void ring_copy(uint8_t *dst, const uint8_t *src, size_t n) {
    if (g_ring_nt < 0) { const char *e = getenv("SPLAT_RING_NT"); g_ring_nt = !(e && *e == '0'); }
    if (!g_ring_nt || n < 128 || ((uintptr_t)dst & 15)) { memcpy(dst, src, n); return; }
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m128i a = _mm_loadu_si128((const __m128i *)(src + i)), b = _mm_loadu_si128((const __m128i *)(src + i + 16));
        __m128i c = _mm_loadu_si128((const __m128i *)(src + i + 32)), d = _mm_loadu_si128((const __m128i *)(src + i + 48));
        _mm_stream_si128((__m128i *)(dst + i), a); _mm_stream_si128((__m128i *)(dst + i + 16), b);
        _mm_stream_si128((__m128i *)(dst + i + 32), c); _mm_stream_si128((__m128i *)(dst + i + 48), d);
    }
    for (; i + 16 <= n; i += 16) _mm_stream_si128((__m128i *)(dst + i), _mm_loadu_si128((const __m128i *)(src + i)));
    if (i < n) memcpy(dst + i, src + i, n - i);
    _mm_sfence();                                  /* the stores are visible before anything that follows (submits, other threads) */
}
static uint64_t ring_raw(const void *p, uint64_t n) {
    R.ring_pos = (R.ring_pos + RING_ALIGN - 1) & ~(uint64_t)(RING_ALIGN - 1);
    if (n > R.ring_size) vkd_fail("a range of %llu bytes does not fit the stream ring (%llu MB)", (unsigned long long)n, (unsigned long long)(R.ring_size >> 20));
    if (n > R.ring_size / 4) {      /* 2026-12-09 (E062, Octo station A04: 128 MB): over a quarter of the ring was refused; it fits after a wrap (which waits for the GPU), rare enough */
        static int nl; if (nl++ < 6) { char w[200]; void nvn_vk_wd_addr(uint64_t pc, char *out, size_t n); nvn_vk_wd_addr((uint64_t)(uintptr_t)__builtin_return_address(0), w, sizeof w);
            printf("nvn_vk_big: frame %lld: %llu MB through the stream ring (from %s)\n", (long long)g_cur_frame, (unsigned long long)(n >> 20), w); fflush(stdout); }
        if (R.ring_pos + n > R.ring_size) { if (g_ov_phase == 1) { ov_flush_to(g_ov_cur); g_ovs_flush[0]++; } if (g_ov_phase == 2) { g_ovs_flush[4]++; up_flush_upto(g_ov_cur); } else if (g_upq_n) up_flush(); cmd_wait_all(); cb_ring_wrap(); R.ring_pos = 0; R.gen++; R.ring_wraps++; }
    }
    if (R.ring_pos + n > R.ring_size) { if (g_ov_phase == 1) { ov_flush_to(g_ov_cur); g_ovs_flush[0]++; } if (g_ov_phase == 2) { g_ovs_flush[4]++; up_flush_upto(g_ov_cur); } else if (g_upq_n) up_flush(); cmd_wait_all(); cb_ring_wrap(); R.ring_pos = 0; R.gen++; R.ring_wraps++; }     /* everything that reads the ring has finished */
    uint64_t off = R.ring_pos;
    if (p) { LONG64 tm_ = tk(); ring_copy((uint8_t *)R.ring_mem.map + off, (const uint8_t *)p, (size_t)n); g_rr_tk += tk() - tm_; g_rr_b += (LONG64)n; g_rk_bytes[g_rk] += (LONG64)n; g_rk_n[g_rk]++; if ((LONG64)n > g_rk_max[g_rk]) g_rk_max[g_rk] = (LONG64)n; }
    R.ring_pos += n;
    return off;
}
static uint64_t ring_put_(uint64_t addr, uint64_t size) {
    unsigned h = (unsigned)(((addr >> 4) ^ (size * 0x9E3779B1u)) * 2654435761u) >> 19;
    for (int probe = 0; probe < 8; probe++) {
        unsigned i = (h + (unsigned)probe) & 8191;
        if (R.acache[i].gen == R.gen && R.acache[i].addr == addr && R.acache[i].size == size) { g_rk_hit[g_rk]++; g_rk_hitb[g_rk] += (LONG64)size; g_rk = RK_OTHER; return R.acache[i].off; }
        if (R.acache[i].gen != R.gen) { h = i; break; }
    }
    unsigned wi = 0; uint64_t ws = 0;
    /* 2026-12-15 (PERF_PLAN step 3b): uniform ranges change nearly every frame; out of the cross-batch cache they also never
     * mark their 2 MB chunks for the write-watch refresh (whose cost grows with the chunks it asks). A07 A/B, 2 pairs: replay
     * -0.5..0.7 ms, refresh 2.6 -> 2.2, lookups 0.47 -> 0.25 ms/frame, for 2 MB/frame more uniform copies. SPLAT_RWW_UBO=1: watched as before. */
    static int rww_ubo = -1; if (rww_ubo < 0) rww_ubo = getenv("SPLAT_RWW_UBO") && *getenv("SPLAT_RWW_UBO") == '1';
    int use_ww = g_rww_ok && (rww_ubo || g_rk != RK_UBO);
    LONG64 tsx = use_ww ? tk() : 0;
    if (use_ww) { ws = nvn_front_mem_stamp(P(addr), (size_t)size); g_rww_stamp_tk += tk() - tsx; }
    if (ws) {
        wi = (unsigned)(((addr >> 4) * 0x9E3779B97F4A7C15ULL ^ size * 0xC2B2AE3D27D4EB4FULL) >> 49) & (WC_N - 1);
        if (g_wc[wi].addr == addr && g_wc[wi].size == size && g_wc[wi].wrap == R.ring_wraps && ws <= g_wc[wi].stamp) {
            h &= 8191; R.acache[h].addr = addr; R.acache[h].size = size; R.acache[h].off = g_wc[wi].off; R.acache[h].gen = R.gen;
            g_rk_whit[g_rk]++; g_rk_whitb[g_rk] += (LONG64)size; g_rk = RK_OTHER;
            return g_wc[wi].off;
        }
    }
    uint64_t off = ring_raw(P(addr), size);
    if (ws) { g_wc[wi].addr = addr; g_wc[wi].size = size; g_wc[wi].off = off; g_wc[wi].wrap = R.ring_wraps; g_wc[wi].stamp = nvn_front_mem_stamp_now(); }
    h &= 8191;
    R.acache[h].addr = addr; R.acache[h].size = size; R.acache[h].off = off; R.acache[h].gen = R.gen;
    g_rk = RK_OTHER;
    return off;
}
static uint64_t ring_put(uint64_t addr, uint64_t size) { OV_BEGIN(); uint64_t r_ = ring_put_(addr, size); OV_END(OVK_RING); return r_; }

/* ---------------------------------------------------------------- formats */
static VkFormat comp_fmt(int comps, int i) {
    static const int b8[4] = {VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}, b16[4] = {VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM, VK_FORMAT_R16G16B16A16_UNORM},
                     b32[4] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT};
    static const struct { uint8_t w, o; } m[12] = {{8, 0}, {8, 1}, {8, 4}, {8, 5}, {16, 6}, {16, 0}, {16, 1}, {16, 4}, {16, 5}, {32, 2}, {32, 0}, {32, 1}};      /* offsets: UNORM 0 SNORM 1 USCALED 2 SSCALED 3 UINT 4 SINT 5 SFLOAT 6; 32-bit: UINT 0 SINT 1 SFLOAT 2 */
    return (VkFormat)((m[i].w == 8 ? b8 : m[i].w == 16 ? b16 : b32)[comps - 1] + m[i].o);
}
static int vkfmt_is_int(VkFormat f) {      /* E022: an integer (UINT / SINT) colour format */
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT: case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: return 1;
    default: return 0;
    }
}
static int fmt_supported(VkFormat f, VkFlags need) { VkFormatProperties p; vkGetPhysicalDeviceFormatProperties(V.gpu, f, &p); return (p.optimalTilingFeatures & need) == need; }
/* NVN texture format -> Vulkan. *expand = 1 + component kind when a 3-component format is stored with 4; *decode = 1 when the texels are decoded to RGBA8 on the CPU. */
static VkFormat tex_vkfmt(int nf, int *expand, int *decode) {
    static int d24 = -1, d24s8, astc;
    if (d24 < 0) { d24 = fmt_supported(VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT); d24s8 = fmt_supported(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT); astc = D.f2.features.textureCompressionASTC_LDR != 0;
        if (getenv("SSBU_VK_TEST") && (atoi(getenv("SSBU_VK_TEST")) & 8)) { d24 = d24s8 = 0; printf("nvn_vk: TEST (SSBU_VK_TEST bit 8): 24-bit depth formats not used: D32_SFLOAT / D32_SFLOAT_S8 as on a GPU without them\n"); } }      /* session 14: the missing stage pieces on NVIDIA only */
    *expand = 0; *decode = 0;
    if ((nf >= 0x01 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) {
        int comps = nf >= 0x6D ? 4 : (nf - 1) / 12 + 1, i = nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12;
        if (comps == 3) { *expand = 1 + i; comps = 4; }
        return comp_fmt(comps, i);
    }
    if (nf >= 0x79 && nf <= 0x94) {
        if (astc) return (VkFormat)(VK_FORMAT_ASTC_4x4_UNORM_BLOCK + 2 * ((nf - 0x79) % 14) + (nf >= 0x87));
        *decode = 1;
        return nf >= 0x87 ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    }
    switch (nf) {
    case 0x31: return VK_FORMAT_S8_UINT; case 0x32: return VK_FORMAT_D16_UNORM; case 0x33: return d24 ? VK_FORMAT_X8_D24_UNORM_PACK32 : VK_FORMAT_D32_SFLOAT; case 0x34: return VK_FORMAT_D32_SFLOAT;
    case 0x35: return d24s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT; case 0x36: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case 0x37: case 0x38: return VK_FORMAT_R8G8B8A8_SRGB; case 0x39: return VK_FORMAT_R4G4B4A4_UNORM_PACK16; case 0x3A: case 0x3B: return VK_FORMAT_R5G5B5A1_UNORM_PACK16;
    case 0x3C: return VK_FORMAT_R5G6B5_UNORM_PACK16; case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; case 0x3E: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32; case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    case 0x41: return VK_FORMAT_BC1_RGB_UNORM_BLOCK; case 0x42: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK; case 0x43: return VK_FORMAT_BC2_UNORM_BLOCK; case 0x44: return VK_FORMAT_BC3_UNORM_BLOCK;
    case 0x45: return VK_FORMAT_BC1_RGB_SRGB_BLOCK; case 0x46: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK; case 0x47: return VK_FORMAT_BC2_SRGB_BLOCK; case 0x48: return VK_FORMAT_BC3_SRGB_BLOCK;
    case 0x49: return VK_FORMAT_BC4_UNORM_BLOCK; case 0x4A: return VK_FORMAT_BC4_SNORM_BLOCK; case 0x4B: return VK_FORMAT_BC5_UNORM_BLOCK; case 0x4C: return VK_FORMAT_BC5_SNORM_BLOCK;
    case 0x4D: return VK_FORMAT_BC7_UNORM_BLOCK; case 0x4E: return VK_FORMAT_BC7_SRGB_BLOCK; case 0x4F: return VK_FORMAT_BC6H_SFLOAT_BLOCK; case 0x50: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case 0x95: return VK_FORMAT_B5G6R5_UNORM_PACK16; case 0x99: case 0x9A: return VK_FORMAT_B8G8R8A8_UNORM; case 0x9B: case 0x9C: return VK_FORMAT_B8G8R8A8_SRGB;
    }
    return VK_FORMAT_UNDEFINED;
}
static VkFlags fmt_aspect(VkFormat f) {
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
    case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
/* 2026-10-20 (render bugs V): NVN vertex format 0x69 (A2B10G10R10 SNORM: the stages' normals / tangents) on a GPU without it as
 * a vertex format, or on AMD (signed 2_10_10_10 fetches: alpha read as unsigned on older AMD hardware / drivers, broken
 * fetches in some Windows drivers; a suspect, NOT confirmed, of the player report of 2026-10-20: a stage drawn wrong on an
 * AMD GPU while the fighters were right): the attribute is fetched as R32_UINT and the vertex code decodes it
 * (mx_translate: bit 16 + n of the stage key's int_attrs). SSBU_VK_TEST bit 512 (test only): the same on any GPU. */
static int vfmt_snorm_emu(void) {
    static int on = -1;
    if (on < 0) {
        VkFormatProperties fp; memset(&fp, 0, sizeof fp);
        vkGetPhysicalDeviceFormatProperties(V.gpu, VK_FORMAT_A2B10G10R10_SNORM_PACK32, &fp);
        int test = getenv("SSBU_VK_TEST") && (atoi(getenv("SSBU_VK_TEST")) & 512);
        on = test || !(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) || V.props.vendorID == 0x1002;      /* AMD: 2_10_10_10 signed fetches have a history of driver faults (alpha read unsigned, broken fetches): decoded by us there */
        printf("nvn_vk: vertex format A2B10G10R10_SNORM (NVN 0x69): %s%s\n", (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? "a vertex format on this GPU" : "NOT a vertex format on this GPU",
               on ? (V.props.vendorID == 0x1002 ? ": AMD: fetched as R32_UINT and decoded by the vertex code" : ": fetched as R32_UINT and decoded by the vertex code") : "");
    }
    return on;
}
static VkFormat vertex_vkfmt(int nf) {
    if (nf == 0x69 && vfmt_snorm_emu()) return VK_FORMAT_R32_UINT;
    if ((nf >= 0x01 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) return comp_fmt(nf >= 0x6D ? 4 : (nf - 1) / 12 + 1, nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12);
    if (nf >= 0x51 && nf <= 0x68) {
        int comps = (nf - 0x51) / 6 + 1, t = (nf - 0x51) % 6;
        if (t >= 4) return VK_FORMAT_UNDEFINED;                       /* 32-bit scaled: Vulkan has none */
        return (VkFormat)(comp_fmt(comps, t < 2 ? 0 : 5) + 2 + (t & 1));
    }
    switch (nf) {
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; case 0x3E: return VK_FORMAT_A2B10G10R10_UINT_PACK32; case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x6A: return VK_FORMAT_A2B10G10R10_SINT_PACK32; case 0x6B: return VK_FORMAT_A2B10G10R10_USCALED_PACK32; case 0x6C: return VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
    }
    return VK_FORMAT_UNDEFINED;
}

/* ---------------------------------------------------------------- images */
typedef struct VView { EView e; int vtype, attach; VkImageView view; struct VView *next; } VView;
struct VTex {
    uint32_t magic; Tex *t; VkImage img; VMem mem; VkFormat fmt; VkImageLayout layout; VkFlags aspect;
    int w, h, d, levels, layers, samples, expand, decode, is3d, feedback, bpb, bw, bh;
    int upq;                                       /* OVERLAP 2a: work for this image waits in the upload queue (up_flush) */
    uint32_t capg;                                 /* OVERLAP 4: the overlap batch whose capture walk last asked for this image */
    int rs; float sx, sy;                          /* track O: rs = 1 when the image is scaled from the game's texture, smaller or larger (w, h are the image's; sx, sy = image / game; PR #8) */
    VView *views; VTex *next, *prev;
    VTex *shadow; int shadow_ok;                   /* 2026-10-21 (AMD render bugs): a copy of this depth target for the shaders that sample it while it is bound (depth_copy_on) */
    int refs; VTex *hnext; const uint8_t *kmem;    /* Splat2nRecomp (E016): texture records sharing this image (same memory + layout), share-table chain, key memory */
    VkImage *blk_imgs; VMem *blk_mems; VkImageView *blk_views; VkFormat blk_fmt; int blk_nlay, blk_nlvl;      /* Splat2nRecomp (E022/E024): per-mip block images for rendering INTO a compressed texture (blk_target), a view per layer x level */
};
/* ---- Track O: internal resolution scale (graphics.ini resolution_scale; SSBU_VK_SCALE wins; plan\phases\O1_options.md, session 7).
 * A texture of the screen class (2D, one layer, attachable, the game's size exactly 1920x1080 >> k, k = 0..6) gets an image
 * of round(size * scale); everything the game says in ITS pixels about such an image is converted where it is used:
 * viewport, scissor, clear rectangles, copy / blit / resolve / downsample regions, uploads and read-backs (through a
 * temporary image of the game's size), the crop of the present. The size table of the shaders (c2) and the regions the game
 * reads keep the game's sizes. Fragment stages are translated with MxIn.screen_scale (another hash: ssrc_hb). At 1.0 none
 * of this runs: every branch is behind RS_ON or VTex.rs / R.pass_rs, which are then 0. */
static float g_rs = -1.0f;
static LONG64 g_rs_images, g_rs_stages, g_rs_fcs, g_rs_tf, g_rs_up, g_rs_down, g_rs_blits;
static LONG64 g_rs_bytes;                          /* PR #8 review: device memory taken by the scaled images made (reported at exit: what a scale above 1.0 costs) */
#define RS_MAX 2.0f                                /* PR #8 (stephenjayakar): the upper limit of resolution_scale / SSBU_VK_SCALE (was 1.0; the PR's 4.0 capped at 2.0) */
static float rs_scale(void) {
    if (g_rs < 0) {
        const char *e = getenv("SSBU_VK_SCALE");
        float v = e && atof(e) > 0 ? (float)atof(e) : gfx_options()->scale;
        if (v < 0.25f) v = 0.25f;
        /* PR #8 (stephenjayakar): above 1.0 = supersampling (the present reduces the picture in 2:1 steps, rs_reduce). The PR
         * allowed up to 4.0; capped at 2.0 here (review 2026-10-16): 2.0 is the 4K case that was measured, the screen-class
         * targets' memory grows with the square of the scale and a failed vkAllocateMemory is fatal (vmem_alloc -> vkd_fail) */
        if (v > RS_MAX) v = RS_MAX;
        g_rs = v;
    }
    return g_rs;
}
#define RS_ON (rs_scale() != 1.0f)
/* E063 (2026-12-10): SSBU_VK_RS_ALWAYS=1 translates fragment stages the scaled way (MxIn.screen_scale) at every scale,
 * 1.0 included (mx_fcs = 1, mx_tf returns the coordinates unchanged), so one cached shader set serves every resolution;
 * without it a change to or from 1.0 translated every fragment stage again (minutes that looked like a freeze) */
static int rs_tr(void) { static int v = -1; if (v < 0) { const char *e = getenv("SSBU_VK_RS_ALWAYS"); v = e && atoi(e) > 0; } return v || RS_ON; }
#define RS_TR rs_tr()
static int rs_screen_class(int w, int h) { for (int k = 0; k < 7; k++) if (w == 1920 >> k && h == 1080 >> k) return 1; return 0; }
/* A coordinate of the game's grid on a scaled image (nearest image texel edge, inside 0..max). */
static int rs_edge(int v, float s, int max) { int r = (int)floorf((float)v * s + 0.5f); return r < 0 ? 0 : r > max ? max : r; }
/* Session 9: the textures of the game's window (nvn_gl.c win_initialize keeps the list; also noted here at every present).
 * SSBU_VK_UI_NATIVE=1 (resolution scale, experiment): a window texture is NOT scaled, so what the game draws straight into it
 * (its last full-screen pass and the 2D interface after it) is drawn at the game's 1920x1080. */
int nvn_front_tex_is_window(const Tex *t);
static Tex *g_wintex[8];
static LONG64 g_rs_mixed;
static int splat_passlog_on(void);
static int splat_passlog_full(void);
static int g_szf_w, g_szf_h; static LONG64 g_szf_draw = -1, g_szf_frame = -1;      /* E037: SPLAT_PASSLOG_FULL=size:<w>x<h> */
static LONG64 g_tiny_draw = -1, g_tiny_frame = -1;      /* Splat2nRecomp: the last draw that sampled a texture of 256 pixels or less */
static LONG64 g_tgt_kept, g_tgt_lost, g_tgt_alias;
#define PL_TGT_MAX 160
static Tex *g_pl_tgt[PL_TGT_MAX]; static int g_pl_ntgt;
static int g_fb_barrier = -1; static LONG64 g_fb_barriers, g_pass_no, g_fb_at_pass = -1;     /* E035: SPLAT_FB_BARRIER (feedback draws: a barrier before each) */
static volatile LONG64 g_rframe;      /* Splat2nRecomp: frames the render thread has finished (counted where R.frame_draws is reset) */
static LONG64 splat_passlog_at(void);
void splat_passlog_request(void);
static volatile LONG64 g_passlog_shot;
static volatile LONG64 g_passlog_at;
static Tex *g_last_off;      /* Splat2nRecomp: SPLAT_SHOT_OFF */
static int wintex_is(const Tex *t) { if (nvn_front_tex_is_window(t)) return 1; for (int i = 0; i < 8; i++) if (g_wintex[i] == t) return 1; return 0; }
static void wintex_note(Tex *t) { if (!t || wintex_is(t)) return; for (int i = 0; i < 8; i++) if (!g_wintex[i]) { g_wintex[i] = t; return; } }
static int rs_ui_native(void) { static int on = -1; if (on < 0) on = getenv("SSBU_VK_UI_NATIVE") && atoi(getenv("SSBU_VK_UI_NATIVE")); return on; }
static VTex *g_vtex_all;
static struct { VTex *vt; uint64_t serial; } *g_garbage;
static int g_ngarbage, g_garbage_cap;
static VkFlags layout_access(VkImageLayout l) {
    switch (l) {
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return VK_ACCESS_TRANSFER_WRITE_BIT; case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return VK_ACCESS_TRANSFER_READ_BIT;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return VK_ACCESS_SHADER_READ_BIT; case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL: return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL: return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    case VK_IMAGE_LAYOUT_GENERAL: return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    default: return 0;
    }
}
static void image_barrier(VkImage img, VkFlags aspect, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    DBG_ASSERT(!R.in_pass, "debug: an image layout change inside a render pass");
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img;
    b.subresourceRange.aspectMask = aspect; b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS; b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    b.srcAccessMask = layout_access(from); b.dstAccessMask = layout_access(to); b.oldLayout = from; b.newLayout = to;
    CKPT_OP("layout change (image, from, to)", img, from, to, aspect);
    vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void vt_layout(VTex *vt, VkImageLayout to) {
    MT_GUARD();
    if (vt->layout == to) return;
    pass_end();
    cmd_begin();
    image_barrier(vt->img, vt->aspect, vt->layout, to);
    vt->layout = to;
}
static LONG64 g_depth_copies;                         /* depth_shadow: copies made */
static void vt_check(VTex *vt) { if (vt->magic != 0x56544558) vkd_fail("an image is used after it was destroyed (texture record %p)", (void *)vt); }
/* Splat2nRecomp (E016): the game names a texture by its memory: it re-creates texture objects over the same memory (agl, every
 * frame), keeps finalized copies and samples through old pool entries. One VkImage per texture object split one GPU
 * texture into several images (written through one, read through another -> zeros). A new texture record whose memory
 * and layout equal those of an image holding GPU-written content now shares that image (refcounted). SPLAT_SHARE_IMG=0: off. */
#define VSH_N 8192
static VTex *g_vsh[VSH_N];
static LONG64 g_vsh_shared;
static int vsh_on(void) { static int on = -1; if (on < 0) on = !(getenv("SPLAT_SHARE_IMG") && !atoi(getenv("SPLAT_SHARE_IMG"))); return on; }
static unsigned vsh_slot(const uint8_t *m) { uint64_t x = (uint64_t)(uintptr_t)m; x ^= x >> 17; x *= 0x9E3779B97F4A7C15ull; return (unsigned)(x >> 51) & (VSH_N - 1); }
static int vsh_same(const Tex *a, const Tex *b) {
    return a->mem == b->mem && a->b.format == b->b.format && a->b.width == b->b.width && a->b.height == b->b.height && a->b.depth == b->b.depth &&
           a->b.levels == b->b.levels && a->b.target == b->b.target && a->b.samples == b->b.samples;
}
static void vsh_remove(VTex *vt) {
    if (!vt->kmem) return;
    for (VTex **pp = &g_vsh[vsh_slot(vt->kmem)]; *pp; pp = &(*pp)->hnext) if (*pp == vt) { *pp = vt->hnext; break; }
    vt->kmem = NULL; vt->hnext = NULL;
}
static VTex *vsh_find(Tex *t) {      /* a live image with this texture's memory and layout that holds GPU-written content */
    if (!vsh_on() || !t->mem) return NULL;
    for (VTex *v = g_vsh[vsh_slot(t->mem)]; v; v = v->hnext) if (v->refs > 0 && v->t && v->t->gpu_written && vsh_same(v->t, t)) {
        /* E081 (2026-12-20): the owner was FINALIZED (an earlier level's texture, filled by a GPU copy) and this new texture
         * is made over the same memory with the same layout: its texels are the new level's file data in guest memory, the
         * old image is stale (garbled posters / signs after playing other levels first; fine from a cold start). A
         * compressed texture can never be a render target, so its image is never the live result of a draw: don't share. */
        if (v->t->zombie || v->t->dead) {
            Fmt f;
            if (nvn_front_fmt(t->b.format, &f) && f.kind == 4) {
                static volatile LONG nl; if (InterlockedIncrement(&nl) <= 20) printf("splat_vsh: E081: %dx%d format 0x%x levels %d mem %p: the image at this memory belongs to a finalized texture: not shared, uploaded from guest memory%c", t->b.width, t->b.height, t->b.format, t->b.levels, (void *)t->mem, 10);
                continue;
            }
            { static volatile LONG nz; if (InterlockedIncrement(&nz) <= 20) printf("splat_vsh: E081 watch: %dx%d format 0x%x mem %p shares the image of a FINALIZED texture (uncompressed: kept; if it looks stale, extend the E081 rule)%c", t->b.width, t->b.height, t->b.format, (void *)t->mem, 10); }
        }
        return v;
    }
    return NULL;
}
static void vsh_add(VTex *vt, Tex *t) { if (!vsh_on() || !t->mem) return; vt->kmem = t->mem; unsigned k = vsh_slot(t->mem); vt->hnext = g_vsh[k]; g_vsh[k] = vt; }
static void blk_free(VTex *vt) {      /* E022/E024: the per-mip block images and their views */
    if (!vt->blk_imgs) return;
    for (int i = 0; i < vt->blk_nlay * vt->blk_nlvl; i++) if (vt->blk_views[i]) vkDestroyImageView(V.device, vt->blk_views[i], NULL);
    for (int l = 0; l < vt->blk_nlvl; l++) if (vt->blk_imgs[l]) { vkDestroyImage(V.device, vt->blk_imgs[l], NULL); vmem_free(vt->blk_mems[l]); }
    free(vt->blk_views); vt->blk_views = NULL; free(vt->blk_imgs); vt->blk_imgs = NULL; free(vt->blk_mems); vt->blk_mems = NULL;
    vt->blk_nlay = vt->blk_nlvl = 0; vt->blk_fmt = VK_FORMAT_UNDEFINED;
}
/* E037: the last 4096 destroyed images that held GPU-written content (memory, layout, frame) */
typedef struct { const uint8_t *mem; size_t size; int w, h, fmt, levels, target; long long frame; } Gone;
static Gone g_gone[4096]; static unsigned g_ngone;
static void vt_destroy(VTex *vt) {
    g_tset_gen++; g_tset_used = 0; g_tset_list_used = 0; g_ar_vtdrop++;      /* (cached texture sets may name this image's views) */
    g_rsm_gen++;                                   /* (and the sampler memo: resolve_sampler) */
    if (vt->t && nvn_front_tex_alive(vt->t) && vt->t->gpu_written && vt->t->mem) { Gone *g = &g_gone[g_ngone++ & 4095]; g->mem = vt->t->mem; g->size = vt->t->data_size; g->w = vt->t->b.width; g->h = vt->t->b.height;
        g->fmt = vt->t->b.format; g->levels = vt->t->b.levels; g->target = vt->t->b.target; g->frame = g_rframe; }
    vsh_remove(vt);
    blk_free(vt);
    if (vt->shadow) {
        VTex *sh = vt->shadow;
        for (VView *v = sh->views, *n; v; v = n) { n = v->next; vkDestroyImageView(V.device, v->view, NULL); free(v); }
        vkDestroyImage(V.device, sh->img, NULL); vmem_free(sh->mem); free(sh); vt->shadow = NULL; R.images_live--;
    }
    for (VView *v = vt->views, *n; v; v = n) { n = v->next; vkDestroyImageView(V.device, v->view, NULL); free(v); }
    vkDestroyImage(V.device, vt->img, NULL);
    vmem_free(vt->mem);
    VTL_LOCK();
    if (vt->prev) vt->prev->next = vt->next; else g_vtex_all = vt->next;
    if (vt->next) vt->next->prev = vt->prev;
    VTL_UNLOCK();
    vt->magic = 0xDEADDEAD; R.images_live--;
    free(vt);
}
static void garbage_collect(void) {
    int n = 0;
    LONG64 t0 = g_ngarbage ? tk() : 0;
    for (int i = 0; i < g_ngarbage; i++) if (g_garbage[i].serial <= R.done) vt_destroy(g_garbage[i].vt); else g_garbage[n++] = g_garbage[i];
    if (t0 && g_ngarbage - n >= 50) {              /* session 8: what destroying many images at once costs (the end of a screen) */
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        double ms = (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart;
        static int nl;
        if (ms > 10.0 && nl++ < 40) printf("nvn_vk_tex: frame %lld: %d images destroyed in %.1f ms\n", (long long)nvn_front_frame_next(), g_ngarbage - n, ms);
    }
    g_ngarbage = n;
}
/* Splat2nRecomp (E016): a finalized texture's image is dropped only after the render thread has finished SPLAT_DROP_DELAY (3) more
 * frames: the game runs ahead and frees textures that commands it already recorded (not yet run here) still use. Until then
 * nvn_front_tex_alive() says it is usable. 0 = drop at once (the old rule). */
static void vk_drop_now(Tex *t);
typedef struct { Tex *t; LONG64 at; } PendDrop;
static PendDrop *g_dpend; static int g_ndpend, g_dpend_cap;
static int drop_delay(void) { static int d = -1; if (d < 0) d = getenv("SPLAT_DROP_DELAY") ? atoi(getenv("SPLAT_DROP_DELAY")) : 3; return d; }
static void vk_drop(int kind, void *host) {
    if (kind != K_TEX) return;
    if (!drop_delay()) { vk_drop_now(host); return; }
    if (g_ndpend == g_dpend_cap) { g_dpend_cap = g_dpend_cap ? g_dpend_cap * 2 : 256; g_dpend = realloc(g_dpend, sizeof *g_dpend * (size_t)g_dpend_cap); }
    g_dpend[g_ndpend].t = host; g_dpend[g_ndpend++].at = g_rframe;
}
static void vk_drop_due(void) {      /* at each frame end (render thread) */
    int k = 0;
    for (int i = 0; i < g_ndpend; i++) { if (g_rframe - g_dpend[i].at >= drop_delay()) vk_drop_now(g_dpend[i].t); else g_dpend[k++] = g_dpend[i]; }
    g_ndpend = k;
}
static void vk_drop_now(Tex *t) {
    VTex *vt = t->vk;
    InterlockedExchange(&t->vk_dropped, 1);
    if (!vt) return;
    t->vk = NULL;
    for (int i = 0; i < 8; i++) if (RN.col[i].tex == t) { pass_end(); RN.col[i].tex = NULL; }
    if (RN.depth.tex == t) { pass_end(); RN.depth.tex = NULL; }
    if (--vt->refs > 0) return;      /* Splat2nRecomp (E016): other texture records still use this image */
    vsh_remove(vt);
    if (g_ngarbage == g_garbage_cap) { g_garbage_cap = g_garbage_cap ? g_garbage_cap * 2 : 256; g_garbage = realloc(g_garbage, sizeof *g_garbage * (size_t)g_garbage_cap); }
    g_garbage[g_ngarbage].vt = vt; g_garbage[g_ngarbage++].serial = R.serial + 1;       /* the command buffer being recorded may still name it */
}
static int lvl_(int v, int l) { v >>= l; return v > 0 ? v : 1; }
/* Track O. A temporary image of w x h (one level, one layer, the format of `like`) for an upload into, or a read-back from,
 * an image that is smaller than the game's texture. The command buffer is being recorded; the image goes when it has finished. */
static VTex *rs_temp(VTex *like, int w, int h) {
    VTex *vt = calloc(1, sizeof *vt);
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkMemoryRequirements rq;
    vt->magic = 0x56544558; vt->fmt = like->fmt; vt->aspect = like->aspect; vt->w = w; vt->h = h; vt->d = 1; vt->levels = 1; vt->layers = 1; vt->samples = 1;
    vt->bpb = like->bpb; vt->bw = like->bw; vt->bh = like->bh;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = vt->fmt; ci.extent.width = (uint32_t)w; ci.extent.height = (uint32_t)h; ci.extent.depth = 1; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(vkCreateImage(V.device, &ci, NULL, &vt->img));
    vkGetImageMemoryRequirements(V.device, vt->img, &rq);
    vt->mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VKC(vkBindImageMemory(V.device, vt->img, vt->mem.mem, vt->mem.off));
    vt->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VTL_LOCK(); vt->next = g_vtex_all; if (g_vtex_all) g_vtex_all->prev = vt; g_vtex_all = vt; VTL_UNLOCK();
    R.images_live++;
    if (g_ngarbage == g_garbage_cap) { g_garbage_cap = g_garbage_cap ? g_garbage_cap * 2 : 256; g_garbage = realloc(g_garbage, sizeof *g_garbage * (size_t)g_garbage_cap); }
    g_garbage[g_ngarbage].vt = vt; g_garbage[g_ngarbage++].serial = R.serial + 1;
    return vt;
}
/* PR #8 (stephenjayakar): track O, scale above 1 (supersampling): the present's reduction chain. One linear blit samples 2x2
 * texels per window pixel only when the picture is at most twice the window's size: a larger picture (2.0 in a window smaller
 * than the screen) would lose the samples between and alias. So the picture is first halved, each step a linear blit of
 * exactly 2:1 (the mean of 2x2 texels), until it is at most twice the window; then the usual blit. The images stay from frame
 * to frame; one of another size goes to the garbage list (the frames in flight may still read it). */
static VTex *g_rs_chain[6];
static VTex *rs_chain_image(int i, VTex *like, int w, int h) {
    VTex *vt = g_rs_chain[i];
    if (vt && vt->w == w && vt->h == h && vt->fmt == like->fmt) return vt;
    if (vt) {
        if (g_ngarbage == g_garbage_cap) { g_garbage_cap = g_garbage_cap ? g_garbage_cap * 2 : 256; g_garbage = realloc(g_garbage, sizeof *g_garbage * (size_t)g_garbage_cap); }
        g_garbage[g_ngarbage].vt = vt; g_garbage[g_ngarbage++].serial = R.serial + 1;
    }
    vt = calloc(1, sizeof *vt);
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkMemoryRequirements rq;
    vt->magic = 0x56544558; vt->fmt = like->fmt; vt->aspect = VK_IMAGE_ASPECT_COLOR_BIT; vt->w = w; vt->h = h; vt->d = 1; vt->levels = 1; vt->layers = 1; vt->samples = 1;
    vt->bpb = like->bpb; vt->bw = like->bw; vt->bh = like->bh;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = vt->fmt; ci.extent.width = (uint32_t)w; ci.extent.height = (uint32_t)h; ci.extent.depth = 1; ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKC(vkCreateImage(V.device, &ci, NULL, &vt->img));
    vkGetImageMemoryRequirements(V.device, vt->img, &rq);
    vt->mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VKC(vkBindImageMemory(V.device, vt->img, vt->mem.mem, vt->mem.off));
    vt->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VTL_LOCK(); vt->next = g_vtex_all; if (g_vtex_all) g_vtex_all->prev = vt; g_vtex_all = vt; VTL_UNLOCK();
    R.images_live++;
    return g_rs_chain[i] = vt;
}
/* PR #8 (stephenjayakar): halves the rectangle s4 (x, y, w, h) of *src while it is more than twice dw x dh; *src and s4 then
 * name the last step. The command buffer is being recorded, no pass is open, *src is in TRANSFER_SRC_OPTIMAL. */
static LONG64 g_rs_reduce_steps, g_rs_reduce_skipped;
static void rs_reduce(VTex **src, int s4[4], int dw, int dh) {
    if (s4[2] <= 2 * dw && s4[3] <= 2 * dh) return;
    /* PR #8 review: the steps are linear blits between images of the window texture's format: without blit and linear-filter
     * support for that format the picture goes to the window with the single present blit, as before (counted at exit) */
    if (!fmt_supported((*src)->fmt, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) { g_rs_reduce_skipped++; return; }
    for (int i = 0; i < 6 && (s4[2] > 2 * dw || s4[3] > 2 * dh); i++) {
        int nw = s4[2] > 2 * dw ? (s4[2] + 1) / 2 : s4[2], nh = s4[3] > 2 * dh ? (s4[3] + 1) / 2 : s4[3];
        VTex *d = rs_chain_image(i, *src, nw, nh);
        VkImageBlit b;
        image_barrier(d->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.dstSubresource = b.srcSubresource;
        b.srcOffsets[0].x = s4[0]; b.srcOffsets[0].y = s4[1]; b.srcOffsets[1].x = s4[0] + s4[2]; b.srcOffsets[1].y = s4[1] + s4[3]; b.srcOffsets[1].z = 1;
        b.dstOffsets[1].x = nw; b.dstOffsets[1].y = nh; b.dstOffsets[1].z = 1;
        vkCmdBlitImage(R.cmd, (*src)->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        image_barrier(d->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        d->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        *src = d; s4[0] = s4[1] = 0; s4[2] = nw; s4[3] = nh;
        g_rs_reduce_steps++;
    }
}
static VkFilter rs_filter(VTex *vt) { return vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT && fmt_supported(vt->fmt, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; }
/* Texels of the game's grid (w x h at `off` of the stream ring, for the rectangle x, y of one level) into a scaled image:
 * through a temporary image of the game's size and a filtered blit. The command buffer is being recorded, no pass is open. */
static void rs_upload(VTex *vt, int level, int layer, uint64_t off, uint32_t rowlen, uint32_t rows, int x, int y, int w, int h) {
    int lw = lvl_(vt->w, level), lh = lvl_(vt->h, level);
    VkBufferImageCopy c;
    VkImageBlit b;
    if (w <= 0 || h <= 0) return;
    if (!fmt_supported(vt->fmt, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) { nvn_vk_missing("resolution scale: an upload into a scaled texture whose format cannot be blitted"); return; }
    VTex *tmp = rs_temp(vt, w, h);
    memset(&c, 0, sizeof c); memset(&b, 0, sizeof b);
    c.bufferOffset = off; c.bufferRowLength = rowlen; c.bufferImageHeight = rows;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w; c.imageExtent.height = (uint32_t)h; c.imageExtent.depth = 1;
    vt_layout(tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(R.cmd, R.ring, tmp->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    vt_layout(tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1;
    b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.dstSubresource.mipLevel = (uint32_t)level; b.dstSubresource.baseArrayLayer = (uint32_t)layer; b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = w; b.srcOffsets[1].y = h; b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = rs_edge(x, vt->sx, lw); b.dstOffsets[0].y = rs_edge(y, vt->sy, lh); b.dstOffsets[1].x = rs_edge(x + w, vt->sx, lw); b.dstOffsets[1].y = rs_edge(y + h, vt->sy, lh); b.dstOffsets[1].z = 1;
    if (b.dstOffsets[1].x <= b.dstOffsets[0].x || b.dstOffsets[1].y <= b.dstOffsets[0].y) return;
    vkCmdBlitImage(R.cmd, tmp->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, rs_filter(vt));
    g_rs_up++;
}
/* 2026-12-16 OVERLAP step 2a: the Vulkan half of texture work. vt_put (capture) reads the texels into the ring and queues
 * the copy; the clear of a new image is queued too. up_flush (record) records them in order: at the end of vt_get2_
 * unless a caller holds g_up_defer, and always before a ring wrap (the queued copies read ring space a wrap reuses). */
/* E082 trace (SPLAT_TEXTRACE=<w>x<h>): the textures of that size are followed from their upload (ring bytes, record, readback every frame) */
static int g_tt_w = -1, g_tt_h; static Tex *g_tt[16]; static int g_tt_n, g_tt_last[16]; static uint64_t g_tt_off[16], g_tt_len[16], g_tt_mh[16];
static int tt_match(const Tex *t) { if (g_tt_w < 0) { g_tt_w = 0; const char *e = getenv("SPLAT_TEXTRACE"); if (e) sscanf(e, "%dx%d", &g_tt_w, &g_tt_h); } return g_tt_w && t && (int)t->b.width == g_tt_w && (int)t->b.height == g_tt_h; }
static uint64_t tt_hash(const uint8_t *p, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }
static void tt_watch_add(Tex *t) { for (int i = 0; i < g_tt_n; i++) if (g_tt[i] == t) return; if (g_tt_n < 16) { g_tt_last[g_tt_n] = -1; g_tt_len[g_tt_n] = 0; g_tt[g_tt_n++] = t; } }
enum { UPQ_CLEAR, UPQ_COPY, UPQ_RS };
typedef struct { VTex *vt; int kind, level, layer, w, h, d, ox, oy, oz; uint32_t rowlen; uint64_t off; LONG64 seq; uint64_t tck, tn; } UpQ;      /* tck, tn: E082 trace (ring bytes checked at record) */      /* ox, oy, oz: write_region's offset */
static UpQ *g_upq; static volatile int g_upq_n; static int g_upq_cap, g_upq_head; static __declspec(thread) int g_up_defer;
static __declspec(thread) int g_ov_phase, g_ov_op; static __declspec(thread) LONG64 g_ov_cur;
static void *arena_grow(void *a, int *cap, int need, size_t el);
static int g_seg_live;      /* MTREC: the record thread is walking a segment (the upload queue is not reset under it) */      /* OVERLAP: 1 capture walk, 2 record walk; the sequence number of the op being walked */
static LONG64 g_upq_max;
static void up_push(int kind, VTex *vt, int level, int layer, int w, int h, int d, uint64_t off, uint32_t rowlen) {
    g_upq = arena_grow(g_upq, &g_upq_cap, g_upq_n + 1, sizeof *g_upq);
    UpQ *u = &g_upq[g_upq_n]; u->vt = vt; InterlockedIncrement((volatile LONG *)&vt->upq); u->kind = kind; u->level = level; u->layer = layer; u->w = w; u->h = h; u->d = d; u->off = off; u->rowlen = rowlen; u->tck = u->tn = 0; u->ox = u->oy = u->oz = 0; u->seq = g_ov_phase ? g_ov_cur : 0;
    _ReadWriteBarrier(); g_upq_n = g_upq_n + 1;      /* (published after the entry is written: the record thread reads it) */
    if (g_upq_n > g_upq_max) g_upq_max = g_upq_n;
}
static void up_flush_upto(LONG64 lim) {      /* OVERLAP 4: the queued work of the ops up to sequence lim (the record walk) */
    while (g_upq_head < g_upq_n && g_upq[g_upq_head].seq <= lim) {
        UpQ *u = &g_upq[g_upq_head++]; VTex *vt = u->vt; InterlockedDecrement((volatile LONG *)&vt->upq);
        if (u->kind == UPQ_CLEAR) {      /* an image nothing was written to reads as zero (the OpenGL driver's behaviour) */
            VkImageSubresourceRange sr = {vt->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
            vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            if (!u->level) continue;
            CKPT_OP("clear of a new image (image, w, h, levels)", vt->img, vt->w, vt->h, vt->levels);
            if (vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT) { VkClearColorValue z; memset(&z, 0, sizeof z); vkCmdClearColorImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
            else { VkClearDepthStencilValue z = {0.0f, 0}; vkCmdClearDepthStencilImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
            /* E082 (2026-12-22): the clear must finish before the upload copy that follows it (same layout, so vt_layout adds no
             * barrier): without this the GPU ran them overlapped and part of the clear landed after the copy (UI pictures made
             * during loading partly black: Zapfish notice icon, comic panels, a button sheet; every level). SPLAT_CLEARBAR=0: off. */
            {   static int cb = -1; if (cb < 0) cb = !(getenv("SPLAT_CLEARBAR") && !atoi(getenv("SPLAT_CLEARBAR")));
                if (cb) { VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = vt->img; b.subresourceRange = sr;
                    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(R.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b); } }
            continue;
        }
        pass_end(); cmd_begin();
        if (u->kind == UPQ_RS) { rs_upload(vt, u->level, u->layer, u->off, u->rowlen, 0, u->ox, u->oy, u->w, u->h); continue; }      /* track O: the texture's own memory holds the game's size */
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy c;
        memset(&c, 0, sizeof c);
        c.bufferOffset = u->off; c.bufferRowLength = u->rowlen;
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.mipLevel = (uint32_t)u->level; c.imageSubresource.baseArrayLayer = vt->is3d ? 0 : (uint32_t)u->layer; c.imageSubresource.layerCount = 1;
        c.imageOffset.x = u->ox; c.imageOffset.y = u->oy; c.imageOffset.z = vt->is3d ? u->oz : 0;
        c.imageExtent.width = (uint32_t)u->w; c.imageExtent.height = (uint32_t)u->h; c.imageExtent.depth = (uint32_t)(vt->is3d ? u->d : 1);
        CKPT_OP("upload or copy into a texture (image, level, layer, w)", vt->img, u->level, u->layer, u->w);
        if (u->tn) { uint64_t h2 = tt_hash((const uint8_t *)R.ring_mem.map + u->off, (size_t)u->tn); printf("splat_textrace: frame %lld: copy of %dx%d level %d RECORDED from ring +0x%llx: ring bytes %s since they were put%c", (long long)g_rframe, vt->w, vt->h, u->level, (unsigned long long)u->off, h2 == u->tck ? "unchanged" : "CHANGED", 10); }
        vkCmdCopyBufferToImage(R.cmd, R.ring, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    }
    if (g_upq_head == g_upq_n && !g_seg_live) g_upq_head = g_upq_n = 0;
}
static void up_flush(void) { up_flush_upto(0x7fffffffffffffffLL); }
static __declspec(thread) VTex *g_put_vt;
static uint32_t g_fmt_hist[256];                   /* images made per NVN format (printed with the totals) */
static Tex *g_e035_tex;                             /* E035: the last texture e035_note saw (the wall-ink tile table) */
/* E035 test aid (SPLAT_CPUTEX_FORCE=<w>x<h>): every Vulkan-side write into a texture of that size */
/* E081 (2026-12-21): which path marks a COMPRESSED texture GPU-written (they cannot be render targets: only copies, image
 * sharing or clears do it, and the mark stops every later upload from guest memory). One line per texture, 60 at most. */
static void gw_note(Tex *t, const char *site) {
    Fmt f;
    if (!t || t->gpu_written || t->gw_said || !nvn_front_fmt(t->b.format, &f) || f.kind != 4) return;
    t->gw_said = 1;
    static volatile LONG n; if (InterlockedIncrement(&n) > 60) return;
    printf("splat_gw: E081: frame %lld: %dx%d format 0x%x levels %d mem %p marked GPU-written by %s%c", (long long)nvn_front_frame_next(), t->b.width, t->b.height, t->b.format, nvn_front_tex_levels(t), (void *)t->mem, site, 10);
}
static void e035_note(const Tex *t, const char *what, int a, int b, int c, int d) {
    static int fw = -1, fh; if (fw < 0) { fw = 0; const char *e = getenv("SPLAT_CPUTEX_FORCE"); if (!e) e = getenv("SPLAT_CPUTEX_LOG"); if (e) sscanf(e, "%dx%d", &fw, &fh); }
    if (!fw || !t || (int)t->b.width != fw || (int)t->b.height != fh) return;
    g_e035_tex = (Tex *)t;
    static volatile LONG n; if (InterlockedIncrement(&n) > 200) return;
    printf("splat_e035w: frame %lld %s (%d %d %d %d) vk %p%c", nvn_front_frame_next(), what, a, b, c, d, (void *)t->vk, 10); fflush(stdout);
}
static void vt_put(Tex *t, int level, int layer, int w, int h, int d, const void *data, size_t size, int rgba8, int64_t row_stride) {
    e035_note(t, "vt_put (upload from guest memory)", level, layer, w, h);
    VTex *vt = g_put_vt;
    uint8_t *tmp = NULL;
    (void)t;
    if (level >= vt->levels) return;
    if (vt->expand && !rgba8) {                    /* 3 components -> 4, the fourth is one */
        static const uint8_t csize[12] = {1, 1, 1, 1, 2, 2, 2, 2, 2, 4, 4, 4};
        static const uint32_t one[12] = {255, 127, 1, 1, 0x3C00, 65535, 32767, 1, 1, 0x3F800000, 1, 1};
        int cs = csize[vt->expand - 1];
        size_t n = (size_t)w * h * d, stride = row_stride ? (size_t)row_stride : (size_t)w * 3 * cs;
        tmp = malloc(n * 4 * cs);
        for (size_t y = 0; y < (size_t)h * d; y++)
            for (size_t x = 0; x < (size_t)w; x++) { uint8_t *o = tmp + (y * w + x) * 4 * cs; memcpy(o, (const uint8_t *)data + y * stride + x * 3 * cs, 3 * (size_t)cs); memcpy(o + 3 * cs, &one[vt->expand - 1], (size_t)cs); }
        data = tmp; size = n * 4 * cs; row_stride = 0;
    }
    uint64_t off = ring_raw(data, size);           /* may submit what was recorded so far (a wrap records the queue first) */
    free(tmp);
    R.upload_bytes += (LONG64)size;
    if (!vt->is3d && (uint32_t)layer >= (uint32_t)vt->layers) return;
    if (vt->rs && vt->is3d) return;
    up_push(vt->rs ? UPQ_RS : UPQ_COPY, vt, level, layer, w, h, d, off, row_stride && vt->bpb ? (uint32_t)(row_stride / vt->bpb) : 0);
    if (tt_match(t)) { UpQ *u = &g_upq[g_upq_n - 1]; u->tn = size; u->tck = tt_hash((const uint8_t *)R.ring_mem.map + off, (size_t)size); size_t z = 0; for (size_t i = 0; i < size && i < 4096; i++) z += ((const uint8_t *)R.ring_mem.map)[off + i] == 0;
        printf("splat_textrace: frame %lld: level %d put at ring +0x%llx (%zu bytes, zero bytes in the first 4 KB %zu); image block %d +0x%llx size 0x%llx; queue %d deferred %d phase %d%c", (long long)g_rframe, level, (unsigned long long)off, size, z, vt->mem.block, (unsigned long long)vt->mem.off, (unsigned long long)vt->mem.size, g_upq_n, g_up_defer, g_ov_phase, 10); tt_watch_add(t);
        for (int i = 0; i < g_tt_n; i++) if (g_tt[i] == t && level == 0 && layer == 0) { g_tt_off[i] = off; g_tt_len[i] = size; g_tt_mh[i] = tt_hash(t->mem, t->data_size); } }
}
/* The image of a texture: made at first use, and holding what the guest memory holds (unless the GPU wrote it). */
/* Session 8: textures made and read AHEAD of their first draw (tex_ahead, below), and what is still made at a draw. */
static LONG64 g_ta_n, g_ta_bytes, g_ta_tk, g_ta_max_tk, g_late_n, g_late_tk, g_late_fight_n, g_late_fight_tk, g_up_fr_tk, g_up_fr_bytes;
static int g_up_fr_n, g_ta_inside;
static LONG64 g_bi[5]; static int g_bi_on;         /* splat_bigtime (SPLAT_UNCOMPLOG) */
/* 2026-11-29 (SPLAT_SPIKELOG): why the textures a frame made at their use were not made ahead (tex_ahead), by class:
 * 0 new (tex_ahead had not seen the record yet), 1 pending (seen, waiting for its turn: budget / fight rule / 2-frame delay),
 * 2 skipped: not block-compressed, 3 skipped: other rule (GPU-written, no memory, multisample), 4 read again (memory changed) */
enum { UC_NEW, UC_PEND, UC_UNCOMP, UC_OTHER, UC_REREAD, UC_N };
static struct { int n; LONG64 tk, bytes, age_min, age_max; } g_uc[UC_N];
static volatile LONG g_load_hold;                  /* 2026-12-15: a game holds ITS loading screen for our work (nvn_vk_load_hold): every frame counts as loading for tex_ahead */
static int g_ta_npend, g_ta_ready;                 /* ready: kept only for age or budget (tex_ahead WILL take them; nvn_vk_load_work) */                             /* tex_ahead's pending list length after its last run */
static struct { int n; LONG64 tk, bytes, age_min, age_max; } g_uc_dip[UC_N];      /* g_uc of the frame just ended (the dip report) */
static const char *const k_uc_name[UC_N] = {"new", "pending", "not-compressed", "other-rule", "re-read"};
static long long uc_nonzero(Tex *t) {      /* SPLAT_UNCOMPLOG: 8-byte words of the texture's memory that are not zero */
    if (!t->mem) return -1; const uint64_t *w = (const uint64_t *)t->mem; long long n = 0; size_t k = t->data_size / 8;
    for (size_t i = 0; i < k; i++) n += w[i] != 0; return n;
}
static void uc_note(Tex *t, int created, long long as0, LONG64 d, LONG64 bytes) {
    int c; Fmt f;
    if (!created) c = UC_REREAD;
    else if (as0 == 0) c = UC_NEW;
    else if (as0 > 0) c = UC_PEND;
    else c = nvn_front_fmt(t->b.format, &f) && f.kind == 4 ? UC_OTHER : UC_UNCOMP;
    LONG64 age = t->ta_born ? g_cur_frame + 1 - t->ta_born : 0;
    {   static int ul = -1; if (ul < 0) ul = getenv("SPLAT_UNCOMPLOG") != NULL;      /* 2026-12-10 perf: which big uncompressed textures a frame reads at their use */
        if (ul && ((c != UC_NEW && c != UC_PEND && bytes >= (1 << 20)) || d * 1000 >= 5 * tkf_uc())) { static int nl; if (nl++ < 300) printf("splat_uncomp: frame %lld %s %dx%dx%d lv%d fmt 0x%x flags 0x%x %.1f MB %.1f ms age %lld gpuw %d '%s' nonzero %lld of %lld words\n",
            (long long)g_cur_frame, k_uc_name[c], t->b.width, t->b.height, t->b.depth, t->b.levels, t->b.format, t->b.flags, bytes / 1048576.0, d * 1000.0 / tkf_uc(), (long long)age, t->gpu_written, nvn_label_get(t->guest), uc_nonzero(t), t->mem ? (long long)(t->data_size / 8) : -1LL); } }
    if (!g_uc[c].n || age < g_uc[c].age_min) g_uc[c].age_min = age;
    if (!g_uc[c].n || age > g_uc[c].age_max) g_uc[c].age_max = age;
    g_uc[c].n++; g_uc[c].tk += d; g_uc[c].bytes += bytes;
}
static volatile LONG g_in_fight;                   /* nvn_vk_m4.c (included further down) */
static const char *volatile g_dip_area;            /* the scene for the dip report (defined below); also in stagemiss.txt */
static int g_psplit = -1;      /* SPLAT_PREPSPLIT=1: the texture-part timers below (off: ~18k clock reads per frame saved) */
#define STK() (g_psplit > 0 ? tk() : 0)
static LONG64 g_zero_skip_n, g_zero_skip_bytes;      /* uploads left out: all-zero memory over a freshly cleared image */
static int mem_all_zero(const uint8_t *p, size_t n) {
    const uint64_t *w = (const uint64_t *)p; size_t k = n / 8, i = 0;
    for (; i + 8 <= k; i += 8) if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return 0;
    for (; i < k; i++) if (w[i]) return 0;
    for (size_t j = k * 8; j < n; j++) if (p[j]) return 0;
    return 1;
}
static LONG64 g_vtc[4];      /* 2026-12-02: vt_get split: change check ticks, upload ticks, checks, uploads */
static VTex *vt_get2_(Tex *t, int sync) {
    VTex *vt = t->vk;
    LONG64 tu0 = 0, ub0 = R.upload_bytes;
    long long as0 = t->ahead_seen; int created = 0, zeroed = 0;      /* SPLAT_SPIKELOG classes (uc_note); zeroed: cleared to 0 just now */
    if (!vt && !t->vk_dropped && (vt = vsh_find(t)) != NULL) {      /* Splat2nRecomp (E016): the image of this memory already exists */
        vt->refs++; t->vk = vt; gw_note(t, "image sharing (vsh_find)"); t->gpu_written = 1; t->uploaded = 1; g_vsh_shared++;
        e035_note(t, "shares the image of another texture at this memory", vt->w, vt->h, vt->fmt, 0);
    }
    if (!vt) {
        tu0 = tk(); created = 1;
        TexBuilder *b = &t->b;
        Fmt f;
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        vt = calloc(1, sizeof *vt);
        vt->magic = 0x56544558; vt->t = t;
        vt->fmt = tex_vkfmt(b->format, &vt->expand, &vt->decode);
        if (!vt->fmt || !nvn_front_fmt(b->format, &f)) { static char msg[80]; snprintf(msg, sizeof msg, "texture format 0x%x", b->format); nvn_vk_missing(msg); vt->fmt = VK_FORMAT_R8G8B8A8_UNORM; nvn_front_fmt(0x25, &f); }
        vt->bpb = vt->decode ? 4 : vt->expand ? f.bpb / 3 * 4 : f.bpb; vt->bw = vt->decode ? 1 : f.bw; vt->bh = vt->decode ? 1 : f.bh;
        vt->aspect = fmt_aspect(vt->fmt);
        vt->w = b->width > 0 ? b->width : 1; vt->h = b->height > 0 ? b->height : 1; vt->d = b->depth > 0 ? b->depth : 1;
        vt->levels = nvn_front_tex_levels(t); vt->layers = nvn_front_tex_layers(t); vt->samples = b->samples > 1 ? b->samples : 1; vt->is3d = b->target == 2;
        if (b->target == 0 || b->target == 3) { ci.imageType = VK_IMAGE_TYPE_1D; vt->h = 1; if (b->target == 3) vt->layers = b->height > 0 && b->depth <= 1 ? b->height : vt->layers; }
        else ci.imageType = vt->is3d ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        if (RS_ON && (b->target == 1 || b->target == 5) && vt->layers == 1 && !vt->decode && rs_screen_class(vt->w, vt->h) && !(rs_ui_native() && wintex_is(t)) &&
            (vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT || (f.kind != 4 && fmt_supported(vt->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)))) {      /* track O: a screen-class target */
            int gw = vt->w, gh = vt->h, lv = 1;
            vt->w = (int)((float)gw * rs_scale() + 0.5f); vt->h = (int)((float)gh * rs_scale() + 0.5f);
            if (vt->w < 1) vt->w = 1; if (vt->h < 1) vt->h = 1;
            vt->rs = 1; vt->sx = (float)vt->w / (float)gw; vt->sy = (float)vt->h / (float)gh;
            while ((vt->w >> lv) || (vt->h >> lv)) lv++;
            if (vt->levels > lv) vt->levels = lv;
            g_rs_images++;
        }
        ci.format = vt->fmt; ci.extent.width = (uint32_t)vt->w; ci.extent.height = (uint32_t)vt->h; ci.extent.depth = (uint32_t)(vt->is3d ? vt->d : 1);
        ci.mipLevels = (uint32_t)vt->levels; ci.arrayLayers = (uint32_t)(vt->is3d ? 1 : vt->layers); ci.samples = (VkSampleCountFlagBits)vt->samples; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        int can_color = vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT && f.kind != 4 && !vt->decode && fmt_supported(vt->fmt, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
        if (can_color) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT) ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (vt->is3d && can_color) ci.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;      /* E016 (2026-11-26): slices of a 3D image as render targets (the tone map's 8x8x8 grading cube) */
        if (ci.imageType == VK_IMAGE_TYPE_2D && vt->w == vt->h && vt->layers >= 6 && vt->samples == 1) ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        g_bi[0] = tk(); g_bi_on = 0;
        VkResult r = vkCreateImage(V.device, &ci, NULL, &vt->img);
        if (r != VK_SUCCESS) vkd_fail("vkCreateImage (NVN format 0x%x -> %d, target %d, %dx%dx%d, %d levels, %d layers, %d samples): %s", b->format, (int)vt->fmt, b->target, vt->w, vt->h, vt->d, vt->levels, vt->layers, vt->samples, vk_result_name(r));
        VkMemoryRequirements rq;
        vkGetImageMemoryRequirements(V.device, vt->img, &rq);
        g_fmt_bytes[b->format & 255] += (LONG64)rq.size; g_fmt_n[b->format & 255]++;
        if (getenv("SPLAT_BIGIMG") && rq.size > (8u << 20)) { static LONG n; if (InterlockedIncrement(&n) <= 60) printf("splat_bigimg: %llu MB: format 0x%x -> vk %d%s, %dx%dx%d, %d levels, %d layers, target %d\n", (unsigned long long)(rq.size >> 20), b->format, (int)vt->fmt, vt->decode ? " (decoded)" : "", vt->w, vt->h, vt->d, vt->levels, vt->layers, b->target); }
        if (vt->rs) g_rs_bytes += (LONG64)rq.size;      /* PR #8 review: what the scaled images take (0 at scale 1.0: vt->rs is never set) */
        g_bi[1] = tk();
        vt->mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VKC(vkBindImageMemory(V.device, vt->img, vt->mem.mem, vt->mem.off));
        g_bi[2] = tk(); g_bi_on = rq.size > (16u << 20);
        vt->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VTL_LOCK(); vt->next = g_vtex_all; if (g_vtex_all) g_vtex_all->prev = vt; g_vtex_all = vt; VTL_UNLOCK();
        t->vk = vt; vt->refs = 1; vsh_add(vt, t);
        e035_note(t, "new image for this texture", vt->w, vt->h, vt->fmt, (int)(intptr_t)((uintptr_t)t->mem & 0x7fffffff));
        if (g_e035_tex == t) { g_e035_blk = vt->mem.block; g_e035_off = vt->mem.off; g_e035_size = vt->mem.size;
            printf("splat_e035m: wall table image at block %d +0x%llx size 0x%llx%c", vt->mem.block, (unsigned long long)vt->mem.off, (unsigned long long)vt->mem.size, 10); }
        R.images++; R.images_live++; nvn_front_count(5, 1);
        g_fmt_hist[b->format & 255]++;
        if (can_color || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {      /* an image nothing was written to reads as zero (the OpenGL driver's behaviour, which the comparison saw) */
            up_push(UPQ_CLEAR, vt, vt->samples == 1, 0, 0, 0, 0, 0, 0);      /* recorded by up_flush (OVERLAP 2a); level = 1: clear, 0: layout only (multisample) */
            if (vt->samples == 1) zeroed = !vt->expand && !vt->decode;
        }
    }
    vt_check(vt);
    if (g_bi_on) g_bi[3] = tk();
    LONG64 tc0 = STK(); int tch = sync && nvn_front_tex_changed(t); g_vtc[0] += STK() - tc0; g_vtc[2]++;
    {   /* texture safety net test aid: SPLAT_TEXTRACE=<w>x<h>: every changed-check of textures of that size that uploads */
        static int tw = -1, th; if (tw < 0) { tw = 0; const char *e = getenv("SPLAT_TEXTRACE"); if (e) sscanf(e, "%dx%d", &tw, &th); }
        if (tw && (int)t->b.width == tw && (int)t->b.height == th && (tch || created)) { static int nt; if (nt++ < 200) {
            size_t z = 0, n = t->data_size < 65536 ? t->data_size : 65536; for (size_t i = 0; i < n && t->mem; i++) z += t->mem[i] == 0;
            printf("splat_textrace: frame %lld mem %p: %s%s; ov_phase %d ahead %d defer %d; zero bytes in memory %zu of %zu\n", (long long)g_rframe, (void *)t->mem, created ? "new image " : "", tch ? "UPLOAD" : "no upload",
                   g_ov_phase, g_ta_inside, g_up_defer, z, n); fflush(stdout); } }
    }
    if (g_bi_on) g_bi[4] = tk();
    if (tch) {
        tc0 = STK();
        if (!tu0) tu0 = tk();
        g_put_vt = vt;
        if (g_ov_phase != 1) cmd_begin();      /* (MTREC: the capture walk queues the copy, the record thread records it) */
        if (splat_passlog_on() && (splat_passlog_full() || (g_szf_w && t->b.width == g_szf_w && t->b.height == g_szf_h)))      /* E037 */
        {
            printf("splat_upl: draw %lld texture %dx%d format 0x%x mem %p: read again from guest memory (%s)\n", (long long)R.frame_draws, t->b.width, t->b.height, t->b.format, (void *)t->mem, created ? "new image" : "changed");
            {   /* E037: a GPU-written image over the same guest memory (aliasing with another size / format)? */
                const uint8_t *lo = t->mem, *hi = t->mem + t->data_size; int na = 0;
                for (VTex *o = g_vtex_all; o && na < 8; o = o->next) {
                    Tex *ot = o->t; if (!ot || ot == t || !ot->gpu_written || !ot->mem || ot->dead) continue;
                    if (ot->mem < hi && ot->mem + ot->data_size > lo) { na++;
                        printf("splat_alias: %dx%d f0x%x mem %p..+%zu overlaps GPU-written %dx%d f0x%x levels %d layers %d target %d mem %p..+%zu (vsh %s)\n", t->b.width, t->b.height, t->b.format, (void *)t->mem, t->data_size,
                               ot->b.width, ot->b.height, ot->b.format, ot->b.levels, nvn_front_tex_layers(ot), (int)ot->b.target, (void *)ot->mem, ot->data_size, vsh_same(ot, t) ? "same" : "differs"); }
                }
                for (unsigned k = 0; k < 4096 && k < g_ngone; k++) { const Gone *g = &g_gone[(g_ngone - 1 - k) & 4095];
                    if (g->mem < hi && g->mem + g->size > lo) { printf("splat_alias:   a GPU-written %dx%d f0x%x levels %d target %d image at %p..+%zu was DESTROYED at frame %lld (now %lld)\n", g->w, g->h, g->fmt, g->levels, g->target, (void *)g->mem, g->size, g->frame, (long long)g_rframe); if (++na > 12) break; } }
                if (!na) printf("splat_alias: %dx%d f0x%x mem %p: no GPU-written image overlaps it\n", t->b.width, t->b.height, t->b.format, (void *)t->mem);
            }
            static int upl_dump = -1; if (upl_dump < 0) upl_dump = getenv("SPLAT_UPL_DUMP") != NULL;
            if (upl_dump && t->mem && !t->b.packaged && t->data_size <= (16u << 20)) {      /* E037: the guest bytes as uploaded, to check them offline */
                char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%supl_%lld_%p_%dx%d_f%x.bin", dir ? dir : "", dir ? "/" : "", (long long)g_rframe, (void *)t->mem, t->b.width, t->b.height, t->b.format);
                FILE *fp = fopen(path, "wb"); if (fp) { fwrite(t->mem, 1, t->data_size, fp); fclose(fp); }
            }
        }
        /* 2026-12-10 perf pass: a new image is cleared to 0 above; when the guest memory is all zero as well (the game's
         * fresh render targets, cube maps and paint maps: 32 + 28 + 4 MB at the Plaza arrival, 50-90 ms of deswizzle and
         * copy), the read adds nothing. The hash nvn_front_tex_changed just stored is that of the zeros, so a later CPU
         * write is still seen and uploaded. SPLAT_ZERO_SKIP=0: off. */
        static int zs = -1; if (zs < 0) zs = !(getenv("SPLAT_ZERO_SKIP") && !atoi(getenv("SPLAT_ZERO_SKIP")));
        if (zs && zeroed && t->mem && !t->b.packaged && t->data_size >= (64u << 10) && mem_all_zero(t->mem, t->data_size)) { g_zero_skip_n++; g_zero_skip_bytes += (LONG64)t->data_size; }
        else
        if (!nvn_front_tex_read(t, vt->decode, vt_put)) { static int n; if (n++ < 20) printf("nvn_vk: texture %dx%d format 0x%x: its memory is not readable; not uploaded\n", t->b.width, t->b.height, t->b.format); }
        R.uploads++;
        g_vtc[1] += STK() - tc0; g_vtc[3]++;
    }
    if (g_ov_phase == 2) up_flush_upto(g_ov_cur); else if (!g_up_defer) up_flush();
    if (g_bi_on) {      /* 2026-12-12 (A06: a 64 MB render target made at its use took 68 ms): where the time of a big new image goes */
        g_bi_on = 0; LONG64 e = tk(); double kq = 1000.0 / tkf_uc();
        static int bl = -1; if (bl < 0) bl = getenv("SPLAT_UNCOMPLOG") != NULL;
        if (bl) printf("splat_bigtime: frame %lld %dx%d fmt 0x%x: create %.1f alloc+bind %.1f clear+layout %.1f changed-check %.1f read %.1f ms\n", (long long)g_cur_frame, t->b.width, t->b.height, t->b.format,
                       (g_bi[1] - g_bi[0]) * kq, (g_bi[2] - g_bi[1]) * kq, (g_bi[3] - g_bi[2]) * kq, (g_bi[4] - g_bi[3]) * kq, (e - g_bi[4]) * kq);
    }
    if (tu0 && !g_ta_inside) {                     /* made or read again at its use (a draw, a copy, a target): the frame pays */
        LONG64 d = tk() - tu0;
        g_up_fr_tk += d; g_up_fr_n++; g_up_fr_bytes += R.upload_bytes - ub0;
        uc_note(t, created, as0, d, R.upload_bytes - ub0);
        g_late_n++; g_late_tk += d;
        if (g_in_fight) { g_late_fight_n++; g_late_fight_tk += d; }
    }
    return vt;
}
static uint32_t g_ov_batch = 1; static LONG64 g_ov_uncap, g_ov_late;
static VTex * vt_get2(Tex *t, int sync) {
    if (g_ov_phase == 2 && t->vk) { VTex *v = t->vk; if (v->capg != g_ov_batch) g_ov_uncap++; return v; }      /* OVERLAP 4: the capture walk checked it */
    if (g_ov_phase == 2) { g_ov_late++;      /* made in the record walk: its texels are read now (counted; the guard counts it too) */
        static int nl; if (nl++ < 12) printf("splat_overlap: image first asked in a record walk: op %d, texture %dx%d f0x%x flags 0x%x vk_dropped %d dead %d%c", g_ov_op, t->b.width, t->b.height, t->b.format, t->b.flags, (int)t->vk_dropped, (int)t->dead, 10); }
    OV_BEGIN(); VTex * r_ = vt_get2_(t, sync); OV_END(OVK_TEX);
    if (g_ov_phase == 1) r_->capg = g_ov_batch;
    return r_;
}
static VTex *vt_get(Tex *t) { return vt_get2(t, 1); }
/* Session 8, render thread, after every present. A texture used to get its image, and its texels read out of the game's
 * memory (hash, de-swizzle, copy into the stream ring), at the first draw that sampled it: the first frame of a fight paid
 * 37-50 ms for the stage's and the fighters' textures (runs s7fn2 / s7gn2, frames 1804-1823). Here every block-compressed
 * texture the game has made (nvnTextureInitialize) and not yet drawn with is given its image two frames after the render
 * thread first saw it, under a time budget per frame (4 ms outside a fight, 1 ms in one; one texture is always taken, so a
 * very large one can exceed it): the loading screen absorbs the work. Only compressed formats: they cannot be render
 * targets, so nothing the GPU is about to write is touched; if the game fills the memory later, the draw sees the change
 * (nvn_front_tex_changed) and reads it again, as before. SSBU_VK_TEXAHEAD=0 = as before (everything at the first draw). */
static int fight_recent(void);                     /* nvn_vk_m4.c */
static void present_progress(float frac);          /* session 11: the held loading screen presented again with the progress bar (defined above vk_present) */
static LONG64 g_ovl_presents, g_ovl_frames;        /* extra presents of a held loading screen; normal frames drawn with the thin bar */
static int holdlog_on(void);
/* 2026-12-15 (A07 mission start: a 64 MB 4096x4096 render target made at its first use spent 75 ms in vkAllocateMemory; the
 * game makes it AFTER its loading screen, so it cannot be made earlier): the sizes of big blocks that had to be allocated
 * in gameplay frames are remembered (cache/vk/big_blocks.txt, across runs), and while a game holds its loading screen
 * (nvn_vk_load_hold) blocks of those sizes are allocated into the kept list (g_bigk, bigkeep_cap), one per frame. The image
 * made later takes one (vmem_alloc: same memory type, 1 to 1.5 times its size). The hold waits for them (nvn_vk_load_work).
 * SPLAT_BIGRESERVE=0: off. */
static const char *vkc_file(const char *name);
static struct { uint32_t type; uint64_t size; } g_bh[24];
static int g_nbh, g_bh_loaded, g_bh_pending, g_bh_on = -1;
static LONG64 g_bh_made, g_bh_tk;
static void bh_save(void) {
    FILE *f = fopen(vkc_file("big_blocks.txt"), "w");
    if (!f) return;
    fprintf(f, "# memory type, block size: big blocks allocated in gameplay frames (reserved during held loading screens)\n");
    for (int i = 0; i < g_nbh; i++) fprintf(f, "%u %llu\n", g_bh[i].type, (unsigned long long)g_bh[i].size);
    fclose(f);
}
static void bh_load(void) {
    if (g_bh_loaded) return;
    g_bh_loaded = 1;
    FILE *f = fopen(vkc_file("big_blocks.txt"), "r");
    char ln[128];
    while (f && fgets(ln, sizeof ln, f) && g_nbh < 24) { unsigned t; unsigned long long z; if (ln[0] != '#' && sscanf(ln, "%u %llu", &t, &z) == 2 && t < 32 && z) { g_bh[g_nbh].type = t; g_bh[g_nbh].size = z; g_nbh++; } }
    if (f) fclose(f);
}
static void bh_note(uint32_t type, uint64_t size) {
    if (g_bh_on < 0) g_bh_on = !(getenv("SPLAT_BIGRESERVE") && *getenv("SPLAT_BIGRESERVE") == '0');
    if (!g_bh_on) return;
    bh_load();
    for (int i = 0; i < g_nbh; i++) if (g_bh[i].type == type && g_bh[i].size == size) return;
    if (g_nbh == 24) { memmove(&g_bh[0], &g_bh[1], sizeof g_bh[0] * 23); g_nbh--; }      /* the oldest goes */
    g_bh[g_nbh].type = type; g_bh[g_nbh].size = size; g_nbh++;
    printf("nvn_vk_mem: a %llu MB block (type %u) was allocated in a gameplay frame: reserved during later held loading screens\n", (unsigned long long)(size >> 20), type);
    bh_save();
}
static void bh_reserve(void) {      /* render thread, each frame of a held loading screen: at most one block per frame */
    if (g_bh_on < 0) g_bh_on = !(getenv("SPLAT_BIGRESERVE") && *getenv("SPLAT_BIGRESERVE") == '0');
    g_bh_pending = 0;
    if (!g_bh_on || !g_load_hold) return;
    bh_load();
    int claimed[16] = {0}, made = 0;
    for (int i = g_nbh - 1; i >= 0; i--) {      /* the newest first */
        int q, best = -1;
        for (q = 0; q < g_nbigk; q++) if (!claimed[q] && g_bigk[q].type == g_bh[i].type && g_bigk[q].size >= g_bh[i].size && g_bigk[q].size <= g_bh[i].size + g_bh[i].size / 2 && (best < 0 || g_bigk[q].size < g_bigk[best].size)) best = q;
        if (best >= 0) { claimed[best] = 1; continue; }      /* a kept block already fits */
        if (g_nbigk == 16 || g_bigk_bytes + g_bh[i].size > bigkeep_cap() || g_bh[i].type >= D.mp.memoryTypeCount) continue;      /* no room: not waited for */
        if (made) { g_bh_pending++; continue; }
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = g_bh[i].size; ai.memoryTypeIndex = g_bh[i].type;
        BigKept *bk = &g_bigk[g_nbigk];
        LONG64 t0 = tk();
        if (vkAllocateMemory(V.device, &ai, NULL, &bk->mem) != VK_SUCCESS) { g_bh_on = 0; printf("nvn_vk_mem: reserving a %llu MB block failed: reservations off\n", (unsigned long long)(g_bh[i].size >> 20)); return; }
        bk->map = NULL;
        if (D.mp.memoryTypes[g_bh[i].type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) VKC(vkMapMemory(V.device, bk->mem, 0, VK_WHOLE_SIZE, 0, &bk->map));
        bk->size = g_bh[i].size; bk->type = g_bh[i].type;
        claimed[g_nbigk] = 1; g_nbigk++; g_bigk_bytes += bk->size; g_mem_total += (LONG64)bk->size;
        g_bh_made++; g_bh_tk += tk() - t0; made = 1;
        printf("nvn_vk_mem: reserved a %llu MB block (type %u) during the held loading screen in %.1f ms\n", (unsigned long long)(bk->size >> 20), bk->type, (double)(tk() - t0) * 1000.0 / (double)tkf_uc());
    }
}
static void tex_ahead(LONG64 frame) {
    static int on = -1;
    static Tex *seen_head, **pend;                  /* 2026-11-28 (perf): only NEW records and the still-pending ones are looked at;
                                                     * before, every record ever made was walked again whenever one was added
                                                     * (27% of the render thread in the tutorial: records are never freed) */
    static int npend, cap;
    static LONG64 fq;
    if (on < 0) { const char *e = getenv("SSBU_VK_TEXAHEAD"); LARGE_INTEGER f; QueryPerformanceFrequency(&f); fq = f.QuadPart; on = !(e && !atoi(e)); }
    bh_reserve();
    g_vm_loading = R.frame_draws <= 60 || g_load_hold;
    if (!on) return;
    Tex *head = nvn_front_tex_first();
    for (Tex *t = head; t && t != seen_head; t = t->all_next) {
        if (!t->ta_born) t->ta_born = frame + 1;
        if (t->ahead_seen < 0) continue;
        if (npend == cap) { int nc = cap ? cap * 2 : 1024; Tex **np = realloc(pend, sizeof *pend * (size_t)nc); if (!np) break; pend = np; cap = nc; }
        pend[npend++] = t;
    }
    seen_head = head;
    if (!npend) { g_ta_npend = 0; g_ta_ready = 0; return; }
    int fr = fight_recent();
    /* 2026-11-29 (run 5 + boot check, splat_spiketex): the list held ~2,000 records and 4 ms a frame did not drain it, so a new
     * area's textures were still 'pending' (seen up to 195 frames earlier) at their first draw: 100-200 ms dips after each
     * area appeared. A loading screen (at most 60 draws) now gets SPLAT_TEXAHEAD_LOAD_MS (default 25; ~30 fps loading) */
    static int load_ms = -1; if (load_ms < 0) { const char *e = getenv("SPLAT_TEXAHEAD_LOAD_MS"); load_ms = e ? atoi(e) : 25; if (load_ms < 1) load_ms = 1; }
    int loading = R.frame_draws <= 60 || g_load_hold;
    LONG64 t0 = tk(), budget = fq * (loading ? load_ms : fr ? 1 : 4) / 1000;
    int pending = 0, taken = 0;
    g_ta_inside = 1;
    int keep = 0, ready = 0;
    for (int i = 0; i < npend; i++) {
        Tex *t = pend[i];
        Fmt f;
#define TA_KEEP { pend[keep++] = t; pending++; continue; }
        if (t->ahead_seen < 0) continue;
        if (t->vk || t->dead) { t->ahead_seen = -1; continue; }
        if (!t->ahead_seen) { t->ahead_seen = frame + 1; ready++; TA_KEEP }
        if (frame + 1 - t->ahead_seen < 2) { ready++; TA_KEEP }
        /* 2026-12-12 (A04's worst frame, 347 ms: a 4096x4096 8-byte texture, 128 MB, CPU-filled during the loading, read at
         * its first draw): while a LOADING screen shows, uncompressed textures are taken too when they cannot be render
         * targets (NVN flags without display 0x1, image 0x4, compressible 0x8, linear render target 0x40, zcull 0x80).
         * A later CPU write is still seen at the draw (nvn_front_tex_changed) and read again. SPLAT_TEXAHEAD_UNCOMP=0: off */
        static int uc_on = -1; if (uc_on < 0) { const char *e = getenv("SPLAT_TEXAHEAD_UNCOMP"); uc_on = !(e && *e == '0'); }
        int uc_ok = uc_on && loading && !(t->b.flags & 0xCD) && t->b.target != 2;
        if (t->gpu_written || (!t->mem && !t->b.packaged) || t->b.samples > 1 || t->b.width <= 0 || t->b.height <= 0 || !nvn_front_fmt(t->b.format, &f)) { t->ahead_seen = -1; continue; }
        if (f.kind != 4) { if (!uc_ok) { if (!uc_on || (t->b.flags & 0xCD)) t->ahead_seen = -1; else TA_KEEP } }
        if (taken && tk() - t0 > budget) { ready++; TA_KEEP }
        if (fr && !loading) {          /* 2026-11-29: a loading screen takes anything */
            /* in and around a fight (a frame of the last 600 had fighters) only what is certainly cheap: at most 512 KB, no
             * decoding on the CPU, no wrap of the stream ring (a wrap waits for the GPU). Measured without this rule (runs s8b
             * frame 3549, s8d 4297, s8f 3840: the result screen's textures arriving while the fight ends, in frames without
             * a dispatch): 15-22 ms after one present and a frame of 34-35 ms. The others wait for a frame far from a fight,
             * or are made at their use as before. */
            VTex probe;
            if (t->data_size > (512u << 10) || R.ring_pos + 2 * (uint64_t)t->data_size + (1u << 20) > R.ring_size) TA_KEEP
            tex_vkfmt(t->b.format, &probe.expand, &probe.decode);
            if (probe.decode) TA_KEEP
        }
        LONG64 b0 = R.upload_bytes;
        vt_get(t);
        t->ahead_seen = -1; taken++;
        g_ta_n++; g_ta_bytes += R.upload_bytes - b0;
#undef TA_KEEP
    }
    npend = keep; g_ta_npend = npend; g_ta_ready = ready;
    g_ta_inside = 0;
    LONG64 d = tk() - t0;
    g_ta_tk += d; if (d > g_ta_max_tk) g_ta_max_tk = d;
    if (d * 1000 > 6 * fq && holdlog_on()) { static int nl; if (nl++ < 100) printf("nvn_vk_tex: frame %lld (%s): %d textures made ahead after the present in %.1f ms\n", (long long)frame, fr ? "in or near a fight" : "far from a fight", taken, (double)d * 1000.0 / (double)fq); }
    (void)pending;
}
/* tex_view_obj's rules: the effective view of `t` through `v`. */
static void eview_of(Tex *t, VTex *vt, const View *v, EView *e) {
    EView base;
    memset(&base, 0, sizeof base);
    base.target = t->b.target; base.format = t->b.format; base.nlvl = vt->levels; base.nlay = nvn_front_tex_layers(t); base.dsmode = t->b.dsmode;
    memcpy(base.swz, t->b.swz, 4);
    *e = base;
    if (!v || !(v->set & 0x80)) return;
    if (v->set & 1) { e->lvl0 = v->lvl0; e->nlvl = v->nlvl; }
    if (v->set & 2) { e->lay0 = v->lay0; e->nlay = v->nlay; }
    if ((v->set & 4) && v->format) e->format = v->format;
    if (v->set & 8) memcpy(e->swz, v->swz, 4);
    if (v->set & 16) e->dsmode = v->dsmode;
    if (v->set & 32) e->target = v->target;
    if (e->lvl0 < 0 || e->lvl0 >= base.nlvl) e->lvl0 = 0;
    if (e->nlvl <= 0 || e->lvl0 + e->nlvl > base.nlvl) e->nlvl = base.nlvl - e->lvl0;
    if (e->lay0 < 0 || e->lay0 >= base.nlay) e->lay0 = 0;
    if (e->nlay <= 0 || e->lay0 + e->nlay > base.nlay) e->nlay = base.nlay - e->lay0;
    if (t->b.target == 2 || t->b.samples > 1) { e->target = base.target; e->lay0 = 0; e->nlay = base.nlay; }
    if ((e->target == 1 || e->target == 7 || e->target == 0) && e->nlay > 1) e->nlay = 1;
    if (e->target == 8 && e->nlay != 6) e->target = e->nlay == 1 ? 1 : 4;
    if (e->target == 9 && e->nlay % 6) e->target = 4;
}
enum { DIM_1D, DIM_2D, DIM_3D, DIM_CUBE, DIM_1DA, DIM_2DA, DIM_CUBEA };
static const VkImageViewType k_vtype[7] = {VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY};
static int target_dim(int target) { static const int m[10] = {DIM_1D, DIM_2D, DIM_3D, DIM_1DA, DIM_2DA, DIM_2D, DIM_2DA, DIM_2D, DIM_CUBE, DIM_CUBEA}; return target >= 0 && target < 10 ? m[target] : DIM_2D; }
/* dim < 0: an attachment view (one level, one layer, both aspects, no swizzle). */
static VkImageView vt_view(VTex *vt, const EView *e, int dim, int attach) {
    /* perf 2026-11-28: most recently used first (the list of a texture viewed many ways was walked with a memcmp per node) */
    for (VView *n = vt->views, *prev = NULL; n; prev = n, n = n->next)
        if (n->vtype == dim && n->attach == attach && !memcmp(&n->e, e, sizeof *e)) {
            if (prev) { prev->next = n->next; n->next = vt->views; vt->views = n; }
            return n->view;
        }
    VView *n = calloc(1, sizeof *n);
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    static const VkComponentSwizzle sw[6] = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A};
    int ex, dec;
    n->e = *e; n->vtype = dim; n->attach = attach;
    ci.image = vt->img; ci.format = vt->fmt;
    if (e->format != vt->t->b.format && vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT && !vt->decode && !vt->expand) { VkFormat f = tex_vkfmt(e->format, &ex, &dec); if (f && !ex && !dec && fmt_aspect(f) == VK_IMAGE_ASPECT_COLOR_BIT) ci.format = f; }
    if (attach) {
        ci.viewType = VK_IMAGE_VIEW_TYPE_2D; ci.subresourceRange.aspectMask = vt->aspect;
        ci.subresourceRange.baseMipLevel = (uint32_t)e->lvl0; ci.subresourceRange.levelCount = 1; ci.subresourceRange.baseArrayLayer = (uint32_t)e->lay0; ci.subresourceRange.layerCount = 1;      /* 3D: the slice (2D-array-compatible image) */
    } else {
        int lay = e->nlay;
        if (dim == DIM_1D || dim == DIM_2D || dim == DIM_3D) lay = 1; else if (dim == DIM_CUBE) lay = 6; else if (dim == DIM_CUBEA) lay -= lay % 6;
        ci.viewType = k_vtype[dim];
        ci.subresourceRange.aspectMask = vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT : (vt->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && (e->dsmode == 1 || vt->aspect == VK_IMAGE_ASPECT_STENCIL_BIT) ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
        ci.subresourceRange.baseMipLevel = (uint32_t)e->lvl0; ci.subresourceRange.levelCount = (uint32_t)e->nlvl; ci.subresourceRange.baseArrayLayer = (uint32_t)(vt->is3d ? 0 : e->lay0); ci.subresourceRange.layerCount = (uint32_t)(vt->is3d ? 1 : lay);
        ci.components.r = sw[e->swz[0] < 6 ? e->swz[0] : 0]; ci.components.g = sw[e->swz[1] < 6 ? e->swz[1] : 0]; ci.components.b = sw[e->swz[2] < 6 ? e->swz[2] : 0]; ci.components.a = sw[e->swz[3] < 6 ? e->swz[3] : 0];
    }
    VkResult r = vkCreateImageView(V.device, &ci, NULL, &n->view);
    if (r != VK_SUCCESS) vkd_fail("vkCreateImageView (type %d, format %d of image format %d, levels %d+%d, layers %d+%d of %d, attach %d): %s", (int)ci.viewType, (int)ci.format, (int)vt->fmt, e->lvl0, e->nlvl, e->lay0, e->nlay, vt->layers, attach, vk_result_name(r));
    n->next = vt->views; vt->views = n; R.views++;
    return n->view;
}

/* ---------------------------------------------------------------- samplers (shared by value, never deleted before shutdown) */
static struct { SamplerParams p; VkSampler s; } g_smp[2048];
static int g_nsmp;
static uint16_t g_smp_ix[4096];                    /* sampler_get: hash slot -> index + 1 (0 = empty) */
static VkSampler g_smp_default;
static VkSampler sampler_get(const SamplerParams *p) {
    static const VkSamplerAddressMode wrap[8] = {VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
                                                 VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    /* perf 2026-11-28: a hash index (open addressing, 4096 slots of index+1) instead of a memcmp per known sampler */
    uint32_t hh = 2166136261u; for (size_t k = 0; k < sizeof *p; k++) hh = (hh ^ ((const uint8_t *)p)[k]) * 16777619u;
    unsigned slot = hh & 4095;
    for (; g_smp_ix[slot]; slot = (slot + 1) & 4095) { int i = g_smp_ix[slot] - 1; if (!memcmp(&g_smp[i].p, p, sizeof *p)) return g_smp[i].s; }
    VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    VkSamplerCustomBorderColorCreateInfoEXT cb = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo red = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    int minf = p->min < 6 ? p->min : 1;          /* nearest, linear, nearest-mip-nearest, linear-mip-nearest, nearest-mip-linear, linear-mip-linear */
    ci.minFilter = (minf & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; ci.magFilter = p->mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode = minf >= 4 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = wrap[p->ws & 7]; ci.addressModeV = wrap[p->wt & 7]; ci.addressModeW = wrap[p->wr & 7];
    ci.mipLodBias = p->bias; ci.minLod = p->lodmin < 0 ? 0 : p->lodmin; ci.maxLod = p->lodmax;
    if (minf < 2) { ci.minLod = 0; ci.maxLod = 0.25f; }      /* no mip maps: level 0 only (the Vulkan specification's own mapping of GL_NEAREST / GL_LINEAR) */
    if (ci.maxLod < ci.minLod) ci.maxLod = ci.minLod;
    float aniso = p->aniso;
    {   /* track O: anisotropic_filtering in graphics.ini = at least that on samplers that filter linearly between mip levels (not shadow-compare samplers) */
        static LONG64 raised;
        float want = (float)gfx_options()->aniso;
        if (want > aniso && minf >= 4 && p->cmode != 1) { aniso = want; raised++; if (raised == 1 || raised % 100 == 0) printf("nvn_vk: anisotropic_filtering=%d: %lld samplers raised so far (this one from %.0f)\n", gfx_options()->aniso, (long long)raised, p->aniso); }
    }
    if (aniso > 1.0f && D.f2.features.samplerAnisotropy) { ci.anisotropyEnable = VK_TRUE; ci.maxAnisotropy = aniso > V.props.limits.maxSamplerAnisotropy ? V.props.limits.maxSamplerAnisotropy : aniso; }
    if (p->cmode == 1) { ci.compareEnable = VK_TRUE; ci.compareOp = (VkCompareOp)(p->cfunc ? (p->cfunc - 1) & 7 : 7); }
    {   /* the OpenGL path can only use four border colours (bindless handles: sampler_gl); the same rounding here */
        float b[4] = {p->border[0], p->border[1], p->border[2], p->border[3]}, mx = b[0] > b[1] ? b[0] : b[1];
        int rgb, al;
        if (b[2] > mx) mx = b[2];
        rgb = mx >= 0.5f; al = b[3] >= 0.5f;
        if (p->border_kind) { int32_t bi[4]; memcpy(bi, p->border, 16); rgb = bi[0] || bi[1] || bi[2]; al = bi[3] != 0; }
        if (!rgb) ci.borderColor = p->border_kind ? (al ? VK_BORDER_COLOR_INT_OPAQUE_BLACK : VK_BORDER_COLOR_INT_TRANSPARENT_BLACK) : (al ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK);
        else if (al) ci.borderColor = p->border_kind ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else {
            int uses = (p->ws & 7) == 5 || (p->wt & 7) == 5 || (p->wr & 7) == 5;
            if (uses && !D.has_cbc) nvn_vk_missing("a sampler border colour (1, 1, 1, 0) on a GPU without VK_EXT_custom_border_color");
            if (D.has_cbc) {
                ci.borderColor = p->border_kind ? VK_BORDER_COLOR_INT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
                if (p->border_kind) { cb.customBorderColor.int32[0] = cb.customBorderColor.int32[1] = cb.customBorderColor.int32[2] = 1; }
                else { cb.customBorderColor.float32[0] = cb.customBorderColor.float32[1] = cb.customBorderColor.float32[2] = 1.0f; }
                cb.pNext = ci.pNext; ci.pNext = &cb;
            }
        }
    }
    if (p->reduction == 1 || p->reduction == 2) {
        if (!D.f12.samplerFilterMinmax) nvn_vk_missing("a min / max reduction sampler on a GPU without samplerFilterMinmax");
        else { red.reductionMode = p->reduction == 1 ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX; red.pNext = ci.pNext; ci.pNext = &red; }
    }
    if (p->lod_snap != 0.0f) nvn_vk_missing("a sampler with LOD snap");
    VkSampler s;
    VKC(vkCreateSampler(V.device, &ci, NULL, &s));
    if (g_nsmp == 2048) vkd_fail("more than 2048 distinct samplers");
    g_smp[g_nsmp].p = *p; g_smp[g_nsmp++].s = s;
    g_smp_ix[slot] = (uint16_t)g_nsmp;
    return s;
}

/* MAC2 / V_novids (2026-10-21). A GPU without VK_EXT_vertex_input_dynamic_state (MoltenVK; an RX 550 / Polaris on AMD's
 * Windows driver): the vertex layout of a draw (per location: format, binding, offset; per binding: instance rate,
 * divisor) is part of the pipeline, the strides stay dynamic (VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE, Vulkan 1.3).
 * Where the layout lives in the key:
 *   - macOS: inside it (PKEY_VI = NvkVl vi: the MAC2 fields under one name, the same bytes), in pipes.bin as before;
 *   - elsewhere: the three pad bytes of the key hold the NUMBER of the layout (nvk_vl_id: 24 bits of a hash of the
 *     layout, the next free number on a collision), the layouts are in ../cache/vk/vi_layouts.bin, the keys in
 *     pipes_novi.bin. On a GPU that has the extension the pad bytes stay zero: PKey, pipes.bin and the prepared markers
 *     are those of before, to the byte. nvn_vk_m4.c only names PKEY_VI / NVK_VI_PIPE / VK_PIPES_BIN / nvk_vl_rec_ok on
 *     lines it already had (its WD_SLEEP uses __LINE__). */
typedef struct { uint32_t na, nb, rate; uint32_t loc[16], fmt[16], bind[16], off[16], div[17]; } NvkVl;
#ifdef __APPLE__
#define PKEY_VI NvkVl vi;
#else
#define PKEY_VI
#endif
typedef struct {
    VkVertexInputBindingDescription b[17];
    VkVertexInputAttributeDescription a[16];
    VkVertexInputBindingDivisorDescriptionEXT dd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT di;
    VkPipelineVertexInputStateCreateInfo vi;
} NvkVi;
static void nvk_vi_pipe(const void *key, VkDynamicState *dyn, VkGraphicsPipelineCreateInfo *gi, NvkVi *s);
static int nvk_vl_rec_ok(const void *key);         /* a key of the pipeline list whose layout is known (else it is not prewarmed) */
#define NVK_VI_PIPE(k, dyn, gi) NvkVi nvk_vi_; nvk_vi_pipe(k, dyn, gi, &nvk_vi_);
#include "nvn_vk_ryu.c"                            /* Splat2nRecomp: the shader helper (Ryujinx translator, child process) */
#include "nvn_vk_m4.c"                             /* session 4: stages, pipelines, workers (M4) */
#ifndef __APPLE__
/* The layout table: 8192 slots, open addressing by number. Filled only by the render thread (vi_key) and at start
 * (nvk_vl_load); the workers read it (nvk_vi_pipe): a layout is written before its number, and a number reaches a worker
 * only inside a key queued under g_sh_lock. */
#define NVK_VL_SLOTS 8192
#define NVK_VL_MAGIC 0x31594C56u                   /* "VLY1" */
typedef struct { volatile LONG id; NvkVl l; } NvkVlEnt;
typedef struct { uint32_t magic, id; NvkVl l; } NvkVlRec;
static NvkVlEnt *g_vlt;
static int g_nvl, g_vl_coll;
static uint32_t nvk_vl_get(const void *key) { const PKey *k = key; return (uint32_t)k->pad[0] | (uint32_t)k->pad[1] << 8 | (uint32_t)k->pad[2] << 16; }
static void nvk_vl_set(PKey *k, uint32_t id) { k->pad[0] = (uint8_t)id; k->pad[1] = (uint8_t)(id >> 8); k->pad[2] = (uint8_t)(id >> 16); }
static NvkVlEnt *nvk_vl_slot(uint32_t id) {        /* the slot of number id, or the empty slot where it would go */
    for (uint32_t i = id & (NVK_VL_SLOTS - 1), n = 0; n < NVK_VL_SLOTS; n++, i = (i + 1) & (NVK_VL_SLOTS - 1))
        if ((uint32_t)g_vlt[i].id == id || !g_vlt[i].id) return &g_vlt[i];
    return NULL;
}
static const NvkVl *nvk_vl_find(uint32_t id) { NvkVlEnt *e = id && g_vlt ? nvk_vl_slot(id) : NULL; return e && (uint32_t)e->id == id ? &e->l : NULL; }
static void nvk_vl_put(NvkVlEnt *e, uint32_t id, const NvkVl *l) { e->l = *l; InterlockedExchange(&e->id, (LONG)id); g_nvl++; }      /* a full barrier: the layout is visible before its number */
static void nvk_vl_load(void) {                    /* start, before the prewarm reads pipes_novi.bin */
    g_vlt = calloc(NVK_VL_SLOTS, sizeof *g_vlt);
    if (!g_vlt) vkd_fail("no memory for the vertex layout table");
    FILE *fp = fopen(vkc_file(VK_VL_FILE), "rb");
    NvkVlRec r;
    int bad = 0;
    if (fp) {
        while (fread(&r, sizeof r, 1, fp) == 1) {
            NvkVlEnt *e;
            if (r.magic != NVK_VL_MAGIC || !r.id || r.id > 0xffffffu || g_nvl > NVK_VL_SLOTS * 3 / 4 || !(e = nvk_vl_slot(r.id))) { bad = 1; break; }
            if (!e->id) nvk_vl_put(e, r.id, &r.l);
        }
        fclose(fp);
    }
    printf("nvn_vk: vertex layouts of earlier runs (../cache/vk/" VK_VL_FILE "): %d%s\n", g_nvl, bad ? " (the file ends in a bad record: read up to it)" : "");
}
static uint32_t nvk_vl_id(const NvkVl *l) {        /* render thread: the number of this layout; a new one is written to the file */
    uint32_t id = (uint32_t)fnv(0xcbf29ce484222325ULL, l, sizeof *l) & 0xffffffu;
    if (!id) id = 1;
    for (int n = 0; n < NVK_VL_SLOTS; n++, id = id >= 0xffffffu ? 1 : id + 1) {
        NvkVlEnt *e = nvk_vl_slot(id);
        if (!e) break;
        if (e->id) { if (!memcmp(&e->l, l, sizeof *l)) return id; g_vl_coll++; continue; }      /* the number of another layout: the next one */
        if (g_nvl > NVK_VL_SLOTS * 3 / 4) break;
        nvk_vl_put(e, id, l);
        NvkVlRec r; memset(&r, 0, sizeof r); r.magic = NVK_VL_MAGIC; r.id = id; r.l = *l;
        FILE *fp = fopen(vkc_file(VK_VL_FILE), "ab");
        if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
        return id;
    }
    nvn_vk_missing("more than 6144 distinct vertex layouts without VK_EXT_vertex_input_dynamic_state");
    return 0;
}
static int nvk_vl_rec_ok(const void *key) { uint32_t id = nvk_vl_get(key); return D.has_vids || !id || nvk_vl_find(id) != NULL; }
#else
static int nvk_vl_rec_ok(const void *key) { (void)key; return 1; }
#endif
/* pipe_make without dynamic vertex input: the key's layout becomes the pipeline's; the strides come with the buffers */
static void nvk_vi_pipe(const void *key, VkDynamicState *dyn, VkGraphicsPipelineCreateInfo *gi, NvkVi *s) {
    static const NvkVl empty;
    uint32_t nvdd = 0;
    if (D.has_vids) return;
#ifdef __APPLE__
    const NvkVl *l = &((const PKey *)key)->vi;
#else
    const NvkVl *l = nvk_vl_find(nvk_vl_get(key));
    if (!l) l = &empty;                            /* number 0: a pipeline without vertex input (the stencil clear) */
#endif
    memset(s, 0, sizeof *s);
    s->di.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT;
    s->vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    dyn[19] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;         /* in place of VK_DYNAMIC_STATE_VERTEX_INPUT_EXT */
    for (uint32_t b = 0; b < l->nb && b < 17; b++) {
        int inst = l->rate >> b & 1;
        s->b[b].binding = b; s->b[b].stride = 0; s->b[b].inputRate = inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        if (inst && l->div[b] > 1) {
            if (D.has_vad && D.vad.vertexAttributeInstanceRateDivisor) { s->dd[nvdd].binding = b; s->dd[nvdd].divisor = l->div[b]; nvdd++; }
            else nvn_vk_missing("an instance divisor above 1 without VK_EXT_vertex_attribute_divisor");
        }
    }
    for (uint32_t a = 0; a < l->na && a < 16; a++) { s->a[a].location = l->loc[a]; s->a[a].binding = l->bind[a]; s->a[a].format = (VkFormat)l->fmt[a]; s->a[a].offset = l->off[a]; }
    s->vi.vertexBindingDescriptionCount = l->nb < 17 ? l->nb : 17; s->vi.pVertexBindingDescriptions = s->b;
    s->vi.vertexAttributeDescriptionCount = l->na < 16 ? l->na : 16; s->vi.pVertexAttributeDescriptions = s->a;
    if (nvdd) { s->di.vertexBindingDivisorCount = nvdd; s->di.pVertexBindingDivisors = s->dd; s->vi.pNext = &s->di; }
    gi->pVertexInputState = &s->vi;
}
/* Splat2nRecomp, SPLAT_GLSL_DUMP=<dir>: every translated stage as <dir>/<what>_<hash>.glsl (also when its SPIR-V is cached) */
void glsl_dump(const char *what, uint64_t h, const char *glsl) {
    const char *dir = getenv("SPLAT_GLSL_DUMP"); if (!dir) return;
    char name[96], path[400]; int n = 0; for (const char *s = what; *s && n < 80; s++) name[n++] = (*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ? *s : '_'; name[n] = 0;
    snprintf(path, sizeof path, "%s/%s_%016llx.glsl", dir, name, (unsigned long long)h);
    FILE *f = fopen(path, "wb"); if (f) { fputs(glsl, f); fclose(f); }
}
#if 0   /* SUPERSEDED by nvn_vk_m4.c (session 3's stages and pipelines made at the draw); kept only until someone deletes the block */
/* ---------------------------------------------------------------- stages: machine code -> Vulkan GLSL -> SPIR-V -> module */
typedef struct { uint8_t unit, dim, shadow; uint16_t binding; } VSmp;
typedef struct VStage {
    uint64_t h; int stage, code_len, ok; uint32_t key[4], fo, in_attr, out_attr, id, cbufs, ssbos, ssbo_w, images, dep, tex_units; int uses_alpha, nsmp;
    VkPipeline cp; VkPipelineLayout cl; VkDescriptorSetLayout cdl[2];      /* compute stage: its pipeline */
    uint32_t local[3];
    VSmp smp[64];
    VkShaderModule mod; struct VStage *next;
} VStage;
/* M4 (design section 5): what a stage needs to become a module again without the translator and glslang, in
 * ..\cache\vk\stage\<stage>_<hash of machine code, constants, variant, translator version>.st */
#define MX_VK_VERSION 3u                           /* part of the stage hash: change it when mx_translate's Vulkan text changes */
typedef struct { uint32_t magic; int32_t stage, code_len; uint32_t key[4], fo; uint64_t spv; uint32_t cbufs, ssbos, ssbo_w, images, dep, tex_units, in_attr, out_attr; int32_t uses_alpha, nsmp; VSmp smp[64]; } StageRec;
static CRITICAL_SECTION g_sh_lock;                 /* the stage and pipeline tables while the start-up workers run */
static VkPipelineCache g_pcache;
static LONG64 g_pw_stages, g_pw_pipes, g_pw_failed, g_pipe_miss;
static VStage *g_vstage[4096];
static uint32_t g_vstage_ids;
static int (*g_glsl_to_spirv)(int, const char *, uint32_t **, size_t *, char *, size_t);
static void (*g_spirv_free)(uint32_t *);
static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ULL; return h; }
static uint64_t g_spv_unused;
static VkShaderModule module_from_spv(uint64_t h) {              /* any thread; NULL when the file is not there */
    char path[128];
    VkShaderModule mod = NULL;
    snprintf(path, sizeof path, "cache/vk/spv/%016llx.spv", (unsigned long long)h);
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint32_t *words = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (words && fread(words, 1, (size_t)n, fp) == (size_t)n && words[0] == 0x07230203) {
        VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = (size_t)n; ci.pCode = words;
        if (vkCreateShaderModule(V.device, &ci, NULL, &mod) != VK_SUCCESS) mod = NULL;
    }
    free(words); fclose(fp);
    return mod;
}
static void stage_rec_path(char *path, size_t n, int s, uint64_t h) { snprintf(path, n, "cache/vk/stage/%d_%016llx.st", s, (unsigned long long)h); }
/* A stage from its record on disk (the caller holds g_sh_lock when workers run). NULL when there is none. */
static VStage *vstage_from_rec(int s, uint64_t h) {
    char path[128];
    StageRec r;
    stage_rec_path(path, sizeof path, s, h);
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    size_t got = fread(&r, 1, sizeof r, fp);
    fclose(fp);
    if (got != sizeof r || r.magic != 0x52545356 + MX_VK_VERSION || r.stage != s || r.nsmp < 0 || r.nsmp > 64) return NULL;
    VkShaderModule mod = module_from_spv(r.spv);
    if (!mod) return NULL;
    VStage *v = calloc(1, sizeof *v);
    v->h = h; v->stage = s; v->code_len = r.code_len; memcpy(v->key, r.key, 16); v->fo = r.fo; v->id = ++g_vstage_ids;
    v->cbufs = r.cbufs; v->ssbos = r.ssbos; v->ssbo_w = r.ssbo_w; v->images = r.images; v->dep = r.dep; v->tex_units = r.tex_units; v->in_attr = r.in_attr; v->out_attr = r.out_attr;
    v->uses_alpha = r.uses_alpha; v->nsmp = r.nsmp; memcpy(v->smp, r.smp, sizeof v->smp);
    v->mod = mod; v->ok = 1;
    v->next = g_vstage[h & 4095]; g_vstage[h & 4095] = v;
    InterlockedIncrement64(&R.modules);
    return v;
}
static VkShaderModule module_from_glsl(int stage, const char *glsl, const char *what, uint64_t *spv_hash) {
    char path[128], log[2000];
    uint32_t *words = NULL;
    size_t count = 0;
    int from_dll = 0;
    VkShaderModule mod = NULL;
    LONG64 t_mod = tk();
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)stage ^ 0x5601, glsl, strlen(glsl));
    *spv_hash = h;
    snprintf(path, sizeof path, "cache/vk/spv/%016llx.spv", (unsigned long long)h);
    FILE *fp = fopen(path, "rb");
    if (fp) {
        fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (n > 20 && n % 4 == 0) { words = malloc((size_t)n); count = (size_t)n / 4; if (fread(words, 1, (size_t)n, fp) != (size_t)n || words[0] != 0x07230203) { free(words); words = NULL; } }
        fclose(fp);
    }
    if (!words) {
        if (!g_glsl_to_spirv) {
            HMODULE m = LoadLibraryA("splat_glslang.dll");
            g_glsl_to_spirv = m ? (void *)GetProcAddress(m, "ssbu_glsl_to_spirv") : NULL; g_spirv_free = m ? (void *)GetProcAddress(m, "ssbu_spirv_free") : NULL;
            if (!g_glsl_to_spirv || !g_spirv_free) vkd_fail("splat_glslang.dll cannot be loaded (tools/17_build_glslang.bat makes it)");
        }
        if (!g_glsl_to_spirv(stage, glsl, &words, &count, log, sizeof log)) { printf("nvn_vk: %s: glslang rejected the translated text: %s\n", what, log); fflush(stdout); return NULL; }
        from_dll = 1;
        CreateDirectoryA("cache", NULL); CreateDirectoryA("cache/vk", NULL); CreateDirectoryA("cache/vk/spv", NULL);
        fp = fopen(path, "wb");
        if (fp) { fwrite(words, 4, count, fp); fclose(fp); }
    }
    VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = count * 4; ci.pCode = words;
    VKC(vkCreateShaderModule(V.device, &ci, NULL, &mod));
    if (from_dll) g_spirv_free(words); else free(words);
    InterlockedIncrement64(&R.modules);
    g_tm[6] += tk() - t_mod;
    return mod;
}
static VStage *vstage_get(Prog *p, int s, const uint32_t *key, uint32_t fo) {
    Stage *st = &p->st[s];
    VStage *v = st->vk;
    if (!st->code) return NULL;
    uint32_t dep_a = v && s == 0 ? v->dep | v->dep << 16 : 0;      /* 2026-10-20: bit 16 + n of key[0]: attribute n decoded from A2B10G10R10 SNORM (key_fits of nvn_vk_m4.c) */
    if (v && ((key[0] ^ v->key[0]) & dep_a) == 0 && ((key[1] ^ v->key[1]) & dep_a) == 0 && ((key[2] ^ v->key[2]) & v->tex_units) == 0 && ((key[3] ^ v->key[3]) & v->tex_units) == 0 && v->fo == fo) return v->ok ? v : NULL;
    const uint8_t *cdata = st->ctl[3] && st->ctl[4] ? st->code - (s == 5 ? 0 : 0x30) + st->ctl[4] : NULL;       /* a compute stage has no program header */
    uint64_t h = fnv(0xcbf29ce484222325ULL ^ (uint64_t)s, st->code, (size_t)st->code_len);
    if (s == 5) { h = fnv(h, st->local, sizeof st->local); h = fnv(h, &st->smem_bytes, 4); h = fnv(h, &st->lmem_bytes, 4); }
    if (cdata) h = fnv(h ^ st->ctl[3], cdata, st->ctl[3]);
    h = fnv(h, key, 16); h = fnv(h, &fo, 4);
    { uint32_t ver = MX_VK_VERSION + 1000u * mx_translate_variant(); h = fnv(h, &ver, 4); }
    for (v = g_vstage[h & 4095]; v; v = v->next) if (v->h == h && v->stage == s && v->code_len == st->code_len && v->fo == fo && !memcmp(v->key, key, 16)) { st->vk = v; memcpy(v->local, st->local, sizeof v->local); return v->ok ? v : NULL; }
    {   LONG64 t_mod = tk();
        v = vstage_from_rec(s, h);                 /* met in an earlier run: no translator, no glslang */
        g_tm[6] += tk() - t_mod;
        if (v) { st->vk = v; memcpy(v->local, st->local, sizeof v->local); return v; }
    }
    MxIn in;
    MxOut out;
    char what[64];
    memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
    in.stage = s; in.code = st->code; in.code_len = st->code_len; in.cdata = cdata; in.cdata_size = cdata ? st->ctl[3] : 0;
    in.int_attrs = key[0]; in.sint_attrs = key[1]; in.int_tex = key[2]; in.sint_tex = key[3]; in.force_out = fo;
    in.target = 1; in.binding_base = 40u * (unsigned)s; in.ssbo_base = 40u * (unsigned)s + 20; in.tex_base = 40u * (unsigned)s; in.image_base = 40u * (unsigned)s + 32; in.wmask_binding = 40u * (unsigned)s + 38;
    if (s == 5) {                                  /* compute has a layout of its own (design, section 4): the bindings of stage 0 */
        in.binding_base = 0; in.ssbo_base = 20; in.tex_base = 0; in.image_base = 32; in.wmask_binding = 38; in.track_writes = 1;
        memcpy(in.local_size, st->local, sizeof in.local_size); in.smem_bytes = st->smem_bytes; in.lmem_bytes = st->lmem_bytes;
    }
    v = calloc(1, sizeof *v);
    v->h = h; v->stage = s; v->code_len = st->code_len; memcpy(v->key, key, 16); v->fo = fo; v->id = ++g_vstage_ids;
    v->next = g_vstage[h & 4095]; g_vstage[h & 4095] = v;
    st->vk = v;
    snprintf(what, sizeof what, "program #%d %s stage", p->serial, s == 5 ? "compute" : s ? "fragment" : "vertex");
    if (!mx_translate(&in, &out)) { printf("nvn_vk: %s: machine code not translated: %s\n", what, out.why); fflush(stdout); return NULL; }
    uint64_t spv_hash = 0;
    v->mod = module_from_glsl(s, out.glsl, what, &spv_hash);
    memcpy(v->local, st->local, sizeof v->local);
    v->cbufs = out.cbufs; v->ssbos = out.ssbos; v->ssbo_w = out.ssbo_written; v->images = out.images; v->in_attr = out.in_attr; v->out_attr = out.out_attr; v->dep = s == 0 ? out.int_dep : 0; v->tex_units = out.tex_units; v->uses_alpha = out.uses_alpha; v->nsmp = out.nsmp;
    if (s == 0) v->dep = out.int_dep; else v->tex_units = out.tex_units | out.int_dep;
    v->tex_units = out.tex_units;
    for (int i = 0; i < out.nsmp && i < 64; i++) {
        const char *ty = out.smp[i].type;
        int arr = strstr(ty, "Array") != NULL, dim = strstr(ty, "Cube") ? (arr ? DIM_CUBEA : DIM_CUBE) : strstr(ty, "3D") ? DIM_3D : strstr(ty, "1D") ? (arr ? DIM_1DA : DIM_1D) : (arr ? DIM_2DA : DIM_2D);
        if (strstr(ty, "MS") || strstr(ty, "Rect") || strstr(ty, "Buffer")) { static char msg[96]; snprintf(msg, sizeof msg, "a shader sampler of type %s", ty); nvn_vk_missing(msg); }
        v->smp[i].unit = out.smp[i].unit; v->smp[i].dim = (uint8_t)dim; v->smp[i].shadow = out.smp[i].shadow; v->smp[i].binding = out.smp[i].binding;
    }
    free(out.glsl);
    v->ok = v->mod != NULL;
    if (v->ok) {
        char path[128];
        StageRec r;
        memset(&r, 0, sizeof r);
        r.magic = 0x52545356 + MX_VK_VERSION; r.stage = s; r.code_len = v->code_len; memcpy(r.key, v->key, 16); r.fo = v->fo; r.spv = spv_hash;
        r.cbufs = v->cbufs; r.ssbos = v->ssbos; r.ssbo_w = v->ssbo_w; r.images = v->images; r.dep = v->dep; r.tex_units = v->tex_units; r.in_attr = v->in_attr; r.out_attr = v->out_attr;
        r.uses_alpha = v->uses_alpha; r.nsmp = v->nsmp; memcpy(r.smp, v->smp, sizeof r.smp);
        CreateDirectoryA("cache", NULL); CreateDirectoryA("cache/vk", NULL); CreateDirectoryA("cache/vk/stage", NULL);
        stage_rec_path(path, sizeof path, s, v->h);
        FILE *fp = fopen(path, "wb");
        if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
    }
    return v->ok ? v : NULL;
}

/* ---------------------------------------------------------------- pipelines (made at the draw that first needs them: session 2; workers are M4) */
typedef struct { uint32_t vs, fs, chanmask, sample_mask; int32_t cfmt[8], dfmt; uint8_t topo_class, ncolor, samples, poly, a2c, dclamp, logic, sshade, blend_on, pad[3]; uint8_t blend[8][8]; } PKey;
typedef struct Pipe { PKey k; VkPipeline p; VkPipelineLayout layout; VkDescriptorSetLayout dl[2]; int nb[2], push0; VStage *vs, *fs; struct Pipe *next; } Pipe;
static Pipe *g_pipes[1024];
static void pkey_targets(PKey *k);
static VkBlendFactor blend_factor(unsigned f) {
    static const uint8_t m[9] = {VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                                 VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    if (f >= 3 && f <= 0xB) return (VkBlendFactor)m[f - 3];
    switch (f) { case 1: return VK_BLEND_FACTOR_ZERO; case 2: return VK_BLEND_FACTOR_ONE; case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR; case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
                 case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR; case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                 case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; }
    return VK_BLEND_FACTOR_ONE;
}
static VkBlendOp blend_op(unsigned e) { static const uint8_t m[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX}; return (VkBlendOp)m[e < 6 ? e : 1]; }
static void layout_bindings(VStage *v, int s, VkDescriptorSetLayoutBinding *b0, int *n0, VkDescriptorSetLayoutBinding *b1, int *n1) {
    VkFlags sf = s ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    for (unsigned n = 1; n < 18; n++) if (v->cbufs >> n & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + n, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[(*n0)++] = b; }
    for (unsigned k = 0; k < 16; k++) if (v->ssbos >> k & 1) { VkDescriptorSetLayoutBinding b = {40u * (unsigned)s + 20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sf, NULL}; b0[(*n0)++] = b; }
    for (int i = 0; i < v->nsmp; i++) { VkDescriptorSetLayoutBinding b = {v->smp[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, sf, NULL}; b1[(*n1)++] = b; }
}
/* Makes the pipeline of a key (any thread: the device calls are thread-safe, the pipeline cache is synchronised by the driver). */
static Pipe *pipe_make(const PKey *k, VStage *vs, VStage *fs, double *took) {
    Pipe *p = calloc(1, sizeof *p);
    LARGE_INTEGER t0, t1, fq;
    QueryPerformanceCounter(&t0);
    p->k = *k; p->vs = vs; p->fs = fs;
    VkDescriptorSetLayoutBinding b0[80], b1[140];
    layout_bindings(vs, 0, b0, &p->nb[0], b1, &p->nb[1]);
    if (fs) layout_bindings(fs, 1, b0, &p->nb[0], b1, &p->nb[1]);
    for (int i = 0; i < 2; i++) {
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = (uint32_t)p->nb[i]; li.pBindings = i ? b1 : b0;
        if (i == 0 && D.has_push && p->nb[0] <= 32) { li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; p->push0 = 1; }      /* 32: the smallest maxPushDescriptors a device may have */
        VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &p->dl[i]));
    }
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2; pl.pSetLayouts = p->dl; pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pc;
    VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &p->layout));

    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs->mod; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs ? fs->mod : NULL; st[1].pName = "main";
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = k->topo_class == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : k->topo_class == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = k->poly == 0 ? VK_POLYGON_MODE_POINT : k->poly == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL; rs.depthClampEnable = k->dclamp; rs.lineWidth = 1.0f;
    if (D.has_pv) rs.pNext = &pv;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkSampleMask smask = k->sample_mask;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(k->samples ? k->samples : 1); ms.alphaToCoverageEnable = k->a2c; ms.pSampleMask = &smask;
    if (k->sshade == 1 && D.f2.features.sampleRateShading) { ms.sampleShadingEnable = VK_TRUE; ms.minSampleShading = 1.0f; }
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.maxDepthBounds = 1.0f;
    VkPipelineColorBlendAttachmentState ba[8];
    memset(ba, 0, sizeof ba);
    for (int i = 0; i < k->ncolor; i++) {
        const uint8_t *b = k->blend[i];
        ba[i].blendEnable = k->blend_on >> i & 1; ba[i].colorWriteMask = (k->chanmask >> (i * 4)) & 15;
        ba[i].srcColorBlendFactor = blend_factor(b[0]); ba[i].dstColorBlendFactor = blend_factor(b[1]); ba[i].srcAlphaBlendFactor = blend_factor(b[2]); ba[i].dstAlphaBlendFactor = blend_factor(b[3]);
        ba[i].colorBlendOp = blend_op(b[4]); ba[i].alphaBlendOp = blend_op(b[5]);
    }
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = k->ncolor; cb.pAttachments = ba;
    if (k->logic != 3 && D.f2.features.logicOp) { cb.logicOpEnable = VK_TRUE; cb.logicOp = (VkLogicOp)(k->logic & 15); }
    static const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
        VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = sizeof dyn / sizeof *dyn; dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkFormat cf[8];
    for (int i = 0; i < 8; i++) cf[i] = (VkFormat)k->cfmt[i];
    ri.colorAttachmentCount = k->ncolor; ri.pColorAttachmentFormats = cf;
    if (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_DEPTH_BIT) ri.depthAttachmentFormat = (VkFormat)k->dfmt;
    if (k->dfmt && (fmt_aspect((VkFormat)k->dfmt) & VK_IMAGE_ASPECT_STENCIL_BIT)) ri.stencilAttachmentFormat = (VkFormat)k->dfmt;
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.pNext = &ri; gi.stageCount = fs ? 2 : 1; gi.pStages = st; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp; gi.pRasterizationState = &rs; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy; gi.layout = p->layout;
    VkResult r = vkCreateGraphicsPipelines(V.device, g_pcache, 1, &gi, NULL, &p->p);
    if (r != VK_SUCCESS) vkd_fail("vkCreateGraphicsPipelines (vertex stage %u, fragment stage %u, %d colour targets, depth format %d): %s", k->vs, k->fs, k->ncolor, k->dfmt, vk_result_name(r));
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    *took = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)fq.QuadPart;
    InterlockedIncrement64(&R.pipelines);
    return p;
}
/* ..\cache\vk\pipes.bin: every pipeline key this PC ever needed, with its stages named by their hashes (design section 5:
 * "pipes.txt"). Read at start by the workers; a key missing at a draw is made there and appended (once per key per PC). */
typedef struct { uint32_t magic, compute; uint64_t vs_h, fs_h; PKey k; } PipeRec;
#define PIPEREC_MAGIC (0x31455049u + MX_VK_VERSION)
static void piperec_append(const PKey *k, VStage *vs, VStage *fs, int compute) {
    PipeRec r;
    memset(&r, 0, sizeof r);
    r.magic = PIPEREC_MAGIC; r.compute = (uint32_t)compute; r.vs_h = vs->h; r.fs_h = fs ? fs->h : 0;
    if (k) { r.k = *k; r.k.vs = r.k.fs = 0; }
    CreateDirectoryA("cache", NULL); CreateDirectoryA("cache/vk", NULL);
    FILE *fp = fopen(vkc_file("pipes.bin"), "ab");
    if (fp) { fwrite(&r, 1, sizeof r, fp); fclose(fp); }
}
static Pipe *pipe_get(const PKey *k, VStage *vs, VStage *fs) {
    uint64_t h = fnv(0xcbf29ce484222325ULL, k, sizeof *k);
    for (Pipe *p = g_pipes[h & 1023]; p; p = p->next) if (!memcmp(&p->k, k, sizeof *k)) return p;
    double ms = 0;
    LONG64 t0 = tk();
    Pipe *p = pipe_make(k, vs, fs, &ms);           /* never met on this PC: made here, the frame is late once (counted) */
    g_tm[5] += tk() - t0;
    g_pipe_miss++;
    if (D.debug) printf("nvn_vk: pipeline miss %lld: stages %u/%u, class %d, %d colour (format %d), depth %d, samples %d: %.1f ms\n", (long long)g_pipe_miss, k->vs, k->fs, k->topo_class, k->ncolor, k->cfmt[0], k->dfmt, k->samples, ms);
    p->next = g_pipes[h & 1023]; g_pipes[h & 1023] = p;
    piperec_append(k, vs, fs, 0);
    return p;
}

#endif
/* ---------------------------------------------------------------- passes */
static int target_level(const TargetRef *r) { return (r->view.set & 0x81) == 0x81 ? r->view.lvl0 : 0; }
static VkImageView target_view(const TargetRef *r, VTex *vt) {
    EView e;
    eview_of(r->tex, vt, &r->view, &e);
    memset(e.swz, 0, 4); e.nlvl = 1; e.nlay = 1; e.format = r->tex->b.format; e.target = 1; e.dsmode = 0;
    if (vt->is3d) {      /* E016: the depth slice the game names in the view's layer (eview_of clears it for 3D textures) */
        e.lay0 = (r->view.set & 2) ? r->view.lay0 : 0; if (e.lay0 < 0 || e.lay0 >= vt->d) e.lay0 = 0;
        static int nlog; if (nlog++ < 12) printf("nvn_vk: 3D render target %dx%dx%d format 0x%x: slice %d (view set 0x%x, layers %d)%s", vt->w, vt->h, vt->d, r->tex->b.format, e.lay0, (unsigned)r->view.set, (r->view.set & 2) ? r->view.nlay : -1, "\n");
    }
    if ((r->view.set & 0x84) == 0x84 && r->view.format) e.format = r->view.format;
    return vt_view(vt, &e, -1, 1);
}
static void fl_pass(int w, int h, int fmt, int win, int ncol, int depth);      /* nvn_vk_flash.c (session 13) */
static int g_vk_test;                              /* session 13, TEST ONLY: SSBU_VK_TEST (see the dynamic state) */
/* Splat2nRecomp (E022, 2026-11-27): rendering INTO a compressed texture. A game may encode BC textures on the GPU: it binds a BC
 * texture (16-byte 4x4 blocks: BC2/3/5/6H/7) as colour target through a view of a 16-byte uncompressed format (RGBA32UI/F)
 * and writes one block per "pixel" (Splatoon 2: the ui2d capture panes behind the character creation button labels, BC5).
 * Vulkan cannot attach a compressed image, so the pass renders into a block image (same format as the view, size in
 * blocks) and the pass end copies it into the compressed image (vkCmdCopyImage allows it: equal block size). Emulators
 * do the same. Level 0, one layer only. SPLAT_BLKTARGET=0: off (the old behaviour: nothing is drawn). */
/* E024 (2026-11-28): any layer and mip level. Splatoon 2 encodes its environment cubes to BC3 face by face, level by level;
 * with "level 0, one layer only" nothing was written, the cubes stayed black, and so did every shadowed surface that takes
 * its ambient light from them. The block image has the texture's layers and levels, with a view per (layer, level). */
typedef struct { VTex *vt; int lay, lvl; } BlkPend;
static BlkPend g_blk_pend[8]; static int g_nblkp;
static LONG64 g_blk_copies;
static uint32_t blk_dim(int texels, int lvl) { int v = texels >> lvl; if (v < 1) v = 1; return (uint32_t)(v + 3) / 4; }      /* blocks of a level */
/* Texture health (2026-12-21, after E081): the known ways a texture can end up showing garbage, counted all run long and
 * reported at exit (splat_texhealth lines; tools/75_texture_audit.ps1 collects them over every recording). */
enum { TH_CTARGET, TH_BLKLEVEL, TH_N };      /* never-uploaded textures: nvn_gl.c splat_texskip lines */
static const char *const k_th_name[TH_N] = {"compressed texture drawn into without a block image", "block-image level outside its chain (not drawn)"};
static volatile LONG g_th[TH_N];
static void th_bad(int k, const Tex *t, const char *what) {
    LONG n = InterlockedIncrement(&g_th[k]);
    if (n <= 8) printf("splat_texhealth: BAD frame %lld: %s: %dx%d format 0x%x levels %d mem %p\n", (long long)g_rframe, what, t ? t->b.width : 0, t ? t->b.height : 0, t ? t->b.format : 0, t ? t->b.levels : 0, t ? (void *)t->mem : NULL);
}
void nvn_vk_texhealth_report(void) {
    LONG tot = 0; for (int k = 0; k < TH_N; k++) tot += g_th[k];
    printf("splat_texhealth: SUMMARY %s:", tot ? "PROBLEMS" : "clean");
    for (int k = 0; k < TH_N; k++) printf(" %s %ld;", k_th_name[k], (long)g_th[k]);
    printf("\n");
    {   extern int nvn_vk_pa_info(long long *mixed, int *old); long long mx; int old; nvn_vk_pa_info(&mx, &old);
        printf("splat_texhealth: render passes whose attachments differ in size: %lld (render area = the smallest%s; E082)\n", mx, old ? " - OFF by SPLAT_PASSAREA_OLD" : ""); }
    fflush(stdout);
}
static VkImageView blk_target(const TargetRef *r, VTex *vt) {
    static int on = -1; if (on < 0) on = !(getenv("SPLAT_BLKTARGET") && !atoi(getenv("SPLAT_BLKTARGET")));
    if (!on || vt->decode || vt->bw != 4 || vt->bh != 4 || (vt->bpb != 16 && vt->bpb != 8) || vt->is3d || vt->samples != 1) return VK_NULL_HANDLE;      /* E081 2026-12-21: 8-byte blocks (BC1 / BC4) too */
    if ((r->view.set & 0x84) != 0x84 || !r->view.format) return VK_NULL_HANDLE;
    int ex, dec; VkFormat f = tex_vkfmt(r->view.format, &ex, &dec);
    if (ex || dec) return VK_NULL_HANDLE;
    if (vt->bpb == 16 && f != VK_FORMAT_R32G32B32A32_UINT && f != VK_FORMAT_R32G32B32A32_SINT && f != VK_FORMAT_R32G32B32A32_SFLOAT) return VK_NULL_HANDLE;
    /* E081: the game encodes BC1 posters / signs on the GPU through an RG32 view (one texel = one 8-byte block). Without
     * this the draw went to a colour view of the compressed image itself (not a valid attachment): nothing on a cold start,
     * garbage after other levels had used that GPU memory. */
    if (vt->bpb == 8 && f != VK_FORMAT_R32G32_UINT && f != VK_FORMAT_R32G32_SINT && f != VK_FORMAT_R32G32_SFLOAT && f != VK_FORMAT_R16G16B16A16_UINT && f != VK_FORMAT_R16G16B16A16_SINT) return VK_NULL_HANDLE;      /* the game uses RGBA16UI (NVN 0x2c) */
    int lvl = target_level(r), lay = (r->view.set & 2) ? r->view.lay0 : 0;
    int nlvl = vt->levels < 1 ? 1 : vt->levels, nlay = vt->layers < 1 ? 1 : vt->layers;
    if (lvl < 0 || lvl >= nlvl || lay < 0 || lay >= nlay) {
        static int nl; if (nl++ < 6) printf("nvn_vk: block target layer %d level %d outside the block image (%d layers, %d levels): not drawn (E024)\n", lay, lvl, nlay, nlvl);
        th_bad(TH_BLKLEVEL, vt->t, "a block-image level outside its chain: not drawn");
        return VK_NULL_HANDLE;
    }
    if (vt->blk_imgs && (vt->blk_fmt != f || vt->blk_nlay != nlay || vt->blk_nlvl != nlvl)) blk_free(vt);
    if (!vt->blk_imgs) {
        vt->blk_imgs = calloc((size_t)nlvl, sizeof *vt->blk_imgs);
        vt->blk_mems = calloc((size_t)nlvl, sizeof *vt->blk_mems);
        vt->blk_views = calloc((size_t)(nlay * nlvl), sizeof *vt->blk_views);
        vt->blk_fmt = f; vt->blk_nlay = nlay; vt->blk_nlvl = nlvl;
    }
    /* Each mip level gets its own 1-mip block image of exact size blk_dim(w, lvl) x blk_dim(h, lvl): for non-power-of-two
     * compressed textures (e.g. 511x171, 9 levels) a single mip-chained block image has smaller mip extents than ceil(mip/4)
     * (and fewer legal mip levels), which caused out-of-bounds rendering/copies and VK_ERROR_DEVICE_LOST on NVIDIA. */
    if (!vt->blk_imgs[lvl]) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        VkMemoryRequirements rq;
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent.width = blk_dim(vt->w, lvl); ci.extent.height = blk_dim(vt->h, lvl); ci.extent.depth = 1;
        ci.mipLevels = 1; ci.arrayLayers = (uint32_t)nlay; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult res = vkCreateImage(V.device, &ci, NULL, &vt->blk_imgs[lvl]);
        if (res != VK_SUCCESS) { vt->blk_imgs[lvl] = VK_NULL_HANDLE; return VK_NULL_HANDLE; }
        vkGetImageMemoryRequirements(V.device, vt->blk_imgs[lvl], &rq);
        vt->blk_mems[lvl] = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VKC(vkBindImageMemory(V.device, vt->blk_imgs[lvl], vt->blk_mems[lvl].mem, vt->blk_mems[lvl].off));
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};      /* kept in GENERAL: attachment and copy source */
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = vt->blk_imgs[lvl]; b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = (uint32_t)nlay;
        b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        static int nl; if (nl++ < 6) printf("nvn_vk: rendering into a %dx%d compressed texture (format %d, %d layers, level %d/%d) through a format-%d view: block image %ux%u (E022/E024)\n",
                                            vt->w, vt->h, (int)vt->fmt, nlay, lvl, nlvl, (int)f, ci.extent.width, ci.extent.height);
    }
    VkImageView *pv = &vt->blk_views[lay * vt->blk_nlvl + lvl];
    if (!*pv) {
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = vt->blk_imgs[lvl]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vi.subresourceRange.baseMipLevel = 0; vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.baseArrayLayer = (uint32_t)lay; vi.subresourceRange.layerCount = 1;
        VKC(vkCreateImageView(V.device, &vi, NULL, pv));
    }
    int k; for (k = 0; k < g_nblkp && !(g_blk_pend[k].vt == vt && g_blk_pend[k].lay == lay && g_blk_pend[k].lvl == lvl); k++) {}
    if (k == g_nblkp && g_nblkp < 8) { g_blk_pend[g_nblkp].vt = vt; g_blk_pend[g_nblkp].lay = lay; g_blk_pend[g_nblkp++].lvl = lvl; }
    return *pv;
}
static void blk_flush(void) {
    for (int i = 0; i < g_nblkp; i++) {
        VTex *vt = g_blk_pend[i].vt; int lay = g_blk_pend[i].lay, lvl = g_blk_pend[i].lvl;
        if (vt->magic != 0x56544558 || !vt->blk_imgs || lvl < 0 || lvl >= vt->blk_nlvl || !vt->blk_imgs[lvl]) continue;
        VkImage bimg = vt->blk_imgs[lvl];
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = bimg;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.baseMipLevel = 0; b.subresourceRange.levelCount = 1;
        b.subresourceRange.baseArrayLayer = (uint32_t)lay; b.subresourceRange.layerCount = 1;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageCopy rg; memset(&rg, 0, sizeof rg);
        rg.srcSubresource.aspectMask = rg.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rg.srcSubresource.layerCount = rg.dstSubresource.layerCount = 1;
        rg.srcSubresource.mipLevel = 0; rg.dstSubresource.mipLevel = (uint32_t)lvl; rg.srcSubresource.baseArrayLayer = rg.dstSubresource.baseArrayLayer = (uint32_t)lay;
        rg.extent.width = blk_dim(vt->w, lvl); rg.extent.height = blk_dim(vt->h, lvl); rg.extent.depth = 1;      /* in texels of the source (blocks of the destination) */
        vkCmdCopyImage(R.cmd, bimg, VK_IMAGE_LAYOUT_GENERAL, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        g_blk_copies++;
    }
    g_nblkp = 0;
}
/* E082 (2026-12-22): the render area is the SMALLEST attachment's size. It was the first attachment's: a smaller second
 * colour or depth target was drawn and cleared past its edge (VUID 06079/06080), and on AMD that wrote zeros over the
 * start of the image placed after it in memory (UI pictures uploaded during loading turned partly black). */
#define PA_MIN(aw, ah) do { int aw_ = (aw), ah_ = (ah); if (w && (aw_ != w || ah_ != h)) g_pa_mixed++; if (!w || (aw_ < w && !g_pa_old)) w = aw_; if (!h || (ah_ < h && !g_pa_old)) h = ah_; } while (0)
static LONG64 g_pa_mixed; static int g_pa_old = -1;      /* SPLAT_PASSAREA_OLD=1: the old rule (test aid) */
int nvn_vk_pa_info(long long *mixed, int *old) { *mixed = (long long)g_pa_mixed; *old = g_pa_old > 0; return 0; }
static int pass_begin(void) {
    if (g_pa_old < 0) g_pa_old = getenv("SPLAT_PASSAREA_OLD") && atoi(getenv("SPLAT_PASSAREA_OLD"));
    VkRenderingAttachmentInfo ca[8], da;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    int w = 0, h = 0;
    if (R.in_pass) return 1;
    g_wb_ntgt = 0;
    if (g_split < 0) { const char *e = getenv("SSBU_VK_SPLIT"); g_split = e ? atoi(e) : VK_SPLIT_DEFAULT; }
    if (g_split > 0 && R.recording && g_cmd_draws >= g_split) { cmd_submit(NULL, NULL); g_splits++; }      /* round 16: the GPU starts on what is recorded so far (a pass has just ended: nothing is cut in two) */
    /* E055, 2026-12-05 (SPLAT_SYNC_LAG bit 32): the SH write-back passes go to the GPU in their own submission at once, so the
     * game's lagged frame wait can wait for just that submission (vk_sync_wait) and the rest of the frame stays in flight */
    if (g_wb_split) {      /* once per run of write-back passes (the SH passes come in a row: a submit after each was ~13 a frame) */
        int lin = 0; for (int i = 0; i < RN.ncol; i++) { Tex *t = RN.col[i].tex; if (nvn_front_tex_alive(t) && (t->b.flags & 0x50)) lin = 1; }
        if (!lin) { g_wb_split = 0; if ((nvn_sync_lag_bits() & 32) && R.recording) { cmd_submit(NULL, NULL); g_wb_splits++; } }
    }
    cmd_begin();
    R.pass_rs = 0;
    memset(ca, 0, sizeof ca); memset(&da, 0, sizeof da);
    for (int i = 0; i < RN.ncol; i++) {
        Tex *t = RN.col[i].tex;
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO; ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (!nvn_front_tex_alive(t)) continue;
        VTex *vt = vt_get(t);
        if (vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { nvn_vk_missing("a depth format bound as colour target"); continue; }
        gw_note(t, "bound as a colour render target"); t->gpu_written = 1;
        if ((t->b.flags & 0x50) && wb_on() && g_wb_ntgt < 8) { if (target_level(&RN.col[i]) == 0 && t->b.depth <= 1) g_wb_tgt[g_wb_ntgt++] = t; else g_wb_skip++; }      /* E026 */
        else if (!(t->b.flags & 0x50) && wb_bl_on() && g_wb_ntgt < 8 && t->b.target == 1 && t->b.levels == 1 && t->b.depth <= 1 && t->storage && t->storage <= (64u << 10)) g_wb_tgt[g_wb_ntgt++] = t;   /* E059: small block-linear target (the game may read it on the CPU) */
        {   VkImageView bv = blk_target(&RN.col[i], vt);      /* E022: a compressed texture written through an uncompressed view */
            if (bv) { ca[i].imageView = bv; ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL; PA_MIN((int)blk_dim(vt->w, target_level(&RN.col[i])), (int)blk_dim(vt->h, target_level(&RN.col[i]))); continue; }
            if (vt->bw > 1 && !vt->decode) th_bad(TH_CTARGET, t, "a compressed texture drawn into without a block image (E081 class): the draw goes to an invalid attachment");      /* texture health */
        }
        vt_layout(vt, vt->feedback ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        ca[i].imageView = target_view(&RN.col[i], vt); ca[i].imageLayout = vt->layout;
        if (!w && vt->rs) { R.pass_rs = 1; R.pass_sx = vt->sx; R.pass_sy = vt->sy; }
        PA_MIN(lvl_(vt->w, target_level(&RN.col[i])), lvl_(vt->h, target_level(&RN.col[i])));
    }
    if (nvn_front_tex_alive(RN.depth.tex)) {
        VTex *vt = vt_get(RN.depth.tex);
        RN.depth.tex->gpu_written = 1;
        if (vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT) nvn_vk_missing("a colour format bound as depth target");
        else if (RS_ON && rs_ui_native() && vt->rs && !R.pass_rs && w && (lvl_(vt->w, target_level(&RN.depth)) != w || lvl_(vt->h, target_level(&RN.depth)) != h)) g_rs_mixed++;      /* session 9 (SSBU_VK_UI_NATIVE): an unscaled colour target with a scaled depth target: the pass runs WITHOUT depth (counted, reported at exit); PR #8 review: != (not <), above 1.0 the scaled depth is LARGER than the colour */
        else {
            vt_layout(vt, vt->feedback ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO; da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            da.imageView = target_view(&RN.depth, vt); da.imageLayout = vt->layout;
            if (vt->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ri.pDepthAttachment = &da;
            if (vt->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &da;
            if (!w && vt->rs) { R.pass_rs = 1; R.pass_sx = vt->sx; R.pass_sy = vt->sy; }
            PA_MIN(lvl_(vt->w, target_level(&RN.depth)), lvl_(vt->h, target_level(&RN.depth)));
        }
    }
    if (!w) return 0;
    { Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; if (c0 && !wintex_is(c0)) g_last_off = c0; }
    {   /* TEST aid: SPLAT_PASSLOG_ON_TARGET=<w>x<h>: pass-log (and save the targets of) the first frame that renders into such a target */
        /* optional ":<w2>x<h2>": only when the pass before rendered into a w2 x h2 target (a pass ORDER, not just a size) */
        static int tw = -1, th, pw, ph, lw, lh, tf = -1; if (tw < 0) { const char *e = getenv("SPLAT_PASSLOG_ON_TARGET"); tw = pw = 0; if (e) { sscanf(e, "%dx%d:%dx%d", &tw, &th, &pw, &ph); const char *at = strchr(e, '@'); if (at) tf = (int)strtol(at + 1, NULL, 16); } }      /* E035: "@<hex format>" = only targets of that format */
        Tex *c0 = RN.ncol ? RN.col[0].tex : NULL;
        int prev_ok = !pw || (lw == pw && lh == ph);
        if (c0) { lw = c0->b.width; lh = c0->b.height; }
        if (tw && c0 && c0->b.width == tw && c0->b.height == th && prev_ok && (tf < 0 || (int)c0->b.format == tf)) { tw = 0; g_passlog_at = g_rframe; g_passlog_shot = g_rframe; printf("splat_pass: frame %lld renders into a %dx%d target: pass log of this frame; target format 0x%x mem %p, view set 0x%x format 0x%x\n", (long long)g_rframe, c0->b.width, c0->b.height, c0->b.format, (void *)c0->mem, RN.col[0].view.set, RN.col[0].view.format); fflush(stdout); }
    }
    {   /* TEST aid (E024): SPLAT_TGT_WATCH=<w>x<h>:<hex format>: every pass (any frame, first 600) with such a colour target,
         * each target's layer/level: which layers of an array texture are ever written */
        static int ww = -1, wh, wf, wfrom; static volatile LONG wn; if (ww < 0) { const char *e = getenv("SPLAT_TGT_WATCH"); ww = 0; if (e) sscanf(e, "%dx%d:%x:%d", &ww, &wh, &wf, &wfrom); }      /* :<from frame> optional */
        if (ww && g_rframe >= wfrom) for (int i = 0; i < RN.ncol; i++) {
            Tex *ct = RN.col[i].tex;
            if (!ct || ct->b.width != ww || ct->b.height != wh || (int)ct->b.format != wf) continue;
            if (InterlockedIncrement(&wn) > 600) break;
            char buf[400]; int n = snprintf(buf, sizeof buf, "splat_twatch: frame %lld mem %p:", (long long)g_rframe, (void *)ct->mem);
            for (int k = 0; k < RN.ncol && n < 380; k++) n += snprintf(buf + n, sizeof buf - n, " [%d L%d m%d]", k, (RN.col[k].view.set & 2) ? (int)RN.col[k].view.lay0 : 0, target_level(&RN.col[k]));
            printf("%s\n", buf); break;
        }
    }
    if (splat_passlog_on()) for (int i = 0; i < RN.ncol; i++) {      /* Splat2nRecomp: every distinct colour target of the pass-logged frame, saved at its present */
        Tex *ct = RN.col[i].tex; int k;
        if (!ct || wintex_is(ct)) continue;
        for (k = 0; k < g_pl_ntgt && g_pl_tgt[k] != ct; k++) {}
        if (k == g_pl_ntgt && g_pl_ntgt < PL_TGT_MAX) g_pl_tgt[g_pl_ntgt++] = ct;
    }      /* Splat2nRecomp: SPLAT_SHOT_OFF */
    { Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; fl_pass(w, h, c0 ? (int)c0->b.format : 0, c0 && wintex_is(c0), RN.ncol, ri.pDepthAttachment != NULL); }      /* session 13: the flash detector's pass list */
    {   /* Splat2nRecomp, SPLAT_PASSLOG=<frame>: every pass begun in that presented frame, with the draws of the frame so far */
        int pl = (int)g_rframe;
        if (splat_passlog_on()) {
            Tex *c0 = RN.ncol ? RN.col[0].tex : NULL, *dt = RN.depth.tex && !RN.depth.tex->dead ? RN.depth.tex : NULL;
            printf("splat_pass: frame %d: %d colour, first %dx%d format 0x%x%s | depth format 0x%x | %dx%d | draws so far %lld, clears so far %lld\n", pl, RN.ncol,
                   c0 ? c0->b.width : 0, c0 ? c0->b.height : 0, c0 ? (int)c0->b.format : 0, c0 && wintex_is(c0) ? " WINDOW" : "", dt ? (int)dt->b.format : 0, w, h,
                   (long long)R.frame_draws, (long long)R.frame_clears);
            if (c0 && splat_passlog_full())      /* E024: which memory / layer / level the pass writes */
                printf("splat_ptgt: frame %d: colour 0 mem %p layers %d levels %d target %d view set 0x%x format 0x%x layer %d level %d\n", pl, (void *)c0->mem, nvn_front_tex_layers(c0),
                       nvn_front_tex_levels(c0), (int)c0->b.target, (unsigned)RN.col[0].view.set, (unsigned)RN.col[0].view.format, (int)RN.col[0].view.lay0, target_level(&RN.col[0]));
        }
    }
    {   /* session 9, SSBU_VK_UILOG=<n>: every pass begun in the n-th battle frame ("nvn_vk_ui:" lines): its targets, whether the
         * colour target is a texture of the window, and the draws of the frame so far (the next line's number minus this one = its draws) */
        static int uil = -2, np;
        if (uil == -2) uil = getenv("SSBU_VK_UILOG") ? atoi(getenv("SSBU_VK_UILOG")) : -1;
        if (uil > 0 && g_battle_frames == uil) {
            Tex *c0 = RN.ncol ? RN.col[0].tex : NULL, *dt = RN.depth.tex && !RN.depth.tex->dead ? RN.depth.tex : NULL;
            printf("nvn_vk_ui: pass %d: %d colour, first %dx%d format 0x%x level %d%s%s | depth %dx%d format 0x%x%s | image size of the pass %dx%d | %lld draws so far, %lld dispatches so far\n", np++, RN.ncol,
                   c0 ? c0->b.width : 0, c0 ? c0->b.height : 0, c0 ? (int)c0->b.format : 0, c0 ? target_level(&RN.col[0]) : 0, c0 && wintex_is(c0) ? " WINDOW TEXTURE" : "", c0 && c0->vk && ((VTex *)c0->vk)->rs ? " (scaled)" : "",
                   dt ? dt->b.width : 0, dt ? dt->b.height : 0, dt ? (int)dt->b.format : 0, dt && dt->vk && ((VTex *)dt->vk)->rs ? " (scaled)" : "", w, h, (long long)R.frame_draws, (long long)R.dispatches);
        }
    }
    {   /* SSBU_VK_RTLOG=1 (track O, resolution scale survey): every distinct render-target size a pass is begun with, with
         * the colour / depth formats and how many passes used it (printed at exit: "nvn_vk_rt:" lines) */
        static int on = -1;
        if (on < 0) on = getenv("SSBU_VK_RTLOG") && atoi(getenv("SSBU_VK_RTLOG"));
        if (on) {
            int cf = RN.ncol && RN.col[0].tex ? (int)RN.col[0].tex->b.format : 0, df = RN.depth.tex ? (int)RN.depth.tex->b.format : 0, lv = RN.ncol && RN.col[0].tex ? target_level(&RN.col[0]) : RN.depth.tex ? target_level(&RN.depth) : 0, i;
            for (i = 0; i < g_rtlog_n; i++) if (g_rtlog[i].w == w && g_rtlog[i].h == h && g_rtlog[i].ncol == RN.ncol && g_rtlog[i].cf == cf && g_rtlog[i].df == df && g_rtlog[i].lv == lv) break;
            if (i == g_rtlog_n && g_rtlog_n < 256) { g_rtlog[i].w = w; g_rtlog[i].h = h; g_rtlog[i].ncol = RN.ncol; g_rtlog[i].cf = cf; g_rtlog[i].df = df; g_rtlog[i].lv = lv; g_rtlog[i].first = nvn_front_frame_next(); g_rtlog_n++; }
            if (i < 256) { g_rtlog[i].n++; if (g_in_fight) g_rtlog[i].fight++; }
        }
    }
    cmd_begin();                                   /* vt_get may have submitted (ring wrap) */
    ri.renderArea.extent.width = (uint32_t)w; ri.renderArea.extent.height = (uint32_t)h; ri.layerCount = 1; ri.colorAttachmentCount = (uint32_t)RN.ncol; ri.pColorAttachments = ca;
    if (g_pt_on > 0) { Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; pt_mark(w, h, RN.ncol, c0 ? (int)c0->b.format : 0, ri.pDepthAttachment != NULL, c0 && wintex_is(c0), 0); }
    CKPT_OP("pass begin (first colour view, w, h, colour count)", ca[0].imageView, w, h, RN.ncol);
    dtm_pass_begin(w, h);
    vkCmdBeginRendering(R.cmd, &ri); g_pass_no++;
    R.in_pass = 1; R.pass_w = w; R.pass_h = h;
    return 1;
}

/* ---------------------------------------------------------------- draws */
static VkDescriptorSet set_alloc(VkDescriptorSetLayout layout) {
    Slot *s = &R.slot[R.cur];
    VkDescriptorSet set;
    if (g_ar_on > 0) for (;;) {
        Arena *a = &g_ar[g_ar_cur];
        if (a->ipool < a->npool) {
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = a->pool[a->ipool]; ai.descriptorSetCount = 1; ai.pSetLayouts = &layout;
            VkResult r = vkAllocateDescriptorSets(V.device, &ai, &set);
            if (r == VK_SUCCESS) { R.sets++; return set; }
            if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) vk_fatal("vkAllocateDescriptorSets", r);
            a->ipool++;
            continue;
        }
        if (a->npool == ARENA_POOLS) {      /* full inside one command buffer: go on in the next arena (both stay with this buffer) */
            arena_next(); g_ar_touched |= 1u << g_ar_cur;
            if (g_ar[g_ar_cur].npool == ARENA_POOLS && g_ar[g_ar_cur].ipool >= ARENA_POOLS) vkd_fail("descriptor arenas exhausted");
            continue;
        }
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768}};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 8192; pi.poolSizeCount = 2; pi.pPoolSizes = ps;
        VKC(vkCreateDescriptorPool(V.device, &pi, NULL, &a->pool[a->npool++]));
    }
    for (;;) {
        if (s->ipool < s->npool) {
            VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = s->pool[s->ipool]; ai.descriptorSetCount = 1; ai.pSetLayouts = &layout;
            VkResult r = vkAllocateDescriptorSets(V.device, &ai, &set);
            if (r == VK_SUCCESS) { R.sets++; return set; }
            if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) vk_fatal("vkAllocateDescriptorSets", r);
            s->ipool++;
            continue;
        }
        if (s->npool == 16) vkd_fail("more than 16 descriptor pools in one command buffer");
        VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768}};
        VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pi.maxSets = 8192; pi.poolSizeCount = 2; pi.pPoolSizes = ps;
        VKC(vkCreateDescriptorPool(V.device, &pi, NULL, &s->pool[s->npool++]));
    }
}
static struct { uint64_t key; VkDescriptorSet set; uint32_t gen; VkDescriptorSetLayout dl; int n, off; } g_tset[4096];      /* texture sets of the command buffer being recorded */
static struct { VTex *d2, *d1, *d3; VkImageView v[7]; } g_dummy;
typedef struct { VkImageView view; VkSampler smp; VkImageLayout layout; } DTexS;
static __declspec(thread) DTexS g_dtex[140]; static DTexS g_tset_list[32768];      /* g_tset_list: the lists of the cached sets, for the full comparison */
static __declspec(thread) int g_ndtex;
/* ---- PR #32: the device loss report. vk_fatal (nvn_vk.c) calls vkd_lost_report once on VK_ERROR_DEVICE_LOST, before the
 * process ends with code 5. What it can say:
 *   - VK_EXT_device_fault (enabled wherever the driver lists it; nothing is called until a loss): the driver's description of
 *     the fault, its address records (read / write / execution of an invalid address) and its vendor records;
 *   - SSBU_VK_CHECKPOINTS=1 (off by default; VK_NV_device_diagnostic_checkpoints, NVIDIA only): a marker before most commands
 *     (every draw and dispatch, layout changes, uploads, the clear of a new image, pass begin / end, copies into and read-backs
 *     of textures, resolves, blits, attachment and texture clears, the progress-bar and present blits, the end of every command
 *     buffer; NOT the track-O upload / read-back, the reduction blits, the overlay clears, vkCmdCopyBuffer or the masked stencil
 *     clear, which their neighbours bracket), each with a record of the command; after a loss the queue says which markers
 *     reached the top and the bottom of the pipe, which names what the GPU was executing.
 * With the markers off the draw path does nothing more than before (every addition here is behind D.has_ckpt). */
typedef struct { uint16_t fmt, w, h, d; uint8_t lv, target, dim, unit, stage, dummy; } DTexInfo;      /* what a draw sampled: one entry per entry of g_dtex */
static __declspec(thread) DTexInfo g_dtex_info[140];
typedef struct { LONG64 frame; uint32_t seq; uint8_t kind, prim, itype, ntex; int prog; uint32_t vs, fs; uint64_t vs_hb, fs_hb; uint32_t count, inst, first; int32_t base; uint64_t serial; const char *what; uint64_t obj; DTexInfo tex[12]; } DrawRec;
#define DREC_N 16384
static DrawRec g_drec[DREC_N];                     /* 256 bytes a record, a ring (zero-filled: only the pages written take memory) */
static uint32_t g_drec_seq;
static __declspec(thread) VStage *g_dvs, *g_dfs;                      /* the stages of the draw draw_prepare prepared last */
static void ckpt_mark(int kind, unsigned prim, uint32_t count, uint32_t inst, uint32_t first, int32_t base, unsigned itype) {      /* D.has_ckpt; kind: 0 draw, 1 indexed draw, 2 dispatch */
    uint32_t seq = ++g_drec_seq;
    DrawRec *d = &g_drec[seq % DREC_N];
    memset(d, 0, sizeof *d);
    d->seq = seq; d->frame = nvn_front_frame_next(); d->kind = (uint8_t)kind; d->prim = (uint8_t)prim; d->itype = (uint8_t)itype; d->count = count; d->inst = inst; d->first = first; d->base = base;
    d->serial = R.serial + 1;
    if (kind != 2) {
        d->prog = RN.prog[1] ? RN.prog[1]->serial : RN.prog[0] ? RN.prog[0]->serial : -1;
        if (g_dvs) { d->vs = g_dvs->id; d->vs_hb = g_dvs->hb; }
        if (g_dfs) { d->fs = g_dfs->id; d->fs_hb = g_dfs->hb; }
        d->ntex = (uint8_t)(g_ndtex < 12 ? g_ndtex : 12);
        memcpy(d->tex, g_dtex_info, sizeof d->tex[0] * d->ntex);
    } else d->prog = RN.prog[5] ? RN.prog[5]->serial : -1;
    vkCmdSetCheckpointNV(R.cmd, (void *)(uintptr_t)seq);
}
static void ckpt_op(const char *what, uint64_t obj, int a, int b, int c) {      /* through CKPT_OP (D.has_ckpt) */
    if (!R.cmd) return;
    uint32_t seq = ++g_drec_seq;
    DrawRec *d = &g_drec[seq % DREC_N];
    memset(d, 0, sizeof *d);
    d->seq = seq; d->frame = nvn_front_frame_next(); d->kind = 3; d->what = what; d->obj = obj; d->count = (uint32_t)a; d->inst = (uint32_t)b; d->first = (uint32_t)c; d->serial = R.serial + 1;
    vkCmdSetCheckpointNV(R.cmd, (void *)(uintptr_t)seq);
}
static void drec_print(const char *tag, uint32_t seq) {
    DrawRec *d = &g_drec[seq % DREC_N];
    if (d->seq != seq) { printf("nvn_vk_lost: %s: marker %u (no record)\n", tag, seq); return; }
    if (d->kind == 3) { printf("nvn_vk_lost: %s: marker %u, frame %lld, submission %llu, %s: object %llx, %d %d %d\n", tag, seq, (long long)d->frame, (unsigned long long)d->serial, d->what, (unsigned long long)d->obj, (int)d->count, (int)d->inst, (int)d->first); return; }
    printf("nvn_vk_lost: %s: marker %u, frame %lld, submission %llu, %s prim %u count %u instances %u first %u base %d, program #%d, stages %u (%016llx) / %u (%016llx), textures:",
           tag, seq, (long long)d->frame, (unsigned long long)d->serial, d->kind == 2 ? "DISPATCH" : d->kind ? "indexed draw" : "draw", d->prim, d->count, d->inst, d->first, d->base, d->prog,
           d->vs, (unsigned long long)d->vs_hb, d->fs, (unsigned long long)d->fs_hb);
    for (int i = 0; i < d->ntex; i++) {
        DTexInfo *t = &d->tex[i];
        printf(" [%s%u kind %u: fmt 0x%x %ux%ux%u lv %u target %u%s]", t->stage ? "f" : "v", t->unit, t->dim, t->fmt, t->w, t->h, t->d, t->lv, t->target, t->dummy ? " DUMMY" : "");
    }
    printf("\n");
}
static void vkd_lost_report(void) {                /* nvn_vk.c vk_fatal: once, whichever thread lost the device first */
    static volatile LONG once;
    if (InterlockedExchange(&once, 1)) return;
    printf("nvn_vk_lost: the device is lost; submissions made %llu, seen finished %llu\n", (unsigned long long)R.serial, (unsigned long long)R.done);
    if (D.has_fault && vkGetDeviceFaultInfoEXT) {  /* the entry points are loaded in vkd_init: a loss before it reports nothing */
        VkDeviceFaultCountsEXT c = {VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        VkResult r = vkGetDeviceFaultInfoEXT(V.device, &c, NULL);
        printf("nvn_vk_lost: vkGetDeviceFaultInfoEXT: %s, %u address records, %u vendor records\n", vk_result_name(r), c.addressInfoCount, c.vendorInfoCount);
        if (r == VK_SUCCESS || r == VK_INCOMPLETE) {
            VkDeviceFaultInfoEXT fi = {VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            fi.pAddressInfos = calloc(c.addressInfoCount + 1, sizeof *fi.pAddressInfos); fi.pVendorInfos = calloc(c.vendorInfoCount + 1, sizeof *fi.pVendorInfos);
            c.vendorBinarySize = 0;
            if (fi.pAddressInfos && fi.pVendorInfos) {
                r = vkGetDeviceFaultInfoEXT(V.device, &c, &fi);
                static const char *const k_at[7] = {"none", "READ OF AN INVALID ADDRESS", "WRITE TO AN INVALID ADDRESS", "EXECUTION OF AN INVALID ADDRESS", "instruction pointer unknown", "instruction pointer invalid", "instruction pointer of a fault"};
                printf("nvn_vk_lost: fault: \"%s\" (%s)\n", fi.description, vk_result_name(r));
                for (uint32_t i = 0; i < c.addressInfoCount; i++)
                    printf("nvn_vk_lost:   address record %u: %s, address 0x%llx (precision 0x%llx)\n", i, fi.pAddressInfos[i].addressType < 7 ? k_at[fi.pAddressInfos[i].addressType] : "?",
                           (unsigned long long)fi.pAddressInfos[i].reportedAddress, (unsigned long long)fi.pAddressInfos[i].addressPrecision);
                for (uint32_t i = 0; i < c.vendorInfoCount; i++)
                    printf("nvn_vk_lost:   vendor record %u: %s, code 0x%llx, data 0x%llx\n", i, fi.pVendorInfos[i].description, (unsigned long long)fi.pVendorInfos[i].vendorFaultCode, (unsigned long long)fi.pVendorInfos[i].vendorFaultData);
            }
        }
    }
    if (D.has_ckpt && vkGetQueueCheckpointDataNV) {
        uint32_t n = 0, top = 0, bottom = 0, mn = ~0u, mx = 0;
        VkCheckpointDataNV cd[32];
        vkGetQueueCheckpointDataNV(V.queue, &n, NULL);
        if (n > 32) n = 32;
        for (uint32_t i = 0; i < n; i++) { memset(&cd[i], 0, sizeof cd[i]); cd[i].sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV; }
        vkGetQueueCheckpointDataNV(V.queue, &n, cd);
        printf("nvn_vk_lost: %u checkpoints reported; the last marker recorded is %u\n", n, g_drec_seq);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t m = (uint32_t)(uintptr_t)cd[i].pCheckpointMarker;
            printf("nvn_vk_lost: checkpoint at pipeline stage 0x%x: marker %u\n", (unsigned)cd[i].stage, m);
            if (cd[i].stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) top = m;
            if (cd[i].stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) bottom = m;
            if (m < mn) mn = m;
            if (m > mx) mx = m;
        }
        if (n && !top) top = mx;
        if (n && !bottom) bottom = mn;
        /* a marker that reached a stage = everything recorded BEFORE it passed that stage: the commands between the last
         * marker that reached the bottom of the pipe and the last one that reached the top are the ones that may not have finished */
        if (bottom) for (uint32_t m = bottom > 12 ? bottom - 12 : 1; m < bottom; m++) drec_print("finished", m);
        for (uint32_t m = bottom ? bottom : 1; top && m <= top + 6 && m <= bottom + 60; m++) drec_print(m <= top ? "STARTED, MAY NOT HAVE FINISHED" : "after the last started", m);
        if (top > bottom + 60) drec_print("the last marker that reached the top of the pipe", top);      /* beyond the range printed above */
    }
    fflush(stdout);
}
/* 2026-10-21, AMD render bugs (four players on AMD RX 6700 XT / 6750 XT / 9070 XT and an integrated Radeon: stages dark,
 * posterized or in a white haze; NVIDIA and Intel fine): every frame some stage effects (fog, soft particles: nvn_vk_fb lines)
 * sample the depth target that is bound to the pass. That was done by keeping the depth image in GENERAL layout, attached
 * and sampled at once (a feedback loop). Legal for reads, but AMD's depth compression is the suspect. With depth_copy_on()
 * (AMD by default; SSBU_VK_DEPTHCOPY=1 / 0 forces it) the depth is instead copied once per target binding into a shadow
 * image of the same format, which the shader samples; the depth target itself stays in its attachment layout. */
static int depth_copy_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("SSBU_VK_DEPTHCOPY");
        on = e && e[0] ? atoi(e) != 0 : V.props.vendorID == 0x1002;
        printf("nvn_vk: depth targets sampled while bound: %s (%s)\n", on ? "a copy is sampled" : "sampled in place (GENERAL layout)", e && e[0] ? "SSBU_VK_DEPTHCOPY" : on ? "AMD: the default there" : "the default");
    }
    return on;
}
static VTex *depth_shadow(VTex *vt) {                  /* the copy of depth target vt, up to date for this binding; the pass is ended */
    VTex *sh = vt->shadow;
    if (!sh) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        VkMemoryRequirements rq;
        sh = calloc(1, sizeof *sh);
        *sh = *vt; sh->views = NULL; sh->next = sh->prev = NULL; sh->shadow = NULL; sh->feedback = 0;
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = vt->fmt; ci.extent.width = (uint32_t)vt->w; ci.extent.height = (uint32_t)vt->h; ci.extent.depth = 1;
        ci.mipLevels = (uint32_t)vt->levels; ci.arrayLayers = (uint32_t)vt->layers; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkResult r = vkCreateImage(V.device, &ci, NULL, &sh->img);
        if (r != VK_SUCCESS) vkd_fail("vkCreateImage (depth copy %dx%d format %d): %s", vt->w, vt->h, (int)vt->fmt, vk_result_name(r));
        vkGetImageMemoryRequirements(V.device, sh->img, &rq);
        sh->mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VKC(vkBindImageMemory(V.device, sh->img, sh->mem.mem, sh->mem.off));
        sh->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        vt->shadow = sh; R.images++; R.images_live++;
    }
    if (!vt->shadow_ok) {
        VkImageCopy rg[32];
        int n = 0;
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vt_layout(sh, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        for (int l = 0; l < vt->levels && n < 30; l++)
            for (int a = 0; a < 2; a++) {
                VkFlags bit = a ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
                if (!(vt->aspect & bit)) continue;
                memset(&rg[n], 0, sizeof rg[n]);
                rg[n].srcSubresource.aspectMask = rg[n].dstSubresource.aspectMask = bit;
                rg[n].srcSubresource.mipLevel = rg[n].dstSubresource.mipLevel = (uint32_t)l;
                rg[n].srcSubresource.layerCount = rg[n].dstSubresource.layerCount = (uint32_t)vt->layers;
                rg[n].extent.width = (uint32_t)lvl_(vt->w, l); rg[n].extent.height = (uint32_t)lvl_(vt->h, l); rg[n].extent.depth = 1;
                n++;
            }
        vkCmdCopyImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sh->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)n, rg);
        vt->shadow_ok = 1;
        g_depth_copies++;
    }
    vt_layout(sh, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return sh;
}
/* The image view and sampler of one declared sampler of stage s. May end the pass (upload, layout change). */
static const uint8_t *g_skip_mem[40]; static int g_nskip_mem;      /* E039: targets of skipped draws (e037_skip_note) */
static LONG64 g_rsx[4];      /* 2026-12-02: resolve_sampler split (nvn_vk_prep line): handle lookup, vt_get, view + layout, sampler */
/* 2026-12-15 (PERF_PLAN step 1: ~7,000 sampler resolves per frame on A07, ~2.6 ms of the render thread): a memo per texture
 * handle. A handle resolved before in the same batch (the texture's change check already done for this serial), with the
 * pools unchanged since (nvn_front_pool_gen_ptr), no image dropped since (g_rsm_gen, vt_destroy), the image still in the
 * layout the memo saw and not a bound target of the pass, gives the same view, layout and sampler again: no pool lookup,
 * no change check, no view search, no sampler hash. Only plain sampled reads are kept (no depth copy, no feedback, no
 * dummy). Off with diagnostics (passlog, device-loss markers); E039's skipped-draw targets take the slow path. SPLAT_RS_MEMO=0: off. */
typedef struct { volatile LONG seq; uint64_t nh; const void *tp, *sp; LONG64 pgen; uint32_t gen; int dim; Tex *t; VTex *vt; VkImageView view; VkImageLayout layout; VkSampler smp; View nview; SamplerParams nsp; int nr; } RsMemo;      /* nview / nsp / nr: what the handle gave (OVERLAP: a capture-walk hit re-checked at record) */
/* 2026-12-17 (MTREC 5b): 8192 entries (1024 missed ~1,550 a frame on A07 by collisions alone), and a sequence count per
 * entry: with the record thread (MTREC 2) rs_rec stores entries while the capture walk reads them. A writer (under
 * g_rsm_wlock) makes seq odd, writes, makes it even; a reader copies the entry and keeps the copy only if seq was even and
 * unchanged. */
#define RSM_BITS 13
static RsMemo g_rsm[1 << RSM_BITS];
static SRWLOCK g_rsm_wlock = SRWLOCK_INIT;
static void rsm_wbegin(RsMemo *m) { AcquireSRWLockExclusive(&g_rsm_wlock); m->seq = m->seq + 1; _ReadWriteBarrier(); }
static void rsm_wend(RsMemo *m) { _ReadWriteBarrier(); m->seq = m->seq + 1; ReleaseSRWLockExclusive(&g_rsm_wlock); }
static void rsm_clear(RsMemo *m) { rsm_wbegin(m); m->t = NULL; rsm_wend(m); }
/* the pools are as the memo saw them: the whole generation unchanged, or (SPLAT_RSM_STAMP=1, 2026-12-17; off by default) only
 * the two entries the handle names (the game rewrites other entries many times a frame: ~1,100 misses a frame on A07) */
static int g_rsm_stamp = -1; static const volatile LONG64 *g_rsm_pgen;
static int rsm_pool_ok(const RsMemo *m, uint64_t nh) {
    if (m->pgen == *g_rsm_pgen) return 1;
    if (g_rsm_stamp < 0) { const char *e = getenv("SPLAT_RSM_STAMP"); g_rsm_stamp = e && *e == '1'; }      /* A07 2 pairs: hits 42 -> 67 %, capture not shorter -> off */
    return g_rsm_stamp && nvn_front_handle_stamp((const TexPool *)m->tp, (const SamplerPool *)m->sp, nh) <= m->pgen;
}
static int g_rsm_on = -1;
static LONG64 g_rsm_hit, g_rsm_miss, g_rsm_why[12], g_rsm_rck;
static const volatile LONG64 *g_rsm_pgen; static const uint32_t *g_rsm_serial;
/* OVERLAP step 2b (2026-12-16): resolve_sampler in two halves. rs_cap (capture): memo, handle -> Tex, vt_get (texel reads
 * staged; their copies wait in the upload queue while g_up_defer is held). rs_rec (record): layouts, feedback barriers,
 * view, sampler, memo store. draw_prepare runs every rs_cap of a draw, up_flush, then every rs_rec. SPLAT_OV_SPLIT=0: the
 * two halves back to back per sampler (the old order). */
typedef struct { int s, i, r, slot; VStage *v; Tex *t; VTex *vt; View view; SamplerParams sp; RsMemo *m; LONG64 pg0; uint32_t gen0; DTexInfo *di; int memo; VkImageView mview; VkSampler msmp; VkImageLayout mlay; } RsPend;
static RsPend *g_rsa; static int g_rsa_n, g_rsa_cap; static __declspec(thread) int g_rs_cap; static LONG64 g_ovs_memo_redo;      /* OVERLAP 3: the samplers a draw's capture left to rs_rec (per batch in overlap mode) */
static void rs_rec(RsPend *p);
static void resolve_sampler(int s, VStage *v, int i) {
    if (g_psplit < 0) g_psplit = getenv("SPLAT_PREPSPLIT") && atoi(getenv("SPLAT_PREPSPLIT"));
    if (g_rsm_on < 0) { const volatile LONG64 *nvn_front_pool_gen_ptr(void); const uint32_t *nvn_front_serial_ptr(void);
        g_rsm_pgen = nvn_front_pool_gen_ptr(); g_rsm_serial = nvn_front_serial_ptr(); g_rsm_on = !(getenv("SPLAT_RS_MEMO") && *getenv("SPLAT_RS_MEMO") == '0'); }
    LONG64 rs_t = STK();
    unsigned u = v->smp[i].unit;
    RsMemo *m = NULL; int cand = 0;      /* cand: this resolve is a plain sampled read (memo it) */
    LONG64 pg0 = 0; uint32_t gen0 = 0;   /* the generations BEFORE the lookup (a change during it: not memoed as current) */
    if (g_rsm_on && u < 32 && !D.has_ckpt && !g_szf_w && !splat_passlog_full()) {
        uint64_t nh = RN.nvn_tex[s][u];
        m = &g_rsm[(unsigned)((nh ^ (nh >> 20) ^ (nh >> 37) ^ ((uintptr_t)RN.tpool >> 6)) * 0x9E3779B1u) >> (32 - RSM_BITS)];
        RsMemo mc_; LONG sq_ = m->seq; _ReadWriteBarrier(); mc_ = *m; _ReadWriteBarrier();
        if ((sq_ & 1) || m->seq != sq_) mc_.t = NULL;      /* being written: a miss */
        RsMemo *const mr_ = m; m = &mc_;                   /* the checks and the hit read the copy */
        Tex *mt = m->t; VTex *mv = m->vt;
        /* 2026-12-17 (5b): an entry valid but for this batch's change check of its texture: run only that check (vt_get),
         * then the memo stands if the image is still the same (SPLAT_RSM_RECHECK=1; off by default) */
        { static int rck = -1; if (rck < 0) { const char *e = getenv("SPLAT_RSM_RECHECK"); rck = e && *e == '1'; }      /* with STAMP: 87 %, no measured gain -> off */
          if (rck && mt && mt->checked != *g_rsm_serial && m->nh == nh && m->tp == RN.tpool && m->sp == RN.spool && m->dim == v->smp[i].dim && m->gen == g_rsm_gen &&
              rsm_pool_ok(m, nh) && !mt->dead && mt->vk == mv && RN.depth.tex != mt) {
              LONG64 tc_ = STK(); (void)vt_get(mt); g_rsx[1] += STK() - tc_; g_rsm_rck++; } }
        if (mt && m->nh == nh && m->tp == RN.tpool && m->sp == RN.spool && m->dim == v->smp[i].dim && m->gen == g_rsm_gen && rsm_pool_ok(m, nh) &&
            !mt->dead && mt->vk == mv && (g_ov_phase == 1 || (!mv->upq && mv->layout == m->layout)) && mt->checked == *g_rsm_serial && RN.depth.tex != mt) {      /* (capture walk: layout re-checked at record) */
            int attached = 0;
            for (int k = 0; k < RN.ncol; k++) attached |= RN.col[k].tex == mt;
            for (int k = 0; k < g_nskip_mem; k++) attached |= g_skip_mem[k] == mt->mem;      /* E039: the slow path notes who reads a skipped draw's target */
            if (!attached) {
                if (mt->b.height == 1 && mt->b.width <= 256 && mt->b.format == 0x2e) { g_tiny_draw = R.frame_draws; g_tiny_frame = g_rframe; }
                g_dtex[g_ndtex].view = m->view; g_dtex[g_ndtex].smp = m->smp; g_dtex[g_ndtex].layout = m->layout;
                if (g_ov_phase == 1) {      /* OVERLAP: kept for the record walk, which checks the layout then */
                    RsPend p_ = {s, i, m->nr, g_ndtex, v, mt, mv, m->nview, m->nsp, NULL, 0, 0, NULL, 1, m->view, m->smp, m->layout};
                    g_rsa = arena_grow(g_rsa, &g_rsa_cap, g_rsa_n + 1, sizeof *g_rsa);
                    g_rsa[g_rsa_n++] = p_;
                }
                g_ndtex++; g_rsm_hit++;
                g_rsx[0] += STK() - rs_t;
                return;
            }
        }
        g_rsm_miss++; pg0 = *g_rsm_pgen; gen0 = g_rsm_gen;
        {   /* 5b diagnostic: why the memo missed (first failing test) */
            int w = !mt ? 0 : m->nh != nh ? 1 : (m->tp != RN.tpool || m->sp != RN.spool) ? 2 : m->dim != v->smp[i].dim ? 3 : m->gen != g_rsm_gen ? 4 : !rsm_pool_ok(m, nh) ? 5 :
                    (mt->dead || mt->vk != mv) ? 6 : !(g_ov_phase == 1 || (!mv->upq && mv->layout == m->layout)) ? 7 : mt->checked != *g_rsm_serial ? 8 : RN.depth.tex == mt ? 9 : 10;
            g_rsm_why[w]++; }
        m = mr_;
    }
    Tex *t = NULL;
    View view;
    SamplerParams sp;
    int r = u < 32 ? nvn_front_handle(RN.tpool, RN.spool, RN.nvn_tex[s][u], &t, &view, &sp) : 0;
    { LONG64 n_ = STK(); g_rsx[0] += n_ - rs_t; rs_t = n_; }
    if ((r & 1) && t && t->b.height == 1 && t->b.width <= 256 && t->b.format == 0x2e) { g_tiny_draw = R.frame_draws; g_tiny_frame = g_rframe; }
    if ((r & 1) && t && g_szf_w && t->b.width == g_szf_w && t->b.height == g_szf_h) { g_szf_draw = R.frame_draws; g_szf_frame = g_rframe; }      /* E037: size:WxH full log */      /* a 1-row RGBA32F texture (exposure, histogram); not small LUTs or 1x1 stand-ins */      /* Splat2nRecomp: SPLAT_PASSLOG_FULL=tiny */
    DTexInfo *di = D.has_ckpt ? &g_dtex_info[g_ndtex] : NULL;      /* PR #32: for the device loss report, only with the markers on */
    if (di) { memset(di, 0, sizeof *di); di->dim = v->smp[i].dim; di->unit = (uint8_t)u; di->stage = (uint8_t)s; di->dummy = 1; }
    g_dtex[g_ndtex].view = g_dummy.v[v->smp[i].dim]; g_dtex[g_ndtex].smp = g_smp_default; g_dtex[g_ndtex].layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    {   int pl = splat_passlog_full();      /* Splat2nRecomp, SPLAT_PASSLOG=<frame>: what each sampler of each draw resolves to */
        if (pl)
            printf("splat_smp: draw %lld %s sampler %d unit %u dim %d handle %llx -> %s %dx%d format 0x%x%s (tpool %p) mem %p layers %d levels %d target %d view set 0x%x format 0x%x\n", (long long)R.frame_draws, s ? "fragment" : "vertex", i, u, v->smp[i].dim,
                   (unsigned long long)(u < 32 ? RN.nvn_tex[s][u] : 0), (r & 1) ? "texture" : "DUMMY", (r & 1) ? t->b.width : 0, (r & 1) ? t->b.height : 0, (r & 1) ? t->b.format : 0,
                   (r & 1) && wintex_is(t) ? " WINDOW" : "", (void *)RN.tpool, (r & 1) ? (void *)t->mem : NULL, (r & 1) ? nvn_front_tex_layers(t) : 0, (r & 1) ? nvn_front_tex_levels(t) : 0,
                   (r & 1) ? (int)t->b.target : -1, (unsigned)view.set, (unsigned)view.format);      /* E024: memory/layers/view of what is sampled */
        if (pl && (r & 1)) printf("splat_smpx: draw %lld unit %u gpu_written %d uploaded %d\n", (long long)R.frame_draws, u, (int)t->gpu_written, (int)t->uploaded);      /* E037 */
        if (pl && (r & 1) && getenv("SPLAT_PASSLOG_SAVE_SMP") && ((int)t->b.width == atoi(getenv("SPLAT_PASSLOG_SAVE_SMP")) || atoi(getenv("SPLAT_PASSLOG_SAVE_SMP")) == 0)) {      /* E081: =0 = every width */
            /* E035 2026-11-29: SPLAT_PASSLOG_SAVE_SMP=<width>: also save the SAMPLED textures of that width (every layer) */
            int k; for (k = 0; k < g_pl_ntgt && g_pl_tgt[k] != t; k++) {}
            if (k == g_pl_ntgt && g_pl_ntgt < PL_TGT_MAX) g_pl_tgt[g_pl_ntgt++] = t;
        }
        if (pl && !(r & 1)) { void nvn_front_handle_why(TexPool *, uint64_t, char *, size_t); char why[160]; nvn_front_handle_why(RN.tpool, u < 32 ? RN.nvn_tex[s][u] : 0, why, sizeof why); printf("splat_smp:   DUMMY because %s\n", why); }
    }
    if (r & 1) {
        if (g_nskip_mem && t->mem) for (int k = 0; k < g_nskip_mem; k++) if (g_skip_mem[k] == t->mem) {      /* E039: who reads what a skipped draw made */
            static int nl; if (nl++ < 24) printf("splat_skipuse: frame %lld draw %lld: %s unit %u samples %dx%d f0x%x mem %p (a target of skipped draws), program #%d\n", (long long)g_rframe, (long long)R.frame_draws,
                s == 0 ? "vertex" : "fragment", u, t->b.width, t->b.height, t->b.format, (void *)t->mem, RN.prog[s] ? RN.prog[s]->serial : -1);
            break; }
        rs_t = STK();
        VTex *vt = vt_get(t);
        { LONG64 n_ = STK(); g_rsx[1] += n_ - rs_t; rs_t = n_; }
        RsPend p_ = {s, i, r, g_ndtex, v, t, vt, view, sp, m, pg0, gen0, di};
        g_ndtex++;
        if (g_rs_cap) {
            g_rsa = arena_grow(g_rsa, &g_rsa_cap, g_rsa_n + 1, sizeof *g_rsa);
            g_rsa[g_rsa_n++] = p_; return;
        }
        rs_rec(&p_);
        return;
    }
    else if (m) rsm_clear(m);
    g_ndtex++;
}
static void rs_rec(RsPend *p) {
        if (p->memo) {      /* a capture-walk memo hit: still valid if nothing changed the image's layout since */
            if (p->vt->layout == p->mlay && p->t->vk == p->vt && !p->vt->upq) { g_dtex[p->slot].view = p->mview; g_dtex[p->slot].smp = p->msmp; g_dtex[p->slot].layout = p->mlay; return; }
            g_ovs_memo_redo++;
        }
        LONG64 rs_t = STK();
        int s = p->s, i = p->i, r = p->r; unsigned u = p->v->smp[i].unit; VStage *v = p->v; Tex *t = p->t; VTex *vt = p->vt;
        View view = p->view; SamplerParams sp = p->sp; RsMemo *m = p->m; LONG64 pg0 = p->pg0; uint32_t gen0 = p->gen0; DTexInfo *di = p->di;
        int g_ndtex = p->slot, cand = 0;      /* this sampler's entry (shadows the global count in this half) */
        EView e;
        int attached = RN.depth.tex == t, dim = v->smp[i].dim;
        for (int k = 0; k < RN.ncol; k++) attached |= RN.col[k].tex == t;
        eview_of(t, vt, &view, &e);
        int have = target_dim(e.target);
        if (di) { di->fmt = (uint16_t)t->b.format; di->w = (uint16_t)t->b.width; di->h = (uint16_t)t->b.height; di->d = (uint16_t)t->b.depth; di->lv = (uint8_t)nvn_front_tex_levels(t); di->target = (uint8_t)e.target; }
        int ok = have == dim || (dim == DIM_2D && (have == DIM_2DA || have == DIM_CUBE || have == DIM_CUBEA)) || (dim == DIM_2DA && (have == DIM_2D || have == DIM_CUBE || have == DIM_CUBEA)) ||
                 (dim == DIM_CUBE && have == DIM_CUBEA) || (dim == DIM_CUBEA && have == DIM_CUBE) || (dim == DIM_1D && have == DIM_1DA) || (dim == DIM_1DA && have == DIM_1D) ||
                 ((dim == DIM_CUBE || dim == DIM_CUBEA) && (have == DIM_2DA) && e.nlay >= 6 && vt->w == vt->h);
        if (ok && vt->samples == 1 && attached && RN.depth.tex == t && vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT && !vt->is3d && have_targets_live() && depth_copy_on()) {
            VTex *sh = depth_shadow(vt);              /* (AMD render bugs) the copy, not the bound image */
            g_dtex[g_ndtex].view = vt_view(sh, &e, dim, 0); g_dtex[g_ndtex].layout = sh->layout; if (di) di->dummy = 0;
        } else if (ok && vt->samples == 1) {
            if (attached && have_targets_live()) { if (!vt->feedback) { vt->feedback = 1; R.feedback++; pass_end();
                    {   /* 2026-10-20 (render bugs V): the first feedback passes in the log: which shader samples which bound target */
                        static int nfb;
                        if (nfb++ < 24) printf("nvn_vk_fb: frame %lld, program #%d, %s unit %u samples a bound %s target (format 0x%x, %d x %d, view kind %d), depth test %d write %d, colour mask %x, targets %d\n",
                                               (long long)nvn_front_frame_next(), RN.prog[s] ? RN.prog[s]->serial : -1, s ? "fragment" : "vertex", u, RN.depth.tex == t ? "DEPTH" : "COLOUR",
                                               t->b.format, t->b.width, t->b.height, dim, (int)(RN.ds & 1), (int)((RN.ds >> 1) & 1), (unsigned)RN.chanmask, RN.ncol);
                    } }
                vt_layout(vt, VK_IMAGE_LAYOUT_GENERAL);
                /* E035 2026-11-29 (SPLAT_FB_BARRIER=1, test): a draw that samples a colour target it also renders into
                 * (Splatoon 2's ink map: each paint stamp reads the layer it writes) read what the draws before it in the
                 * same pass wrote on the Switch (Maxwell's texture reads see earlier draws after the game's texture
                 * barrier); in Vulkan, nothing orders them inside a pass, and an iGPU's sampler cache keeps old texels.
                 * End the pass and order the earlier colour writes before this draw's reads. */
                if (g_fb_barrier < 0) g_fb_barrier = getenv("SPLAT_FB_BARRIER") ? atoi(getenv("SPLAT_FB_BARRIER")) : 0;
                /* E057 (2026-12-10, World 1 boss intro: blocky pink bloom): the bloom chain renders mip level N of a
                 * texture while sampling level N+1 of it, written by the pass just before. A layout already GENERAL
                 * gets no transition, so nothing ordered that pass's writes before these reads: stale texels came
                 * back as 30x17 blocks. Default: one barrier per pass (at its first such draw); =1: before every draw. */
                if (RN.depth.tex != t && (g_fb_barrier || g_pass_no + (R.in_pass ? 0 : 1) != g_fb_at_pass)) {
                    pass_end(); g_fb_at_pass = g_pass_no + 1;
                    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
                    vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
                    g_fb_barriers++;
                } }
            else { vt_layout(vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); cand = 1; }
            g_dtex[g_ndtex].view = vt_view(vt, &e, dim, 0); g_dtex[g_ndtex].layout = vt->layout; if (di) di->dummy = 0;
        } else { static int n; R.dummy_kind++;
            if (n < 3) printf("nvn_vk: (detail of the next line) frame %lld, program #%d, texture format 0x%x, %d x %d x %d, %d levels, draws so far with a dummy for a view-kind mismatch: %lld\n", (long long)nvn_front_frame_next(), RN.prog[s] ? RN.prog[s]->serial : -1, t->b.format, t->b.width, t->b.height, t->b.depth, nvn_front_tex_levels(t), (long long)R.dummy_kind);
            if (n++ < 20) printf("nvn_vk: texture unit %u of the %s stage: the shader declares view kind %d, the texture is kind %d (target %d, %d samples): a dummy is bound\n", u, s ? "fragment" : "vertex", dim, have, e.target, vt->samples); }
        { LONG64 n_ = STK(); g_rsx[2] += n_ - rs_t; rs_t = n_; }
        if (r & 2) g_dtex[g_ndtex].smp = sampler_get(&sp);
        g_rsx[3] += STK() - rs_t;
        if (m && cand && t->vk == vt && vt->layout == g_dtex[g_ndtex].layout && t->checked == *g_rsm_serial) {      /* a plain sampled read: remember it */
            rsm_wbegin(m);
            m->nview = p->view; m->nsp = p->sp; m->nr = p->r;
            m->nh = RN.nvn_tex[s][u]; m->vt = vt; m->tp = RN.tpool; m->sp = RN.spool; m->pgen = pg0; m->gen = gen0; m->dim = dim; m->t = t;
            m->view = g_dtex[g_ndtex].view; m->layout = g_dtex[g_ndtex].layout; m->smp = g_dtex[g_ndtex].smp;
            rsm_wend(m);
        } else if (m) rsm_clear(m);
}
static int have_targets_live(void);
/* 2026-12-15 (PERF_PLAN step 2, A07: the stream ring copied 23.6 MB of uniform buffers a frame, ~1,200 ranges of ~20 KB,
 * and wrapped 4 times a second, each wrap a wait for the GPU): a draw copied and bound the WHOLE range the game bound to a
 * uniform buffer slot, though most stages read a few dozen words of it. The stage's SPIR-V (spv/<spvh>.spv, read once at
 * the stage's first draw) says what it can read: each slot is a storage buffer (binding 40 * stage + n) of uint words,
 * read as OpAccessChain(buffer, 0, index). All indices constant: the stage reads words 0..max, so (max + 1) * 4 bytes
 * (rounded up to 16) are copied and bound; any other use (a computed index, the array itself): the whole range as before.
 * Nothing is stored on disk. SPLAT_UBO_TRIM=0: off. */
/* 2026-12-15 (PERF_PLAN step 4, measured): time of the two descriptor sets per draw (nvn_vk_push line). A07 1200..1800:
 * set 0 (buffers, ~6 writes a draw, new set each draw) ~0.55 ms/frame, set 1 (textures, cached per command buffer) ~0.9.
 * Reusing set 0 when the buffer list equals the previous draw's: 1-2 % of draws (ring offsets move): dropped. */
static LONG64 g_pd_tk0, g_pd_tk1, g_pd_writes;
static int g_ubo_trim = -1;
static LONG64 g_cbn_scans, g_cbn_tk, g_ubo_trim_n, g_ubo_trim_saved;
static LONG64 g_cbn_cached, g_cbn_fallback;
static void cbneed_scan(VStage *v, int s) {      /* at the stage's first draw: from the module-time scan (spv_need_note), else the file */
    for (int n = 0; n < 18; n++) v->cbneed[n] = 0xffffffffu;
    v->cbneed_ok = 1;
    if (!v->spvh) return;
    LONG64 t0 = tk();
    SpvNeed e;
    if (spv_need_get(v->spvh, &e)) g_cbn_cached++;
    else {      /* the module was made before this run's scan existed (another path): read and scan the file once */
        char path[200]; snprintf(path, sizeof path, "%s/spv/%016llx.spv", vkc_dir(), (unsigned long long)v->spvh);
        FILE *fp = fopen(path, "rb");
        if (!fp) return;
        fseek(fp, 0, SEEK_END); long nb = ftell(fp); fseek(fp, 0, SEEK_SET);
        uint32_t *w = nb > 20 && nb % 4 == 0 ? malloc((size_t)nb) : NULL;
        size_t nw = w && fread(w, 1, (size_t)nb, fp) == (size_t)nb ? (size_t)nb / 4 : 0;
        fclose(fp);
        e.h = v->spvh; spv_need_scan(w, nw, &e); free(w);
        g_cbn_fallback++;
    }
    if (e.n != 255) for (int n = 1; n < 18; n++) {
        uint32_t need = 16u;      /* a binding the module does not declare: not read; the same number twice (another set): the larger */
        for (int i = 0; i < e.n; i++) if (e.bd[i] == 40u * (unsigned)s + (unsigned)n && e.need[i] > need) need = e.need[i];
        v->cbneed[n] = need;
    }
    g_cbn_scans++; g_cbn_tk += tk() - t0;
}
/* Track O: a rectangle of the game's pixels (scissor, clear) on the scaled images of the pass: every image pixel the
 * rectangle touches (floor of the first edge, ceiling of the last). */
static void rs_rect(int *x, int *y, int *w, int *h) {
    int x0 = (int)floorf((float)*x * R.pass_sx), y0 = (int)floorf((float)*y * R.pass_sy);
    int x1 = (int)ceilf((float)(*x + *w) * R.pass_sx - 0.001f), y1 = (int)ceilf((float)(*y + *h) * R.pass_sy - 0.001f);
    *x = x0; *y = y0; *w = x1 > x0 ? x1 - x0 : 0; *h = y1 > y0 ? y1 - y0 : 0;
}
/* 2026-12-14 (PERF_PLAN step 2c, AMD integrated GPU draw-bound at ~9 us of GPU per draw): the dynamic state is sent only
 * when its value differs from what this command buffer already holds. Before, any change of the game's state re-sent the
 * whole group (~22 calls; 8 more for the blend group) and topology + primitive restart went out with every draw; AMD turns
 * redundant state writes into register writes / context rolls. The shadow is forgotten (dsh_reset) wherever something else
 * could have changed the GPU state: a new command buffer, our own pipelines with static state (utility draw, menu).
 * SPLAT_DYN_SHADOW=0: every value sent as before. */
static struct {
    uint64_t have;                                  /* bit per field: its value below is what the command buffer holds */
    VkViewport vp; VkRect2D sc; float lw, db[3], bc[4]; uint32_t scm[2], swm[2], sref[2], cull, ff, dte, dwe, dco, ste, sop[2][4], dbe, rd, topo, pre;
    VkBool32 en[8]; VkColorBlendEquationEXT eq[8]; VkColorComponentFlags wm[8]; uint32_t pm, a2c, smask[2], dclamp;
} g_dsh;
static int g_dsh_on = -1; static LONG64 g_dsh_sent, g_dsh_kept;
static void dsh_reset(void) { g_dsh.have = 0; }
static int dsh_on(void) { if (g_dsh_on < 0) { const char *e = getenv("SPLAT_DYN_SHADOW"); g_dsh_on = !(e && *e == '0'); } return g_dsh_on; }
/* DSH(bit, field, value, call): the call is made when the field is unknown or holds another value */
#define DSH(bit, field, val, call) do { __typeof__(g_dsh.field) v_ = (val); \
        if (!dsh_on() || !(g_dsh.have >> (bit) & 1) || memcmp(&g_dsh.field, &v_, sizeof v_)) { call; memcpy(&g_dsh.field, &v_, sizeof v_); g_dsh.have |= 1ull << (bit); g_dsh_sent++; } else g_dsh_kept++; } while (0)
/* DSHA: the same for an array field; ptr points to as many bytes as the field has */
#define DSHA(bit, field, ptr, call) do { \
        if (!dsh_on() || !(g_dsh.have >> (bit) & 1) || memcmp(&g_dsh.field, (ptr), sizeof g_dsh.field)) { call; memcpy(&g_dsh.field, (ptr), sizeof g_dsh.field); g_dsh.have |= 1ull << (bit); g_dsh_sent++; } else g_dsh_kept++; } while (0)
static void set_dynamic_state(void) {
    VkViewport vp;
    VkRect2D sc;
    uint64_t d = RN.ds;
    float x = RN.have_viewport ? RN.viewport[0] : 0, y = RN.have_viewport ? RN.viewport[1] : 0, w = RN.have_viewport ? RN.viewport[2] : (float)R.pass_w, h = RN.have_viewport ? RN.viewport[3] : (float)R.pass_h;
    if (R.pass_rs && RN.have_viewport) { x *= R.pass_sx; w *= R.pass_sx; y *= R.pass_sy; h *= R.pass_sy; }      /* track O: the game's rectangle on the scaled image */
    vp.x = x; vp.y = y + h; vp.width = w; vp.height = -h; vp.minDepth = RN.drange[0]; vp.maxDepth = RN.drange[1];      /* NVN upper-left origin: clip y = +1 is row y (design, section 3) */
    if (vp.minDepth < 0) vp.minDepth = 0; if (vp.maxDepth > 1) vp.maxDepth = 1;
    DSH(0, vp, vp, vkCmdSetViewport(R.cmd, 0, 1, &vp));
    int sx = RN.have_scissor ? RN.scissor[0] : 0, sy = RN.have_scissor ? RN.scissor[1] : 0, sw = RN.have_scissor ? RN.scissor[2] : R.pass_w, sh = RN.have_scissor ? RN.scissor[3] : R.pass_h;
    if (R.pass_rs && RN.have_scissor) rs_rect(&sx, &sy, &sw, &sh);
    if (sx < 0) { sw += sx; sx = 0; } if (sy < 0) { sh += sy; sy = 0; }
    if (sx > R.pass_w) sx = R.pass_w; if (sy > R.pass_h) sy = R.pass_h;
    if (sw > R.pass_w - sx) sw = R.pass_w - sx; if (sh > R.pass_h - sy) sh = R.pass_h - sy;
    sc.offset.x = sx; sc.offset.y = sy; sc.extent.width = (uint32_t)(sw > 0 ? sw : 0); sc.extent.height = (uint32_t)(sh > 0 ? sh : 0);
    DSH(1, sc, sc, vkCmdSetScissor(R.cmd, 0, 1, &sc));
    {   float lw = D.f2.features.wideLines ? RN.line_width : 1.0f;
        if (R.pass_rs && D.f2.features.wideLines) { lw = RN.line_width * R.pass_sx; if (lw < V.props.limits.lineWidthRange[0]) lw = V.props.limits.lineWidthRange[0]; }
        DSH(2, lw, lw, vkCmdSetLineWidth(R.cmd, lw)); }
    {   static int tst = -1;      /* session 13, TEST ONLY (the missing stage pieces on zelda_temple): SSBU_VK_TEST bits: 1 no culling, 2 depth clamp always on, 4 no depth bias */
        if (tst < 0) { tst = getenv("SSBU_VK_TEST") ? atoi(getenv("SSBU_VK_TEST")) : 0; if (tst & 5) g_dsh_on = 0; }
        g_vk_test = tst;
    }
    {   float db[3] = {RN.polyoff[1], D.f2.features.depthBiasClamp ? RN.polyoff[2] : 0.0f, RN.polyoff[0]};
        if (g_vk_test & 4) db[0] = db[1] = db[2] = 0;
        DSHA(3, db, db, vkCmdSetDepthBias(R.cmd, db[0], db[1], db[2])); }
    DSHA(4, bc, RN.blendc, vkCmdSetBlendConstants(R.cmd, RN.blendc));
    DSH(5, scm[0], (uint32_t)RN.svmask[0], vkCmdSetStencilCompareMask(R.cmd, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)RN.svmask[0]));
    DSH(6, scm[1], (uint32_t)RN.svmask[1], vkCmdSetStencilCompareMask(R.cmd, VK_STENCIL_FACE_BACK_BIT, (uint32_t)RN.svmask[1]));
    DSH(7, swm[0], (uint32_t)RN.swmask[0], vkCmdSetStencilWriteMask(R.cmd, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)RN.swmask[0]));
    DSH(8, swm[1], (uint32_t)RN.swmask[1], vkCmdSetStencilWriteMask(R.cmd, VK_STENCIL_FACE_BACK_BIT, (uint32_t)RN.swmask[1]));
    DSH(9, sref[0], (uint32_t)RN.sref[0], vkCmdSetStencilReference(R.cmd, VK_STENCIL_FACE_FRONT_BIT, (uint32_t)RN.sref[0]));
    DSH(10, sref[1], (uint32_t)RN.sref[1], vkCmdSetStencilReference(R.cmd, VK_STENCIL_FACE_BACK_BIT, (uint32_t)RN.sref[1]));
    {   uint32_t cm = (g_vk_test & 1) ? VK_CULL_MODE_NONE : (uint32_t)(RN.poly[0] & 3);
        DSH(11, cull, cm, vkCmdSetCullMode(R.cmd, cm)); }
    {   uint32_t ff = RN.poly[1] ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        DSH(12, ff, ff, vkCmdSetFrontFace(R.cmd, (VkFrontFace)ff)); }
    DSH(13, dte, (uint32_t)(d & 1), vkCmdSetDepthTestEnable(R.cmd, d & 1));
    DSH(14, dwe, (uint32_t)((d >> 1) & 1), vkCmdSetDepthWriteEnable(R.cmd, (d >> 1) & 1));
    { unsigned f = (unsigned)(d >> 4) & 15; VkCompareOp op = (VkCompareOp)(f >= 1 && f <= 8 ? f - 1 : 7);
      if ((g_vk_test & 32) && op == VK_COMPARE_OP_EQUAL) op = VK_COMPARE_OP_ALWAYS;      /* session 14, TEST: SSBU_VK_TEST bit 32: a depth test "equal" passes always (is the missing wall an equal-depth pass after a depth pre-pass?) */
      if ((g_vk_test & 128) && op == VK_COMPARE_OP_EQUAL) op = VK_COMPARE_OP_LESS_OR_EQUAL;      /* round 17, TEST: bit 128 / 256: "equal" becomes less-or-equal / greater-or-equal */
      if ((g_vk_test & 256) && op == VK_COMPARE_OP_EQUAL) op = VK_COMPARE_OP_GREATER_OR_EQUAL;
      if ((g_vk_test & 64) && (d & 1)) { static LONG64 n[8]; if (n[op & 7]++ == 0) printf("nvn_vk: TEST: depth compare op %d in use (0 never, 1 less, 2 equal, 3 less-or-equal, 4 greater, 5 not equal, 6 greater-or-equal, 7 always), depth write %d\n", (int)op, (int)((d >> 1) & 1)); }
      DSH(15, dco, (uint32_t)op, vkCmdSetDepthCompareOp(R.cmd, op)); }
    DSH(16, ste, (uint32_t)((d >> 2) & 1), vkCmdSetStencilTestEnable(R.cmd, (d >> 2) & 1));
    {   static const uint8_t op[9] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
                                      VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP};
#define SOP(sh) ((VkStencilOp)op[((d >> (sh)) & 15) < 9 ? ((d >> (sh)) & 15) : 1])
#define SFN(sh) ((VkCompareOp)((((d >> (sh)) & 15) >= 1 && ((d >> (sh)) & 15) <= 8) ? ((d >> (sh)) & 15) - 1 : 7))
        uint32_t f4[4] = {SOP(16), SOP(24), SOP(20), SFN(8)}, b4[4] = {SOP(28), SOP(36), SOP(32), SFN(12)};      /* (fail, pass, depth fail, compare); NVN order: stencil fail, depth fail, depth pass */
        DSHA(17, sop[0], f4, vkCmdSetStencilOp(R.cmd, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)f4[0], (VkStencilOp)f4[1], (VkStencilOp)f4[2], (VkCompareOp)f4[3]));
        DSHA(18, sop[1], b4, vkCmdSetStencilOp(R.cmd, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)b4[0], (VkStencilOp)b4[1], (VkStencilOp)b4[2], (VkCompareOp)b4[3]));
#undef SOP
#undef SFN
    }
    {   uint32_t be = (RN.poly[3] >> (RN.poly[2] < 3 ? RN.poly[2] : 2)) & 1;          /* offset enable bits: point, line, fill; the polygon mode picks one */
        DSH(19, dbe, be, vkCmdSetDepthBiasEnable(R.cmd, be)); }
    DSH(20, rd, (uint32_t)RN.rast_discard, vkCmdSetRasterizerDiscardEnable(R.cmd, RN.rast_discard));
}
static int have_targets_live(void) { return R.in_pass || RN.have_targets; }
/* Session 4: the state that left the pipeline key (VK_EXT_extended_dynamic_state3). Set after a pipeline is bound, whenever
 * one of the values changed, the pass changed, or a pipeline of our own (static state) was bound in between. */
static void set_dynamic_state3(int samples) {
    VkBool32 en[8];
    VkColorBlendEquationEXT eq[8];
    VkColorComponentFlags wm[8];
    uint32_t n = V.props.limits.maxColorAttachments < 8 ? V.props.limits.maxColorAttachments : 8;
    for (int i = 0; i < 8; i++) {
        const uint8_t *b = RN.blend[i];
        en[i] = RN.blend_on >> i & 1; wm[i] = (RN.chanmask >> (i * 4)) & 15;
        eq[i].srcColorBlendFactor = blend_factor(b[0]); eq[i].dstColorBlendFactor = blend_factor(b[1]); eq[i].colorBlendOp = blend_op(b[4]);
        eq[i].srcAlphaBlendFactor = blend_factor(b[2]); eq[i].dstAlphaBlendFactor = blend_factor(b[3]); eq[i].alphaBlendOp = blend_op(b[5]);
    }
    for (uint32_t i = n; i < 8; i++) { en[i] = 0; wm[i] = 0; memset(&eq[i], 0, sizeof eq[i]); }      /* (unused slots: not sent; zeroed for the compare) */
    DSHA(21, en, en, vkCmdSetColorBlendEnableEXT(R.cmd, 0, n, en));
    DSHA(22, eq, eq, vkCmdSetColorBlendEquationEXT(R.cmd, 0, n, eq));
    DSHA(23, wm, wm, vkCmdSetColorWriteMaskEXT(R.cmd, 0, n, wm));
    {   uint32_t pm = RN.poly[2] == 0 ? VK_POLYGON_MODE_POINT : RN.poly[2] == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        DSH(24, pm, pm, vkCmdSetPolygonModeEXT(R.cmd, (VkPolygonMode)pm)); }
    DSH(25, a2c, (uint32_t)(RN.ms[1] != 0), vkCmdSetAlphaToCoverageEnableEXT(R.cmd, RN.ms[1] != 0));
    {   VkSampleMask m = RN.sample_mask; uint32_t sm[2] = {(uint32_t)(samples ? samples : 1), m};
        DSHA(26, smask, sm, vkCmdSetSampleMaskEXT(R.cmd, (VkSampleCountFlagBits)sm[0], &m)); }
    if (D.f2.features.depthClamp) { uint32_t dc = RN.depth_clamp != 0 || (g_vk_test & 2); DSH(27, dclamp, dc, vkCmdSetDepthClampEnableEXT(R.cmd, dc)); }
    R.dyn3_samples = samples;
}

/* ---------------------------------------------------------------- compute (M3; design section 3, "DispatchCompute" and "Storage buffers written by compute")
 * A storage buffer a compute stage may write gets a Vulkan buffer of its own (CB: host-visible memory, filled from guest
 * memory at its first dispatch of the batch). Later commands of the SAME batch whose range lies inside it bind that buffer
 * (the fighter's vertex buffers: no round trip). At the end of the batch the command buffer is submitted and the CBs become
 * "pending"; when that submission has finished the ranges a dispatch REALLY wrote (mx_wm, one word per dispatch in the
 * stream ring) are copied back to guest memory (cb_land): at the latest before the next batch reads guest memory, earlier
 * when the render thread is idle or a sync is waited for. The OpenGL path copies back before the next draw; what guest
 * memory holds once the batch is done is the same. Anything that reads guest memory through a range that only partly lies
 * in a CB forces the copy-back at once (cb_sync: submit, wait; counted). */
typedef struct { uint64_t addr, size, cap, busy; VkBuffer buf; VMem mem; int state, dirty; uint8_t *snap; uint64_t snap_cap; int stale, age; uint64_t kserial, ww; VkBuffer stg; VMem stg_mem; uint64_t stg_cap, lserial; uint32_t wchk; uint8_t wrote, touch, mid_stg; } CB;  /* state: 0 free, 1 live in this batch, 2 pending (batch submitted), 3 kept (SSBU_VK_CBKEEP); snap: guest memory as it was when the CB was filled; stale: the buffer holds what compute wrote and guest memory does not; kserial: the submission that ended the last batch that used it */
static int g_cb_merge = -1;                        /* SSBU_VK_CBMERGE=0: the whole range is copied back as before session 5 */
/* Round 16 (P3 section 15), SSBU_VK_CBKEEP=1 (0 = before: every buffer is filled from guest memory at its first dispatch of
 * a batch, twice, and merged back after the batch): a compute-written buffer STAYS on the GPU side between batches.
 * When the batch that used it has finished it becomes "kept": nothing is copied back. The next batch's dispatch into
 * the SAME range (address and size) takes the kept buffer as it is: no copy in either. Its bytes go back to guest memory
 * ("landing") only when something needs them there: a read of an overlapping range by a draw or a dispatch that is not
 * served by the buffer itself, a new compute buffer over a different extent, a command that reads or writes guest memory
 * (buffer copies, texel copies), or when two batches have passed without a dispatch into it. What a draw reads is the
 * same bytes as before as long as the GAME does not write the range itself between two dispatches (it would be
 * overwritten by the old copy-back as well, one batch later) and does not read compute's output from guest memory.
 * The game writing the range is not left to luck: the game's heap is write-watched (nvn_gl.c, ww_newest); before a
 * kept buffer is taken again the watch is asked, and when a page of the range was written by the CPU since the buffer
 * was filled, the buffer lands with the word-by-word merge of session 5 (a word the game changed stays the game's) and is
 * filled from guest memory again: what the old path did every batch, now only when there was a write (counted). Memory
 * that is not write-watched: no such check (counted as "unwatched").
 * SSBU_VK_CBKEEP=2 (test): the same, and the whole pages inside every kept range are made inaccessible; any access by
 * any thread is counted and logged ("nvn_vk_cbguard:": address, read or write, thread, host code address), the pages
 * are opened again and the access goes on. Counts in the "nvn_vk_cbkeep:" line every 600 frames.
 * SSBU_VK_CBMEM=1: the buffers are made in device-local host-visible memory (as SSBU_VK_BUFMEM does for the ring). */
#define VK_CBKEEP_DEFAULT 1                        /* since runs p16_s_* / p16_g_* / p16t_*: state hash identical on four stages, same-frame pictures identical on two, 0 trapped accesses */
static int g_cb_keep = -1, g_cb_nkept, g_cb_dl = -1;
static uint64_t g_kept_lo = ~0ull, g_kept_hi, g_live_lo = ~0ull, g_live_hi;      /* g_live_*: bounds of the buffers live in this batch (cb_inside / cb_overlap are not asked for a range outside them) */
static LONG64 g_ck_hits, g_ck_fills, g_ck_fill_bytes, g_ck_land[5], g_ck_land_bytes, g_ck_guard_fail, g_ck_unwatched, g_ck_gwords, g_ck_conflicts, g_ck_land_tk, g_ck_land_max;     /* landings by cause: 0 not dispatched into for two batches, 1 a read of an overlapping range, 2 a new compute buffer over another extent, 3 a guest-memory command, 4 the game wrote a page of the range */
uint64_t nvn_front_mem_newest(const void *p, size_t n);      /* nvn_gl.c */
static SRWLOCK g_cg_lock = SRWLOCK_INIT;
static struct { uintptr_t lo, hi; DWORD old; } g_cg[256];
static volatile LONG64 g_cg_reads, g_cg_writes, g_cg_render;
static uintptr_t g_cg_span_lo = ~(uintptr_t)0, g_cg_span_hi;
static DWORD g_cg_render_tid;
#ifdef _WIN32
static LONG CALLBACK cg_veh(EXCEPTION_POINTERS *x) {
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || x->ExceptionRecord->NumberParameters < 2 || x->ExceptionRecord->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = (uintptr_t)x->ExceptionRecord->ExceptionInformation[1];
    int wr = x->ExceptionRecord->ExceptionInformation[0] == 1;
    LONG res = EXCEPTION_CONTINUE_SEARCH;
    if (a < g_cg_span_lo || a >= g_cg_span_hi) return res;
    AcquireSRWLockExclusive(&g_cg_lock);
    for (int i = 0; i < 256; i++) {
        if (!g_cg[i].hi || a < g_cg[i].lo || a >= g_cg[i].hi) continue;
        DWORD old;
        VirtualProtect((void *)g_cg[i].lo, g_cg[i].hi - g_cg[i].lo, g_cg[i].old, &old);
        if (wr) InterlockedIncrement64(&g_cg_writes); else InterlockedIncrement64(&g_cg_reads);
        if (GetCurrentThreadId() == g_cg_render_tid) InterlockedIncrement64(&g_cg_render);
        { static volatile LONG n; if (InterlockedIncrement(&n) <= 60) printf("nvn_vk_cbguard: %s of %llx (kept compute range pages %llx..%llx) by thread %lu%s, host code %p\n", wr ? "WRITE" : "READ", (unsigned long long)a, (unsigned long long)g_cg[i].lo, (unsigned long long)g_cg[i].hi,
                                                                 (unsigned long)GetCurrentThreadId(), GetCurrentThreadId() == g_cg_render_tid ? " (the render thread)" : "", (void *)x->ExceptionRecord->ExceptionAddress); }
        g_cg[i].lo = g_cg[i].hi = 0;
        res = EXCEPTION_CONTINUE_EXECUTION;
        break;
    }
    if (res == EXCEPTION_CONTINUE_SEARCH) {       /* opened by the render thread between the fault and here */
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery((void *)a, &mi, sizeof mi) && mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) res = EXCEPTION_CONTINUE_EXECUTION;
    }
    ReleaseSRWLockExclusive(&g_cg_lock);
    return res;
}
#endif
static int cb_keep_mode(void) {
    if (g_cb_keep < 0) {
        const char *e = getenv("SSBU_VK_CBKEEP");
        g_cb_keep = e ? atoi(e) : VK_CBKEEP_DEFAULT;
        if (getenv("SSBU_COMPUTE_CMP") && atoi(getenv("SSBU_COMPUTE_CMP"))) g_cb_keep = 0;      /* that comparison reads compute's output from guest memory after every batch */
#ifdef _WIN32
        if (g_cb_keep == 2) { AddVectoredExceptionHandler(1, cg_veh); printf("nvn_vk: SSBU_VK_CBKEEP=2: accesses to kept compute ranges are trapped and logged (test)\n"); }
#else
        if (g_cb_keep == 2) { g_cb_keep = 1; printf("nvn_vk: SSBU_VK_CBKEEP=2 (trapping accesses, a test) is not available in the Linux build: 1 is used\n"); }
#endif
        g_cg_render_tid = GetCurrentThreadId();
    }
    return g_cb_keep;
}
static void cg_guard(int i, uint64_t addr, uint64_t size) {
    uintptr_t lo = ((uintptr_t)addr + 4095) & ~(uintptr_t)4095, hi = (uintptr_t)(addr + size) & ~(uintptr_t)4095;
    if (hi <= lo) return;
    AcquireSRWLockExclusive(&g_cg_lock);
    if (!g_cg[i].hi) {
        DWORD old = 0;
        if (lo < g_cg_span_lo) g_cg_span_lo = lo;
        if (hi > g_cg_span_hi) g_cg_span_hi = hi;
        if (VirtualProtect((void *)lo, hi - lo, PAGE_NOACCESS, &old)) { g_cg[i].lo = lo; g_cg[i].hi = hi; g_cg[i].old = old; } else g_ck_guard_fail++;
    }
    ReleaseSRWLockExclusive(&g_cg_lock);
}
static void cg_unguard(int i) {
    if (g_cb_keep != 2) return;
    AcquireSRWLockExclusive(&g_cg_lock);
    if (g_cg[i].hi) { DWORD old; VirtualProtect((void *)g_cg[i].lo, g_cg[i].hi - g_cg[i].lo, g_cg[i].old, &old); g_cg[i].lo = g_cg[i].hi = 0; }
    ReleaseSRWLockExclusive(&g_cg_lock);
}
typedef struct { uint64_t wm_off; uint32_t written; int16_t cb[16]; } CDisp;
static CB g_cb[256];
static CDisp g_cdisp[2048];
static int g_ncdisp, g_cb_live, g_cb_pending, g_cb_cached = -1;
static LONG64 g_lag_cb;                            /* SPLAT_SYNC_LAG: batch starts that kept the last batch's compute buffers without waiting */
static uint64_t g_cb_serial;                       /* the submission the pending CBs wait for */
/* SSBU_VK_CBKEEP: the buffer's bytes go to guest memory. With the snapshot of the fill (SSBU_VK_CBMERGE, the default) only
 * the words compute changed since the fill are written, and a word the game changed since then stays the game's. */
static void cb_keep_back(CB *c, const uint8_t *src) {      /* src: the bytes in ordinary memory already (the copy of an asynchronous landing), or NULL = the buffer itself */
    if (!c->dirty && !c->stale) return;
#ifdef R1_MARK
    { void r1_wrote(uint64_t, uint64_t); r1_wrote(c->addr, c->size); }      /* R1 (r1_state.c): compute results written back into guest memory are marked */
#endif
    if (!c->snap) memcpy(P(c->addr), src ? src : (const uint8_t *)c->mem.map, (size_t)c->size);
    else if (src) {
        uint64_t *g = P(c->addr);
        const uint64_t *s = (const uint64_t *)c->snap, *m = (const uint64_t *)src;
        size_t nw = (size_t)(c->size / 8), tail = (size_t)(c->size & 7);
        for (size_t k = 0; k < nw; k++) {
            uint64_t sv = s[k], mv = m[k];
            if (mv == sv) { if (g[k] != sv) g_ck_gwords++; continue; }
            if (g[k] == sv) g[k] = mv; else { g_ck_gwords++; g_ck_conflicts++; }
        }
        if (tail) memcpy((uint8_t *)g + nw * 8, (const uint8_t *)m + nw * 8, tail);
    } else {
        /* the buffer may be write-combined device memory (SSBU_VK_CBMEM): read word by word it costs about 1 us per word
         * (run p16t_bf_after: 12.8 ms of the render thread for one landing); it is read ONCE, in one block, into ordinary
         * memory, and compared there */
        static uint8_t *tmp; static uint64_t tmp_cap;
        if (tmp_cap < c->size) { free(tmp); tmp_cap = (c->size + 65535) & ~(uint64_t)65535; tmp = malloc((size_t)tmp_cap); }
        memcpy(tmp, c->mem.map, (size_t)c->size);
        uint64_t *g = P(c->addr);
        const uint64_t *s = (const uint64_t *)c->snap, *m = (const uint64_t *)tmp;
        size_t nw = (size_t)(c->size / 8), tail = (size_t)(c->size & 7);
        for (size_t k = 0; k < nw; k++) {
            uint64_t sv = s[k], mv = m[k];
            if (mv == sv) { if (g[k] != sv) g_ck_gwords++; continue; }
            if (g[k] == sv) g[k] = mv; else { g_ck_gwords++; g_ck_conflicts++; }
        }
        if (tail) memcpy((uint8_t *)g + nw * 8, (const uint8_t *)m + nw * 8, tail);
    }
    R.cb_bytes += (LONG64)c->size; g_ck_land_bytes += (LONG64)c->size;
}
static void cb_masks(void) {                       /* every recorded dispatch has run: which buffers did each one write? */
    for (int i = 0; i < g_ncdisp; i++) {
        uint32_t wm;
        memcpy(&wm, (uint8_t *)R.ring_mem.map + g_cdisp[i].wm_off, 4);
        wm &= g_cdisp[i].written;
        for (int k = 0; k < 16; k++) if ((wm >> k & 1) && g_cdisp[i].cb[k] >= 0) g_cb[g_cdisp[i].cb[k]].dirty = 1;
    }
    g_ncdisp = 0;
}
static uint32_t g_cb_epoch;
/* midbatch: the command being prepared may still name a freed CB's buffer (it is recorded into the next submission), so
 * that buffer is not given out again before that submission has finished. */
static void cb_land(int midbatch) {                /* the GPU has finished everything that wrote a CB */
    LONG64 t0 = tk();
    cb_masks();
    for (int i = 0; i < 256; i++) {
        CB *c = &g_cb[i];
        if (!c->state || c->state >= 3) continue;
        if (g_cb_keep > 0 && c->state == 2) {      /* SSBU_VK_CBKEEP: the batch is over: the buffer stays, nothing is copied */
            c->stale |= c->dirty; c->dirty = 0; c->state = 3; c->age = 0; g_cb_nkept++;
            if (c->addr < g_kept_lo) g_kept_lo = c->addr;
            if (c->addr + c->size > g_kept_hi) g_kept_hi = c->addr + c->size;
            if (g_cb_keep == 2) cg_guard(i, c->addr, c->size);
            continue;
        }
#ifdef R1_MARK
        if (g_cb_keep <= 0 && c->dirty) { void r1_wrote(uint64_t, uint64_t); r1_wrote(c->addr, c->size); }      /* R1 (r1_state.c): the copy-back below is marked */
#endif
        if (g_cb_keep > 0) { cg_unguard(i); cb_keep_back(c, c->mid_stg ? (const uint8_t *)c->stg_mem.map : NULL); c->stale = 0; }      /* mid_stg: cb_sync had the GPU copy it into ordinary memory (V 2026-10-21) */
        else if (c->dirty && !c->snap) { memcpy(P(c->addr), c->mem.map, (size_t)c->size); R.cb_bytes += (LONG64)c->size; }
        else if (c->dirty) {
            /* Session 5: the copy-back is DEFERRED (up to the next batch), so the guest may have written into the range since
             * the CB was filled. Only what compute changed goes back: a word the guest changed meanwhile (guest != snapshot)
             * is kept and counted; when compute changed that word too it is a real conflict (counted apart; the guest's later
             * write stays, as on the OpenGL path where the copy-back comes before it). */
            uint64_t *g = P(c->addr);
            const uint64_t *s = (const uint64_t *)c->snap, *m = (const uint64_t *)c->mem.map;
            size_t nw = (size_t)(c->size / 8), tail = (size_t)(c->size & 7);
            LONG64 gw = 0, cf = 0;
            for (size_t k = 0; k < nw; k++) {
                uint64_t sv = s[k], mv = m[k];
                if (mv == sv) { if (g[k] != sv) gw++; continue; }
                if (g[k] == sv) g[k] = mv; else { gw++; cf++; }
            }
            if (tail) memcpy((uint8_t *)g + nw * 8, (const uint8_t *)m + nw * 8, tail);
            R.cb_bytes += (LONG64)c->size; R.cb_guest_words += gw; R.cb_conflict_words += cf;
            if (gw) { static int n; if (n++ < 10) printf("nvn_vk: copy-back of %llx+%llu: the guest wrote %lld words of the range while it was pending (%lld of them also written by compute); merged\n", (unsigned long long)c->addr, (unsigned long long)c->size, (long long)gw, (long long)cf); }
        }
        c->state = c->dirty = 0; c->mid_stg = 0;
        c->busy = midbatch ? R.serial + 1 : 0;
    }
    g_cb_live = g_cb_pending = 0; g_live_lo = ~0ull; g_live_hi = 0;
    nvn_front_ccmp_landed();                       /* SSBU_COMPUTE_CMP: what the dispatches wrote is in guest memory now */
    g_cb_epoch++;
    g_tm[1] += tk() - t0;
    R.gen++; rww_unknown();                        /* guest memory changed: ranges are streamed again */
}
static void cb_ring_wrap(void) { if (g_cb_pending) cb_land(0); else cb_masks(); }      /* after cmd_wait_all: the mask words in the ring are about to be reused */
/* SSBU_VK_CBKEEP: a kept buffer's bytes go to guest memory and the entry is free (see the comment at g_cb_keep). The batch
 * that used it last has finished (it became "kept" only then); its Vulkan buffer is not given out again before the
 * submission that ended that batch has finished (busy). */
static void cb_kept_land(CB *c, int cause) {
    if (R.done < c->kserial) {                     /* SPLAT_SYNC_LAG: kept before its submission finished (cb_sync_batch_start) */
        if (R.recording && c->kserial > R.serial) cmd_submit(NULL, NULL);
        for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial <= c->kserial) slot_wait(&R.slot[i]);
    }
    LONG64 t0 = tk();
    cg_unguard((int)(c - g_cb));
    cb_keep_back(c, NULL);
    c->state = 0; c->stale = c->dirty = 0; c->busy = c->touch ? R.serial + 2 : c->kserial; c->touch = 0;      /* touch: a draw of this batch names the buffer (buf_ref): it may be in the command buffer after the one being recorded */
    g_ck_land[cause]++;
    if (--g_cb_nkept == 0) { g_kept_lo = ~0ull; g_kept_hi = 0; }
    R.gen++; rww_unknown();                        /* guest memory changed */
    { LONG64 dt = tk() - t0; g_tm[1] += dt; g_ck_land_tk += dt; if (dt > g_ck_land_max) g_ck_land_max = dt; }
}
/* Round 16, SSBU_VK_CBASYNC (default 1; 0 = every landing reads the buffer itself): a kept buffer that was not dispatched
 * into for two batches lands WITHOUT the CPU reading device memory (write-combined: 19-20 ms for the largest buffer,
 * runs p16t_bf_d / ica_d): the GPU copies it into a buffer in ordinary host memory (state 4, "landing"), and when that
 * submission has finished the bytes are merged into guest memory from there. Until then the entry counts as kept: a
 * read of an overlapping range, a new compute buffer over it or a guest-memory command first makes the copy finish
 * (submit if it is still being recorded, wait) and lands it: what guest memory holds when anything looks is the same. */
static int g_cb_async = -1;
static LONG64 g_ck_async, g_ck_async_forced, g_ck_dropped, g_ck_drawn;
static uint32_t g_cb_batch = 1;                    /* counts batches (vk_submit) */
static void cb_stg_ensure(CB *c) {               /* the buffer in ordinary (cached) memory a GPU copy of the CB lands in */
    if (c->stg_cap < c->size) {
        if (c->stg) { vkDestroyBuffer(V.device, c->stg, NULL); vmem_free(c->stg_mem); c->stg = NULL; }      /* only ever named by a landing that has finished */
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        VkMemoryRequirements rq;
        c->stg_cap = (c->size + 4095) & ~(uint64_t)4095;
        bi.size = c->stg_cap; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VKC(vkCreateBuffer(V.device, &bi, NULL, &c->stg));
        vkGetBufferMemoryRequirements(V.device, c->stg, &rq);
        VkFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        int found = 0;
        for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++) if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & want) == want) found = 1;
        if (!found) want &= ~(VkFlags)VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        c->stg_mem = vmem_alloc(rq, want, 2);
        VKC(vkBindBufferMemory(V.device, c->stg, c->stg_mem.mem, c->stg_mem.off));
    }
}
static void cb_land_start(CB *c) {
    cb_stg_ensure(c);
    pass_end(); cmd_begin();
    VkBufferCopy r = {0, 0, c->size};
    vkCmdCopyBuffer(R.cmd, c->buf, c->stg, 1, &r);
    c->state = 4; c->lserial = R.serial + 1;       /* the number the command buffer being recorded gets at its submission */
    g_ck_async++;
}
static void cb_land_finish(CB *c) {                /* state 4 and its copy has finished */
    LONG64 t0 = tk();
    cg_unguard((int)(c - g_cb));
    cb_keep_back(c, (const uint8_t *)c->stg_mem.map);
    c->state = 0; c->stale = c->dirty = 0; c->busy = c->lserial > c->kserial ? c->lserial : c->kserial;
    if (--g_cb_nkept == 0) { g_kept_lo = ~0ull; g_kept_hi = 0; }
    R.gen++; rww_unknown();
    { LONG64 dt = tk() - t0; g_tm[1] += dt; g_ck_land_tk += dt; if (dt > g_ck_land_max) g_ck_land_max = dt; }
}
static void cb_land_force(CB *c, int cause) {      /* the bytes are needed in guest memory now */
    if (R.recording && c->lserial > R.serial) cmd_submit(NULL, NULL);
    if (R.done < c->lserial) {
        for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial <= c->lserial) slot_wait(&R.slot[i]);
        if (R.done < c->lserial) R.done = c->lserial;
    }
    g_ck_async_forced++; g_ck_land[cause]++;
    cb_land_finish(c);
}
static void cb_landing_poll(void) {                /* at the start of a batch: landings whose copy has finished; never waits */
    int open = 0;
    for (int i = 0; i < 256; i++) if (g_cb[i].state == 4 && R.done < g_cb[i].lserial) open = 1;
    if (open) for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && vkGetFenceStatus(V.device, R.slot[i].fence) == VK_SUCCESS) slot_wait(&R.slot[i]);
    for (int i = 0; i < 256; i++) if (g_cb[i].state == 4 && R.done >= g_cb[i].lserial) cb_land_finish(&g_cb[i]);
}
/* The kept and landing buffers as they are at the START of the batch (cb_kept_index, from vk_submit): during a batch the
 * set only shrinks (a buffer becomes kept only when a batch has finished), so a walk over this list sees every one. With
 * a landing in flight the count stays above zero for the whole batch, and every range a draw names was compared with
 * all 256 entries (runs p16_e_bfe / p16t_bf_g: draw preparation 4.1 -> 5.5-6.5 ms); now with the few of the list, inside
 * bounds that are exact at the start of the batch. */
static int16_t g_kept_idx[256];
static int g_kept_n;
static void cb_kept_index(void) {
    g_kept_n = 0; g_kept_lo = ~0ull; g_kept_hi = 0;
    if (!g_cb_nkept) return;
    for (int i = 0; i < 256; i++) {
        if (g_cb[i].state < 3) continue;
        g_kept_idx[g_kept_n++] = (int16_t)i;
        if (g_cb[i].addr < g_kept_lo) g_kept_lo = g_cb[i].addr;
        if (g_cb[i].addr + g_cb[i].size > g_kept_hi) g_kept_hi = g_cb[i].addr + g_cb[i].size;
    }
}
static void cb_kept_range(uint64_t addr, uint64_t size, int cause) {
    if (!g_cb_nkept || addr >= g_kept_hi || addr + size <= g_kept_lo) return;
    for (int n = 0; n < g_kept_n && g_cb_nkept; n++) {
        int i = g_kept_idx[n];
        if (g_cb[i].state < 3 || !(addr < g_cb[i].addr + g_cb[i].size && g_cb[i].addr < addr + size)) continue;
        if (g_cb[i].state == 3) cb_kept_land(&g_cb[i], cause); else cb_land_force(&g_cb[i], cause);
    }
}
/* SSBU_VK_CBKEEP, the write check (SSBU_VK_CBWW=0: off). The whole pages inside the range are asked of the write watch
 * (a stamp newer than the one of the fill = the CPU wrote one of them); the bytes of the range on its first and last,
 * shared, page are compared with the snapshot of the fill (guest memory there is untouched by us since the fill). */
static int g_cb_ww = -1;
static uint64_t cb_ww_query(CB *k) {
    uintptr_t a = (uintptr_t)k->addr, e = a + (uintptr_t)k->size, lo = (a + 4095) & ~(uintptr_t)4095, hi = e & ~(uintptr_t)4095;
    if (g_cb_merge <= 0) return nvn_front_mem_newest((void *)a, (size_t)k->size);
    return hi > lo ? nvn_front_mem_newest((void *)lo, hi - lo) : 1;
}
static int cb_guest_wrote(CB *k) {
    uintptr_t a = (uintptr_t)k->addr, e = a + (uintptr_t)k->size, lo = (a + 4095) & ~(uintptr_t)4095, hi = e & ~(uintptr_t)4095;
    if (k->snap) {
        if (hi <= lo) return memcmp((void *)a, k->snap, (size_t)k->size) != 0;
        if (lo > a && memcmp((void *)a, k->snap, lo - a)) return 1;
        if (e > hi && memcmp((void *)hi, k->snap + (hi - a), e - hi)) return 1;
    }
    uint64_t nw = cb_ww_query(k);
    if (!nw) { g_ck_unwatched++; return 0; }
    return nw > k->ww;
}
static void cb_kept_all(int cause) { for (int i = 0; i < 256 && g_cb_nkept; i++) { if (g_cb[i].state == 3) cb_kept_land(&g_cb[i], cause); else if (g_cb[i].state == 4) cb_land_force(&g_cb[i], cause); } }
static void cb_kept_age(void) {                    /* at the start of a batch */
    static int lim = -1;
    if (lim < 0) lim = getenv("SSBU_VK_CBAGE") && atoi(getenv("SSBU_VK_CBAGE")) > 0 ? atoi(getenv("SSBU_VK_CBAGE")) : 2;      /* batches a kept buffer may stay without a dispatch into it */
    if (g_cb_async < 0) g_cb_async = !(getenv("SSBU_VK_CBASYNC") && !atoi(getenv("SSBU_VK_CBASYNC")));
    cb_landing_poll();
    for (int i = 0; i < 256 && g_cb_nkept; i++) {
        CB *c = &g_cb[i];
        if (c->state == 3 && c->touch) { c->touch = 0; c->age = 0; c->kserial = R.serial + 1; continue; }      /* drawn from in the last batch: every command of that batch is in a submission up to this number */
        if (c->state != 3 || ++c->age <= lim) continue;
        if (!c->stale) {                           /* compute never wrote it: guest memory holds the same bytes: nothing to copy */
            cg_unguard(i);
            c->state = 0; c->dirty = 0; c->busy = c->kserial; g_ck_dropped++;
            if (--g_cb_nkept == 0) { g_kept_lo = ~0ull; g_kept_hi = 0; }
        } else if (g_cb_async) { g_ck_land[0]++; cb_land_start(c); }
        else cb_kept_land(c, 0);
    }
}
static void cb_poll(void) {                        /* pending CBs whose submission has finished are copied back; never waits */
    if (!g_cb_pending) return;
    if (R.done < g_cb_serial) for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && vkGetFenceStatus(V.device, R.slot[i].fence) == VK_SUCCESS) slot_wait(&R.slot[i]);
    if (R.done >= g_cb_serial) cb_land(0);
}
/* V 2026-10-21 (plan/phases/V_fps_collapse_2026-10-20.md): the owner's online match went to 28 fps, then 2, as soon as
 * Pikachu was in it: no dispatch target was ever kept any more (0.0 taken, 4.5 filled from guest memory per frame, 2.9 MB)
 * and copy-back cost 21 ms per frame inside the draw preparation. That is cb_sync called while buffers of the batch are
 * live: every one lands at once (submit, wait, and with SSBU_VK_CBMEM the CPU reads write-combined device memory, about
 * 20 ms per MB) and is freed, so nothing is kept for the next batch, and the next batch does it again: a slow path that
 * holds as long as the content that causes it is on screen. Every such landing is now counted by its cause and the first
 * ones are logged with the range and the buffer; 30 frames in a row with one print "SLOW PATH" with the cause. */
static int g_cb_hi;                                /* defined with the searches below */
enum { CBW_READ, CBW_ALIGN, CBW_WRITE, CBW_GCMD, CBW_TEX, CBW_FULL, CBW_RETIRE, CBW_OTHER, CBW_N };
static const char *const g_cbw_name[CBW_N] = {
    "a draw or dispatch reads a range that overlaps a compute buffer of this batch without lying inside it",
    "a draw or dispatch reads a range inside a compute buffer of this batch at an offset its descriptor cannot take",
    "a dispatch writes a range that overlaps another compute buffer of this batch",
    "a guest-memory command (buffer copy / uniform update / buffer clear)",
    "a texture copy or texel read-back",
    "2048 dispatches in one batch",
    "memory the game gave back",
    "other"};
static int g_cbw = CBW_OTHER;
static uint64_t g_cbw_addr, g_cbw_size;
static LONG64 g_ck_mid[CBW_N], g_ck_mid_bytes, g_ck_mid_gpu, g_ck_asm, g_ck_asm_bytes;
static LONG64 g_mid_last_frame = -10, g_mid_run_start, g_mid_run_n;
static int g_mid_reported, g_mid_last_why;
static char g_mid_last_desc[256];
#define CB_WHY(w, a, n) (g_cbw = (w), g_cbw_addr = (uint64_t)(a), g_cbw_size = (uint64_t)(n))
static void cb_mid_note(int why) {                 /* cb_sync is about to land the buffers live in this batch */
    uint64_t bytes = 0; const CB *hit = NULL;
    for (int i = 0; i < g_cb_hi; i++) {
        const CB *c = &g_cb[i];
        if (c->state != 1) continue;
        bytes += c->size;
        if (!hit && g_cbw_size && g_cbw_addr < c->addr + c->size && c->addr < g_cbw_addr + g_cbw_size) hit = c;
    }
    g_ck_mid[why]++; g_ck_mid_bytes += (LONG64)bytes;
    if (hit) snprintf(g_mid_last_desc, sizeof g_mid_last_desc, "range %llx+%llu, compute buffer %llx+%llu", (unsigned long long)g_cbw_addr, (unsigned long long)g_cbw_size, (unsigned long long)hit->addr, (unsigned long long)hit->size);
    else if (g_cbw_size) snprintf(g_mid_last_desc, sizeof g_mid_last_desc, "range %llx+%llu", (unsigned long long)g_cbw_addr, (unsigned long long)g_cbw_size);
    else g_mid_last_desc[0] = 0;
    g_mid_last_why = why; g_cbw_size = 0;
    { static int n; if (n++ < 16) printf("nvn_vk_cbkeep: frame %lld: compute buffers landed INSIDE a batch (%d live, %llu KB): %s%s%s\n", (long long)g_cur_frame, g_cb_live, (unsigned long long)(bytes >> 10), g_cbw_name[why], g_mid_last_desc[0] ? ": " : "", g_mid_last_desc); }
    if (g_cur_frame != g_mid_last_frame) {
        if (g_cur_frame - g_mid_last_frame > 2) { g_mid_run_start = g_cur_frame; g_mid_run_n = 0; }
        g_mid_run_n++; g_mid_last_frame = g_cur_frame;
        if (g_mid_run_n == 30 && !g_mid_reported) {
            g_mid_reported = 1;
            printf("nvn_vk_cbkeep: SLOW PATH since frame %lld: compute buffers are landed inside the batch in 30 frames in a row, so none is kept between batches (each one filled from guest memory and copied back every frame); cause: %s%s%s\n",
                   (long long)g_mid_run_start, g_cbw_name[why], g_mid_last_desc[0] ? ": " : "", g_mid_last_desc);
        }
    }
}
static int g_cb_midcopy = -1;                      /* SSBU_VK_CBMIDCOPY=0: a landing inside a batch reads the buffer with the CPU as before */
static void cb_sync_(void) {                        /* guest memory must hold what compute wrote, now */
    int mid = g_cb_live != 0, why = g_cbw;
    g_cbw = CBW_OTHER;
    if (!g_cb_live && !g_cb_pending) { g_cbw_size = 0; return; }
    if (g_cb_live) {
        cb_mid_note(why);
        if (g_cb_midcopy < 0) g_cb_midcopy = !(getenv("SSBU_VK_CBMIDCOPY") && !atoi(getenv("SSBU_VK_CBMIDCOPY")));
        if (g_cb_keep > 0 && g_cb_dl == 1 && g_cb_midcopy) {
            /* the buffers are in write-combined device memory: the GPU copies them into ordinary memory in the submission
             * waited for below, and cb_land merges from there (the CPU reading the buffer itself: ~20 ms per MB) */
            pass_end(); cmd_begin();
            VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            for (int i = 0; i < g_cb_hi; i++) {
                CB *c = &g_cb[i];
                if (c->state != 1) continue;
                cb_stg_ensure(c);
                VkBufferCopy r = {0, 0, c->size};
                vkCmdCopyBuffer(R.cmd, c->buf, c->stg, 1, &r);
                c->mid_stg = 1; g_ck_mid_gpu++;
            }
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        }
        g_cb_serial = cmd_submit(NULL, NULL); R.cb_syncs++;
    }
    if (R.done < g_cb_serial) {
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial <= g_cb_serial) slot_wait(&R.slot[i]);
        if (R.done < g_cb_serial) R.done = g_cb_serial;
        QueryPerformanceCounter(&t1);
        R.cb_waits++; R.cb_wait_ticks += t1.QuadPart - t0.QuadPart;
    }
    cb_land(mid);
}
static void cb_sync(void) { if (g_ov_phase == 1 && (g_cb_live || g_cb_pending)) { ov_flush_to(g_ov_cur); g_ovs_flush[1]++; } OV_BEGIN(); cb_sync_(); OV_END(OVK_CBSYNC); }
/* SPLAT_SYNC_LAG=1 (2026-12-04, off by default): at a batch start the last batch's compute buffers become kept WITHOUT waiting for the GPU
 * (the wait was 3-8 ms/frame once the GPU runs a frame behind). Which ones a dispatch really wrote is unknown then, so all
 * count as written (stale: they land later, only the words compute changed). The barrier after each dispatch orders the
 * GPU side; a CPU read of a kept buffer waits for its submission (cb_kept_land). */
/* SPLAT_SYNC_LAG bits (2026-12-04, E055 hunt): 1 = the lagged frame fence wait, 2 = the window sync on the game thread (nvn_gl.c),
 * 4 = compute buffers kept at a batch start without a GPU wait; 7 = all three. Off by default. */
/* 2026-12-05: default 47 = 1 lagged frame wait, 2 window sync on the game thread, 4 compute kept, 8+32 SH write-back passes
 * submitted early and waited for (E055 fix). Mission 2 replay back to back: 54.9 vs 47.1 fps. SPLAT_SYNC_LAG=0 = old. */
int nvn_sync_lag_bits(void) { static int on = -1; if (on < 0) on = getenv("SPLAT_SYNC_LAG") ? atoi(getenv("SPLAT_SYNC_LAG")) : 47; return on; }
static int sync_lag_on(void) { return nvn_sync_lag_bits() & 1; }      /* the blue tint (E055) came from the SH write-backs: bits 8 + 32 */
static void cb_sync_batch_start(void) {
    if ((nvn_sync_lag_bits() & 4) && !g_cb_live && g_cb_pending && g_cb_keep > 0 && R.done < g_cb_serial) {
        for (int i = 0; i < 256; i++) if (g_cb[i].state == 2) g_cb[i].dirty = 1;
        g_ncdisp = 0;                              /* their write masks are not read: every one counts as written */
        g_lag_cb++;
        cb_land(0);
        return;
    }
    cb_sync();
}
/* PR #41 (v1Ta44): finalization runs in queue order, while the guest storage still exists. Drain every overlapping CB,
 * including state 4 (an asynchronous landing). Never use the per-batch kept index here: cb_sync can add entries to it
 * after that index was built. Unrelated kept buffers retain their GPU-side contents and their reuse opportunity. */
static int cb_in_range(const CB *c, const Range *r) {
    if (!c->size || !r->size) return 0;
    return c->addr >= r->addr ? c->addr - r->addr < r->size : r->addr - c->addr < c->size;
}
/* perf 2026-11-28 (nvn_gl.c nvn_front_memory_retire, GAME thread): may a compute buffer of ours land into [a, a+n)? Any
 * entry in use (live, pending, kept, landing) that overlaps answers yes. Read without a lock: entries for a range change
 * only when a dispatch into it is replayed, which a game that frees the range has already waited for. */
int nvn_vk_cb_overlaps(uint64_t a, uint64_t n) {
    for (int i = 0; i < 256; i++) {
        volatile CB *c = &g_cb[i];
        if (c->state && a < c->addr + c->size && c->addr < a + n) return 1;
    }
    return 0;
}
void nvn_vk_memory_retire(void *arg) {
    const Range *range = arg;
    for (int i = 0; i < 256; i++) {
        if (g_cb[i].state && g_cb[i].state <= 2 && cb_in_range(&g_cb[i], range)) { CB_WHY(CBW_RETIRE, range->addr, range->size); cb_sync(); break; }
    }
    for (int i = 0; i < 256; i++) {
        CB *c = &g_cb[i];
        if (c->state < 3 || !cb_in_range(c, range)) continue;
        if (c->state == 3) cb_kept_land(c, 3); else cb_land_force(c, 3);
    }
}
static void cb_batch_end(void) {
    if (!g_cb_live) return;
    g_cb_serial = cmd_submit(NULL, NULL);
    for (int i = 0; i < 256; i++) if (g_cb[i].state == 1) { g_cb[i].state = 2; g_cb[i].kserial = g_cb_serial; g_cb[i].touch = 0; }
    g_cb_pending = g_cb_live; g_cb_live = 0; g_live_lo = ~0ull; g_live_hi = 0;
}
/* Round "four players" (P3): both searches are made for every buffer a draw names (about 2.5 million entries looked at per
 * frame with four fighters: 1.9 ms of the render thread). g_cb_hi = one past the highest entry cb_new has ever handed out
 * (it never goes down): entries above it have state 0, so stopping there finds exactly what the walk over all 256 found,
 * in the same order. SSBU_VK_CBSCAN=0 = the walk over all 256 as before. */
static int g_cb_hi, g_cb_scan = -1, g_cb_bound = -1;
static CB *cb_inside(uint64_t addr, uint64_t size) {
    int n = g_cb_scan ? g_cb_hi : 256;
    for (int i = 0; i < n; i++) if (g_cb[i].state == 1 && addr >= g_cb[i].addr && addr + size <= g_cb[i].addr + g_cb[i].size) return &g_cb[i];
    return NULL;
}
static int cb_overlap(uint64_t addr, uint64_t size) {
    int n = g_cb_scan ? g_cb_hi : 256;
    for (int i = 0; i < n; i++) if (g_cb[i].state == 1 && addr < g_cb[i].addr + g_cb[i].size && g_cb[i].addr < addr + size) return 1;
    return 0;
}
/* 2026-11-28 (perf): a guest-memory command (buffer copy, uniform update, buffer clear) landed EVERY compute buffer of the
 * batch (a submit and a full wait for the GPU) even when its range touched none of them: 2-3 times per tutorial frame,
 * ~10 ms of the render thread. Now it syncs only when the range overlaps a compute buffer whose result is still on its
 * way to guest memory (live 1, pending 2, landing 4). SPLAT_CB_GCMD_ALL=1: every command syncs as before. */
static LONG64 g_gcmd_skip, g_gcmd_sync;
static int cb_gcmd_needs(uint64_t a, uint64_t n, uint64_t b, uint64_t m) {
    static int all = -1;
    if (all < 0) all = getenv("SPLAT_CB_GCMD_ALL") && atoi(getenv("SPLAT_CB_GCMD_ALL"));
    if (all || !n) { g_gcmd_sync++; return 1; }
    int hi = g_cb_scan ? g_cb_hi : 256;
    for (int i = 0; i < hi; i++) {
        const CB *c = &g_cb[i];
        if (c->state != 1 && c->state != 2 && c->state != 4) continue;
        if ((a < c->addr + c->size && c->addr < a + n) || (m && b < c->addr + c->size && c->addr < b + m)) { g_gcmd_sync++; return 1; }
    }
    g_gcmd_skip++; g_cbw = CBW_OTHER; g_cbw_size = 0;
    return 0;
}
static CB *cb_new_(uint64_t addr, uint64_t size) {
    CB *c = NULL, *empty = NULL, *victim = NULL;
    if (cb_keep_mode() && g_cb_nkept) {            /* SSBU_VK_CBKEEP: the buffer of the last dispatch into this very range, as the GPU left it */
        for (int i = 0; i < g_cb_hi; i++) {
            CB *k = &g_cb[i];
            if (k->state != 3 || k->addr != addr || k->size != size) continue;
            if (g_cb_ww && cb_guest_wrote(k)) { cb_kept_land(k, 4); break; }      /* the game wrote into the range: merged back, then filled again below */
            k->state = 1; k->dirty = 0; g_cb_live++; g_ck_hits++;
            if (--g_cb_nkept == 0) { g_kept_lo = ~0ull; g_kept_hi = 0; }
            if (addr < g_live_lo) g_live_lo = addr;
            if (addr + size > g_live_hi) g_live_hi = addr + size;
            return k;
        }
        cb_kept_range(addr, size, 2);
    }
    for (int i = 0; i < 256 && !c; i++) {
        CB *k = &g_cb[i];
        if (k->state || k->busy > R.done) continue;
        if (!k->buf) { if (!empty) empty = k; }
        else if (k->cap >= size && k->cap <= size * 2 + 4096) c = k;
        else if (!victim) victim = k;
    }
    if (!c) {
        c = empty ? empty : victim;
        if (!c) vkd_fail("more than 256 storage buffers written by compute in one batch");
        if (c->buf) { vkDestroyBuffer(V.device, c->buf, NULL); vmem_free(c->mem); c->buf = NULL; }      /* free and not busy: nothing in flight names it */
        if (g_cb_cached < 0) {                     /* read back by the CPU: cached host memory when the device has it */
            g_cb_cached = 0;
            for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++) if ((D.mp.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) g_cb_cached = 1;
        }
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        VkMemoryRequirements rq;
        c->cap = (size + 4095) & ~(uint64_t)4095;
        bi.size = c->cap; bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VKC(vkCreateBuffer(V.device, &bi, NULL, &c->buf));
        vkGetBufferMemoryRequirements(V.device, c->buf, &rq);
        VkFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | (g_cb_cached ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0);
        int found = 0;
        for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++) if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & want) == want) found = 1;
        if (!found) want &= ~(VkFlags)VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        if (g_cb_dl < 0) g_cb_dl = getenv("SSBU_VK_CBMEM") ? atoi(getenv("SSBU_VK_CBMEM")) : cb_keep_mode() ? 1 : 0;      /* default 1 with SSBU_VK_CBKEEP (the CPU then reads them only at a landing), 0 without */
        if (g_cb_dl == 1) {                        /* round 16: where the GPU writes and reads them without the bus (the CPU reads them only at a landing) */
            VkFlags dl = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            for (uint32_t i = 0; i < D.mp.memoryTypeCount; i++)
                if ((rq.memoryTypeBits >> i & 1) && (D.mp.memoryTypes[i].propertyFlags & dl) == dl && D.mp.memoryHeaps[D.mp.memoryTypes[i].heapIndex].size >= (2ull << 30)) { want = dl; break; }
        }
        c->mem = vmem_alloc(rq, want, want & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? 3 : 2);
        VKC(vkBindBufferMemory(V.device, c->buf, c->mem.mem, c->mem.off));
        R.cb_made++;
    }
    c->addr = addr; c->size = size; c->state = 1; c->dirty = 0;
    if (addr < g_live_lo) g_live_lo = addr;
    if (addr + size > g_live_hi) g_live_hi = addr + size;
    if (g_cb_scan < 0) g_cb_scan = !(getenv("SSBU_VK_CBSCAN") && !atoi(getenv("SSBU_VK_CBSCAN")));
    if ((int)(c - g_cb) + 1 > g_cb_hi) g_cb_hi = (int)(c - g_cb) + 1;
    if (g_cb_merge < 0) g_cb_merge = !(getenv("SSBU_VK_CBMERGE") && !atoi(getenv("SSBU_VK_CBMERGE")));
    if (g_cb_ww < 0) g_cb_ww = !(getenv("SSBU_VK_CBWW") && !atoi(getenv("SSBU_VK_CBWW")));
    if (g_cb_keep > 0 && g_cb_ww) c->ww = cb_ww_query(c);      /* BEFORE the copy: a write between this question and the copy is in the copy and is also seen at the next question (the buffer is then filled once more) */
    if (g_cb_merge) {                              /* the snapshot the copy-back is compared with (cb_land) */
        if (c->snap_cap < size) { free(c->snap); c->snap_cap = (size + 4095) & ~(uint64_t)4095; c->snap = malloc((size_t)c->snap_cap); }
        memcpy(c->snap, P(addr), (size_t)size);
        memcpy(c->mem.map, c->snap, (size_t)size);
    } else
    memcpy(c->mem.map, P(addr), (size_t)size);
    c->stale = 0; g_ck_fills++; g_ck_fill_bytes += (LONG64)size;
    g_cb_live++;
    return c;
}
static CB * cb_new(uint64_t addr, uint64_t size) { OV_BEGIN(); CB * r_ = cb_new_(addr, size); OV_END(OVK_CB); return r_; }
typedef struct { uint64_t off, size; int zero; VkBuffer buf; } BufRef;
/* V 2026-10-21, SSBU_VK_CBASM (default 1; 0 = as before: the buffers land first): a range a draw or dispatch reads that
 * overlaps compute buffers (live in this batch, or kept) without lying inside one, or lies inside one at an offset its
 * descriptor cannot take, is put together ON THE GPU: guest memory is streamed into a fresh ring slot as for any range,
 * then the overlapping parts are copied over it from the buffers, in command order. What the command reads is what the
 * old path gave it after landing the buffers (compute's bytes inside them, guest memory outside), without the wait and
 * without the CPU reading device memory, and the buffers stay kept. Not when one of them is pending, landing, or kept
 * with a write of the game into its range: the old path then. */
static int g_cb_asm = -1;
static int cb_assemble_(uint64_t addr, uint64_t size, BufRef *b) {
    if (g_cb_asm < 0) g_cb_asm = !(getenv("SSBU_VK_CBASM") && !atoi(getenv("SSBU_VK_CBASM")));
    if (!g_cb_asm || g_cb_keep <= 0) return 0;
    for (int i = 0; i < g_cb_hi; i++) {                /* first, without side effects: can it be done? */
        CB *c = &g_cb[i];
        if (!c->state || !(addr < c->addr + c->size && c->addr < addr + size)) continue;
        if (c->state == 2 || c->state == 4) return 0;
        if (c->state == 3) {
            if (c->wchk != g_cb_batch) { c->wchk = g_cb_batch; c->wrote = (uint8_t)(g_cb_ww > 0 && cb_guest_wrote(c)); }
            if (c->wrote) return 0;
        }
    }
    uint64_t off = ring_raw(P(addr), size);        /* may wrap the ring (wait for everything; pending buffers become kept): asked again below */
    static int16_t idx[256];
    int n = 0;
    for (int i = 0; i < g_cb_hi; i++) {
        CB *c = &g_cb[i];
        if (!c->state || !(addr < c->addr + c->size && c->addr < addr + size)) continue;
        if (c->state == 2 || c->state == 4) return 0;
        if (c->state == 3) {
            if (c->wchk != g_cb_batch) { c->wchk = g_cb_batch; c->wrote = (uint8_t)(g_cb_ww > 0 && cb_guest_wrote(c)); }
            if (c->wrote) return 0;
        }
        idx[n++] = (int16_t)i;
    }
    b->buf = R.ring; b->off = off; b->size = size;
    if (!n) return 0;                              /* landed by a ring wrap meanwhile: the slot holds it all */
    if (g_ov_phase == 1) { ov_flush_to(g_ov_cur); g_ovs_flush[2]++; }      /* OVERLAP 4: the copy is recorded now: what came before first */
    pass_end(); cmd_begin();
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    for (int k = 0; k < n; k++) {
        CB *c = &g_cb[idx[k]];
        uint64_t lo = addr > c->addr ? addr : c->addr, hi = addr + size < c->addr + c->size ? addr + size : c->addr + c->size;
        VkBufferCopy r = {lo - c->addr, off + (lo - addr), hi - lo};
        vkCmdCopyBuffer(R.cmd, c->buf, R.ring, 1, &r);
        if (c->state == 3) c->touch = 1;           /* named by this batch: not given out again before it has finished (cb_kept_age, cb_kept_land) */
        g_ck_asm_bytes += (LONG64)(hi - lo);
    }
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    g_ck_asm++;
    { static int lg; if (lg++ < 8) printf("nvn_vk_cbkeep: frame %lld: range %llx+%llu put together on the GPU from %d compute buffer(s) (first %llx+%llu) and guest memory, no landing\n", (long long)g_cur_frame, (unsigned long long)addr, (unsigned long long)size, n, (unsigned long long)g_cb[idx[0]].addr, (unsigned long long)g_cb[idx[0]].size); }
    return 1;
}
static int cb_assemble(uint64_t addr, uint64_t size, BufRef *b) { OV_BEGIN(); int r_ = cb_assemble_(addr, size, b); OV_END(OVK_CB); return r_; }
/* Ranges larger than a quarter of the stream ring (seen: 128 MB in Octo station A04): up to 4 buffers of their own, kept
 * across batches. A slot used by the current batch is never overwritten; another slot is overwritten only after every
 * submitted batch has finished (rare). A range whose heap pages were not written since its copy is bound again without a copy. */
static struct { VkBuffer buf; VMem mem; uint64_t cap, addr, size, stamp; uint32_t batch; int used; } g_big[4];
static VkBuffer big_ref_(uint64_t addr, uint64_t size, int rk) {
    static const char *const kn[] = {"ubo", "ssbo", "vertex", "index", "const", "other"};
    { static int nl; if (nl++ < 6) { printf("nvn_vk_big: frame %lld: a %s range %llx+%llu MB is bound: a buffer of its own (the stream ring takes up to %llu MB)\n", (long long)g_cur_frame, rk >= 0 && rk < 6 ? kn[rk] : "?", (unsigned long long)addr, (unsigned long long)(size >> 20), (unsigned long long)(R.ring_size >> 22)); fflush(stdout); } }
    uint64_t st = g_rww_ok ? nvn_front_mem_stamp(P(addr), (size_t)size) : 0;
    for (int i = 0; i < 4; i++) if (g_big[i].used && g_big[i].addr == addr && g_big[i].size == size) {
        if (g_big[i].batch == g_cb_batch || (st && g_big[i].stamp && st <= g_big[i].stamp)) { g_big[i].batch = g_cb_batch; return g_big[i].buf; }      /* this batch has it, or nothing changed */
    }
    int s = -1;
    for (int i = 0; i < 4 && s < 0; i++) if (g_big[i].used && g_big[i].addr == addr && g_big[i].size == size && g_big[i].batch != g_cb_batch) s = i;
    for (int i = 0; i < 4 && s < 0; i++) if (!g_big[i].used) s = i;
    for (int i = 0; i < 4 && s < 0; i++) if (g_big[i].batch != g_cb_batch) s = i;
    if (s < 0) vkd_fail("more than 4 ranges over %llu MB in one batch", (unsigned long long)(R.ring_size >> 22));
    if (g_big[s].used) cmd_wait_all();             /* the GPU may still read it for an earlier batch */
    if (g_big[s].cap < size) {
        if (g_big[s].buf) { vkDestroyBuffer(V.device, g_big[s].buf, NULL); vmem_free(g_big[s].mem); }
        g_big[s].cap = (size + (16u << 20) - 1) & ~(uint64_t)((16u << 20) - 1);
        g_big[s].buf = vbuf_new(g_big[s].cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &g_big[s].mem);
    }
    memcpy(g_big[s].mem.map, P(addr), (size_t)size);
    g_big[s].addr = addr; g_big[s].size = size; g_big[s].stamp = g_rww_ok ? nvn_front_mem_stamp_now() : 0; g_big[s].batch = g_cb_batch; g_big[s].used = 1;
    g_rk_bytes[rk >= 0 && rk < RK_N ? rk : RK_OTHER] += (LONG64)size;
    return g_big[s].buf;
}
static VkBuffer big_ref(uint64_t addr, uint64_t size, int rk) { OV_BEGIN(); VkBuffer r_ = big_ref_(addr, size, rk); OV_END(OVK_BIG); return r_; }
/* Where a command reads the guest range from: a CB of this batch that contains it, else the stream ring. align: the offset
 * alignment the use needs (storage descriptors), 1 = none. Returns 1 when a CB is bound. */
static int buf_ref(uint64_t addr, uint64_t size, uint64_t align, BufRef *b) {
    int rk = g_rk; g_rk = RK_OTHER;                 /* splat_ring: the kind applies only to this range's ring_put */
    b->zero = 0; b->size = size;
    if (g_cb_bound < 0) g_cb_bound = !(getenv("SSBU_VK_CBBOUND") && !atoi(getenv("SSBU_VK_CBBOUND")));      /* round 16, default 1 (=0: cb_inside / cb_overlap are asked for every range as before): a range outside the bounds of the live buffers cannot be inside or overlap one. Proof of the picture: run p16_h_bf5 (old path + this) = p16_d_bfd (this off), all pixels, three frames. NOTE for picture tests on battle_field: the picture has two forms that alternate with the PRESENTED frame number (17-19 % of the pixels, small differences): compare shots whose "saved at presented frame" numbers have the same parity. */
    if (g_cb_live && (!g_cb_bound || (addr < g_live_hi && addr + size > g_live_lo))) {
        CB *c = cb_inside(addr, size);
        if (c && (addr - c->addr) % align == 0) { b->buf = c->buf; b->off = addr - c->addr; return 1; }
        if (cb_overlap(addr, size)) {
            if (cb_assemble(addr, size, b)) return 1;
            CB_WHY(c ? CBW_ALIGN : CBW_READ, addr, size); cb_sync();
        }
    }
    if (g_cb_nkept && addr < g_kept_hi && addr + size > g_kept_lo) {
        /* SSBU_VK_CBKEEP: guest memory would be read. A kept buffer that CONTAINS the range holds exactly the bytes the old
         * path would have copied back and streamed (unless the game wrote into the range since: asked once per batch):
         * it is bound as it is (SSBU_VK_CBDRAW=0: it lands first and the range is streamed; landing reads device
         * memory, up to 19 ms: runs p16_e_bfe / p16t_bf_d). Any other overlap: the buffer lands first. */
        static int on = -1;
        if (on < 0) on = !(getenv("SSBU_VK_CBDRAW") && !atoi(getenv("SSBU_VK_CBDRAW")));
        if (on) for (int n = 0; n < g_kept_n; n++) {
            CB *k = &g_cb[g_kept_idx[n]];
            if (k->state != 3 || addr < k->addr || addr + size > k->addr + k->size || (addr - k->addr) % align) continue;
            if (k->wchk != g_cb_batch) { k->wchk = g_cb_batch; k->wrote = (uint8_t)(g_cb_ww > 0 && cb_guest_wrote(k)); }
            if (k->wrote) break;
            b->buf = k->buf; b->off = addr - k->addr; k->touch = 1; g_ck_drawn++;
            return 1;
        }
        if (on && cb_assemble(addr, size, b)) return 1;
        cb_kept_range(addr, size, 1);
    }
    if (size > R.ring_size / 4) {      /* 2026-12-09 (Octo station A04 quit with "a range of 128 MB does not fit the stream ring"): an oversized range gets a buffer of its own */
        b->off = 0; b->buf = big_ref(addr, size, rk);
        return 0;
    }
    g_rk = rk; b->off = ring_put(addr, size); b->buf = R.ring;      /* in this order: a ring wrap submits */
    return 0;
}
static void compute_pipe_make(VStage *v);
static void compute_dispatch_run(Prog *p, Stage *st, VStage *v, uint32_t gx, uint32_t gy, uint32_t gz);
typedef struct { VkImageView view; VkSampler smp; VkImageLayout layout; } DTexE;
static DTexE *g_dta; static int g_dta_n, g_dta_cap;
/* MTREC step 3 (2026-12-17): a dispatch = capture (samplers, buffers, compute buffers, ring) + record (sets, vkCmdDispatch,
 * barrier, copy-back list), like a draw, so it no longer ends the record thread's segment. */
typedef struct { int ok, cap; VStage *v; uint32_t gx, gy, gz; int nbuf; BufRef bufs[40]; int16_t wcb[16]; uint64_t wm_off; int rsp0, nrsp, dt0, ndtex; } CPk;
static CPk *g_cpk; static int g_cpk_n, g_cpk_cap, g_cpk_rd; static __declspec(thread) CPk *t_cpk; static volatile LONG g_ncdisp_q;
static void cdisp_record(CPk *k);
static void compute_dispatch_(uint32_t gx, uint32_t gy, uint32_t gz);
static void compute_dispatch(uint32_t gx, uint32_t gy, uint32_t gz) {
    if (g_ov_phase == 2) { if (g_cpk_rd >= g_cpk_n) vkd_fail("mtrec: a dispatch of the record walk has no packet (%d made)", g_cpk_n); CPk *k = &g_cpk[g_cpk_rd++]; if (k->ok) cdisp_record(k); return; }
    if (g_ov_phase == 1) { g_cpk = arena_grow(g_cpk, &g_cpk_cap, g_cpk_n + 1, sizeof *g_cpk); CPk *k = &g_cpk[g_cpk_n]; memset(k, 0, sizeof *k); t_cpk = k; compute_dispatch_(gx, gy, gz); t_cpk = NULL; g_cpk_n++; return; }
    compute_dispatch_(gx, gy, gz);
}
static void compute_dispatch_(uint32_t gx, uint32_t gy, uint32_t gz) {
    Prog *p = RN.prog[5];
    static int nlog;
    R.dispatches++;
    if (!p) { if (nlog++ < 10) printf("nvn_vk: DispatchCompute with no compute program bound\n"); return; }
    Stage *st = &p->st[5];
    if (!st->code) { nvn_vk_missing("nvnCommandBufferDispatchCompute of a program that has no machine code (assembly text only)"); return; }
    uint32_t key[4] = {0, 0, RN.tex_int[5], RN.tex_sint[5]};
    VStage *v = vstage_get(p, 5, key, 0);
    if (!v) { nvn_vk_missing("nvnCommandBufferDispatchCompute: the compute stage could not be translated or compiled (the log names the program)"); return; }
    if (v->images) { nvn_vk_missing("a compute program that uses images (nvnCommandBufferBindImage)"); return; }
    if (v->nsmp > 32) { nvn_vk_missing("a compute program with more than 32 samplers"); return; }
    if (!gx || !gy || !gz) return;
    int cp_how = 0;
    if (v->cp_state != 2) { LONG64 t0 = tk(); cp_how = compute_pipe_ensure(v); if (cp_how) { hold_note(cp_how == 1 ? H_PIPE_DRAW : H_PIPE_WAIT, tk() - t0); g_tm[5] += tk() - t0; } }
    if (!v->cp_recorded) { v->cp_recorded = 1; piperec_append(NULL, v, NULL, 1); }
    if (cp_how == 1) {
        g_pipe_miss++;
        printf("nvn_vk: compute program #%d: pipeline made at its first dispatch (%d bytes of machine code, work group %u x %u x %u, constant buffers 0x%x, storage 0x%x written 0x%x, %d samplers)\n", p->serial, st->code_len,
               st->local[0], st->local[1], st->local[2], v->cbufs, v->ssbos, v->ssbo_w, v->nsmp);
    }
    compute_dispatch_run(p, st, v, gx, gy, gz);
}
static void compute_pipe_make(VStage *v) {         /* any thread */
    {
        VkDescriptorSetLayoutBinding b0[40], b1[64];
        int n0 = 0, n1 = 0;
        for (unsigned n = 0; n < 18; n++) if (v->cbufs >> n & 1) { VkDescriptorSetLayoutBinding b = {n, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}; b0[n0++] = b; }
        for (unsigned k = 0; k < 16; k++) if (v->ssbos >> k & 1) { VkDescriptorSetLayoutBinding b = {20 + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}; b0[n0++] = b; }
        if (v->ssbo_w) { VkDescriptorSetLayoutBinding b = {38, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}; b0[n0++] = b; }
        for (int i = 0; i < v->nsmp; i++) { VkDescriptorSetLayoutBinding b = {v->smp[i].binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}; b1[n1++] = b; }
        for (int i = 0; i < 2; i++) {
            VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.bindingCount = (uint32_t)(i ? n1 : n0); li.pBindings = i ? b1 : b0;
            VKC(vkCreateDescriptorSetLayout(V.device, &li, NULL, &v->cdl[i]));
        }
        VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 2; pl.pSetLayouts = v->cdl;
        VKC(vkCreatePipelineLayout(V.device, &pl, NULL, &v->cl));
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = v->mod; ci.stage.pName = "main"; ci.layout = v->cl;
        VkPipeline cp = NULL;
        VkResult r = pw_compute(&ci, &cp);         /* PR #33: vkCreateComputePipelines (g_pcache), measured with SSBU_VK_PREWARM_PROFILE=1 */
        if (r != VK_SUCCESS) vkd_fail("vkCreateComputePipelines (compute stage %u): %s", v->id, vk_result_name(r));
        v->cp = cp;
        InterlockedIncrement64(&R.pipelines);
    }
}
static void compute_dispatch_run(Prog *p, Stage *st, VStage *v, uint32_t gx, uint32_t gy, uint32_t gz) {
    static BufRef bufs[40];
    int nbuf = 0;
    int16_t wcb[16];
    uint64_t al = V.props.limits.minStorageBufferOffsetAlignment ? V.props.limits.minStorageBufferOffsetAlignment : 1;
    CPk *ck = t_cpk;      /* MTREC 3: the capture walk fills the packet; the record walk records it */
    if (!ck) pass_end();
    /* textures, then buffers (both may submit: upload, ring wrap, copy-back), then the mask word, then the commands */
    g_ndtex = 0;
    if (ck) { g_rs_cap = 1; g_up_defer++; ck->rsp0 = g_rsa_n; }
    for (int i = 0; i < v->nsmp; i++) resolve_sampler(5, v, i);
    if (ck) {
        g_rs_cap = 0; g_up_defer--; ck->nrsp = g_rsa_n - ck->rsp0;
        g_dta = arena_grow(g_dta, &g_dta_cap, g_dta_n + g_ndtex, sizeof *g_dta);
        memcpy(&g_dta[g_dta_n], g_dtex, (size_t)g_ndtex * sizeof *g_dta); ck->dt0 = g_dta_n; ck->ndtex = g_ndtex; g_dta_n += g_ndtex;
    }
    if (g_ncdisp + g_ncdisp_q >= 2040 || g_cb_pending) { CB_WHY(g_ncdisp == 2048 ? CBW_FULL : CBW_OTHER, 0, 0); cb_sync(); }
    uint64_t wm_off = 0;
    for (int attempt = 0; ; attempt++) {           /* a copy-back in here (cb_sync) frees the CBs chosen before it: everything is then chosen again */
        uint32_t epoch = g_cb_epoch;
        nbuf = 0;
        memset(wcb, 0xff, sizeof wcb);
        for (unsigned n = 0; n < 18; n++) {
            if (!(v->cbufs >> n & 1)) continue;
            BufRef *b = &bufs[nbuf++];
            b->zero = 0; b->buf = R.ring;
            if (n == 2) { b->off = ring_raw(RN.c2[5], sizeof RN.c2[5]); b->size = sizeof RN.c2[5]; }
            else if (n == 1 && st->ctl[3] && st->ctl[4]) { b->size = st->ctl[3]; g_rk = RK_CONST; b->off = ring_put((uint64_t)(uintptr_t)(st->code + st->ctl[4]), b->size); }
            else if (n >= 3 && RN.ubo[5][n - 3].addr && RN.ubo[5][n - 3].size) g_rk = RK_UBO, buf_ref(RN.ubo[5][n - 3].addr, RN.ubo[5][n - 3].size, al, b);
            else b->zero = 1;                      /* c0 outside the storage descriptors, or nothing bound: zeros (OpenGL: nothing bound) */
        }
        for (unsigned k = 0; k < 16; k++) {
            if (!(v->ssbos >> k & 1)) continue;
            BufRef *b = &bufs[nbuf++];
            Range r = RN.ssbo[5][k];
            b->zero = !(r.addr && r.size); b->buf = R.ring;
            if (b->zero) continue;
            if (!(v->ssbo_w >> k & 1)) { g_rk = RK_SSBO; buf_ref(r.addr, r.size, al, b); continue; }
            if (splat_passlog_on()) printf("splat_cwrite: draws so far %lld: compute program #%d writes storage %u = %llx + %llu (%ux%ux%u groups)\n", (long long)R.frame_draws, p->serial, k, (unsigned long long)r.addr, (unsigned long long)r.size, gx, gy, gz);      /* E037 */
            CB *c = g_cb_live ? cb_inside(r.addr, r.size) : NULL;
            if (c && (r.addr - c->addr) % al) c = NULL;
            if (!c) { if (g_cb_live && cb_overlap(r.addr, r.size)) { CB_WHY(CBW_WRITE, r.addr, r.size); cb_sync(); } c = cb_new(r.addr, r.size); }
            b->buf = c->buf; b->off = r.addr - c->addr; b->size = r.size; wcb[k] = (int16_t)(c - g_cb);
        }
        if (v->ssbo_w) { static const uint32_t zero[4]; wm_off = ring_raw(zero, 16); }
        if (epoch == g_cb_epoch) break;
        if (attempt == 3) vkd_fail("compute program #%d: its buffers cannot be bound without a copy-back in between", p->serial);
    }
    nvn_front_ccmp_dispatch(RN.ubo[5], RN.ssbo[5], v->ssbo_w, st->code, st->code_len, gx, gy, gz);      /* SSBU_COMPUTE_CMP */
    CPk lk; if (!ck) { ck = &lk; ck->cap = 0; } else ck->cap = 1;
    ck->v = v; ck->gx = gx; ck->gy = gy; ck->gz = gz; ck->nbuf = nbuf; memcpy(ck->bufs, bufs, sizeof(BufRef) * (size_t)nbuf); memcpy(ck->wcb, wcb, sizeof wcb); ck->wm_off = wm_off; ck->ok = 1;
    if (ck->cap) { if (v->ssbo_w) InterlockedIncrement(&g_ncdisp_q); return; }
    cdisp_record(ck);
}
static void cdisp_record(CPk *k) {
    VStage *v = k->v; BufRef *bufs = k->bufs; uint32_t gx = k->gx, gy = k->gy, gz = k->gz; uint64_t wm_off = k->wm_off;
    if (k->cap) {      /* the samplers its capture left (as dp_record) */
        pass_end();
        if (g_ov_phase != 2) up_flush();
        memcpy(g_dtex, &g_dta[k->dt0], (size_t)k->ndtex * sizeof *g_dta); g_ndtex = k->ndtex;
        for (int i = 0; i < k->nrsp; i++) rs_rec(&g_rsa[k->rsp0 + i]);
    }
    cmd_begin();
    if (g_pt_on > 0 && g_pt_slot[R.cur].last_what != 1) pt_mark(0, 0, 0, 0, 0, 0, 1);
    static VkWriteDescriptorSet w[80];
    static VkDescriptorBufferInfo bi[40];
    static VkDescriptorImageInfo ii[64];
    VkDescriptorSet sets[2];
    int nw = 0, ib = 0;
    sets[0] = set_alloc(v->cdl[0]); sets[1] = set_alloc(v->cdl[1]);
    memset(w, 0, sizeof w);
    for (unsigned n = 0; n < 34; n++) {
        unsigned bit = n < 18 ? v->cbufs >> n & 1 : v->ssbos >> (n - 18) & 1;
        if (!bit) continue;
        BufRef *b = &bufs[ib];
        bi[ib].buffer = b->zero ? R.zero : b->buf; bi[ib].offset = b->zero ? 0 : b->off; bi[ib].range = b->zero ? 65536 : b->size;
        w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[nw].dstSet = sets[0]; w[nw].dstBinding = n < 18 ? n : 20 + n - 18; w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[nw].pBufferInfo = &bi[ib]; nw++; ib++;
    }
    if (v->ssbo_w) {
        bi[ib].buffer = R.ring; bi[ib].offset = wm_off; bi[ib].range = 16;
        w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[nw].dstSet = sets[0]; w[nw].dstBinding = 38; w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[nw].pBufferInfo = &bi[ib]; nw++; ib++;
    }
    for (int i = 0; i < v->nsmp; i++) {
        ii[i].sampler = g_dtex[i].smp; ii[i].imageView = g_dtex[i].view; ii[i].imageLayout = g_dtex[i].layout;
        w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[nw].dstSet = sets[1]; w[nw].dstBinding = v->smp[i].binding; w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[nw].pImageInfo = &ii[i]; nw++;
    }
    if (nw) vkUpdateDescriptorSets(V.device, (uint32_t)nw, w, 0, NULL);
    vkCmdBindPipeline(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v->cp);
    vkCmdBindDescriptorSets(R.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v->cl, 0, 2, sets, 0, NULL);
    if (D.has_ckpt) ckpt_mark(2, 0, gx, gy, gz, 0, 0);
    vkCmdDispatch(R.cmd, gx, gy, gz);
    if (v->ssbo_w) {                               /* what the dispatch wrote is read by later dispatches and draws of this command buffer */
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        CDisp *d = &g_cdisp[g_ncdisp++];
        d->wm_off = wm_off; d->written = v->ssbo_w; memcpy(d->cb, k->wcb, sizeof k->wcb);
        if (k->cap) InterlockedDecrement(&g_ncdisp_q);
    }
}
/* Everything of a draw up to the draw call. topo: NVN primitive. Returns 0 when the draw cannot be done (counted as skipped). */
static uint64_t g_dt_voff[16]; static VkBuffer g_dt_vb[16]; int nvn_front_draw_tag(void);      /* round 17, test (SSBU_DRAWTAG): see dt_vk */
/* MAC2 / V_novids: the vertex layout of the draw into the pipeline key, without VK_EXT_vertex_input_dynamic_state. The
 * same bindings, in the same order, with the same formats, as step 4 of draw_prepare gives vkCmdSetVertexInputEXT on the
 * other devices (2026-10-21: the constant binding's integer format also for ints bit 16 + i, as step 4 does). */
static void vi_key(PKey *k, const uint64_t *voff, uint32_t ints, uint32_t sints) {
    NvkVl l;
    uint32_t bmap[32], nb = 0, na = 0, need_const = 0;
    memset(&l, 0, sizeof l);
    memset(bmap, 0xff, sizeof bmap);
    for (int i = 0; i < 16; i++) {
        uint32_t a = i < RN.nattr ? RN.vattr[i] : 0;
        int nf = (int)(a & 0xff), stream = (int)((a >> 8) & 31);
        VkFormat f = nf ? vertex_vkfmt(nf) : VK_FORMAT_UNDEFINED;
        l.loc[na] = (uint32_t)i;
        if (f && stream < 16 && voff[stream] != ~0ull) {
            if (bmap[stream] == 0xffffffffu) {
                bmap[stream] = nb;
                if (RN.vstream[stream].divisor) { l.rate |= 1u << nb; l.div[nb] = RN.vstream[stream].divisor; }
                nb++;
            }
            l.bind[na] = bmap[stream]; l.fmt[na] = (uint32_t)f; l.off[na] = a >> 14; na++;
        } else {                                   /* not supplied: the constant binding, as in step 4 */
            int in = (ints >> i & 1) || (ints >> (16 + i) & 1);
            l.bind[na] = 16; l.fmt[na] = in ? ((sints >> i & 1) ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT) : VK_FORMAT_R32G32B32A32_SFLOAT;
            l.off[na] = in ? 16 : 0;
            need_const = 1; na++;
        }
    }
    if (need_const) {
        for (uint32_t i = 0; i < na; i++) if (l.bind[i] == 16) l.bind[i] = nb;
        l.rate |= 1u << nb; l.div[nb] = 1; nb++;
    }
    l.na = na; l.nb = nb;
#ifdef __APPLE__
    k->vi = l;
#else
    nvk_vl_set(k, nvk_vl_id(&l));
#endif
}
/* TEST aid (E026), SPLAT_UBO_RT=1: a uniform buffer whose guest memory overlaps a texture the GPU drew into is logged once
 * per (texture memory, shader). We render into VkImages and do not write them back, so such a UBO reads stale guest bytes. */
static void ubo_rt_check_(uint64_t gaddr, uint64_t size, int s, unsigned n, uint64_t spvh) {
    static int on = -1;
    if (on < 0) on = getenv("SPLAT_UBO_RT") && atoi(getenv("SPLAT_UBO_RT"));
    if (!on || !gaddr || !size) return;
    {   /* SPLAT_UBO_SPV=<spv hash>: that stage's UBO addresses + vec4s 32..38 of guest memory, every 300 frames */
        static uint64_t want = 1; static long long last[18];
        static uint64_t seen_a[64]; static int nsa;      /* SPLAT_UBO_SPV=all: every fragment c8, once per address (64) */
        if (want == 1) { const char *e = getenv("SPLAT_UBO_SPV"); want = !e ? 0 : !strcmp(e, "all") ? 2 : strtoull(e, NULL, 16); }
        int hit = 0;
        if (want == 2 && s == 1 && n == 8 && nsa < 64 && g_rframe >= 1300) { hit = 1; for (int k = 0; k < nsa; k++) if (seen_a[k] == gaddr) hit = 0; if (hit) seen_a[nsa++] = gaddr; }
        else if (want > 2 && want == spvh && n < 18 && g_rframe - last[n] >= 300) hit = 1;
        if (hit) {
            last[n] = g_rframe;
            const float *u = (const float *)P(gaddr);
            printf("ubo_spv: frame %lld spv %016llx %s c%u ubo %llx+%llu:", (long long)g_rframe, (unsigned long long)spvh, s ? "fragment" : "vertex", n, (unsigned long long)gaddr, (unsigned long long)size);
            for (int q = 128; q < 156 && (uint64_t)q * 4 < size; q++) printf(" %g", u[q]);
            printf("\n"); fflush(stdout);
            if (want == 2 && nsa == 1 && size >= 624 && getenv("SPLAT_UBO_WATCH")) rt_watch_arm((uint64_t)(uintptr_t)P(gaddr) + 512, 112, 24);   /* who writes vec4s 32..38 (rt.log "watch") */
        }
    }
    enum { UMAX = 4096 };
    static struct { uint64_t lo, hi; Tex *t; } L[UMAX]; static int nl; static long long built = -1000;
    static struct { uint64_t lo, spvh; } seen[512]; static int ns;
    if (g_rframe - built >= 60) {
        built = g_rframe; nl = 0;
        for (Tex *t = nvn_front_tex_first(); t && nl < UMAX; t = t->all_next) {
            if (!t->gpu_written || !t->mem || !t->storage) continue;
            L[nl].lo = (uint64_t)(uintptr_t)t->mem; L[nl].hi = L[nl].lo + t->storage; L[nl].t = t; nl++;
        }
    }
    uint64_t lo = (uint64_t)(uintptr_t)P(gaddr), hi = lo + size;
    for (int i = 0; i < nl; i++) {
        if (lo >= L[i].hi || hi <= L[i].lo) continue;
        int dup = 0;
        for (int k = 0; k < ns; k++) if (seen[k].lo == L[i].lo && seen[k].spvh == spvh) { dup = 1; break; }
        if (dup || ns >= 512) continue;
        seen[ns].lo = L[i].lo; seen[ns++].spvh = spvh;
        Tex *t = L[i].t;
        printf("ubo_rt: frame %lld %s c%u ubo %llx+%llu overlaps GPU-drawn texture %dx%d fmt 0x%x levels %d%s at ubo-tex %lld (tex storage %llu) spv %016llx\n",
               (long long)g_rframe, s ? "fragment" : "vertex", n, (unsigned long long)gaddr, (unsigned long long)size, t->b.width, t->b.height,
               t->b.format, t->b.levels, t->dead ? " (dead)" : "", (long long)(lo - L[i].lo), (unsigned long long)t->storage, (unsigned long long)spvh);
        fflush(stdout);
    }
}
static void ubo_rt_check(uint64_t gaddr, uint64_t size, int s, unsigned n, uint64_t spvh) { OV_BEGIN(); ubo_rt_check_(gaddr, size, s, n, spvh); OV_END(OVK_UBOCHK); }
/* perf 2026-11-28: draw_prepare by section (textures, buffers, pass+pipeline+state, vertex input, descriptors+push); printed with nvn_vk_perf */
static LONG64 g_dp[5], g_dp_n;
/* 2026-11-28: the 300-frame report block timed in parts (it held the present job 0.3 s) */
#define RPT_CK(line) do { LONG64 n_ = tk(); if (rpt_n < 16) { rpt_ms[rpt_n] = (double)(n_ - rpt_t); rpt_ln[rpt_n++] = (line); } rpt_t = n_; } while (0)
/* E037: which targets the draws we skip would have drawn into (first 40 distinct target memories, run-wide) */
static void e037_skip_note(const char *why) {
    static const uint8_t *seen[40]; static int ns;
    Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; const uint8_t *m = c0 ? c0->mem : NULL;
    for (int i = 0; i < ns; i++) if (seen[i] == m) return;
    if (ns >= 40) return; seen[ns++] = m;
    if (m && g_nskip_mem < 40) g_skip_mem[g_nskip_mem++] = m;
    for (int st = 0; st < 5; st++) {      /* E039: the machine code of every stage of the skipped draw (offline translation) */
        Prog *pp = RN.prog[st]; if (!pp || !pp->st[st].code || pp->st[st].code_len <= 0) continue;
        char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%sskip_prog%d_stage%d.bin", dir ? dir : "logs", "/", pp->serial, st);
        FILE *fp = fopen(path, "wb"); if (fp) { fwrite(pp->st[st].code, 1, (size_t)pp->st[st].code_len, fp); fclose(fp); printf("splat_skipdraw:   stage %d code (%d bytes) -> %s\n", st, pp->st[st].code_len, path); }
    }
    printf("splat_skipdraw: frame %lld: %s: target %dx%d f0x%x mem %p (%d colour), program #%d\n", (long long)g_rframe, why, c0 ? c0->b.width : 0, c0 ? c0->b.height : 0, c0 ? (int)c0->b.format : 0, (void *)m, RN.ncol, RN.prog[0] ? RN.prog[0]->serial : -1);
}
/* E039 (2026-11-29): does a geometry stage ever emit a vertex? Splatoon 2 binds a 144-byte geometry stage ("MOV R0, RZ; EXIT",
 * no OUT) to two full-screen draws (a 512x512 RGBA16F target at boot, the 1920x1080 scene target in the Plaza): on the GPU
 * such a draw makes no primitive at all, so it is skipped silently instead of as a missing feature. Machine code after the
 * 0x50-byte program header; every 4th word of a 32-byte bundle is scheduling info. Cached per code pointer. */
static int gs_emits(const uint8_t *code, int len) {
    static const uint8_t *ck[64]; static int8_t cv[64]; static unsigned nck;
    for (unsigned k = 0; k < 64 && k < nck; k++) if (ck[k] == code) return cv[k];
    int emits = 0;
    for (int off = 0x50; off + 8 <= len; off += 8) {
        if (((off - 0x50) & 31) == 0) continue;
        uint64_t w; memcpy(&w, code + off, 8);
        if ((w & 0xfff8000000000000ull) == 0xebe0000000000000ull || (w & 0xfff8000000000000ull) == 0xfbe0000000000000ull ||
            (w & 0xfef8000000000000ull) == 0xf6e0000000000000ull) { emits = 1; break; }
    }
    ck[nck & 63] = code; cv[nck & 63] = (int8_t)emits; nck++;
    return emits;
}
/* OVERLAP step 3 (2026-12-16): a draw = dp_capture (everything that reads guest memory: textures checked and staged,
 * buffer ranges into the ring; the result is a packet) + dp_record (pass, pipeline, vertex input, descriptors). In overlap
 * mode (step 4) the capture walk fills the packets of a whole segment and the record walk consumes them in order. */
typedef struct { int ok; VStage *vs, *fs; uint32_t ints, sints; int rsp0, nrsp, dt0, ndtex, buf0, nbuf; uint64_t voff[16]; VkBuffer vbufs[16]; BufRef ib; } DPkt;
static DPkt *g_pk; static int g_pk_n, g_pk_cap, g_pk_rd; static __declspec(thread) DPkt *g_dp_cur; static __declspec(thread) BufRef g_dp_ib;
static BufRef *g_bfa; static int g_bfa_n, g_bfa_cap;
typedef struct { TargetRef col[8], depth; int ncol, ht; } OvTgt;
typedef struct { uint32_t dims[4]; int isint; } OvTx;
static OvTx *g_otx; static int g_otx_n, g_otx_cap, g_otx_rd;      /* MTREC: OP_TEXTURES as the capture walk resolved it */
static OvTgt *g_ovt; static int g_ovt_n, g_ovt_cap, g_ovt_rd;      /* OVERLAP 4: SetRenderTargets as the capture walk resolved them */
/* MTREC step 2: an arena never moves (1 GB of address space reserved, committed as it grows): the record thread reads it while
 * the capture appends */
static void *arena_grow(void *a, int *cap, int need, size_t el) {
    if (need <= *cap) return a;
    const size_t res = (size_t)1 << 30;
    if (!a) { a = VirtualAlloc(NULL, res, MEM_RESERVE, PAGE_READWRITE); if (!a) vkd_fail("draw packets: no address space"); }
    int c = *cap ? *cap : 1024; while (c < need) c *= 2;
    if ((size_t)c * el > res || !VirtualAlloc(a, (size_t)c * el, MEM_COMMIT, PAGE_READWRITE)) vkd_fail("draw packets: out of memory");
    *cap = c; return a;
}
static int dp_capture(unsigned prim, DPkt *pk) {
    static const int8_t topo[7] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, -1, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
    static const uint8_t tclass[7] = {0, 1, 1, 1, 2, 2, 2};
    if (!RN.have_targets || RN.render_off) return 0;
    if (prim > 6 || topo[prim] < 0) { static char msg[64]; snprintf(msg, sizeof msg, "a draw with NVN primitive type %u", prim); nvn_vk_missing(msg); return 0; }
    if (!RN.prog[0]) return 0;
    if (RN.prog[2] && !RN.prog[3] && !RN.prog[4] && RN.prog[2]->st[2].code && !gs_emits(RN.prog[2]->st[2].code, RN.prog[2]->st[2].code_len)) {
        static int nl; if (nl++ < 2) printf("nvn_vk: a draw whose geometry stage never emits a vertex (program #%d): nothing to draw, skipped (as on the GPU)\n", RN.prog[2]->serial);
        return 0;
    }
    if (RN.prog[2] || RN.prog[3] || RN.prog[4]) { e037_skip_note(RN.prog[2] && !RN.prog[3] && !RN.prog[4] ? "geometry stage" : RN.prog[2] ? "geometry + tessellation stages" : "tessellation stages"); nvn_vk_missing("a draw with a geometry or tessellation stage"); return 0; }
    uint32_t ints = 0, sints = 0;
    for (int i = 0; i < 16 && i < RN.nattr; i++) {
        int nf = (int)(RN.vattr[i] & 0xff), k = nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12;
        if (((nf >= 1 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) && (k == 2 || k == 3 || k == 7 || k == 8 || k == 10 || k == 11)) { ints |= 1u << i; if (k == 3 || k == 8 || k == 11) sints |= 1u << i; }
        if (nf == 0x3E) ints |= 1u << i;
        if (nf == 0x6A) { ints |= 1u << i; sints |= 1u << i; }
        if (nf == 0x69 && vfmt_snorm_emu()) ints |= 1u << (16 + i);      /* fetched as R32_UINT, decoded by the vertex code */
    }
    uint32_t key0[4] = {ints, sints, RN.tex_int[0], RN.tex_sint[0]}, key1[4] = {0, 0, RN.tex_int[1], RN.tex_sint[1]};
    int depth_only = !RN.prog[1];
    /* fragment inputs the vertex code never writes are declared by a vertex variant of their own, left at (0, 0, 0, 1). Session 4:
     * the variant the program used last is asked for first (session 3 asked for the plain one at every draw of such a pair,
     * which hashed the machine code each time). */
    VStage *cur = RN.prog[0]->st[0].vk;
    VStage *fs = depth_only ? NULL : vstage_get(RN.prog[1], 1, key1, 0), *vs = vstage_get(RN.prog[0], 0, key0, cur ? cur->fo : 0);
    if (vs) { uint32_t need = fs ? fs->in_attr & ~(vs->out_attr & ~vs->fo) : 0; if (need != vs->fo) vs = vstage_get(RN.prog[0], 0, key0, need); }
    if (g_skip_flag) { g_skip_flag = 0; if (!vs || (!depth_only && !fs)) return 0; }      /* shader_wait = skip: the draw is left out (counted in vstage_get) */
    if (!vs || (!depth_only && !fs)) { e037_skip_note(!vs ? "vertex stage not translated" : "fragment stage not translated"); nvn_vk_missing("a draw whose vertex or fragment stage could not be translated or compiled (the log names the stage)"); return 0; }
    if (D.has_ckpt) { g_dvs = vs; g_dfs = fs; }    /* PR #32: for the device loss report's draw markers */

    LONG64 dp_t = tk();
    /* 1. textures (may upload, change layouts, end the pass) */
    g_ndtex = 0;
    {   static int ovs = -1; if (ovs < 0) ovs = !(getenv("SPLAT_OV_SPLIT") && *getenv("SPLAT_OV_SPLIT") == '0');
        int cap = ovs || g_ov_phase == 1;      /* OVERLAP 2b: capture every sampler, record them in dp_record (SPLAT_OV_SPLIT=0: per sampler, old order) */
        g_up_defer += cap; g_rs_cap = cap; pk->rsp0 = g_rsa_n;
        for (int i = 0; i < vs->nsmp; i++) resolve_sampler(0, vs, i);
        if (fs) for (int i = 0; i < fs->nsmp; i++) resolve_sampler(1, fs, i);
        g_up_defer -= cap; g_rs_cap = 0; pk->nrsp = g_rsa_n - pk->rsp0;
        g_dta = arena_grow(g_dta, &g_dta_cap, g_dta_n + g_ndtex, sizeof *g_dta);
        memcpy(&g_dta[g_dta_n], g_dtex, (size_t)g_ndtex * sizeof *g_dta); pk->dt0 = g_dta_n; pk->ndtex = g_ndtex; g_dta_n += g_ndtex;
    }
    { LONG64 n_ = tk(); g_dp[0] += n_ - dp_t; dp_t = n_; }
    /* 2. buffers: every range the draw reads, into the ring (may wrap the ring = submit) */
    g_bfa = arena_grow(g_bfa, &g_bfa_cap, g_bfa_n + 80, sizeof *g_bfa);
    BufRef *bufs = &g_bfa[g_bfa_n];      /* (nothing appends to the arena until this draw's list is counted below) */
    int nbuf = 0;
    uint64_t sal = V.props.limits.minStorageBufferOffsetAlignment ? V.props.limits.minStorageBufferOffsetAlignment : 1;
    if (g_ubo_trim < 0) g_ubo_trim = !(getenv("SPLAT_UBO_TRIM") && *getenv("SPLAT_UBO_TRIM") == '0');
    for (int s = 0; s < (fs ? 2 : 1); s++) {
        VStage *v = s ? fs : vs;
        Stage *st = &RN.prog[s]->st[s];
        if (g_ubo_trim && !v->cbneed_ok) cbneed_scan(v, s);
        for (unsigned n = 1; n < 18; n++) {
            if (!(v->cbufs >> n & 1)) continue;
            BufRef *b = &bufs[nbuf++];
            b->zero = 0; b->buf = R.ring;
            if (n == 2) { b->off = ring_raw(RN.c2[s], sizeof RN.c2[s]); b->size = sizeof RN.c2[s]; }
            else if (n == 1 && st->ctl[3] && st->ctl[4]) { b->size = st->ctl[3]; g_rk = RK_CONST; b->off = ring_put((uint64_t)(uintptr_t)(st->code - 0x30 + st->ctl[4]), b->size); }
            else if (n >= 3 && RN.ubo[s][n - 3].addr && RN.ubo[s][n - 3].size) { uint64_t usz = RN.ubo[s][n - 3].size;
                if (g_ubo_trim && v->cbneed_ok && v->cbneed[n] < usz) { g_ubo_trim_n++; g_ubo_trim_saved += (LONG64)(usz - v->cbneed[n]); usz = v->cbneed[n]; }      /* only what the stage can read */
                g_rk = RK_UBO; buf_ref(RN.ubo[s][n - 3].addr, usz, sal, b); ubo_rt_check(RN.ubo[s][n - 3].addr, RN.ubo[s][n - 3].size, s, n, v->spvh); }
            else b->zero = 1;
        }
        for (unsigned k = 0; k < 16; k++) {
            if (!(v->ssbos >> k & 1)) continue;
            BufRef *b = &bufs[nbuf++];
            b->zero = !(RN.ssbo[s][k].addr && RN.ssbo[s][k].size); b->buf = R.ring;
            if (!b->zero) g_rk = RK_SSBO, buf_ref(RN.ssbo[s][k].addr, RN.ssbo[s][k].size, sal, b);
        }
    }
    /* vertex streams: only the ones an attribute names (a stale binding of another mesh is not read, and is not copied) */
    pk->buf0 = g_bfa_n; pk->nbuf = nbuf; g_bfa_n += nbuf;
    uint64_t *voff = pk->voff;
    VkBuffer *vbufs = pk->vbufs;
    uint32_t streams = 0;
    int from_cb = 0;
    for (int i = 0; i < 16 && i < RN.nattr; i++) if (RN.vattr[i] & 0xff) streams |= 1u << ((RN.vattr[i] >> 8) & 31);
    for (int i = 0; i < 16; i++) {
        BufRef b;
        voff[i] = ~0ull; vbufs[i] = R.ring;
        if (!(streams >> i & 1) || !RN.vbuf[i].addr || !RN.vbuf[i].size) continue;
        g_rk = RK_VB; from_cb |= buf_ref(RN.vbuf[i].addr, RN.vbuf[i].size, 1, &b);
        voff[i] = b.off; vbufs[i] = b.buf;
    }
    if (nvn_front_draw_tag()) { memcpy(g_dt_voff, voff, sizeof g_dt_voff); memcpy(g_dt_vb, vbufs, sizeof g_dt_vb); }      /* round 17, test (SSBU_DRAWTAG) */
    R.cb_draws += from_cb;
    { LONG64 n_ = tk(); g_dp[1] += n_ - dp_t; dp_t = n_; }
    if (g_ov_phase == 1) for (int i = 0; i < RN.ncol; i++) if (nvn_front_tex_alive(RN.col[i].tex)) vt_get(RN.col[i].tex);      /* pass_begin's targets, checked now */
    if (g_ov_phase == 1 && nvn_front_tex_alive(RN.depth.tex)) vt_get(RN.depth.tex);
    pk->vs = vs; pk->fs = fs; pk->ints = ints; pk->sints = sints; pk->ib = g_dp_ib; pk->ok = 1;
    return 1;
}
static int dp_record(unsigned prim, DPkt *pk) {
    static const int8_t topo[7] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, -1, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN};
    static const uint8_t tclass[7] = {0, 1, 1, 1, 2, 2, 2};
    if (!pk->ok) return 0;
    VStage *vs = pk->vs, *fs = pk->fs; uint32_t ints = pk->ints, sints = pk->sints;
    uint64_t *voff = pk->voff; VkBuffer *vbufs = pk->vbufs; BufRef *bufs = &g_bfa[pk->buf0];
    LONG64 dp_t = tk();
    if (g_ov_phase != 2) up_flush();      /* the texture work the capture queued (the record walk flushed it at the op's start) */
    memcpy(g_dtex, &g_dta[pk->dt0], (size_t)pk->ndtex * sizeof *g_dta); g_ndtex = pk->ndtex;
    for (int k = 0; k < pk->nrsp; k++) rs_rec(&g_rsa[pk->rsp0 + k]);
    { LONG64 n_ = tk(); g_dp[0] += n_ - dp_t; dp_t = n_; }
    /* 3. pass and pipeline */
    if (!pass_begin()) return 0;
    PKey k;
    memset(&k, 0, sizeof k);
    k.vs = vs->id; k.fs = fs ? fs->id : 0; k.topo_class = tclass[prim]; k.logic = RN.logic; k.sshade = fs ? (uint8_t)RN.prog[1]->sample_shading : 0;
    if (!D.has_eds3) {                             /* without extended dynamic state 3 this state is part of the key */
        k.chanmask = RN.chanmask; k.sample_mask = RN.sample_mask; k.poly = RN.poly[2] < 3 ? RN.poly[2] : 2;
        k.a2c = RN.ms[1] != 0; k.dclamp = RN.depth_clamp && D.f2.features.depthClamp; k.blend_on = RN.blend_on;
        memcpy(k.blend, RN.blend, sizeof k.blend);
    }
    if (!D.has_vids) vi_key(&k, voff, ints, sints);      /* MAC2 / V_novids */
    pkey_targets(&k);
    Pipe *p = pipe_get(&k, vs, fs);
    if (!p) return 0;                              /* shader_wait = skip: the pipeline is being made by a worker, the draw is left out (counted in pipe_get) */
    if (!R.pipe_bound) R.dyn3_dirty = 1;          /* a new command buffer, or a pipeline of our own with static state was bound */
    if (R.pipe_bound != p) { vkCmdBindPipeline(R.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->p); R.pipe_bound = p; }
    if (R.dyn_dirty) { set_dynamic_state(); R.dyn_dirty = 0; }
    if (D.has_eds3 && (R.dyn3_dirty || R.dyn3_samples != k.samples)) { set_dynamic_state3(k.samples); R.dyn3_dirty = 0; }
    DSH(28, topo, (uint32_t)topo[prim], vkCmdSetPrimitiveTopology(R.cmd, (VkPrimitiveTopology)topo[prim]));
    {   uint32_t pr = RN.restart && ((D.has_plr && !(g_vk_test & 16)) || prim == 3 || prim == 5 || prim == 6);
        DSH(29, pre, pr, vkCmdSetPrimitiveRestartEnable(R.cmd, pr)); }      /* SSBU_VK_TEST bit 16 (session 14, test): no restart in list topologies */
    { LONG64 n_ = tk(); g_dp[2] += n_ - dp_t; dp_t = n_; }
    /* 4. vertex input */
    {
        VkVertexInputBindingDescription2EXT bd[17];
        VkVertexInputAttributeDescription2EXT ad[16];
        VkBuffer vb[17];
        VkDeviceSize vo[17];
        uint32_t nb = 0, na = 0, bmap[32], need_const = 0;
        memset(bmap, 0xff, sizeof bmap);
        for (int i = 0; i < 16; i++) {
            uint32_t a = i < RN.nattr ? RN.vattr[i] : 0;
            int nf = (int)(a & 0xff), stream = (int)((a >> 8) & 31);
            VkFormat f = nf ? vertex_vkfmt(nf) : VK_FORMAT_UNDEFINED;
            if (nf && !f) { static char msg[64]; snprintf(msg, sizeof msg, "vertex attribute format 0x%x", nf); nvn_vk_missing(msg); }
            if (nf && f) {   /* 2026-10-20 (render bugs V): each vertex format once in the log, with this GPU's support for it */
                static uint8_t seen[256];
                if (!seen[nf & 255]) { VkFormatProperties fp; memset(&fp, 0, sizeof fp); vkGetPhysicalDeviceFormatProperties(V.gpu, f, &fp); seen[nf & 255] = 1;
                    printf("nvn_vk_vfmt: vertex attribute format 0x%x -> VkFormat %d: %s\n", nf, (int)f, (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? "a vertex format on this GPU" : "NOT a vertex format on this GPU"); }
            }
            memset(&ad[na], 0, sizeof ad[na]);
            ad[na].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT; ad[na].location = (uint32_t)i;
            if (f && stream < 16 && voff[stream] != ~0ull) {
                if (bmap[stream] == 0xffffffffu) {
                    bmap[stream] = nb;
                    memset(&bd[nb], 0, sizeof bd[nb]);
                    bd[nb].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT; bd[nb].binding = nb; bd[nb].stride = RN.vstream[stream].stride;
                    bd[nb].inputRate = RN.vstream[stream].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX; bd[nb].divisor = RN.vstream[stream].divisor ? RN.vstream[stream].divisor : 1;
                    vb[nb] = vbufs[stream]; vo[nb] = voff[stream]; nb++;
                }
                ad[na].binding = bmap[stream]; ad[na].format = f; ad[na].offset = a >> 14; na++;
            } else if (vs->dep >> i & 1 || 1) {       /* not supplied: (0, 0, 0, 1), as OpenGL's current attribute value; integer inputs take the integer copy */
                ad[na].binding = 16; ad[na].format = (ints >> i & 1) || (ints >> (16 + i) & 1) ? ((sints >> i & 1) ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT) : VK_FORMAT_R32G32B32A32_SFLOAT; ad[na].offset = (ints >> i & 1) || (ints >> (16 + i) & 1) ? 16 : 0;
                need_const = 1; na++;
            }
        }
        if (need_const) {
            memset(&bd[nb], 0, sizeof bd[nb]);
            bd[nb].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT; bd[nb].binding = nb; bd[nb].stride = 0; bd[nb].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE; bd[nb].divisor = 1;
            for (uint32_t i = 0; i < na; i++) if (ad[i].binding == 16) ad[i].binding = nb;
            vb[nb] = R.zero; vo[nb] = 65536; nb++;
        }
        if (!D.has_vids) {                         /* MAC2 / V_novids: the layout is the pipeline's (vi_key); only the strides are given here */
            VkDeviceSize vst[17];
            for (uint32_t i = 0; i < nb; i++) vst[i] = bd[i].stride;
            if (nb) vkCmdBindVertexBuffers2(R.cmd, 0, nb, vb, vo, NULL, vst);
        } else {
        {   /* 2026-12-14 (PERF_PLAN 2c): the vertex input layout is sent only when it differs from the one the command buffer
             * holds (bit 30 of the dynamic-state shadow); the buffers and their offsets still go with every draw */
            static uint32_t l_nb, l_na; static VkVertexInputBindingDescription2EXT l_bd[17]; static VkVertexInputAttributeDescription2EXT l_ad[32];
            static int vi_sh = -1; if (vi_sh < 0) { const char *e = getenv("SPLAT_VI_SHADOW"); vi_sh = !(e && *e == '0'); }      /* SPLAT_VI_SHADOW=0: sent every draw */
            if (!dsh_on() || !vi_sh || !(g_dsh.have >> 30 & 1) || nb != l_nb || na != l_na || memcmp(l_bd, bd, sizeof bd[0] * nb) || memcmp(l_ad, ad, sizeof ad[0] * na)) {
                vkCmdSetVertexInputEXT(R.cmd, nb, bd, na, ad);
                l_nb = nb; l_na = na; memcpy(l_bd, bd, sizeof bd[0] * nb); memcpy(l_ad, ad, sizeof ad[0] * na); g_dsh.have |= 1ull << 30; g_dsh_sent++;
            } else g_dsh_kept++;
        }
        if (nb) vkCmdBindVertexBuffers(R.cmd, 0, nb, vb, vo);
        }
    }
    { LONG64 n_ = tk(); g_dp[3] += n_ - dp_t; dp_t = n_; }
    /* 5. descriptors */
    {
        static VkWriteDescriptorSet w[220];
        static VkDescriptorBufferInfo bi[80];
        static VkDescriptorImageInfo ii[140];
        /* M4: buffers change with every draw: pushed into the command buffer (no set, no pool) when the device can; the
         * textures of a draw repeat: one set per distinct list (layout, views, samplers, image layouts) per command buffer */
        VkDescriptorSet sets[2] = {NULL, NULL};
        int nw = 0, ib = 0, it = 0;
        memset(w, 0, sizeof w[0] * (size_t)(p->nb[0] + p->nb[1]));
        for (int s = 0; s < (fs ? 2 : 1); s++) {
            VStage *v = s ? fs : vs;
            for (unsigned n = 1; n < 34; n++) {
                unsigned bit = n < 18 ? v->cbufs >> n & 1 : v->ssbos >> (n - 18) & 1;
                if (!bit) continue;
                BufRef *b = &bufs[ib];
                bi[ib].buffer = b->zero ? R.zero : b->buf; bi[ib].offset = b->zero ? 0 : b->off; bi[ib].range = b->zero ? 65536 : b->size;
                w[nw].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[nw].dstSet = sets[0]; w[nw].dstBinding = 40u * (unsigned)s + (n < 18 ? n : 20 + n - 18); w[nw].descriptorCount = 1;
                w[nw].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[nw].pBufferInfo = &bi[ib]; nw++; ib++;
            }
        }
        LONG64 pd_t0 = tk();
        if (p->push0) { if (nw) vkCmdPushDescriptorSetKHR(R.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, (uint32_t)nw, w); }
        else if (p->nb[0]) {
            sets[0] = set_alloc(p->dl[0]); g_tset_miss_kind[2]++;
            for (int i = 0; i < nw; i++) w[i].dstSet = sets[0];      /* (the writes are made before the set) */
            vkUpdateDescriptorSets(V.device, (uint32_t)nw, w, 0, NULL); vkCmdBindDescriptorSets(R.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, 1, &sets[0], 0, NULL);
        }
        g_pd_writes += nw;
        LONG64 pd_t1 = tk(); g_pd_tk0 += pd_t1 - pd_t0;
        if (p->nb[1]) {
            uint64_t key = fnv(0xcbf29ce484222325ULL, &p->dl[1], sizeof p->dl[1]);
            unsigned slot;
            if (p->dl[1] == g_udl[1]) for (int s = 0; s < (fs ? 2 : 1); s++) { VStage *v = s ? fs : vs; for (int i = 0; i < v->nsmp; i++) key = fnv(key, &v->smp[i].binding, sizeof v->smp[i].binding); }      /* session 9: one layout for every pipeline: the binding numbers tell the lists apart */
            for (int i = 0; i < g_ndtex; i++) { key = fnv(key, &g_dtex[i].view, sizeof g_dtex[i].view); key = fnv(key, &g_dtex[i].smp, sizeof g_dtex[i].smp); key = fnv(key, &g_dtex[i].layout, sizeof g_dtex[i].layout); }
            if (!key) key = 1;
            for (slot = (unsigned)key & 4095; g_tset[slot].gen == g_tset_gen && g_tset[slot].key != key; slot = (slot + 1) & 4095) {}
            /* session 4: a hash hit is confirmed by comparing the whole list (layout, views, samplers, image layouts); a
             * different list with the same hash gets a set of its own and is counted */
            int hit = g_tset[slot].gen == g_tset_gen && g_tset[slot].key == key;
            if (hit && (g_tset[slot].dl != p->dl[1] || g_tset[slot].n != g_ndtex || memcmp(&g_tset_list[g_tset[slot].off], g_dtex, sizeof g_dtex[0] * (size_t)g_ndtex))) { hit = 0; R.tset_collisions++; slot = 4096; }
            if (hit) { sets[1] = g_tset[slot].set; R.sets_reused++; }
            else {
                int n1 = 0;
                g_tset_miss_kind[slot == 4096 ? 1 : 0]++;
                if (slot < 4096 && g_tset_used >= 3000) g_ar_full++;
                sets[1] = set_alloc(p->dl[1]);
                for (int s = 0; s < (fs ? 2 : 1); s++) {
                    VStage *v = s ? fs : vs;
                    for (int i = 0; i < v->nsmp; i++) {
                        ii[it].sampler = g_dtex[it].smp; ii[it].imageView = g_dtex[it].view; ii[it].imageLayout = g_dtex[it].layout;
                        memset(&w[n1], 0, sizeof w[n1]);
                        w[n1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; w[n1].dstSet = sets[1]; w[n1].dstBinding = v->smp[i].binding; w[n1].descriptorCount = 1;
                        w[n1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[n1].pImageInfo = &ii[it]; n1++; it++;
                    }
                }
                vkUpdateDescriptorSets(V.device, (uint32_t)n1, w, 0, NULL);
                if (slot < 4096 && g_tset_used < 3000 && g_tset_list_used + g_ndtex <= (int)(sizeof g_tset_list / sizeof g_tset_list[0])) {
                    g_tset[slot].key = key; g_tset[slot].set = sets[1]; g_tset[slot].gen = g_tset_gen; g_tset[slot].dl = p->dl[1]; g_tset[slot].n = g_ndtex; g_tset[slot].off = g_tset_list_used;
                    memcpy(&g_tset_list[g_tset_list_used], g_dtex, sizeof g_dtex[0] * (size_t)g_ndtex);
                    g_tset_list_used += g_ndtex; g_tset_used++;
                }
            }
            vkCmdBindDescriptorSets(R.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 1, 1, &sets[1], 0, NULL);
        }
        g_pd_tk1 += tk() - pd_t1;
    }
    g_dtm_vs = vs ? vs->spvh : 0; g_dtm_fs = fs ? fs->spvh : 0;      /* SPLAT_DRAWTIME */
    if (splat_passlog_full()) printf("splat_stages: draw %lld vertex spv %016llx fragment spv %016llx (SPLAT_GLSL_DUMP file names)\n", (long long)R.frame_draws, (unsigned long long)(vs ? vs->spvh : 0), (unsigned long long)(fs ? fs->spvh : 0));
    if (splat_passlog_full()) { float ar; memcpy(&ar, &RN.alpha_ref, 4); printf("splat_alpha: draw %lld alpha func %u ref %g blend_on %x logic %u\n", (long long)R.frame_draws, (unsigned)RN.alpha_func, ar, (unsigned)RN.blend_on, (unsigned)RN.logic);
        for (int st = 0; st < 2; st++) for (int b = 0; b < 16; b++) if (RN.ubo[st][b].addr) {      /* vertex + fragment (NVN stage 1) UBOs, up to 48 floats each */
            const float *u = (const float *)P(RN.ubo[st][b].addr); int nf = (int)(RN.ubo[st][b].size / 4), mx_ = getenv("SPLAT_UBO_FLOATS") ? atoi(getenv("SPLAT_UBO_FLOATS")) : 48; if (nf > mx_) nf = mx_;      /* E035: SPLAT_UBO_FLOATS=<n> (default 48) */
            printf("splat_ubo: draw %lld %s ubo%d %llx size %llu:", (long long)R.frame_draws, st ? "fragment" : "vertex", b, (unsigned long long)RN.ubo[st][b].addr, (unsigned long long)RN.ubo[st][b].size);
            for (int q = 0; q < nf; q++) printf(" %g", u[q]); printf("\n"); }
        {   /* Splat2nRecomp, SPLAT_WATCH_DRAW=<draw>[,<byte off>[,<len>]]: write watch on that draw's vertex ubo0 (rt.log "watch") */
            static const char *wd; static int wd_read;      /* (read once: getenv per draw was 16% of the render thread's samples, 2026-12-12) */
            if (!wd_read) { wd = getenv("SPLAT_WATCH_DRAW"); wd_read = 1; }
            if (wd && atoll(wd) == R.frame_draws && RN.ubo[0][0].addr) {
                const char *c1 = strchr(wd, ','), *c2 = c1 ? strchr(c1 + 1, ',') : NULL;
                uint64_t off = c1 ? strtoull(c1 + 1, NULL, 0) : 64, len = c2 ? strtoull(c2 + 1, NULL, 0) : 48;
                rt_watch_arm((uint64_t)(uintptr_t)P(RN.ubo[0][0].addr) + off, len, 24);
            } }
        for (int b = 0; b < 4; b++) if (RN.vbuf[b].addr) {      /* the first 16 words of vertex buffers 0-3 */
            const float *u = (const float *)P(RN.vbuf[b].addr); printf("splat_vb: draw %lld vb%d %llx size %llu:", (long long)R.frame_draws, b, (unsigned long long)RN.vbuf[b].addr, (unsigned long long)RN.vbuf[b].size);
            for (int q = 0; q < 16; q++) printf(" %g", u[q]); printf("\n"); } }
    {   uint32_t pc[4] = {(uint32_t)RN.alpha_func & 0xffu, 0, 0, 0};
        for (int i = 0; i < RN.ncol && i < 8; i++) if (RN.col[i].tex && RN.col[i].tex->vk) {      /* E022: integer colour targets get the shader's raw bits (no finite clamp) */
            VTex *ct = RN.col[i].tex->vk; int ex, dec; VkFormat f = ct->fmt;
            if ((RN.col[i].view.set & 0x84) == 0x84 && RN.col[i].view.format) { VkFormat f2 = tex_vkfmt(RN.col[i].view.format, &ex, &dec); if (f2 && !ex && !dec) f = f2; }
            if (vkfmt_is_int(f)) pc[0] |= 0x100u << i;
        }
        memcpy(&pc[1], &RN.alpha_ref, 4); memcpy(&pc[2], &RN.point_size, 4);
        {   /* TEST aid: SPLAT_DBG_FRAME=<frame> sets bit 31 of mx_alpha.x on that frame only, so a hand-edited debug shader
             * (SPLAT_GLSL_OVERRIDE) can gate debugPrintfEXT to one frame */
            static long long dbg_at = -2;
            if (dbg_at == -2) dbg_at = getenv("SPLAT_DBG_FRAME") ? atoll(getenv("SPLAT_DBG_FRAME")) : -1;
            if (dbg_at > 0 && g_rframe == dbg_at) pc[0] |= 0x80000000u;
        }
        if (RS_TR) {                               /* track O: mx_fcs = game pixels per image pixel of this pass (fragment stages translated with screen_scale); points shrink with the image */
            float fcs = R.pass_rs ? 1.0f / R.pass_sx : 1.0f, ps = R.pass_rs ? RN.point_size * R.pass_sx : RN.point_size;
            memcpy(&pc[3], &fcs, 4); memcpy(&pc[2], &ps, 4);
        }
        vkCmdPushConstants(R.cmd, p->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    }
    { LONG64 n_ = tk(); g_dp[4] += n_ - dp_t; g_dp_n++; }
    oq_draw();                                     /* E031: real samples-passed counters */
    return 1;
}
static int draw_prepare(unsigned prim) {
    if (g_ov_phase == 2) {      /* OVERLAP 4: the record walk takes the packet its capture walk made */
        if (g_pk_rd >= g_pk_n) vkd_fail("overlap: a draw of the record walk has no packet (%d made)", g_pk_n);
        g_dp_cur = &g_pk[g_pk_rd++];
        return dp_record(prim, g_dp_cur);
    }
    DPkt pk; memset(&pk, 0, sizeof pk);
    int rs0 = g_rsa_n, dt0 = g_dta_n, bf0 = g_bfa_n;
    dp_capture(prim, &pk);
    g_dp_ib.buf = VK_NULL_HANDLE;
    if (g_ov_phase == 1) { g_pk = arena_grow(g_pk, &g_pk_cap, g_pk_n + 1, sizeof *g_pk); g_pk[g_pk_n++] = pk; return 0; }
    g_dp_cur = &pk;
    int ok = dp_record(prim, &pk);
    g_rsa_n = rs0; g_dta_n = dt0; g_bfa_n = bf0;      /* per draw outside overlap mode */
    return ok;
}

/* The pass formats of a target set as the pipeline key holds them (also used by the look-ahead of nvn_vk_m4.c on targets
 * that are not bound yet). Returns 0 when one of the images does not exist yet. */
static int pkey_targets_of(PKey *k, int ncol, const TargetRef *col, const TargetRef *depth) {
    int all = 1;
    k->ncolor = (uint8_t)ncol; k->samples = 1;
    for (int i = 0; i < ncol; i++) {
        if (!col[i].tex) continue;
        VTex *vt = col[i].tex->vk;
        int ex, dec;
        if (!vt) { all = 0; continue; }
        VkFormat f = vt->fmt;
        if ((col[i].view.set & 0x84) == 0x84 && col[i].view.format) { VkFormat f2 = tex_vkfmt(col[i].view.format, &ex, &dec); if (f2 && !ex && !dec) f = f2; }
        k->cfmt[i] = (int32_t)f; k->samples = (uint8_t)vt->samples;
    }
    if (depth->tex) { VTex *vt = depth->tex->vk; if (!vt) all = 0; else { k->dfmt = (int32_t)vt->fmt; k->samples = (uint8_t)vt->samples; } }
    return all;
}
static void pkey_targets(PKey *k) { pkey_targets_of(k, RN.ncol, RN.col, &RN.depth); }
#if 0   /* session 3's form */
static void pkey_targets(PKey *k) {
    k->ncolor = (uint8_t)RN.ncol; k->samples = 1;
    for (int i = 0; i < RN.ncol; i++) if (RN.col[i].tex && RN.col[i].tex->vk) { VTex *vt = RN.col[i].tex->vk; int ex, dec; VkFormat f = vt->fmt; if ((RN.col[i].view.set & 0x84) == 0x84 && RN.col[i].view.format) { VkFormat f2 = tex_vkfmt(RN.col[i].view.format, &ex, &dec); if (f2 && !ex && !dec) f = f2; } k->cfmt[i] = (int32_t)f; k->samples = (uint8_t)vt->samples; }
    if (RN.depth.tex && RN.depth.tex->vk) { VTex *vt = RN.depth.tex->vk; k->dfmt = (int32_t)vt->fmt; k->samples = (uint8_t)vt->samples; }
}
#endif
/* ClearDepthStencil with a stencil mask that is not all bits: Vulkan's clears have no mask, so one triangle over the
 * rectangle replaces the masked bits (no colour, no depth). The pass is active. */
static void stencil_clear_masked(uint32_t mask, uint32_t value, int sx, int sy, int sw, int sh) {
    static VStage *vs;
    PKey k;
    if (!vs) {
        vs = calloc(1, sizeof *vs);
        vs->id = ++g_vstage_ids; vs->ok = 1; vs->stage = -1;
        vs->mod = module_from_glsl(0, "#version 460\nvoid main() { gl_Position = vec4(vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2) * 2.0 - 1.0, 0.0, 1.0); }\n", "internal stencil clear", &g_spv_unused);
        if (!vs->mod) vkd_fail("the internal stencil-clear vertex shader does not compile");
        vs->next = g_vstage[0]; g_vstage[0] = vs;
    }
    memset(&k, 0, sizeof k);
    k.vs = vs->id; k.sample_mask = 0xffffffffu; k.topo_class = 2; k.poly = 2; k.logic = 3;
    pkey_targets(&k);
    Pipe *p = pipe_get(&k, vs, NULL);
    VkViewport vp = {0, 0, (float)R.pass_w, (float)R.pass_h, 0, 1};
    VkRect2D sc = {{sx, sy}, {(uint32_t)sw, (uint32_t)sh}};
    float zero4[4] = {0, 0, 0, 0};
    vkCmdBindPipeline(R.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->p);
    if (D.has_eds3) {                              /* session 4: what the key held (no colour written, no blending, fill, every sample) is dynamic state now */
        VkBool32 en[8] = {0};
        VkColorBlendEquationEXT eq[8];
        VkColorComponentFlags wm[8] = {0};
        VkSampleMask all = 0xffffffffu;
        uint32_t n = V.props.limits.maxColorAttachments < 8 ? V.props.limits.maxColorAttachments : 8;
        for (int i = 0; i < 8; i++) { eq[i].srcColorBlendFactor = eq[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; eq[i].dstColorBlendFactor = eq[i].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO; eq[i].colorBlendOp = eq[i].alphaBlendOp = VK_BLEND_OP_ADD; }
        vkCmdSetColorBlendEnableEXT(R.cmd, 0, n, en); vkCmdSetColorBlendEquationEXT(R.cmd, 0, n, eq); vkCmdSetColorWriteMaskEXT(R.cmd, 0, n, wm);
        vkCmdSetPolygonModeEXT(R.cmd, VK_POLYGON_MODE_FILL); vkCmdSetAlphaToCoverageEnableEXT(R.cmd, VK_FALSE); vkCmdSetSampleMaskEXT(R.cmd, (VkSampleCountFlagBits)(k.samples ? k.samples : 1), &all);
        if (D.f2.features.depthClamp) vkCmdSetDepthClampEnableEXT(R.cmd, VK_FALSE);
        R.dyn3_dirty = 1;
    }
    vkCmdSetViewport(R.cmd, 0, 1, &vp); vkCmdSetScissor(R.cmd, 0, 1, &sc); vkCmdSetLineWidth(R.cmd, 1.0f); vkCmdSetDepthBias(R.cmd, 0, 0, 0); vkCmdSetBlendConstants(R.cmd, zero4);
    vkCmdSetStencilCompareMask(R.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff); vkCmdSetStencilWriteMask(R.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, mask); vkCmdSetStencilReference(R.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, value);
    vkCmdSetCullMode(R.cmd, VK_CULL_MODE_NONE); vkCmdSetFrontFace(R.cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE); vkCmdSetPrimitiveTopology(R.cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(R.cmd, VK_FALSE); vkCmdSetDepthWriteEnable(R.cmd, VK_FALSE); vkCmdSetDepthCompareOp(R.cmd, VK_COMPARE_OP_ALWAYS); vkCmdSetStencilTestEnable(R.cmd, VK_TRUE);
    vkCmdSetStencilOp(R.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS);
    vkCmdSetDepthBiasEnable(R.cmd, VK_FALSE); vkCmdSetPrimitiveRestartEnable(R.cmd, VK_FALSE); vkCmdSetRasterizerDiscardEnable(R.cmd, VK_FALSE);
    if (D.has_vids)                                /* without it the pipeline has no vertex input (layout number 0 / an all-zero layout in the key) */
    vkCmdSetVertexInputEXT(R.cmd, 0, NULL, 0, NULL);
    vkCmdDraw(R.cmd, 3, 1, 0, 0);
    R.pipe_bound = NULL; R.dyn_dirty = 1; dsh_reset();
}

/* ---------------------------------------------------------------- copies */
/* PR #31. The layout of the texels of a copy between a texture and the game's memory (region r: x, y, z, w, h, d). In the
 * game's memory a row of blocks starts every `pitch` bytes (the copy row stride, uncompressed formats; else rows are tight)
 * and a layer / slice every `ipitch` bytes (the copy image stride, only with a row stride; else tight). Vulkan's copy is
 * always given the texels PACKED TIGHT (bufferRowLength = bufferImageHeight = 0, always valid): when the game's strides are
 * not tight the rows are moved between that and the game's memory on the CPU, one row at a time, in order (a row stride
 * under the row's size makes the rows overlap, as the console's copy engine would presumably write them: not verified).
 * Before, the strides went into the copy (bufferRowLength = row stride / bytes per texel, bufferImageHeight = image stride /
 * row stride) and the buffer was sized from them. A 1024 x 1024 RGBA8 read-back with the strides of an earlier 320 x 360
 * copy still set (row stride 1280, image stride 460800) gave bufferRowLength 320, under the width (invalid in Vulkan), and
 * a buffer of 460800 bytes for a copy of about 4 MB: the read-back wrote past its buffer, and NVIDIA lost the device at the
 * next submission ("VK_ERROR_DEVICE_LOST", 2026-10-15, RTX 4060 Laptop). PR #14's per-command-buffer strides removed that
 * trigger; this removes the overrun for any stride. It also stops a padded read-back from writing the buffer's bytes into
 * the game's memory between the rows and after the last one, and a padded upload from reading whole padded images. */
typedef struct { uint64_t rowb, nrows, pitch, ipitch, size, span; int nz, direct; } CopyLayout;
static void copy_layout(const VTex *vt, const int *r, int64_t row_stride, int64_t image_stride, int nz, CopyLayout *L) {
    L->nz = nz > 0 ? nz : 1;
    L->rowb = ((uint64_t)(r[3] > 0 ? r[3] : 0) + vt->bw - 1) / vt->bw * vt->bpb; L->nrows = ((uint64_t)(r[4] > 0 ? r[4] : 0) + vt->bh - 1) / vt->bh;
    L->pitch = row_stride > 0 && vt->bw == 1 && vt->bpb ? (uint64_t)row_stride / vt->bpb * vt->bpb : L->rowb;      /* as GL_PACK_ROW_LENGTH = stride / bytes per texel */
    L->ipitch = image_stride > 0 && row_stride > 0 && vt->bw == 1 ? (uint64_t)image_stride / (uint64_t)row_stride * L->pitch : L->pitch * L->nrows;
    L->size = L->rowb * L->nrows * (uint64_t)L->nz;      /* the packed texels: what the Vulkan copy reads or writes */
    L->span = L->nrows ? (uint64_t)(L->nz - 1) * L->ipitch + (L->nrows - 1) * L->pitch + L->rowb : 0;      /* the bytes of the game's memory the region covers */
    L->direct = L->pitch == L->rowb && (L->nz == 1 || L->ipitch == L->rowb * L->nrows);
    if (vt->bw == 1 && row_stride > 0 && (L->pitch < L->rowb || (L->nz > 1 && image_stride > 0 && L->ipitch < L->pitch * L->nrows))) {      /* the image stride counts only with more than one slice */
        static int n;
        if (n++ < 10) printf("nvn_vk: a copy of a %d x %d x %d region (block size %d bytes) with row stride %lld and image stride %lld: smaller than the region; packed copy, laid out at those strides (before: an invalid copy that went past its buffer)\n",
                             r[3], r[4], L->nz, vt->bpb, (long long)row_stride, (long long)image_stride);
    } else if (!L->direct && L->size) {
        static int n;
        if (n++ < 3) printf("nvn_vk: a copy of a %d x %d x %d region (block size %d bytes) with padded strides (row %lld, image %lld): the rows are moved on the CPU, the Vulkan copy is packed\n",
                            r[3], r[4], L->nz, vt->bpb, (long long)row_stride, (long long)image_stride);
    }
}
/* CopyBufferToTexture and WriteTexels: texels from memory into a region of one level. The image is not synchronised
 * with the texture's own memory first (the OpenGL path does not either). */
static void write_region(Tex *t, const View *vp, const int *r, const void *data, int64_t row_stride, int64_t image_stride) {
    e035_note(t, "write_region (copy into)", r[0], r[1], r[3], r[4]);
    View v;
    memset(&v, 0, sizeof v);
    if (vp) v = *vp;
    /* E081 (2026-12-21): a copy into PART of a texture (one level, one layer or a sub-rectangle) that was never uploaded:
     * the texels the copy does not cover are the game's own (file data in guest memory), but gpu_written below stops
     * every later upload, so they stayed whatever the new image held (garbled posters / signs after other levels). Load
     * the texture from guest memory first, then copy the region over it. */
    int partial = r[0] != 0 || r[1] != 0 || r[3] < (int)t->b.width || r[4] < (int)t->b.height || nvn_front_tex_levels(t) > 1 || nvn_front_tex_layers(t) > 1;
    int presync = partial && !t->uploaded && !t->gpu_written && t->mem;
    if (presync) { static volatile LONG nl; if (InterlockedIncrement(&nl) <= 20) printf("splat_wrsync: E081: copy of %dx%d at %d,%d into %dx%d format 0x%x levels %d (never uploaded): loaded from guest memory first%c", r[3], r[4], r[0], r[1], t->b.width, t->b.height, t->b.format, nvn_front_tex_levels(t), 10); }
    VTex *vt = vt_get2(t, presync);
    if (vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT || vt->decode || vt->expand) { nvn_vk_missing("CopyBufferToTexture / WriteTexels into a depth, ASTC-decoded or 3-component texture"); return; }
    int level = (v.set & 0x81) == 0x81 ? v.lvl0 : 0, layer = (v.set & 0x82) == 0x82 ? v.lay0 : 0, depth = r[5] > 0 ? r[5] : 1;
    if (t->b.target != 2 && t->b.target != 4 && t->b.target != 9 && t->b.target != 8) layer = 0; else if (t->b.target != 2) layer += r[2];
    /* the texels go into the stream ring packed tight (see copy_layout); only the slices the copy takes (one layer) */
    CopyLayout L;
    copy_layout(vt, r, row_stride, image_stride, vt->is3d ? depth : 1, &L);
    if (!L.size) { gw_note(t, "write_region (empty region)"); t->gpu_written = 1; t->uploaded = 1; return; }      /* an empty region: no zero-extent copy is recorded (invalid in Vulkan); the texture's flags as before */
    uint64_t off = ring_raw(L.direct ? data : NULL, L.size);      /* may submit what was recorded so far */
    if (!L.direct) {                               /* strides not tight: the rows are packed straight into the ring (no temporary) */
        uint8_t *dst = (uint8_t *)R.ring_mem.map + off;
        for (int z = 0; z < L.nz; z++) for (uint64_t y = 0; y < L.nrows; y++) memcpy(dst + (z * L.nrows + y) * L.rowb, (const uint8_t *)data + z * L.ipitch + y * L.pitch, (size_t)L.rowb);
    }
    up_push(vt->rs ? UPQ_RS : UPQ_COPY, vt, level, layer, r[3], r[4], depth, off, 0);      /* OVERLAP 2d: the copy waits in the upload queue */
    { UpQ *u = &g_upq[g_upq_n - 1]; u->ox = r[0]; u->oy = r[1]; u->oz = r[2]; }
    if (!g_up_defer) up_flush();      /* (the capture walk holds g_up_defer) */
    gw_note(t, "write_region (CopyBufferToTexture / WriteTexels)"); t->gpu_written = 1; t->uploaded = 1;
}
static void copy_buf_tex_(const Cmd *m) {
    Tex *t = P(m->a[1]);
    View v;
    int r[6];
    if (!nvn_front_tex_alive(t) || !m->a[0]) return;
    memcpy(&v, BLOB(m), sizeof v); memcpy(r, BLOB(m) + 24, 24);
    if (splat_passlog_on() && (splat_passlog_full() || (g_szf_w && t->b.width == g_szf_w && t->b.height == g_szf_h)))      /* E037 */
        printf("splat_copy: draws so far %lld: buffer %llx -> texture %dx%d f0x%x mem %p layers %d region %d,%d,%d %dx%dx%d\n", (long long)R.frame_draws, (unsigned long long)m->a[0],
               t->b.width, t->b.height, t->b.format, (void *)t->mem, nvn_front_tex_layers(t), r[0], r[1], r[2], r[3], r[4], r[5]);
    if (m->size >= 56) {      /* E035 (SPLAT_WTLOG): the source again at replay: changed since the game recorded the copy? */
        uint64_t h0; memcpy(&h0, BLOB(m) + 48, 8);
        if (h0) {
            size_t n = (size_t)(m->a[5] ? (int64_t)m->a[5] : (int64_t)r[3] * 16) * (size_t)(r[4] > 0 ? r[4] : 1); if (n > (4u << 20)) n = 4u << 20;
            uint64_t hh = 1469598103934665603ull; const uint8_t *src = P(m->a[0]); for (size_t i = 0; i < n; i++) hh = (hh ^ src[i]) * 1099511628211ull;
            static volatile LONG nl; if (InterlockedIncrement(&nl) <= 300)
                printf("splat_cbt: replay copy into %dx%d region %d,%d %dx%d: source %s since record%c", t->b.width, t->b.height, r[0], r[1], r[3], r[4], hh == h0 ? "unchanged" : "CHANGED", 10);
        }
    }
    write_region(t, &v, r, P(m->a[0]), (int64_t)m->a[5], (int64_t)m->a[6]);     /* PR #14 (xtlg511): the strides of its own command buffer (nvn_gl.c cmd_copy_buf_tex) */
}
static void copy_buf_tex(const Cmd *m) { OV_BEGIN(); copy_buf_tex_(m); OV_END(OVK_COPYBT); }
static void vk_write_texels(void *arg) {
    WriteJob *j = arg;
    if (V.alive && j->tex && !j->tex->dead) write_region(j->tex, j->has_view ? &j->view : NULL, j->region, j->data, j->row_stride, 0);
}
/* Splat2nRecomp 2026-11-28, E026 (every shadow far too dark): the game renders its SH ambient (IrradianceMap::drawCubeMapToSH2)
 * into eight 8x8 RGBA32F LINEAR textures and reads them on the CPU through nvnMemoryPoolMap + offset (0x710011a658), after
 * its fence wait. On NVN the pool is coherent; we render into VkImages, so the CPU read zeros -> zero ambient in the
 * environment UBO every lit shader uses. Now every LINEAR colour target (NVN texture flags 0x10 LINEAR / 0x40 LINEAR_RENDER_TARGET: pitch
 * layout the CPU can read) is copied into a host buffer at the end of each pass that drew into it, and those bytes go to its guest memory (rows at
 * its stride) when the command buffer's fence has signalled: the game's fence wait (vk_sync_wait) or the slot's reuse,
 * like the counter reports. Block-linear targets are not touched. SPLAT_RTWB=0: off (the old behaviour). */
#define WB_MAX 1024                                 /* E059: was 64; the Octo Expansion train draws 65+ CPU-read 128x128 masks in one frame (the 65th was dropped -> its object read garbage) */
typedef struct { Tex *t; VkBuffer buf; VMem mem; CopyLayout L; int bl; uint8_t *out; int w, h, fmt; } WbEv;   /* out, w, h, fmt: kept at record (E059: the game may finalize the texture before the fence; its pool memory stays) */
/* E059 (2026-12-09): the Octo Expansion train reads a GPU-drawn 128x128 R8 BLOCK-LINEAR target on the CPU (FUN_7100112a60, marching
 * squares over it): our stale guest memory gave a noise field -> 15000 outline pieces -> its record pool overflowed -> crash. Small
 * block-linear colour targets (2D, one level, <= 64 KB) are now written back too, re-tiled into the NVN layout (tex_swizzle_level).
 * SPLAT_RTWB_BL=0: off. */
static int wb_bl_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("SPLAT_RTWB_BL"); on = e && *e == '1'; } return on; }   /* off by default (not needed for E059) */
static int wb_copy_on(void) { static int on = -1; if (on < 0) { const char *e = getenv("SPLAT_RTWB_COPY"); on = e && *e == '1'; } return on; }   /* copy destinations: off by default */
static LONG64 g_wb_bl_n, g_wb_dead;
/* E059 (2026-12-09): a CPU read of a render target whose GPU result is still on its way. The Octo Expansion train draws 128x128
 * R8 LINEAR masks and reads them on the CPU (FUN_7100112a60) before our write-back has landed (it lands at a fence wait of the
 * game or at the slot's reuse): stale memory -> noise -> its outline pool overflowed -> crash. While a write-back is pending, the
 * target's whole pages are made inaccessible; a game thread touching them waits for the GPU (as nvnQueueFinish), the
 * collection opens the pages and writes the result, and the access continues. The render thread itself only opens them.
 * SPLAT_RTWB_GUARD=0: off. */
static void vk_finish(void *arg);
void nvn_render_run(void (*fn)(void *), void *arg);
#define WBG_MAX 256
static SRWLOCK g_wbg_lock = SRWLOCK_INIT;
static struct { uintptr_t lo, hi; DWORD old; int si; } g_wbg[WBG_MAX];
static int g_wbg_on = -1; static DWORD g_wbg_render_tid;
static uintptr_t g_wbg_span_lo = ~(uintptr_t)0, g_wbg_span_hi;
static volatile LONG64 g_wbg_waits, g_wbg_render_opens, g_wbg_guards, g_wbg_full;
static void wbg_open_locked(int i) { DWORD o; VirtualProtect((void *)g_wbg[i].lo, g_wbg[i].hi - g_wbg[i].lo, g_wbg[i].old, &o); g_wbg[i].lo = g_wbg[i].hi = 0; }
static LONG CALLBACK wbg_veh(EXCEPTION_POINTERS *x) {
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || x->ExceptionRecord->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = (uintptr_t)x->ExceptionRecord->ExceptionInformation[1];
    if (a < g_wbg_span_lo || a >= g_wbg_span_hi) return EXCEPTION_CONTINUE_SEARCH;
    int found = 0;
    AcquireSRWLockExclusive(&g_wbg_lock);
    for (int i = 0; i < WBG_MAX; i++) if (g_wbg[i].hi && a >= g_wbg[i].lo && a < g_wbg[i].hi) {
        found = 1;
        if (GetCurrentThreadId() == g_wbg_render_tid || (g_rec_tid && GetCurrentThreadId() == g_rec_tid)) { wbg_open_locked(i); g_wbg_render_opens++; }      /* (MTREC: the record thread is the render side too) */
        break;
    }
    ReleaseSRWLockExclusive(&g_wbg_lock);
    if (found && GetCurrentThreadId() != g_wbg_render_tid && !(g_rec_tid && GetCurrentThreadId() == g_rec_tid)) {
        LONG64 n = InterlockedIncrement64(&g_wbg_waits);
        if (n <= 4) { printf("nvn_vk_rtwb: a game thread touched a render target whose GPU result is pending (%llx): waiting for the GPU (wait %lld)\n", (unsigned long long)a, (long long)n); fflush(stdout); }
        nvn_render_run(vk_finish, NULL);           /* every slot collected: the pages are open and hold the result */
        AcquireSRWLockExclusive(&g_wbg_lock);       /* still closed (its slot was not collected): open it with what is there */
        for (int i = 0; i < WBG_MAX; i++) if (g_wbg[i].hi && a >= g_wbg[i].lo && a < g_wbg[i].hi) { wbg_open_locked(i); break; }
        ReleaseSRWLockExclusive(&g_wbg_lock);
    }
    if (found) return EXCEPTION_CONTINUE_EXECUTION;
    MEMORY_BASIC_INFORMATION mi;                    /* opened by the collection between the fault and here */
    if (VirtualQuery((void *)a, &mi, sizeof mi) && mi.State == MEM_COMMIT && (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}
static int g_ov_wbguard;      /* OVERLAP 5 (SPLAT_OVERLAP=3): write-back pages guarded from the capture on; pages rounded OUT inside the texture's storage */
static int g_wbg_out;         /* E079 2026-12-20, SPLAT_RTWB_GUARD=2: every page the result touches (a 1 KB SH target is inside one page: mode 1 guarded nothing) */
static void wbg_range(const uint8_t *p, uint64_t n, uint64_t limit, uintptr_t *lo, uintptr_t *hi) {
    if (g_wbg_out) { *lo = (uintptr_t)p & ~(uintptr_t)4095; *hi = ((uintptr_t)p + n + 4095) & ~(uintptr_t)4095; return; }
    *lo = ((uintptr_t)p + 4095) & ~(uintptr_t)4095; *hi = ((uintptr_t)p + n) & ~(uintptr_t)4095;
    if (g_ov_wbguard && !((uintptr_t)p & 4095)) { uintptr_t h2 = ((uintptr_t)p + n + 4095) & ~(uintptr_t)4095; if (h2 <= (uintptr_t)p + limit) *hi = h2; }
}
static void wbg_guard(uint8_t *p, uint64_t n, int si, uint64_t limit) {     /* render thread, at wb_record (and the capture walk, OVERLAP 3) */
    if (g_wbg_on < 0) {
        /* E079 2026-12-20: ON by default, mode 2. The game reads its SH ambient (E026, 8x8 RGBA32F linear targets, 1 KB each) on
         * the CPU; read before our write-back landed, a bad SH lights the env cube maps, which feed the next SH: the area stays
         * tinted (blue hub / yellow mission). Mode 2 guards every page a result touches, so such a read waits for the GPU
         * (TentakeelOutpost replay, SPLAT_SYNC_LAG=7: tinted 3 of 7 without, 0 of 5 with; 2-3 waits per run). 0 = off, 1 = old. */
        const char *e = getenv("SPLAT_RTWB_GUARD"); g_wbg_on = !(e && *e == '0');
        g_wbg_out = !(e && *e == '1');
        if (g_wbg_on) AddVectoredExceptionHandler(1, wbg_veh);
        g_wbg_render_tid = GetCurrentThreadId();
    }
    if (!g_wbg_on || !p) return;
    uintptr_t lo, hi; wbg_range(p, n, limit, &lo, &hi);
    if (hi <= lo) return;
    AcquireSRWLockExclusive(&g_wbg_lock);
    int free_i = -1, i;
    for (i = 0; i < WBG_MAX; i++) { if (g_wbg[i].hi && g_wbg[i].lo == lo && g_wbg[i].hi == hi) break; if (!g_wbg[i].hi && free_i < 0) free_i = i; }
    if (i < WBG_MAX) g_wbg[i].si = si;              /* already closed for an older result: the newest one opens it */
    else if (free_i >= 0) {
        DWORD old;
        if (VirtualProtect((void *)lo, hi - lo, PAGE_NOACCESS, &old)) {
            g_wbg[free_i].lo = lo; g_wbg[free_i].hi = hi; g_wbg[free_i].old = old; g_wbg[free_i].si = si; g_wbg_guards++;
            if (lo < g_wbg_span_lo) g_wbg_span_lo = lo;
            if (hi > g_wbg_span_hi) g_wbg_span_hi = hi;
        }
    } else g_wbg_full++;
    ReleaseSRWLockExclusive(&g_wbg_lock);
}
static void wbg_release(int si, const uint8_t *p, uint64_t n, uint64_t limit) {   /* render thread, at collection: open the pages of this result */
    if (g_wbg_on <= 0 || !p) return;
    uintptr_t lo, hi; wbg_range(p, n, limit, &lo, &hi);
    AcquireSRWLockExclusive(&g_wbg_lock);
    for (int i = 0; i < WBG_MAX; i++) if (g_wbg[i].hi && g_wbg[i].lo == lo && g_wbg[i].hi == hi) { if (g_wbg[i].si == si) wbg_open_locked(i); break; }
    ReleaseSRWLockExclusive(&g_wbg_lock);
}
static struct { int n; WbEv ev[WB_MAX]; } g_wb[NSLOT];
/* 2026-12-16 step 5 diagnostic (SPLAT_WBLOG): does the GAME change a write-back target's memory between our collections? */
#define WBD_N 64
static struct { uint8_t *out; uint64_t n, h; float f[4]; } g_wbd[WBD_N]; static LONG64 g_wbd_same, g_wbd_changed;
static uint64_t wbd_hash(const uint8_t *p, uint64_t n) { uint64_t h = 0xcbf29ce484222325ULL; for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ULL; return h; }
static void wbd_check(void) {
    for (int i = 0; i < WBD_N; i++) if (g_wbd[i].out) {
        uint64_t h = wbd_hash(g_wbd[i].out, g_wbd[i].n);
        if (h == g_wbd[i].h) g_wbd_same++;
        else { const float *f = (const float *)g_wbd[i].out; if (g_wbd_changed++ < 12) printf("splat_wbd: frame %lld: target memory %p (%llu bytes) CHANGED by the game since our write-back: was %g %g %g %g now %g %g %g %g%c", (long long)g_cur_frame, (void *)g_wbd[i].out, (unsigned long long)g_wbd[i].n, g_wbd[i].f[0], g_wbd[i].f[1], g_wbd[i].f[2], g_wbd[i].f[3], f[0], f[1], f[2], f[3], 10); g_wbd[i].h = h; }
    }
    static LONG64 nc; if (++nc % 600 == 0) printf("splat_wbd: frame %lld: target memory unchanged %lld, changed by the game %lld%c", (long long)g_cur_frame, (long long)g_wbd_same, (long long)g_wbd_changed, 10);
}
static void wb_record(void) {
    int n = g_wb_ntgt; g_wb_ntgt = 0;
    int any = 0;
    for (int i = 0; i < n; i++) {
        Tex *t = g_wb_tgt[i];
        if (!nvn_front_tex_alive(t) || !t->mem) continue;
        VTex *vt = vt_get(t);
        int si = R.cur;
        if (g_wb[si].n >= WB_MAX) { static int nfull; if (nfull++ < 3) { printf("nvn_vk_rtwb: frame %lld: MORE THAN %d write-backs in one command buffer: %dx%d format 0x%x left stale (E059)\n", (long long)g_cur_frame, WB_MAX, t->b.width, t->b.height, t->b.format); fflush(stdout); } }
        if (vt->rs || vt->decode || vt->expand || vt->samples > 1 || vt->is3d || vt->bw != 1 || g_wb[si].n >= WB_MAX) { g_wb_skip++; continue; }
        WbEv *e = &g_wb[si].ev[g_wb[si].n];
        int r[6] = {0, 0, 0, (int)vt->w, (int)vt->h, 1};
        e->bl = !(t->b.flags & 0x50);
        copy_layout(vt, r, e->bl ? (int64_t)vt->w * (tex_format(t->b.format) ? tex_format(t->b.format)->bpb : 4) : t->b.stride, 0, 1, &e->L);     /* block-linear: tight rows, re-tiled at collection */
        if (!e->L.size || e->L.span > t->storage) { g_wb_skip++; continue; }
        e->buf = vbuf_new(e->L.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &e->mem); e->t = t; e->out = t->mem; e->w = t->b.width; e->h = t->b.height; e->fmt = t->b.format;
        if (!e->bl && e->L.span <= (256u << 10)) wbg_guard(e->out, e->L.span, si, t->storage);      /* E059: CPU reads wait for this result */
        VkImageLayout was = vt->layout;
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c; memset(&c, 0, sizeof c);
        c.imageSubresource.aspectMask = vt->aspect; c.imageSubresource.layerCount = 1;
        c.imageExtent.width = (uint32_t)vt->w; c.imageExtent.height = (uint32_t)vt->h; c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, e->buf, 1, &c);
        if (was != VK_IMAGE_LAYOUT_UNDEFINED) vt_layout(vt, was);
        g_wb[si].n++; any = 1;
    }
    if (any) g_wb_split = 1;
    if (any) {                                     /* the copies are visible to the host once the fence has signalled */
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
}
static void wb_collect_slot(int si) {             /* the fence of slot si has signalled */
    for (int k = 0; k < g_wb[si].n; k++) {
        WbEv *e = &g_wb[si].ev[k];
        Tex *t = e->t; const CopyLayout *L = &e->L;
        int alive = nvn_front_tex_alive(t);
        if (!alive && !e->bl && e->out && g_wb_dead++ < 4) { printf("nvn_vk_rtwb: frame %lld: linear target %dx%d format 0x%x was finalized before its fence: result written to its pool memory %p anyway\n", (long long)g_cur_frame, e->w, e->h, e->fmt, (void *)e->out); fflush(stdout); }   /* E059 */
        if ((alive && t->mem) || (!e->bl && e->out)) {
            const uint8_t *src = (const uint8_t *)e->mem.map; uint8_t *out = e->out ? e->out : t->mem;
            if (!e->bl) wbg_release(si, out, L->span, e->t ? e->t->storage : 0);
            if (e->bl && alive) {                                 /* E059: tight rows -> the texture's GOB layout */
                TexLayout TL;
                if (tex_layout(&TL, t->b.target, t->b.format, t->b.width, t->b.height, t->b.depth, t->b.levels, t->b.flags & ~0x50, 0,
                               t->b.has_layout && t->b.layout[0] <= 4 ? t->b.layout[0] : -1) == 0 && TL.lvl_offset[0] + TL.lvl_size[0] <= t->storage) {
                    tex_swizzle_level(&TL, 0, src, out + TL.lvl_offset[0]);
                    if (g_wb_bl_n++ < 4) { printf("nvn_vk_rtwb: frame %lld: block-linear target %dx%d format 0x%x re-tiled into its guest memory (%llu bytes)\n",
                                                  (long long)g_cur_frame, t->b.width, t->b.height, t->b.format, (unsigned long long)TL.lvl_size[0]); fflush(stdout); }
                }
            }
            else if (e->bl) { }
            else if (L->direct) memcpy(out, src, (size_t)L->size);
            else for (uint64_t y = 0; y < L->nrows; y++) memcpy(out + y * L->pitch, src + y * L->rowb, (size_t)L->rowb);
            g_wb_n++; g_wb_bytes += (LONG64)L->size;
            { static int wl = -1; if (wl < 0) wl = getenv("SPLAT_WBLOG") ? atoi(getenv("SPLAT_WBLOG")) : 0;      /* 2026-12-16 step 5: which guest memory each write-back lands in, per frame */
              if (wl > 0 && L->size <= 65536) { int k2 = -1; for (int q = 0; q < WBD_N; q++) { if (g_wbd[q].out == out) { k2 = q; break; } if (!g_wbd[q].out && k2 < 0) k2 = q; }
                  if (k2 >= 0) { g_wbd[k2].out = out; g_wbd[k2].n = L->size; g_wbd[k2].h = wbd_hash(out, L->size); memcpy(g_wbd[k2].f, out, 16); } }
              if (wl > 0) { static LONG64 nwl; if (nwl++ < wl) printf("splat_wblog: collected frame %lld slot %d serial %llu out %p %dx%d fmt 0x%x bytes %llu first %08x%c", (long long)g_cur_frame, si, (unsigned long long)R.slot[si].serial, (void *)out, e->w, e->h, e->fmt, (unsigned long long)L->size, *(const uint32_t *)src, 10); } }
            static int nlog;
            if (nlog < 6) { nlog++; printf("nvn_vk_rtwb: frame %lld: linear target %dx%d format 0x%x stride %lld written back to its guest memory (%llu bytes; first word %08x)\n",
                                       (long long)g_cur_frame, e->w, e->h, e->fmt, (long long)(alive ? t->b.stride : 0), (unsigned long long)L->size, *(const uint32_t *)src); fflush(stdout); }
        }
        vkDestroyBuffer(V.device, e->buf, NULL); vmem_free(e->mem);
    }
    g_wb[si].n = 0;
}
/* Session 5. CopyTextureToBuffer, ReadTexels, the movie maker's present: a region of one level to host memory, as the
 * OpenGL path's glGetTextureSubImage (tight rows, or the given row / image strides). Synchronous: the command buffer is
 * submitted and waited for (these calls are rare: album, replays, screenshots). Returns the bytes written, 0 when it stopped. */
static size_t read_region(Tex *t, const View *vp, const int *r, void *out, int64_t row_stride, int64_t image_stride) {
    VTex *vt = vt_get(t);
    if (vt->decode || vt->expand || vt->samples > 1) { nvn_vk_missing("ReadTexels / CopyTextureToBuffer of an ASTC-decoded, 3-component or multisample texture"); return 0; }
    if (vt->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) { nvn_vk_missing("ReadTexels / CopyTextureToBuffer of a combined depth-stencil texture"); return 0; }
    int level = vp && (vp->set & 0x81) == 0x81 ? vp->lvl0 : 0, layer = vp && (vp->set & 0x82) == 0x82 ? vp->lay0 : 0, depth = r[5] > 0 ? r[5] : 1;
    CopyLayout L;                                  /* PR #31: the copy lands packed; its rows are laid out at the game's strides below */
    copy_layout(vt, r, row_stride, image_stride, depth, &L);
    uint64_t size = L.size;
    if (!size) return 0;
    VMem mem;
    VkBuffer buf = vbuf_new(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &mem);
    VkBufferImageCopy c;
    pass_end(); cmd_begin();
    VkImageLayout was = vt->layout;
    vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = vt->aspect; c.imageSubresource.mipLevel = (uint32_t)level; c.imageSubresource.baseArrayLayer = vt->is3d ? 0 : (uint32_t)(layer + r[2]); c.imageSubresource.layerCount = vt->is3d ? 1 : (uint32_t)depth;
    c.imageOffset.x = r[0]; c.imageOffset.y = r[1]; c.imageOffset.z = vt->is3d ? r[2] : 0;
    c.imageExtent.width = (uint32_t)r[3]; c.imageExtent.height = (uint32_t)r[4]; c.imageExtent.depth = (uint32_t)(vt->is3d ? depth : 1);
    if (vt->rs) {                                  /* track O: the game reads ITS rectangle: the image's part of it is blitted up to a temporary image of that size */
        int lw = lvl_(vt->w, level), lh = lvl_(vt->h, level);
        VkImageBlit b;
        if (r[3] <= 0 || r[4] <= 0 || !fmt_supported(vt->fmt, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            nvn_vk_missing("resolution scale: ReadTexels / CopyTextureToBuffer of a scaled texture whose format cannot be blitted");
            if (was != VK_IMAGE_LAYOUT_UNDEFINED) vt_layout(vt, was);
            vkDestroyBuffer(V.device, buf, NULL); vmem_free(mem);
            return 0;
        }
        VTex *tmp = rs_temp(vt, r[3], r[4]);
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = vt->aspect; b.srcSubresource.mipLevel = (uint32_t)level; b.srcSubresource.baseArrayLayer = (uint32_t)(layer + r[2]); b.srcSubresource.layerCount = 1;
        b.dstSubresource.aspectMask = vt->aspect; b.dstSubresource.layerCount = 1;
        b.srcOffsets[0].x = rs_edge(r[0], vt->sx, lw); b.srcOffsets[0].y = rs_edge(r[1], vt->sy, lh); b.srcOffsets[1].x = rs_edge(r[0] + r[3], vt->sx, lw); b.srcOffsets[1].y = rs_edge(r[1] + r[4], vt->sy, lh); b.srcOffsets[1].z = 1;
        if (b.srcOffsets[1].x <= b.srcOffsets[0].x) b.srcOffsets[1].x = b.srcOffsets[0].x + 1; if (b.srcOffsets[1].y <= b.srcOffsets[0].y) b.srcOffsets[1].y = b.srcOffsets[0].y + 1;
        if (b.srcOffsets[1].x > lw) { b.srcOffsets[0].x = lw - 1; b.srcOffsets[1].x = lw; } if (b.srcOffsets[1].y > lh) { b.srcOffsets[0].y = lh - 1; b.srcOffsets[1].y = lh; }
        b.dstOffsets[1].x = r[3]; b.dstOffsets[1].y = r[4]; b.dstOffsets[1].z = 1;
        vt_layout(tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tmp->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, rs_filter(vt));
        vt_layout(tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        c.imageSubresource.mipLevel = 0; c.imageSubresource.baseArrayLayer = 0; c.imageSubresource.layerCount = 1; c.imageOffset.x = c.imageOffset.y = c.imageOffset.z = 0;
        vkCmdCopyImageToBuffer(R.cmd, tmp->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
        g_rs_down++;
    } else {
        CKPT_OP("read back of a texture (image, w, h, layers)", vt->img, c.imageExtent.width, c.imageExtent.height, depth);
        vkCmdCopyImageToBuffer(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
    }
    if (was != VK_IMAGE_LAYOUT_UNDEFINED) vt_layout(vt, was);
    cmd_wait_all();
    if (L.direct) memcpy(out, mem.map, (size_t)size);
    else for (int z = 0; z < L.nz; z++) for (uint64_t y = 0; y < L.nrows; y++) memcpy((uint8_t *)out + z * L.ipitch + y * L.pitch, (const uint8_t *)mem.map + (z * L.nrows + y) * L.rowb, (size_t)L.rowb);      /* only the texel rows: the gaps between them stay the game's */
    vkDestroyBuffer(V.device, buf, NULL); vmem_free(mem);
    R.readbacks++;
    return (size_t)L.span;                         /* the bytes of the game's memory written (callers test it for 0 only) */
}
static void vk_read_texels(void *arg) {
    ReadJob *j = arg;
    if (!V.alive || !j->tex || j->tex->dead) return;
    if (j->to_pool) { nvn_vk_missing("nvnTextureInvalidateTexels (rendered texels written back into the texture's pool memory)"); return; }
    CB_WHY(CBW_TEX, 0, 0); cb_sync();
    read_region(j->tex, j->has_view ? &j->view : NULL, j->region, j->out, j->row_stride, j->image_stride);
}
int album_movie_push_frame(const uint8_t *rgba, int w, int h, int stride, int bottom_up);      /* nnalbum.c, as nvn_gl.c job_present_movie */
static void vk_present_movie(void *arg) {
    PresentJob *j = arg;
    Tex *t = j->win && j->index >= 0 && j->index < j->win->count ? j->win->tex[j->index] : NULL;
    if (!V.alive || !t || t->dead || t->b.width <= 0 || t->b.height <= 0) return;
    VTex *vt = vt_get(t);
    int w = vt->rs ? t->b.width : vt->w, h = vt->rs ? t->b.height : vt->h, r[6] = {0, 0, 0, w, h, 1}, bgr = vt->fmt == VK_FORMAT_B8G8R8A8_UNORM || vt->fmt == VK_FORMAT_B8G8R8A8_SRGB;      /* track O: read_region takes the game's rectangle */
    if (vt->bpb != 4 || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { nvn_vk_missing("nvnQueuePresentTexture to the movie maker's window with a window texture that is not 8-bit RGBA"); return; }
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) return;
    if (read_region(t, NULL, r, px, 0, 0)) {
        if (bgr) for (size_t i = 0; i < (size_t)w * h; i++) { uint8_t b = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = b; }
        album_movie_push_frame(px, w, h, w * 4, 0);
    }
    free(px);
}
static void blit_tex_(Tex *s, const View *sv, const int *sr, Tex *d, const View *dv, const int *dr, int linear) {
    if (splat_passlog_on() && (splat_passlog_full() || (g_szf_w && ((d->b.width == g_szf_w && d->b.height == g_szf_h) || (s->b.width == g_szf_w && s->b.height == g_szf_h)))))      /* E037 */
        printf("splat_copy: draws so far %lld: texture %dx%d f0x%x mem %p region z %d -> texture %dx%d f0x%x mem %p layers %d region %d,%d,%d %dx%dx%d\n", (long long)R.frame_draws,
               s->b.width, s->b.height, s->b.format, (void *)s->mem, sr[2], d->b.width, d->b.height, d->b.format, (void *)d->mem, nvn_front_tex_layers(d), dr[0], dr[1], dr[2], dr[3], dr[4], dr[5]);
    VTex *vs = vt_get(s), *vd = vt_get(d);
    VkImageBlit b;
    gw_note(d, "texture-to-texture copy"); d->gpu_written = 1;
    if (vs == vd) { nvn_vk_missing("CopyTextureToTexture within one texture"); return; }
    pass_end(); cmd_begin();
    vt_layout(vs, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); vt_layout(vd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = vs->aspect; b.srcSubresource.mipLevel = sv && (sv->set & 0x81) == 0x81 ? (uint32_t)sv->lvl0 : 0; b.srcSubresource.baseArrayLayer = sv && (sv->set & 0x82) == 0x82 && !vs->is3d ? (uint32_t)sv->lay0 : 0; b.srcSubresource.layerCount = 1;
    b.dstSubresource.aspectMask = vd->aspect; b.dstSubresource.mipLevel = dv && (dv->set & 0x81) == 0x81 ? (uint32_t)dv->lvl0 : 0; b.dstSubresource.baseArrayLayer = dv && (dv->set & 0x82) == 0x82 && !vd->is3d ? (uint32_t)dv->lay0 : 0; b.dstSubresource.layerCount = 1;
    b.srcOffsets[0].x = sr[0]; b.srcOffsets[0].y = sr[1]; b.srcOffsets[1].x = sr[0] + sr[3]; b.srcOffsets[1].y = sr[1] + sr[4]; b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = dr[0]; b.dstOffsets[0].y = dr[1]; b.dstOffsets[1].x = dr[0] + dr[3]; b.dstOffsets[1].y = dr[1] + dr[4]; b.dstOffsets[1].z = 1;
    {   /* E037 (2026-11-29): the region's z is the LAYER of an array texture (as WriteTexels / the buffer copies above use it) and
         * the slice of a 3D one; it was ignored, so every copy went to layer 0. Mission 2's water ripples copy into layer 0 or 1
         * of a 64x64 2-layer RGBA16F array by frame parity: layer 1 kept garbage and the water flickered every other frame. */
        int sarr = !vs->is3d && (s->b.target == 4 || s->b.target == 8 || s->b.target == 9), darr = !vd->is3d && (d->b.target == 4 || d->b.target == 8 || d->b.target == 9);
        int sdep = sr[5] > 0 ? sr[5] : 1, ddep = dr[5] > 0 ? dr[5] : 1;
        if (sarr) b.srcSubresource.baseArrayLayer += (uint32_t)sr[2];
        if (darr) b.dstSubresource.baseArrayLayer += (uint32_t)dr[2];
        if (darr && dr[2] > 0) { static int nl; if (nl++ < 4) printf("nvn_vk: E037 copy into layer %d of a %dx%d %d-layer texture (format 0x%x)%c", dr[2], d->b.width, d->b.height, vd->layers, d->b.format, 10); }
        if (sarr && darr) b.srcSubresource.layerCount = b.dstSubresource.layerCount = (uint32_t)(sdep < ddep ? sdep : ddep);
        if (vs->is3d) { b.srcOffsets[0].z = sr[2]; b.srcOffsets[1].z = sr[2] + sdep; }
        if (vd->is3d) { b.dstOffsets[0].z = dr[2]; b.dstOffsets[1].z = dr[2] + ddep; }
        if (b.srcSubresource.baseArrayLayer + b.srcSubresource.layerCount > (uint32_t)(vs->is3d ? 1 : vs->layers) ||
            b.dstSubresource.baseArrayLayer + b.dstSubresource.layerCount > (uint32_t)(vd->is3d ? 1 : vd->layers)) { nvn_vk_missing("CopyTextureToTexture to or from a layer past the end of the texture"); return; }
    }
    int rs_sw = sr[3], rs_sh = sr[4], rs_dw = dr[3], rs_dh = dr[4];
    if (vs->rs || vd->rs) {                        /* track O: the game's rectangles on the scaled images */
        if (vs->rs) {
            int lw = lvl_(vs->w, (int)b.srcSubresource.mipLevel), lh = lvl_(vs->h, (int)b.srcSubresource.mipLevel);
            b.srcOffsets[0].x = rs_edge(sr[0], vs->sx, lw); b.srcOffsets[0].y = rs_edge(sr[1], vs->sy, lh); b.srcOffsets[1].x = rs_edge(sr[0] + sr[3], vs->sx, lw); b.srcOffsets[1].y = rs_edge(sr[1] + sr[4], vs->sy, lh);
            rs_sw = b.srcOffsets[1].x - b.srcOffsets[0].x; rs_sh = b.srcOffsets[1].y - b.srcOffsets[0].y;
        }
        if (vd->rs) {
            int lw = lvl_(vd->w, (int)b.dstSubresource.mipLevel), lh = lvl_(vd->h, (int)b.dstSubresource.mipLevel);
            b.dstOffsets[0].x = rs_edge(dr[0], vd->sx, lw); b.dstOffsets[0].y = rs_edge(dr[1], vd->sy, lh); b.dstOffsets[1].x = rs_edge(dr[0] + dr[3], vd->sx, lw); b.dstOffsets[1].y = rs_edge(dr[1] + dr[4], vd->sy, lh);
            rs_dw = b.dstOffsets[1].x - b.dstOffsets[0].x; rs_dh = b.dstOffsets[1].y - b.dstOffsets[0].y;
        }
        if (!rs_sw || !rs_sh || !rs_dw || !rs_dh) return;
        g_rs_blits++;
    }
    if (vs->aspect != vd->aspect) { nvn_vk_missing("CopyTextureToTexture between a colour and a depth format"); return; }
    if (vs->samples > 1 && vd->samples == 1 && vs->aspect == VK_IMAGE_ASPECT_COLOR_BIT && rs_sw == rs_dw && rs_sh == rs_dh) {
        VkImageResolve rv;
        memset(&rv, 0, sizeof rv);
        rv.srcSubresource = b.srcSubresource; rv.dstSubresource = b.dstSubresource; rv.srcOffset = b.srcOffsets[0]; rv.dstOffset = b.dstOffsets[0];
        rv.extent.width = (uint32_t)rs_sw; rv.extent.height = (uint32_t)rs_sh; rv.extent.depth = 1;
        CKPT_OP("resolve (destination image, w, h)", vd->img, rv.extent.width, rv.extent.height, 0);
        vkCmdResolveImage(R.cmd, vs->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vd->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rv);
        return;
    }
    if (vs->samples > 1 || vd->samples > 1) { nvn_vk_missing("a scaled or depth copy of a multisample texture"); return; }
    /* glBlitFramebuffer with FRAMEBUFFER_SRGB off copies the stored values; vkCmdBlitImage converts between an sRGB and a
     * linear format. Same class on both sides = the same values. */
    CKPT_OP("blit (destination image, x1, y1)", vd->img, b.dstOffsets[1].x, b.dstOffsets[1].y, 0);
    vkCmdBlitImage(R.cmd, vs->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vd->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, linear && vs->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}
/* E059 (2026-12-09): a texture copy's destination is written back too, like a pass's target: the Octo Expansion train copies its
 * GPU-drawn masks into textures it reads on the CPU (FUN_7100112a60); only render-pass targets were written back. Same rules:
 * LINEAR textures, or small block-linear ones (2D, one level, <= 64 KB). */
static LONG64 g_wb_copy;
static void blit_tex(Tex *s, const View *sv, const int *sr, Tex *d, const View *dv, const int *dr, int linear) {
    blit_tex_(s, sv, sr, d, dv, dr, linear);
    if (!wb_copy_on() || !V.alive || !R.cmd || R.in_pass || !d || !nvn_front_tex_alive(d) || !d->mem || !wb_on() || g_wb_ntgt >= 8 || d->b.depth > 1) return;
    if (dv && (dv->set & 0x81) == 0x81 && dv->lvl0) return;           /* level 0 only */
    int lin = (d->b.flags & 0x50) != 0;
    if (!lin && !(wb_bl_on() && d->b.target == 1 && d->b.levels == 1 && d->storage && d->storage <= (64u << 10))) return;
    if (vt_get(d)->aspect != VK_IMAGE_ASPECT_COLOR_BIT) return;
    g_wb_tgt[g_wb_ntgt++] = d;
    wb_record();
    if (g_wb_copy++ < 4) { printf("nvn_vk_rtwb: frame %lld: copy destination %dx%d format 0x%x flags 0x%x queued for write-back to its guest memory\n", (long long)g_cur_frame, d->b.width, d->b.height, d->b.format, d->b.flags); fflush(stdout); }
}
/* ---------------------------------------------------------------- replay */
/* Round 17, TEST ONLY (nvn_dt.h, SSBU_DRAWTAG=1 with SSBU_SHOT_FIGHT): the draws of the tagged game frame. "DT vk" = the
 * same line the OpenGL back end prints (command data, hashes of guest memory); "DTV" = what THIS back end bound: the hash
 * of the bytes in the Vulkan buffer at the bound offset when the draw was recorded (ring = the stream ring's copy; cb = a
 * compute buffer, whose content at that moment is not what the GPU will read), and the state values set for the draw. */
#include "nvn_dt.h"
int nvn_front_draw_tag(void); int nvn_front_draw_tag_next(void); void nvn_front_draw_tag_clear(void);      /* nvn_gl.c */
static uint64_t g_dt_voff[16];
static VkBuffer g_dt_vb[16];
static void *dt_host(uint64_t a) { return P(a); }
static const uint8_t *dt_map(VkBuffer b) { if (b == R.ring) return R.ring_mem.map; for (int i = 0; i < 256; i++) if (g_cb[i].state && g_cb[i].buf == b) return g_cb[i].mem.map; return NULL; }
/* Splat2nRecomp: the frame SPLAT_PASSLOG logs: SPLAT_PASSLOG=<frame>, or set at run time by splat_passlog_request() (F3 in
 * input_host.c, or SPLAT_PASSLOG_DRAWS=<n>: the first time 120 frames in a row have n draws or more). */
static volatile LONG64 g_passlog_at = -2;
static LONG64 splat_passlog_at(void) { if (g_passlog_at == -2) { LONG64 v = getenv("SPLAT_PASSLOG") ? atoi(getenv("SPLAT_PASSLOG")) : -1; if (InterlockedCompareExchange64(&g_passlog_at, v, -2) == -2 && v > 0) g_passlog_shot = v; } return g_passlog_at; }
void report_and_exit(int code);
static DWORD WINAPI passlog_quit(LPVOID p) { (void)p; report_and_exit(0); return 0; }      /* off the render thread: the exit shuts the renderer down */
/* Splat2nRecomp 2026-11-28, E031 diagnostic (squid cannot sink into ink): SPLAT_RTREAD=1. Every 120 frames the guest memory of
 * every texture the GPU has drawn into (gpu_written, up to 8 MB each) is made inaccessible; the first access of game code
 * to such a page is logged (game function, texture size / format, offset, read or write) and the page opened again.
 * Our Vulkan renderer never writes GPU results back to a texture's guest memory, so a game function READING one here
 * sees stale data: the candidate for a GPU-to-CPU write-back (Ryujinx flushes textures on such CPU reads). */
uint64_t guest_function_of(uint64_t host_rip);
#define RTR_MAXP 65536
#define RTR_MAXT 2048
static SRWLOCK g_rtr_lock = SRWLOCK_INIT;
static struct { uint64_t page; DWORD old; } g_rtr_p[RTR_MAXP * 2];      /* open addressing; page 0 = empty slot */
static int g_rtr_np, g_rtr_on = -1, g_rtr_logged;
static int rtr_slot(uint64_t pg) {      /* the slot of pg, or the empty slot where it would go */
    uint32_t i = (uint32_t)((pg >> 12) * 2654435761u) & (RTR_MAXP * 2 - 1);
    while (g_rtr_p[i].page && g_rtr_p[i].page != pg) i = (i + 1) & (RTR_MAXP * 2 - 1);
    return (int)i;
}
static void rtr_remove(int i) {         /* backward-shift deletion keeps the probe chains intact */
    int j = i;
    for (;;) {
        g_rtr_p[i].page = 0;
        for (;;) {
            j = (j + 1) & (RTR_MAXP * 2 - 1);
            if (!g_rtr_p[j].page) return;
            int k = (int)((uint32_t)((g_rtr_p[j].page >> 12) * 2654435761u) & (RTR_MAXP * 2 - 1));
            if ((i <= j) ? (i < k && k <= j) : (i < k || k <= j)) continue;
            break;
        }
        g_rtr_p[i] = g_rtr_p[j]; i = j;
    }
}
static struct { uint64_t lo, hi; int w, h, fmt, levels; } g_rtr_t[RTR_MAXT];
static int g_rtr_nt;
static volatile LONG g_rtr_fault_game, g_rtr_fault_host, g_rtr_fault_other;
static struct { uint64_t fn; int t; } g_rtr_seen[512];
static int g_rtr_nseen;
static LONG WINAPI rtread_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *r = ep->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t a = (uint64_t)r->ExceptionInformation[1], pg = a & ~0xfffULL;
    int found = 0;
    AcquireSRWLockExclusive(&g_rtr_lock);
    {   int i = rtr_slot(pg);
        if (g_rtr_p[i].page == pg) { DWORD o; VirtualProtect((void *)(uintptr_t)pg, 4096, g_rtr_p[i].old, &o); rtr_remove(i); g_rtr_np--; found = 1; }
    }
    if (found) {
        uint64_t fn = guest_function_of((uint64_t)ep->ContextRecord->Rip);
        int inside = 0; for (int t = 0; t < g_rtr_nt; t++) if (a >= g_rtr_t[t].lo && a < g_rtr_t[t].hi) { inside = 1; break; }
        if (!inside) g_rtr_fault_other++; else if (fn) g_rtr_fault_game++; else g_rtr_fault_host++;
        for (int t = 0; fn && t < g_rtr_nt; t++) if (a >= g_rtr_t[t].lo && a < g_rtr_t[t].hi) {
            int dup = 0;
            for (int k = 0; k < g_rtr_nseen; k++) if (g_rtr_seen[k].fn == fn && g_rtr_seen[k].t == t) { dup = 1; break; }
            if (!dup && g_rtr_logged < 300) {
                if (g_rtr_nseen < 512) { g_rtr_seen[g_rtr_nseen].fn = fn; g_rtr_seen[g_rtr_nseen++].t = t; }
                g_rtr_logged++;
                printf("rtread: game function %llx %s GPU-drawn texture %dx%d fmt 0x%x levels %d at +0x%llx (texture memory %llx)\n",
                       (unsigned long long)fn, r->ExceptionInformation[0] == 1 ? "WROTE" : "READ", g_rtr_t[t].w, g_rtr_t[t].h, g_rtr_t[t].fmt,
                       g_rtr_t[t].levels, (unsigned long long)(a - g_rtr_t[t].lo), (unsigned long long)g_rtr_t[t].lo);
                fflush(stdout);
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_rtr_lock);
    return found ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
static void rtread_arm(void) {
    if (g_rtr_on < 0) {
        const char *e = getenv("SPLAT_RTREAD"); g_rtr_on = e && atoi(e);
        if (g_rtr_on) { AddVectoredExceptionHandler(1, rtread_veh); printf("rtread: on (E031 diagnostic)\n"); fflush(stdout); }
    }
    if (!g_rtr_on) return;
    AcquireSRWLockExclusive(&g_rtr_lock);
    g_rtr_nt = 0;
    for (Tex *t = nvn_front_tex_first(); t && g_rtr_nt < RTR_MAXT; t = t->all_next) {
        if (t->dead || t->zombie || !t->gpu_written || !t->mem || !t->storage || t->storage > (8u << 20)) continue;
        uint64_t lo = (uint64_t)(uintptr_t)t->mem, hi = lo + t->storage;
        g_rtr_t[g_rtr_nt].lo = lo; g_rtr_t[g_rtr_nt].hi = hi; g_rtr_t[g_rtr_nt].w = t->b.width; g_rtr_t[g_rtr_nt].h = t->b.height;
        g_rtr_t[g_rtr_nt].fmt = t->b.format; g_rtr_t[g_rtr_nt].levels = t->b.levels; g_rtr_nt++;
        for (uint64_t pg = lo & ~0xfffULL; pg < hi && g_rtr_np < RTR_MAXP; pg += 4096) {
            int i = rtr_slot(pg);
            if (g_rtr_p[i].page) continue;      /* still protected from an earlier round */
            DWORD old;
            if (VirtualProtect((void *)(uintptr_t)pg, 4096, PAGE_NOACCESS, &old)) { g_rtr_p[i].page = pg; g_rtr_p[i].old = old; g_rtr_np++; }
        }
    }
    {   static int rounds; int prot = g_rtr_np, nt = g_rtr_nt;
        ReleaseSRWLockExclusive(&g_rtr_lock);
        if (rounds++ < 40) { printf("rtread: round %d: %d GPU-drawn textures, %d pages locked; faults so far: game code %ld, our code %ld, other data on the pages %ld\n",
                                    rounds, nt, prot, g_rtr_fault_game, g_rtr_fault_host, g_rtr_fault_other); fflush(stdout); }
    }
}
void rdoc_capture(unsigned n);
static int g_passlog_nodelay;                          /* the SPLAT_PASSLOG_DRAWS trigger already waited SPLAT_PASSLOG_DELAY (2026-11-28 fix) */
void splat_passlog_request(void) { if (getenv("SPLAT_RENDERDOC")) rdoc_capture(8); LONG64 f = g_rframe + 2 + (!g_passlog_nodelay && getenv("SPLAT_PASSLOG_DELAY") ? atoi(getenv("SPLAT_PASSLOG_DELAY")) : 0); g_passlog_at = f; g_passlog_shot = f; printf("splat_pass: pass log requested for frame %lld\n", (long long)f); fflush(stdout); }
/* the per-draw part (samplers, alpha/blend, UBOs, DT draw state) is slow (seconds per 30 draws): only with SPLAT_PASSLOG_FULL=1 */
/* Splat2nRecomp TEST ONLY (2026-11-26, E020): SPLAT_DRAW_SKIP=<a-b>[,<a-b>...]: draws a..b of every frame (numbered like
 * "draws so far") are not drawn, to see in a capture what they are. */
static int splat_draw_skip(long long d) {
    static int n = -1; static long long lo[8], hi[8];
    if (n < 0) { n = 0; const char *e = getenv("SPLAT_DRAW_SKIP");
        while (e && *e && n < 8) { long long a, b; int k = 0; if (sscanf(e, "%lld-%lld%n", &a, &b, &k) == 2) { lo[n] = a; hi[n] = b; n++; } else if (sscanf(e, "%lld%n", &a, &k) == 1) { lo[n] = hi[n] = a; n++; } else break;
            e += k; if (*e == ',') e++; else break; }
        if (n) printf("nvn_vk: SPLAT_DRAW_SKIP: %d ranges, first %lld-%lld\n", n, lo[0], hi[0]); }
    for (int i = 0; i < n; i++) if (d >= lo[i] && d <= hi[i]) return 1;
    return 0;
}
/* SPLAT_PASSLOG_FULL=1: every draw; =<from>-<to>: only draws from..to of the frame (counted like "draws so far") */
static int splat_passlog_full(void) {
    static int f = -1, lo, hi;
    if (f < 0) { const char *e = getenv("SPLAT_PASSLOG_FULL"); f = 0; if (e) { if (!strcmp(e, "tiny")) f = 3; else if (!strncmp(e, "size:", 5) && sscanf(e + 5, "%dx%d", &g_szf_w, &g_szf_h) == 2) f = 4; else if (strchr(e, '-') && sscanf(e, "%d-%d", &lo, &hi) == 2) f = 2; else f = atoi(e) != 0; } }
    if (!f || !splat_passlog_on()) return 0;
    if (f == 3) { Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; return (c0 && (long long)c0->b.width * c0->b.height <= 256) || (g_tiny_draw == R.frame_draws && g_tiny_frame == g_rframe); }      /* =tiny: passes into targets of 256 pixels or less (exposure: 128x1, 1x1) */
    if (f == 4) { Tex *c0 = RN.ncol ? RN.col[0].tex : NULL; return (c0 && c0->b.width == g_szf_w && c0->b.height == g_szf_h) || (g_szf_draw == R.frame_draws && g_szf_frame == g_rframe); }      /* =size:WxH: draws into or sampling a WxH texture (the samplers before the matching one are not printed) */
    return f == 1 || (R.frame_draws >= lo && R.frame_draws <= hi);
}
/* SPLAT_PASSLOG_FRAMES=<n> (default 2): consecutive frames logged (some passes, like auto exposure, run every other frame) */
static int splat_passlog_on(void) {
    static int nf = -1; if (nf < 0) { nf = getenv("SPLAT_PASSLOG_FRAMES") ? atoi(getenv("SPLAT_PASSLOG_FRAMES")) : 2; if (nf < 1) nf = 1; }
    LONG64 a = splat_passlog_at(); return a > 0 && g_rframe >= a && g_rframe < a + nf;
}      /* render-thread frame: the guest runs ahead */
static void dt_vk(int fight, int idx, int ok, const Cmd *m, int indexed, const BufRef *ib) {
    const uint64_t *a = m->a;
    unsigned t = (unsigned)a[1] < 3 ? (unsigned)a[1] : 1;
    if (indexed) dt_line("vk", fight, idx, ok, (unsigned)a[0], (int)t, (int)a[2], a[3], (long long)(int32_t)a[4], (unsigned)a[5], (unsigned)a[6], RN.prog, RN.nattr, RN.vattr, RN.vbuf, (const uint32_t *)RN.vstream, RN.ubo, RN.ssbo, dt_host);
    else dt_line("vk", fight, idx, ok, (unsigned)a[0], -1, (int)a[2], 0, (long long)a[1], (unsigned)a[3], (unsigned)a[4], RN.prog, RN.nattr, RN.vattr, RN.vbuf, (const uint32_t *)RN.vstream, RN.ubo, RN.ssbo, dt_host);
    printf("DTV %d %d", fight, idx);
    if (indexed && ib) {
        const uint8_t *map = dt_map(ib->buf);
        printf(" ib_bound=%s@%llu:%016llx", ib->buf == R.ring ? "ring" : "cb", (unsigned long long)ib->off, (unsigned long long)(map ? dt_fnv(map + ib->off, (size_t)ib->size) : 0));
    }
    if (ok) for (int i = 0; i < 16; i++) {
        if (g_dt_voff[i] == ~0ull) continue;
        const uint8_t *map = dt_map(g_dt_vb[i]);
        printf(" s%d_bound=%s@%llu:%016llx", i, g_dt_vb[i] == R.ring ? "ring" : "cb", (unsigned long long)g_dt_voff[i], (unsigned long long)(map ? dt_fnv(map + g_dt_voff[i], (size_t)RN.vbuf[i].size) : 0));
    }
    printf(" | vkfmt");
    for (int i = 0; i < 16 && i < RN.nattr; i++) if (RN.vattr[i] & 0xff) {
        VkFormat f = vertex_vkfmt((int)(RN.vattr[i] & 0xff));
        VkFormatProperties fp; memset(&fp, 0, sizeof fp);
        if (f) vkGetPhysicalDeviceFormatProperties(V.gpu, f, &fp);
        printf(" %d:%d%s", i, (int)f, (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? "" : "(NOT a vertex format on this GPU)");
    }
    printf(" | ds=%llx poly=%u,%u,%u,%u polyoff=%g,%g,%g viewport=%g,%g,%g,%g(%d) scissor=%d,%d,%d,%d(%d) drange=%g,%g dclamp=%d restart=%d discard=%d pass=%dx%d ncol=%d depth=%d chanmask=%x blend_on=%x ring_gen=%u\n",
           (unsigned long long)RN.ds, RN.poly[0], RN.poly[1], RN.poly[2], RN.poly[3], RN.polyoff[0], RN.polyoff[1], RN.polyoff[2], RN.viewport[0], RN.viewport[1], RN.viewport[2], RN.viewport[3], RN.have_viewport,
           RN.scissor[0], RN.scissor[1], RN.scissor[2], RN.scissor[3], RN.have_scissor, RN.drange[0], RN.drange[1], RN.depth_clamp, RN.restart, RN.rast_discard, R.pass_w, R.pass_h, RN.ncol, RN.depth.tex != NULL, RN.chanmask, RN.blend_on, R.gen);
}
uint64_t g_fake_counter[17];                         /* OP_COUNTER_REPORT with SPLAT_FAKE_COUNTERS */
static void replay(uint64_t handle, int depth);
static LONG64 g_op_tk[OP_COUNT], g_op_n[OP_COUNT], g_be_tk[3];      /* per command type: render-thread time and count; g_be_tk: -, cb_batch_end, front batch begin */
/* 2026-12-09, user: "track as many causes for dips as we can, so I play a level and send the log". Every frame over
 * SPLAT_DIP_MS (default 25 ms) between two presents is written to logs/play/dips.txt with where the time went; the cause
 * is the biggest part. At the end: totals per cause and the 15 worst. Parts (ms, this frame):
 *   build  shaders / pipelines made or waited for at a draw (holds)      upload  textures made or read at their use
 *   cmd    other render-thread work in the batch replay (+ costliest command type)   gpu  waiting for the GPU
 *   copy   copy-backs to guest memory      present  the present job      game  the render thread had nothing to do:
 *   the game's own threads (logic, loading, or waiting on something of ours that is not counted here) */
static const char *volatile g_dip_area = "?";
void nvn_dip_area(const char *name) { if (name && *name) g_dip_area = name; }
enum { DC_BUILD, DC_UPLOAD, DC_CMD, DC_GPU, DC_COPY, DC_PRESENT, DC_GAME, DC_N };
static const char *const k_dc_name[DC_N] = {"shader/pipeline build", "texture upload", "render commands", "GPU wait", "copy-back", "present", "game threads"};
static double g_dc_ms[DC_N]; static long long g_dc_n[DC_N], g_dip_frames, g_dip_total_frames;
typedef struct { double ms; long long frame; int cause; char line[1400]; } DipWorst;
static DipWorst g_dip_worst[15]; static FILE *g_dip_f; static LONG64 g_dip_t0;
void nvn_dip_summary(void);
static void dip_frame(long long frame) {
    static int on = -1; static double lim; static LONG64 last, l_tm[12], l_hold, l_op[OP_COUNT], l_dp[5], l_dpn; static LARGE_INTEGER fq;
    if (on < 0) { const char *e = getenv("SPLAT_DIP_MS"); lim = e ? atof(e) : 25.0; on = lim > 0; QueryPerformanceFrequency(&fq); }
    if (!on) return;
    LONG64 now = tk(); double k = 1000.0 / (double)fq.QuadPart;
    LONG64 hold = 0; for (int i = 0; i < 4; i++) hold += g_hold_tk[i];
    if (last && frame > 30) {
        g_dip_total_frames++;
        double dt = (double)(now - last) * k;
        int display_interval(void); int iv = display_interval(); if (iv < 1) iv = 1;      /* the game asks for 30 fps in the Plaza (interval 2): a 33 ms frame there is its target, not a dip */
        if (dt >= lim + 1000.0 / 60.0 * (iv - 1)) {
            double p[DC_N];
            double batch = (double)(g_tm[3] - l_tm[3]) * k, build = (double)(hold - l_hold) * k, up = (double)g_up_fr_tk * k;
            p[DC_BUILD] = build; p[DC_UPLOAD] = up; p[DC_GPU] = (double)(g_tm[0] - l_tm[0]) * k;
            p[DC_COPY] = (double)(g_tm[1] - l_tm[1] + g_tm[7] - l_tm[7]) * k; p[DC_PRESENT] = (double)(g_tm[4] - l_tm[4]) * k;
            p[DC_CMD] = batch - build - up - p[DC_GPU]; if (p[DC_CMD] < 0) p[DC_CMD] = 0;
            double busy = batch + p[DC_PRESENT] + (double)(g_tm[7] - l_tm[7]) * k;
            p[DC_GAME] = dt - busy; if (p[DC_GAME] < 0) p[DC_GAME] = 0;
            int c = 0; for (int i = 1; i < DC_N; i++) if (p[i] > p[c]) c = i;
            int top = -1; LONG64 tb = 0; for (int o = 0; o < OP_COUNT; o++) if (g_op_tk[o] - l_op[o] > tb) { tb = g_op_tk[o] - l_op[o]; top = o; }
            const char *const *nvn_front_op_names(void); const char *const *nm = nvn_front_op_names();
            char line[1400];
            int lo = snprintf(line, sizeof line, "%8.1f s  frame %6lld  %-14s %6.1f ms  cause: %-22s | build %.1f upload %.1f cmd %.1f (most: %s %.1f) gpu %.1f copy %.1f present %.1f game %.1f%s",
                     (double)(now - g_dip_t0) * k / 1000.0, frame, g_dip_area, dt, k_dc_name[c], p[DC_BUILD], p[DC_UPLOAD], p[DC_CMD], top >= 0 && nm ? nm[top] : "-", (double)tb * k,
                     p[DC_GPU], p[DC_COPY], p[DC_PRESENT], p[DC_GAME], g_in_fight ? "  [fight]" : iv > 1 ? "  [game aims at 30 fps]" : "");
            if (lo < 0 || lo >= (int)sizeof line) lo = (int)sizeof line - 1;
            if (p[DC_UPLOAD] >= 5.0 && lo < (int)sizeof line - 300) {      /* 2026-12-09: the textures behind the upload time, by why they were not made ahead */
                lo += snprintf(line + lo, sizeof line - (size_t)lo, " || textures %d, %.1f MB:", g_up_fr_n, (double)g_up_fr_bytes / 1048576.0);
                for (int q = 0; q < UC_N; q++) if (g_uc_dip[q].n && lo < (int)sizeof line - 80)
                    lo += snprintf(line + lo, sizeof line - (size_t)lo, " %s %d (%.1f MB, %.0f ms)", k_uc_name[q], g_uc_dip[q].n, (double)g_uc_dip[q].bytes / 1048576.0, (double)g_uc_dip[q].tk * k);
            }
            if (p[DC_CMD] >= 20.0 && g_dp_n >= l_dpn && lo < (int)sizeof line - 200)      /* (the 300-frame report clears g_dp: that frame is left out) */      /* 2026-12-12: the draws' preparation by part (draw_prepare) */
                lo += snprintf(line + lo, sizeof line - (size_t)lo, " || draws %lld: textures %.1f buffers %.1f pass+pipeline %.1f vertex input %.1f descriptors %.1f",
                               (long long)(g_dp_n - l_dpn), (double)(g_dp[0] - l_dp[0]) * k, (double)(g_dp[1] - l_dp[1]) * k, (double)(g_dp[2] - l_dp[2]) * k, (double)(g_dp[3] - l_dp[3]) * k, (double)(g_dp[4] - l_dp[4]) * k);
            if ((p[DC_GAME] >= 12.0 || p[DC_CMD] >= 40.0) && lo < (int)sizeof line - 300) {      /* 2026-12-09: what the game's threads did (nvn_vk_wd.c sampler); 2026-12-12 also for long command replays (the render thread) */
                int nvn_dip_prof(LONG64 t0, LONG64 t1, char *out, int cap);
                lo += nvn_dip_prof(last, now, line + lo, (int)sizeof line - lo);
            }
            if (!g_dip_f) { g_dip_f = fopen("logs/play/dips.txt", "w"); if (g_dip_f) fprintf(g_dip_f, "Dip report: every frame over %.0f ms (+16.7 ms where the game aims at 30 fps itself, like the Plaza). Parts in ms; cause = the biggest part. Summary: dips_summary.txt (rewritten every 30 s).\n", lim); }
            if (g_dip_f && g_dip_frames < 20000) { fprintf(g_dip_f, "%s\n", line); fflush(g_dip_f); }
            g_dip_frames++; g_dc_ms[c] += dt; g_dc_n[c]++;
            int w = -1; for (int i = 0; i < 15; i++) if (w < 0 || g_dip_worst[i].ms < g_dip_worst[w].ms) w = i;
            if (dt > g_dip_worst[w].ms) { g_dip_worst[w].ms = dt; g_dip_worst[w].frame = frame; g_dip_worst[w].cause = c; memcpy(g_dip_worst[w].line, line, sizeof line); }
        }
    } else if (!g_dip_t0) g_dip_t0 = now;
    if (frame % 1800 == 0) nvn_dip_summary();
    last = now; memcpy(l_tm, g_tm, sizeof l_tm); l_hold = hold; memcpy(l_op, g_op_tk, sizeof l_op); memcpy(l_dp, g_dp, sizeof l_dp); l_dpn = g_dp_n;
}
void nvn_dip_summary(void) {
    if (!g_dip_frames) return;
    FILE *sf = fopen("logs/play/dips_summary.txt", "w");      /* rewritten during play too: closing the window skips the shutdown */
    if (!sf) return;
    fprintf(sf, "\n==== SUMMARY: %lld dip frames of %lld (%.2f %%) ====\nBy cause (frames, ms of those frames in all):\n", g_dip_frames, g_dip_total_frames, g_dip_total_frames ? 100.0 * (double)g_dip_frames / (double)g_dip_total_frames : 0.0);
    for (int i = 0; i < DC_N; i++) if (g_dc_n[i]) fprintf(sf, "  %-22s %6lld frames  %9.0f ms\n", k_dc_name[i], g_dc_n[i], g_dc_ms[i]);
    fprintf(sf, "Worst %d:\n", 15);
    for (int r = 0; r < 15; r++) { int b = -1; for (int i = 0; i < 15; i++) if (g_dip_worst[i].ms > 0 && (b < 0 || g_dip_worst[i].ms > g_dip_worst[b].ms)) b = i; if (b < 0) break; fprintf(sf, "  %s\n", g_dip_worst[b].line); g_dip_worst[b].ms = -g_dip_worst[b].ms; }
    for (int i = 0; i < 15; i++) if (g_dip_worst[i].ms < 0) g_dip_worst[i].ms = -g_dip_worst[i].ms;      /* restore: the summary is written again later */
    fclose(sf);
}
static void exec_(const Cmd *m, int depth) {
    const uint8_t *blob = BLOB(m);
    const uint64_t *a = m->a;
    switch (m->op) {
    case OP_NOP: case OP_DEBUG: case OP_DISCARD: case OP_CONSDILATE: case OP_SUBPIXEL: break;
    case OP_TEXPOOL: RN.tpool = P(a[0]); break;
    case OP_SMPPOOL: RN.spool = P(a[0]); break;
    case OP_PROGRAM:
        for (int s = 0; s < 6; s++) if (a[1] & (1u << s)) { Prog *p = P(a[0]); RN.prog[s] = p && (!p->dead || g_ov_phase == 2) && p->st[s].state ? p : NULL; }      /* (OVERLAP 5: the game may finalize it after the capture) */
        break;
    case OP_UBO: case OP_SSBO: {
        int stage = (int)a[0] % 6, first = (int)a[1], count = (int)a[2], max = m->op == OP_UBO ? 16 : 32;
        Range *dst = m->op == OP_UBO ? RN.ubo[stage] : RN.ssbo[stage];
        for (int i = 0; i < count && first + i < max; i++) memcpy(&dst[first + i], blob + i * 16, 16);
        break;
    }
    case OP_TEXTURES: {
        int stage = (int)a[0] % 6, first = (int)a[1], count = (int)a[2];
        for (int i = 0; i < count && first + i < 32; i++) {
            uint64_t h;
            unsigned u = (unsigned)(first + i);
            uint32_t dims[4] = {0, 0, 0, 0};
            int isint = 0;
            Tex *t;
            View v;
            SamplerParams sp;
            memcpy(&h, blob + i * 8, 8);
            RN.nvn_tex[stage][u] = h;
            if (g_ov_phase == 2) {      /* MTREC: what the capture walk resolved */
                if (g_otx_rd >= g_otx_n) vkd_fail("mtrec: OP_TEXTURES of the record walk has no capture entry");
                OvTx *q = &g_otx[g_otx_rd++]; memcpy(dims, q->dims, 16); isint = q->isint;
            } else if (nvn_front_handle(RN.tpool, RN.spool, h, &t, &v, &sp) & 1) {      /* what TXQ reports, and whether the shader must use an integer sampler (resolve_handle's rules) */
                int glevels = nvn_front_tex_levels(t), l0 = (v.set & 0x81) == 0x81 ? v.lvl0 : 0, nl = (v.set & 0x81) == 0x81 && v.nlvl > 0 ? v.nlvl : glevels - l0, is3d = t->b.target == 2;
                int layers = (v.set & 0x82) == 0x82 && v.nlay > 0 ? v.nlay : nvn_front_tex_layers(t), nf = (v.set & 0x84) == 0x84 && v.format ? v.format : t->b.format, k = nf >= 0x6D ? nf - 0x6D : (nf - 1) % 12;
                dims[0] = (uint32_t)lvl_(t->b.width, l0); dims[1] = (uint32_t)lvl_(t->b.height, l0);
                dims[2] = is3d ? (uint32_t)lvl_(t->b.depth, l0) : (uint32_t)(t->b.target == 9 ? layers / 6 : layers);
                dims[3] = (uint32_t)(nl > 0 ? nl : 1) | ((uint32_t)is3d << 16);
                if (((nf >= 1 && nf <= 0x30) || (nf >= 0x6D && nf <= 0x78)) && (k == 2 || k == 3 || k == 7 || k == 8 || k == 10 || k == 11)) isint = k == 3 || k == 8 || k == 11 ? 2 : 1;
                if (nf == 0x3E) isint = 1;
            }
            if (g_ov_phase == 1) { g_otx = arena_grow(g_otx, &g_otx_cap, g_otx_n + 1, sizeof *g_otx); OvTx *q = &g_otx[g_otx_n]; memcpy(q->dims, dims, 16); q->isint = isint; g_otx_n++; }
            memcpy(&RN.c2[stage][48 + 2 * u], dims, 16);
            RN.tex_int[stage] = (RN.tex_int[stage] & ~(1u << u)) | ((uint32_t)(isint != 0) << u);
            RN.tex_sint[stage] = (RN.tex_sint[stage] & ~(1u << u)) | ((uint32_t)(isint == 2) << u);
        }
        break;
    }
    case OP_VBUF: for (int i = 0; i < (int)a[1] && (int)a[0] + i < 32; i++) memcpy(&RN.vbuf[a[0] + i], blob + i * 16, 16); break;
    case OP_VATTR: RN.nattr = (int)a[0] < 32 ? (int)a[0] : 32; memcpy(RN.vattr, blob, (size_t)RN.nattr * 4); break;
    case OP_VSTREAM: for (int i = 0; i < (int)a[0] && i < 32; i++) memcpy(&RN.vstream[i], blob + i * 8, 8); break;
    case OP_BLEND: { const uint8_t *b = (const uint8_t *)&a[0]; if (b[7]) nvn_vk_missing("an advanced blend equation (nvnBlendStateSetAdvancedMode)"); memcpy(RN.blend[b[0] & 7], b + 1, 6); R.dyn3_dirty = 1; break; }
    case OP_COLOR: { const uint8_t *b = (const uint8_t *)&a[0]; RN.blend_on = b[0]; RN.logic = b[1]; RN.alpha_func = b[2]; R.dyn3_dirty = 1; if (b[1] != 3 && !D.f2.features.logicOp) nvn_vk_missing("a logic op on a GPU without logicOp"); break; }
    case OP_CHANMASK: RN.chanmask = (uint32_t)a[0]; R.dyn3_dirty = 1; break;
    case OP_MULTISAMPLE: { const uint8_t *b = (const uint8_t *)&a[0]; memcpy(RN.ms, b, 24); R.dyn3_dirty = 1; if (b[3] || b[5]) nvn_vk_missing("a multisample state with coverage-to-colour, coverage modulation, sample locations or raster samples"); break; }
    case OP_POLYGON: memcpy(RN.poly, &a[0], 4); R.dyn_dirty = 1; R.dyn3_dirty = 1; break;
    case OP_DEPTHSTENCIL: RN.ds = a[0]; R.dyn_dirty = 1; break;
    case OP_VIEWPORTS: if (a[0] == 0 && a[1] > 0) { memcpy(RN.viewport, blob, 16); RN.have_viewport = 1; R.dyn_dirty = 1; } break;
    case OP_SCISSORS: if (a[0] == 0 && a[1] > 0) { memcpy(RN.scissor, blob, 16); if (RN.scissor[2] < 0) RN.scissor[2] = 0; if (RN.scissor[3] < 0) RN.scissor[3] = 0; RN.have_scissor = 1; R.dyn_dirty = 1; } break;
    case OP_DEPTHRANGES: if (a[0] == 0 && a[1] > 0) { memcpy(RN.drange, blob, 8); R.dyn_dirty = 1; } break;
    case OP_TARGETS: {
        const TargetRef *col = (const TargetRef *)blob, *dep = col + 8;
        int n = (int)a[0] < 8 ? (int)a[0] : 8;
        {   /* 2026-12-16 (Hero perf): the game sets the SAME targets again inside an open pass (~10 % of SetRenderTargets in Hero
             * mission 1): with SPLAT_SAME_TARGETS=1 the pass stays open (each end + begin is a render-pass restart on the GPU). The targets' texture objects
             * are compared too (a finalized one replaced at the same address is another target). */
            static TargetRef last[9]; static int lastn = -1, on = -1; static LONG64 ns, nd;
            if (on < 0) on = getenv("SPLAT_SAME_TARGETS") && *getenv("SPLAT_SAME_TARGETS") == '1';      /* OFF by default: A/B 2 pairs on Hero mission 1 within noise (GPU 14.2/14.9 vs 14.4/13.1 ms) */
            int same = R.in_pass && lastn == n && !memcmp(last, col, sizeof(TargetRef) * 8) && !memcmp(&last[8], dep, sizeof(TargetRef));
            if (g_pw_on > 0) { if (same) ns++; else nd++; if ((ns + nd) % 20000 == 0) printf("splat_passwhy: SetRenderTargets in a pass with the same targets %lld, different %lld%c", (long long)ns, (long long)nd, 10); }
            memcpy(last, col, sizeof(TargetRef) * 8); memcpy(&last[8], dep, sizeof(TargetRef)); lastn = n;
            if (same && on && !g_ov_phase) break;
        }
        if (g_ov_phase != 1) {      /* OVERLAP 4: Vulkan-side effects belong to the record walk */
        pass_end();
        for (int i = 0; i < RN.ncol; i++) if (RN.col[i].tex && RN.col[i].tex->vk) ((VTex *)RN.col[i].tex->vk)->feedback = 0;
        if (RN.depth.tex && RN.depth.tex->vk) { ((VTex *)RN.depth.tex->vk)->feedback = 0; ((VTex *)RN.depth.tex->vk)->shadow_ok = 0; }
        }
        memset(RN.col, 0, sizeof RN.col); memset(&RN.depth, 0, sizeof RN.depth);
        RN.ncol = 0; RN.have_targets = 0;
        if (g_ov_phase == 2) {      /* OVERLAP 4: the targets the capture walk resolved (the live texture over a memory can change once images are made) */
            if (g_ovt_rd >= g_ovt_n) vkd_fail("overlap: SetRenderTargets of the record walk has no capture entry");
            OvTgt *q = &g_ovt[g_ovt_rd++]; memcpy(RN.col, q->col, sizeof RN.col); RN.depth = q->depth; RN.ncol = q->ncol; RN.have_targets = q->ht;
            R.dyn_dirty = 1; break;
        }
        for (int i = 0; i < n; i++) if (col[i].tex) {      /* E016: a finalized target -> the live texture over its memory */
            Tex *lt = nvn_front_tex_live(col[i].tex);
            {   static int tw = -1, th; static volatile LONG nb; if (tw < 0) { const char *e = getenv("SPLAT_PASSLOG_ON_TARGET"); tw = 0; if (e) sscanf(e, "%dx%d", &tw, &th); }      /* TEST aid */
                Tex *ot = col[i].tex;
                if (tw && ot->b.width == tw && ot->b.height == th && InterlockedIncrement(&nb) <= 12)
                    printf("splat_tbind: frame %lld slot %d/%d tex %p format 0x%x flags 0x%x mem %p alive %d dead %d view set 0x%x format 0x%x -> live %p format 0x%x\n", (long long)g_rframe, i, n, (void *)ot, ot->b.format, ot->b.flags, (void *)ot->mem,
                           nvn_front_tex_alive(ot), (int)ot->dead, col[i].view.set, col[i].view.format, (void *)lt, lt ? lt->b.format : 0);
            }
            {   Fmt cf_; Tex *ot = col[i].tex;      /* E081: a compressed texture as a colour target: who and how */
                if (lt && nvn_front_fmt(lt->b.format, &cf_) && cf_.kind == 4 && (lt->b.width >= 512 || !(lt == ot && (col[i].view.set & 4) && col[i].view.format))) { static volatile LONG nk; if (InterlockedIncrement(&nk) <= 40)
                    printf("splat_ctgt: E081: frame %lld slot %d: target %p %dx%d f0x%x lv%d flags 0x%x alive %d dead %d zombie %d view set 0x%x f0x%x lvl0 %d -> %s %p %dx%d lv%d flags 0x%x gpu_written %d uploaded %d\n",
                           (long long)g_rframe, i, (void *)ot, ot->b.width, ot->b.height, ot->b.format, ot->b.levels, ot->b.flags, nvn_front_tex_alive(ot), (int)ot->dead, (int)ot->zombie, col[i].view.set, col[i].view.format, col[i].view.lvl0,
                           lt == ot ? "itself" : "STAND-IN", (void *)lt, lt->b.width, lt->b.height, lt->b.levels, lt->b.flags, (int)lt->gpu_written, (int)lt->uploaded); }
            }
            if (lt) { RN.col[i] = col[i]; RN.col[i].tex = lt; RN.ncol = i + 1; RN.have_targets = 1; if (lt != col[i].tex) g_tgt_alias++; else if (lt->dead) g_tgt_kept++; } else g_tgt_lost++;
        }
        if (g_ov_phase == 1) { g_ovt = arena_grow(g_ovt, &g_ovt_cap, g_ovt_n + 1, sizeof *g_ovt); }      /* (filled below) */
        if (dep->tex) { Tex *lt = nvn_front_tex_live(dep->tex); if (lt) { RN.depth = *dep; RN.depth.tex = lt; RN.have_targets = 1; if (lt != dep->tex) g_tgt_alias++; else if (lt->dead) g_tgt_kept++; } else g_tgt_lost++; }
        if (g_ov_phase == 1) { OvTgt *q = &g_ovt[g_ovt_n++]; memcpy(q->col, RN.col, sizeof RN.col); q->depth = RN.depth; q->ncol = RN.ncol; q->ht = RN.have_targets; }
        R.dyn_dirty = 1;                           /* default viewport / scissor follow the target size */
        break;
    }
    case OP_STENCIL_REF: case OP_STENCIL_VMASK: case OP_STENCIL_MASK: {
        int *dst = m->op == OP_STENCIL_REF ? RN.sref : m->op == OP_STENCIL_VMASK ? RN.svmask : RN.swmask;
        if (a[0] & 1) dst[0] = (int)a[1];
        if (a[0] & 2) dst[1] = (int)a[1];
        R.dyn_dirty = 1;
        break;
    }
    case OP_BLENDCOLOR: memcpy(RN.blendc, blob, 16); R.dyn_dirty = 1; break;
    case OP_ALPHAREF: memcpy(&RN.alpha_ref, &a[0], 4); break;
    case OP_POINTSIZE: memcpy(&RN.point_size, &a[0], 4); break;
    case OP_LINEWIDTH: memcpy(&RN.line_width, &a[0], 4); R.dyn_dirty = 1; break;
    case OP_POLYOFFSET: memcpy(RN.polyoff, &a[0], 12); R.dyn_dirty = 1; break;
    case OP_SAMPLEMASK: RN.sample_mask = (uint32_t)a[0]; R.dyn3_dirty = 1; break;
    case OP_RASTDISCARD: RN.rast_discard = a[0] & 1; R.dyn_dirty = 1; break;
    case OP_DEPTHCLAMP: RN.depth_clamp = a[0] & 1; R.dyn3_dirty = 1; if ((a[0] & 1) && !D.f2.features.depthClamp) nvn_vk_missing("depth clamp on a GPU without depthClamp"); break;
    case OP_PRIMRESTART: RN.restart = a[0] & 1; break;
    case OP_PATCHSIZE: break;                      /* only read by tessellation, which stops at the draw */
    case OP_IMAGES: break;                         /* only read by compute programs: DispatchCompute stops with its name until M3 */
    case OP_FENCE: if (a[0]) { SyncObj *o = P(a[0]); if (!o->dead) o->s = (void *)(uintptr_t)(cmd_submit(NULL, NULL) + 1); } break;
    case OP_WAITSYNC: break;                       /* one queue: what was submitted before has run before */
    case OP_CONSRASTER: if (a[0] & 1) nvn_vk_missing("conservative rasterisation (nvnCommandBufferSetConservativeRasterEnable)"); break;
    case OP_DEPTHBOUNDS: if (a[0] & 1) nvn_vk_missing("the depth bounds test (nvnCommandBufferSetDepthBounds)"); break;
    case OP_RENDER_ENABLE: if (!a[1]) RN.render_off = !(a[0] & 1); else nvn_vk_missing("conditional rendering (nvnCommandBufferSetRenderEnableConditional)"); break;
    case OP_ROWSTRIDE: RN.row_stride = (int64_t)a[0]; break;      /* PR #14 (xtlg511): no longer read by the copies (they carry their own strides); kept as state */
    case OP_IMAGESTRIDE: RN.image_stride = (int64_t)a[0]; break;
    case OP_BARRIER: if (a[0] & 0x10) nvn_front_barrier_texmem(); break;      /* ordering bits: every draw is recorded in order; feedback is handled at the draw */
    case OP_DISPATCH: { LONG64 t0 = tk(); compute_dispatch((uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]); g_tm[2] += tk() - t0; break; }
    case OP_COPY_BUF_BUF: if (splat_passlog_on() && a[2] >= 4096) printf("splat_bcopy: draws so far %lld: buffer %llx -> %llx, %llu bytes\n", (long long)R.frame_draws, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2]);      /* E037 */
        CB_WHY(CBW_GCMD, a[0], a[2]); if (cb_gcmd_needs(a[0], a[2], a[1], a[2])) cb_sync(); if (g_cb_nkept) { cb_kept_range(a[0], a[2], 3); cb_kept_range(a[1], a[2], 3); } if (a[0] && a[1]) memmove(P(a[1]), P(a[0]), (size_t)a[2]); rww_wrote(a[1], a[2]); R.gen++; break;      /* guest memory is read / written: what compute wrote must be there (as OpenGL's compute_flush) */
    case OP_UPDATE_UBO: CB_WHY(CBW_GCMD, a[0] + a[2], a[3]); if (cb_gcmd_needs(a[0] + a[2], a[3], 0, 0)) cb_sync(); if (g_cb_nkept) cb_kept_range(a[0] + a[2], a[3], 3); if (a[0]) memcpy((uint8_t *)P(a[0]) + a[2], blob, (size_t)a[3]); rww_wrote(a[0] + a[2], a[3]); R.gen++; break;
    case OP_CLEAR_BUF: CB_WHY(CBW_GCMD, a[0], a[1]); if (cb_gcmd_needs(a[0], a[1], 0, 0)) cb_sync(); if (g_cb_nkept) cb_kept_range(a[0], a[1], 3); if (a[0]) { uint32_t v = (uint32_t)a[2]; for (uint64_t i = 0; i + 4 <= a[1]; i += 4) memcpy((uint8_t *)P(a[0]) + i, &v, 4); } rww_wrote(a[0], a[1]); R.gen++; break;
    case OP_CLEARCOLOR: {
        unsigned i = (unsigned)a[0] & 7, mask = (unsigned)a[2] & 15;
        if (!RN.have_targets || RN.render_off || (int)i >= RN.ncol || !RN.col[i].tex) break;
        if (!pass_begin()) break;
        if (mask != 15) {                          /* a partial channel mask only matters for channels the format has */
            Fmt f; int comps = 4, nf = RN.col[i].tex->b.format;
            if (nf >= 1 && nf <= 0x30) comps = (nf - 1) / 12 + 1;
            if (!nvn_front_fmt(nf, &f) || (mask & ((1u << comps) - 1)) != (1u << comps) - 1) { if (mask) nvn_vk_missing("ClearColor with a partial channel mask"); break; }
        }
        VkClearAttachment ca;
        VkClearRect cr;
        int sx = RN.have_scissor ? RN.scissor[0] : 0, sy = RN.have_scissor ? RN.scissor[1] : 0, sw = RN.have_scissor ? RN.scissor[2] : R.pass_w, sh = RN.have_scissor ? RN.scissor[3] : R.pass_h;
        if (R.pass_rs && RN.have_scissor) rs_rect(&sx, &sy, &sw, &sh);
        if (sx < 0) { sw += sx; sx = 0; } if (sy < 0) { sh += sy; sy = 0; }
        if (sw > R.pass_w - sx) sw = R.pass_w - sx; if (sh > R.pass_h - sy) sh = R.pass_h - sy;
        if (sw <= 0 || sh <= 0) break;
        memset(&ca, 0, sizeof ca); memset(&cr, 0, sizeof cr);
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ca.colorAttachment = i; memcpy(&ca.clearValue.color, blob, 16);
        cr.rect.offset.x = sx; cr.rect.offset.y = sy; cr.rect.extent.width = (uint32_t)sw; cr.rect.extent.height = (uint32_t)sh; cr.layerCount = 1;
        CKPT_OP("clear of an attachment (aspect, w, h, colour attachment)", ca.aspectMask, cr.rect.extent.width, cr.rect.extent.height, ca.colorAttachment);
        vkCmdClearAttachments(R.cmd, 1, &ca, 1, &cr);
        R.frame_clears++; nvn_front_count(2, 1);
        break;
    }
    case OP_CLEARDS: {
        if (!RN.have_targets || RN.render_off || !RN.depth.tex || !((a[0] & 1) || (uint32_t)a[2])) break;
        if (!pass_begin()) break;
        VTex *vt = RN.depth.tex->vk;
        VkClearAttachment ca;
        VkClearRect cr;
        int sx = RN.have_scissor ? RN.scissor[0] : 0, sy = RN.have_scissor ? RN.scissor[1] : 0, sw = RN.have_scissor ? RN.scissor[2] : R.pass_w, sh = RN.have_scissor ? RN.scissor[3] : R.pass_h;
        if (R.pass_rs && RN.have_scissor) rs_rect(&sx, &sy, &sw, &sh);
        if (sx < 0) { sw += sx; sx = 0; } if (sy < 0) { sh += sy; sy = 0; }
        if (sw > R.pass_w - sx) sw = R.pass_w - sx; if (sh > R.pass_h - sy) sh = R.pass_h - sy;
        if (sw <= 0 || sh <= 0 || !vt) break;
        memset(&ca, 0, sizeof ca); memset(&cr, 0, sizeof cr);
        ca.aspectMask = ((a[0] & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((uint32_t)a[2] ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if ((ca.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && (vt->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && ((uint32_t)a[2] & 0xff) != 0xff) {
            stencil_clear_masked((uint32_t)a[2] & 0xff, (uint32_t)a[1], sx, sy, sw, sh);
            ca.aspectMask &= ~(VkFlags)VK_IMAGE_ASPECT_STENCIL_BIT;
        }
        ca.aspectMask &= vt->aspect;
        if (!ca.aspectMask) break;
        memcpy(&ca.clearValue.depthStencil.depth, &a[3], 4); ca.clearValue.depthStencil.stencil = (uint32_t)a[1];
        cr.rect.offset.x = sx; cr.rect.offset.y = sy; cr.rect.extent.width = (uint32_t)sw; cr.rect.extent.height = (uint32_t)sh; cr.layerCount = 1;
        CKPT_OP("clear of an attachment (aspect, w, h, colour attachment)", ca.aspectMask, cr.rect.extent.width, cr.rect.extent.height, ca.colorAttachment);
        vkCmdClearAttachments(R.cmd, 1, &ca, 1, &cr);
        R.frame_clears++; nvn_front_count(2, 1);
        break;
    }
    case OP_DRAW_ARRAYS:
        if (g_ov_phase == 1) { draw_prepare((unsigned)a[0]); break; }      /* OVERLAP 4: capture only */
        { LONG64 t0 = tk(); int ok = draw_prepare((unsigned)a[0]); g_tm[8] += tk() - t0; { int dtag = nvn_front_draw_tag(); if (dtag) dt_vk(dtag, nvn_front_draw_tag_next(), ok, m, 0, NULL); } if (splat_passlog_full()) dt_vk(0, (int)R.frame_draws, ok, m, 0, NULL); if (!ok) { R.frame_skipped++; nvn_front_count(1, 1); break; } }
        if (D.has_ckpt) ckpt_mark(0, (unsigned)a[0], (uint32_t)a[2], (uint32_t)a[4], (uint32_t)a[1], 0, 0);
        if (!splat_draw_skip(R.frame_draws)) { vkCmdDraw(R.cmd, (uint32_t)a[2], (uint32_t)a[4], (uint32_t)a[1], (uint32_t)a[3]); dtm_draw((uint32_t)a[2], (uint32_t)a[4]); }
        R.frame_draws++; g_cmd_draws++; nvn_front_count(0, 1);
        break;
    case OP_DRAW_ELEMENTS: {
        unsigned t = (unsigned)a[1] < 3 ? (unsigned)a[1] : 1;
        int count = (int)a[2];
        if (count <= 0 || !a[3]) { if (g_ov_phase == 1) break; int dtag = nvn_front_draw_tag(); if (dtag) dt_vk(dtag, nvn_front_draw_tag_next(), 0, m, 0, NULL); R.frame_skipped++; nvn_front_count(1, 1); break; }
        if (t == 0 && !D.has_iu8) { nvn_vk_missing("8-bit indices on a GPU without VK_EXT_index_type_uint8"); break; }
        BufRef ib;
        if (g_ov_phase != 2) { g_rk = RK_IB; buf_ref(a[3], (uint64_t)count << t, (uint64_t)1 << t, &ib); g_dp_ib = ib; }    /* before the draw is prepared: a ring wrap submits */
        if (g_ov_phase == 1) { draw_prepare((unsigned)a[0]); break; }      /* OVERLAP 4: capture only (the index range is in the packet) */
        { LONG64 t0 = tk(); int ok = draw_prepare((unsigned)a[0]); g_tm[8] += tk() - t0; if (g_ov_phase == 2 && g_dp_cur) ib = g_dp_cur->ib; { int dtag = nvn_front_draw_tag(); if (dtag) dt_vk(dtag, nvn_front_draw_tag_next(), ok, m, 1, &ib); } if (splat_passlog_full()) dt_vk(0, (int)R.frame_draws, ok, m, 1, &ib); if (!ok) { R.frame_skipped++; nvn_front_count(1, 1); break; } }
        vkCmdBindIndexBuffer(R.cmd, ib.buf, ib.off, t == 0 ? VK_INDEX_TYPE_UINT8_EXT : t == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        if (D.has_ckpt) ckpt_mark(1, (unsigned)a[0], (uint32_t)count, (uint32_t)a[6], 0, (int32_t)a[4], t);
        if (!splat_draw_skip(R.frame_draws)) { vkCmdDrawIndexed(R.cmd, (uint32_t)count, (uint32_t)a[6], 0, (int32_t)a[4], (uint32_t)a[5]); dtm_draw((uint32_t)count, (uint32_t)a[6]); }
        R.frame_draws++; g_cmd_draws++; nvn_front_count(0, 1);
        break;
    }
    case OP_COPY_BUF_TEX: CB_WHY(CBW_TEX, 0, 0); cb_sync(); if (g_cb_nkept) cb_kept_all(3); copy_buf_tex(m); break;
    case OP_COPY_TEX_BUF: {                        /* a0 texture, a3 buffer address, a5 / a6 the strides of its command buffer; blob: view, region (as nvn_gl.c) */
        if (splat_passlog_on() && nvn_front_tex_alive(P(a[0]))) { Tex *tt = P(a[0]); printf("splat_tcopy: draws so far %lld: texture %dx%d f0x%x mem %p -> buffer %llx\n", (long long)R.frame_draws, tt->b.width, tt->b.height, tt->b.format, (void *)tt->mem, (unsigned long long)a[3]); }      /* E037 */
        Tex *t = P(a[0]);
        View v;
        int r[6];
        if (!nvn_front_tex_alive(t) || !a[3]) break;
        memcpy(&v, blob, sizeof v); memcpy(r, blob + 24, 24);
        CB_WHY(CBW_TEX, a[3], 0); cb_sync();
        if (g_cb_nkept) cb_kept_all(3);
        read_region(t, &v, r, P(a[3]), (int64_t)a[5], (int64_t)a[6]);     /* PR #14 (xtlg511): the strides of its own command buffer */
        R.gen++; rww_unknown();                   /* guest memory changed: ranges are streamed again */
        break;
    }
    case OP_COPY_TEX_TEX: {
        Tex *s = P(a[0]), *d = P(a[3]);
        View sv, dv;
        int sr[6], dr[6];
        if (!nvn_front_tex_alive(s) || !nvn_front_tex_alive(d)) break;
        memcpy(&sv, blob, sizeof sv); memcpy(sr, blob + 24, 24); memcpy(&dv, blob + 48, sizeof dv); memcpy(dr, blob + 72, 24);
        if (a[6] & 4) { dr[0] += dr[3]; dr[3] = -dr[3]; }
        if (a[6] & 8) { dr[1] += dr[4]; dr[4] = -dr[4]; }
        e035_note(d, "copy texture to texture: destination", dr[0], dr[1], dr[3], dr[4]);
        blit_tex(s, &sv, sr, d, &dv, dr, (int)(a[6] & 1));
        break;
    }
    case OP_DOWNSAMPLE: {
        Tex *s = P(a[0]), *d = P(a[1]);
        if (!nvn_front_tex_alive(s) || !nvn_front_tex_alive(d)) break;
        int sr[6] = {0, 0, 0, s->b.width, s->b.height, 1}, dr[6] = {0, 0, 0, d->b.width, d->b.height, 1};
        blit_tex(s, NULL, sr, d, NULL, dr, 0);
        break;
    }
    case OP_CLEARTEX: {                            /* a0 texture, a4 channel mask, a5 0 float / 1 int / 2 uint, a6 whole level; blob: view, region, colour (as nvn_gl.c) */
        Tex *t = P(a[0]);
        View v;
        int r[6];
        Fmt f;
        if (!nvn_front_tex_alive(t)) break;
        memcpy(&v, blob, sizeof v); memcpy(r, blob + 24, 24);
        e035_note(t, "clear texture", r[0], r[1], r[3], r[4]);
        int level = (v.set & 0x81) == 0x81 ? v.lvl0 : 0, layer = (v.set & 0x82) == 0x82 ? v.lay0 : 0;
        int whole = a[6] || (r[0] == 0 && r[1] == 0 && r[2] == 0 && r[3] >= lvl_(t->b.width, level) && r[4] >= lvl_(t->b.height, level));
        pass_end();
        /* 2026-12-09 (Plaza start: one ClearTexture cost 312 ms): a texture with no image yet was made AND read from guest
         * memory, then overwritten by this clear. A whole-texture clear (one level, one layer) marks it GPU-written first,
         * so its image is made without the read; undone below if the clear cannot be done. SPLAT_CLEAR_NOREAD=0: off. */
        static int noread = -1; if (noread < 0) { const char *e = getenv("SPLAT_CLEAR_NOREAD"); noread = !(e && *e == '0'); }
        int skip_read = noread && whole && !t->gpu_written && nvn_front_tex_levels(t) == 1 && nvn_front_tex_layers(t) == 1;
        if (skip_read) { gw_note(t, "clear (skip_read)"); t->gpu_written = 1; }
        VTex *vt = vt_get(t);
        int comps = t->b.format >= 1 && t->b.format <= 0x30 ? (t->b.format - 1) / 12 + 1 : 4;
        if (vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !nvn_front_fmt(t->b.format, &f) || f.kind == 4 || vt->decode || vt->expand) { if (skip_read) { t->gpu_written = 0; t->dirty = 1; } nvn_vk_missing("nvnCommandBufferClearTexture of a depth, compressed or 3-component texture"); break; }
        if (!whole || ((unsigned)a[4] & ((1u << comps) - 1)) != (1u << comps) - 1) { if (skip_read) { t->gpu_written = 0; t->dirty = 1; } nvn_vk_missing("nvnCommandBufferClearTexture of a part of a level or with a partial channel mask"); break; }
        cmd_begin();
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)level, 1, (uint32_t)(vt->is3d ? 0 : layer), 1};
        VkClearColorValue cv;
        memcpy(&cv, blob + 48, 16);
        CKPT_OP("clear of a texture (image, level, layer)", vt->img, sr.baseMipLevel, sr.baseArrayLayer, 0);
        vkCmdClearColorImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &sr);
        gw_note(t, "ClearTexture"); t->gpu_written = 1; t->uploaded = 1;
        break;
    }
    case OP_CALL: for (int i = 0; i < (int)a[0]; i++) { uint64_t h; memcpy(&h, blob + i * 8, 8); if (depth < 8) replay(h, depth + 1); } break;
    /* Splat2nRecomp: counters and report values, as nvn_gl.c writes them: {counter, timestamp ns} (statistics counters read 0) */
    /* 2026-11-26 (Inkling body missing): a statistics counter (samples passed = occlusion query, primitives, ...) that always
     * reads 0 tells the game "nothing visible" and it stops drawing what it tested. With SPLAT_FAKE_COUNTERS (default 1) each
     * counter grows by 0x10000 per report and goes back to 0 on reset: any before/after difference is > 0, i.e. visible. */
    case OP_COUNTER_RESET: if (a[0] < 17) g_fake_counter[a[0]] = 0; if (a[0] == 1 && g_oq_on > 0) { if (!R.recording) cmd_begin(); oq_event(2, 0, 0); } break;
    case OP_COUNTER_REPORT: case OP_REPORT_VALUE: if (a[1]) {
        static int fake = -1; if (fake < 0) { const char *e = getenv("SPLAT_FAKE_COUNTERS"); fake = e ? atoi(e) != 0 : 1; }
        LARGE_INTEGER q, f; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
        {   /* 2026-11-26 (scene at 960x540): the game times its GPU work with these timestamps and lowers its render resolution
             * when it looks slow; ours are wall-clock times of our (slow) replay. SPLAT_GPU_TS (default 1): within one frame each
             * timestamp is 10 us after the previous one, starting from the real time of the frame's first report. */
            static int gts = -1; static long long ts_frame = -1; static uint64_t ts_last;
            if (gts < 0) { const char *e = getenv("SPLAT_GPU_TS"); gts = e ? atoi(e) != 0 : 1; }
            if (gts) {
                uint64_t now = (uint64_t)((double)q.QuadPart * 1e9 / (double)f.QuadPart); long long fr = nvn_front_frame_next();
                if (fr != ts_frame || now < ts_last) { ts_frame = fr; ts_last = now > ts_last ? now : ts_last + 10000; } else ts_last += 10000;
                q.QuadPart = (LONGLONG)((double)ts_last * (double)f.QuadPart / 1e9);
            }
        }
        uint64_t cnt =m->op == OP_REPORT_VALUE ? (uint32_t)a[0] : (fake && a[0] > 0 && a[0] < 15) ? (g_fake_counter[a[0]] += 0x10000) : 0;
        uint64_t d[2] = {cnt, (uint64_t)((double)q.QuadPart * 1e9 / (double)f.QuadPart)};
        if (m->op == OP_COUNTER_REPORT && a[0] == 1 && g_oq_on > 0) {      /* E031: written when the GPU has run the draws before it */
            if (!R.recording) cmd_begin();
            if (!oq_event(1, a[1], d[1])) { d[0] = g_oq_total; memcpy(P(a[1]), d, 16); }
        } else memcpy(P(a[1]), d, 16);
        static unsigned seen; if (m->op == OP_COUNTER_REPORT && a[0] < 32 && !(seen & 1u << a[0]) && (seen |= 1u << a[0])) printf("nvn_vk: counter report type %d -> %llu (SPLAT_FAKE_COUNTERS=%d)\n", (int)a[0], (unsigned long long)cnt, fake);
    } break;
    default: { static char msg[OP_COUNT][64]; snprintf(msg[m->op % OP_COUNT], 64, "nvnCommandBuffer%s", nvn_front_op_name(m->op)); nvn_vk_missing(msg[m->op % OP_COUNT]); break; }
    }
}
/* OVERLAP step 4 (2026-12-16, SPLAT_OVERLAP=1): a batch is walked twice. The capture walk (g_ov_phase 1) runs the state
 * commands, the guest-memory commands and each draw's capture (packets); the record walk (2) restores the NVN state of
 * the segment's start, runs the state commands again, the Vulkan commands and each draw's record from its packet. A
 * command that needs the GPU to have run what came before (dispatch, texture read-back, ClearTexture, a fence, anything
 * not classified) ends the segment: the record walk catches up, the command runs as before (phase 0). So do a ring wrap,
 * a compute sync and a compute-buffer assembly met during the capture. */
enum { OVC_BOTH, OVC_CAP, OVC_REC, OVC_FLUSH };
static int g_mtrec;      /* (defined below: -1 until read) */
static int ov_class(const Cmd *m) {
    switch (m->op) {
    case OP_COPY_BUF_BUF: case OP_UPDATE_UBO: case OP_CLEAR_BUF: case OP_REPORT_VALUE: case OP_BARRIER: case OP_COPY_BUF_TEX: return OVC_CAP;
    case OP_COUNTER_REPORT: return m->a[0] == 1 && g_oq_on > 0 && m->a[1] ? OVC_REC : OVC_CAP;
    case OP_CLEARCOLOR: case OP_CLEARDS: case OP_COPY_TEX_TEX: case OP_DOWNSAMPLE: return OVC_REC;      /* (their textures are checked in the capture walk) */
    case OP_CLEARTEX: return OVC_REC;
    case OP_FENCE: return OVC_REC;      /* (the capture names the fence's ticket; the submission is the record walk's) */
    case OP_DISPATCH: { static int sp = -1; if (sp < 0) sp = getenv("SPLAT_MTREC_DISPSPLIT") && atoi(getenv("SPLAT_MTREC_DISPSPLIT")) > 0; return g_mtrec > 1 && sp ? OVC_BOTH : OVC_FLUSH; }      /* MTREC 3: SPLAT_MTREC_DISPSPLIT=1 captures + records a dispatch like a draw (no segment end); A07: no gain (those drains were short), off */
    case OP_COPY_TEX_BUF: return OVC_FLUSH;
    case OP_COUNTER_RESET: case OP_CALL: case OP_TARGETS: case OP_DRAW_ARRAYS: case OP_DRAW_ELEMENTS: return OVC_BOTH;      /* (each handles the phase itself) */
    case OP_NOP: case OP_DEBUG: case OP_DISCARD: case OP_CONSDILATE: case OP_SUBPIXEL: case OP_TEXPOOL: case OP_SMPPOOL: case OP_PROGRAM: case OP_UBO: case OP_SSBO:
    case OP_TEXTURES: case OP_VBUF: case OP_VATTR: case OP_VSTREAM: case OP_BLEND: case OP_COLOR: case OP_CHANMASK: case OP_MULTISAMPLE: case OP_POLYGON:
    case OP_DEPTHSTENCIL: case OP_VIEWPORTS: case OP_SCISSORS: case OP_DEPTHRANGES: case OP_STENCIL_REF: case OP_STENCIL_VMASK: case OP_STENCIL_MASK:
    case OP_BLENDCOLOR: case OP_ALPHAREF: case OP_POINTSIZE: case OP_LINEWIDTH: case OP_POLYOFFSET: case OP_SAMPLEMASK: case OP_RASTDISCARD: case OP_DEPTHCLAMP:
    case OP_PRIMRESTART: case OP_PATCHSIZE: case OP_IMAGES: case OP_WAITSYNC: case OP_CONSRASTER: case OP_DEPTHBOUNDS: case OP_RENDER_ENABLE: case OP_ROWSTRIDE: case OP_IMAGESTRIDE:
        return OVC_BOTH;
    default: return OVC_FLUSH;
    }
}
static void exec_(const Cmd *m, int depth);
static __declspec(thread) LONG64 g_ov_seq, g_ov_hi; static LONG64 g_ov_lo; static int g_ov_stop;
static volatile LONG64 g_ov_rel; static LONG64 g_ov_tcap, g_ov_wb_seq = -1, g_ov_wb_end = 0x7fffffffffffffffLL, g_ov_rec_seq = -1, g_ov_t0;
static uint64_t g_ov_base; static LONG64 g_ov_bframe = -1; static int g_ov_relmode;
static LONG64 g_ovs_wb_n, g_ovs_wb_pos, g_ovs_wb_open, g_ovs_wb_endpos;
static LONG64 g_ovs_rel[3], g_ovs_rel_tk, g_ovs_batch_tk, g_ovs_last_ops, g_ovs_ops, g_ovs_norel[4];
static void ov_try_release(int where); static LONG64 g_ov_tcur, g_ov_ropen0;
typedef struct { const Cmd *m; int depth; } OvOp;
static LONG64 g_ovs_fop[OP_COUNT];      /* MTREC step 3: segment ends per command */
static OvOp *g_ovq; static int g_ovq_cap;      /* the capture walk's commands in order (CALLs flattened): the record walks run slices of it */
static void ov_seg_reset(LONG64 lo);
static void ov_cap_tex(Tex *t) { if (nvn_front_tex_alive(t)) vt_get(t); }
static void exec_ov_(const Cmd *m, int depth);
static void ov_publish(LONG64 n);
static int g_mtrec;      /* (defined below: -1 until read) */
static void exec_ov(const Cmd *m, int depth) {
    if (g_ov_phase != 1 || g_mtrec < 2) { exec_ov_(m, depth); return; }
    LONG64 seq = g_ov_seq;
    exec_ov_(m, depth);
    ov_publish(seq + 1);      /* MTREC 2: the op is captured (a CALL: after its commands; the record walk skips CALLs) */
}
static void exec_ov_(const Cmd *m, int depth) {
    LONG64 seq = g_ov_seq++;
    const uint64_t *a = m->a;
    if (g_ov_phase == 2) {
        if (m->op == OP_CALL) return;      /* (its commands follow it in the list) */
        g_ov_cur = seq; g_ov_op = m->op; up_flush_upto(seq);
        int c = ov_class(m);
        if (c == OVC_CAP || c == OVC_FLUSH) return;      /* done in the capture walk (a flush op ran there, after a catch-up) */
        if (m->op == OP_COUNTER_RESET) { if (a[0] == 1 && g_oq_on > 0) { if (!R.recording) cmd_begin(); oq_event(2, 0, 0); } return; }
        exec_(m, depth);
        return;
    }
    g_ov_cur = seq; g_ov_op = m->op;
    if (seq >= g_ovq_cap) g_ovq = arena_grow(g_ovq, &g_ovq_cap, (int)seq + 1, sizeof *g_ovq);
    g_ovq[seq].m = m; g_ovq[seq].depth = depth;
    int c = ov_class(m);
    if (c == OVC_FLUSH) {      /* the GPU must have run what came before: catch up, run it as before, a new segment after it */
        ov_flush_to(seq); g_ovs_flush[3]++; if (m->op < OP_COUNT) g_ovs_fop[m->op]++;
        g_ov_phase = 0; g_up_defer--; exec_(m, depth); g_up_defer++; g_ov_phase = 1;
        ov_seg_reset(seq + 1);      /* the next segment starts after it, with the state as it is now */
        return;
    }
    if (c == OVC_REC) {      /* the capture part: the textures the command will ask for */
        if (m->op == OP_CLEARCOLOR || m->op == OP_CLEARDS) { for (int i = 0; i < RN.ncol; i++) ov_cap_tex(RN.col[i].tex); ov_cap_tex(RN.depth.tex); }
        else if (m->op == OP_COPY_TEX_TEX) { ov_cap_tex(P(a[0])); ov_cap_tex(P(a[3])); }
        else if (m->op == OP_DOWNSAMPLE) { ov_cap_tex(P(a[0])); ov_cap_tex(P(a[1])); }
        else if (m->op == OP_FENCE) { SyncObj *o = P(a[0]); if (o && g_ov_tcur > 0 && (uint32_t)o->ov_gen == (uint32_t)a[1]) InterlockedExchange64(&o->ov_need, g_ov_tcur); }
        else if (m->op == OP_CLEARTEX) {      /* as the command: a whole-texture clear of a texture with no image is made without a read */
            Tex *t = P(a[0]); View v; int r[6];
            if (!nvn_front_tex_alive(t)) return;
            memcpy(&v, BLOB(m), sizeof v); memcpy(r, BLOB(m) + 24, 24);
            int level = (v.set & 0x81) == 0x81 ? v.lvl0 : 0;
            int whole = a[6] || (r[0] == 0 && r[1] == 0 && r[2] == 0 && r[3] >= lvl_(t->b.width, level) && r[4] >= lvl_(t->b.height, level));
            static int noread = -1; if (noread < 0) { const char *e = getenv("SPLAT_CLEAR_NOREAD"); noread = !(e && *e == '0'); }
            if (noread && whole && !t->gpu_written && nvn_front_tex_levels(t) == 1 && nvn_front_tex_layers(t) == 1) { gw_note(t, "noread whole"); t->gpu_written = 1; }
            vt_get(t);
        }
        return;
    }
    if (m->op == OP_COUNTER_RESET) { if (a[0] < 17) g_fake_counter[a[0]] = 0; return; }
    exec_(m, depth);
    if (m->op == OP_TARGETS) {      /* OVERLAP 5: the last pass with linear targets (written back for the game) and the command that ends it */
        int lin = 0; for (int i = 0; i < RN.ncol; i++) { Tex *t = RN.col[i].tex; if (nvn_front_tex_alive(t) && (t->b.flags & 0x50)) { lin = 1;
            static int nl; if (nl++ < 16) printf("splat_ovwb: frame %lld linear target %dx%d f0x%x flags 0x%x stride %d mem %p storage %zu (page offset %u)%c", (long long)g_rframe, t->b.width, t->b.height, t->b.format, t->b.flags, (int)t->b.stride, (void *)t->mem, (size_t)t->storage, (unsigned)((uintptr_t)t->mem & 4095), 10); } }
        if (lin && g_ov_wbguard) for (int i = 0; i < RN.ncol; i++) { Tex *t = RN.col[i].tex;
            if (nvn_front_tex_alive(t) && (t->b.flags & 0x50) && t->mem && t->b.stride > 0) { uint64_t span = (uint64_t)t->b.stride * (uint64_t)(t->b.height > 0 ? t->b.height : 1);
                if (span <= (256u << 10) && span <= t->storage) wbg_guard(t->mem, span, -2, t->storage); } }
        if (lin) { g_ov_wb_seq = seq; g_ov_wb_end = 0x7fffffffffffffffLL; } else if (g_ov_wb_seq >= 0 && g_ov_wb_end > seq) g_ov_wb_end = seq;
    }
}
static void exec(const Cmd *m, int depth) {
    if (g_ov_phase) { exec_ov(m, depth); return; }
    int g = m->op == OP_COPY_BUF_BUF || m->op == OP_UPDATE_UBO || m->op == OP_CLEAR_BUF || m->op == OP_COPY_TEX_BUF || m->op == OP_COUNTER_REPORT || m->op == OP_REPORT_VALUE;
    if (!g || !ov_on()) { exec_(m, depth); return; }
    OV_BEGIN(); exec_(m, depth); OV_END(OVK_OPS);
}
static void replay(uint64_t handle, int depth) {
    size_t len = 0;
    uint8_t *data = nvn_front_list(handle, &len);
    if (!data) { static int n; n++; if (n <= 40 || !(n & (n - 1))) { int r1_ra_phase(void); char why[300]; nvn_front_list_why(handle, why, sizeof why); printf("nvn_vk: command handle %llx is unknown or expired (%d so far; depth %d, run-ahead phase at the replay %d): %s\n", (unsigned long long)handle, n, depth, r1_ra_phase(), why); } return; }
    for (size_t off = 0; off + sizeof(Cmd) <= len;) {
        const Cmd *m = (const Cmd *)(data + off);
        if (m->size < sizeof(Cmd)) break;
        if (g_ov_stop) break;
        if (m->op == OP_CALL || m->op >= OP_COUNT) exec(m, depth);
        else { LONG64 to = tk(); exec(m, depth); g_op_tk[m->op] += tk() - to; g_op_n[m->op]++; }      /* 2026-12-09: where batch replay time goes, per command */
        off += m->size;
    }
}
/* OVERLAP 4: the NVN state block of R (tpool .. image_stride) is restored at each record walk's start */
#define OV_ST0 ((char *)&RN)
#define OV_STN sizeof(RNState)
static char *g_ov_snap, *g_ov_keep; static const uint64_t *g_ov_h; static int g_ov_hn;
static LONG64 g_ovs_batches, g_ovs_walks, g_ovs_pk, g_ovs_bad;
static LONG64 g_ovs_rec_tk;      /* MTREC step 0: time in record walks (the rest of a batch = capture) */
/* MTREC step 2 (SPLAT_MTREC=2): ops below g_cap_pub are captured (published by the capture thread); ops below g_rec_pos are
 * recorded. The record thread follows the capture inside a segment; a segment end waits for it (a drain). */
static volatile LONG64 g_cap_pub, g_rec_pos, g_rec_lo, g_rec_hi;
static volatile LONG g_rec_sleep; static HANDLE g_rec_wake;
static int g_mtrec = -1;
static void ov_seg_reset(LONG64 lo) { g_ov_lo = lo; memcpy(g_ov_snap, OV_ST0, OV_STN); if (g_mtrec > 1) InterlockedExchange64(&g_cap_pub, lo); }
/* MTREC (2026-12-17). Step 1 (SPLAT_MTREC=1): the record walks run on the record thread with its own NVN state block
 * (g_rn_rec); the capture thread waits for each walk to end. Step 2 (SPLAT_MTREC=2): the record thread starts on a
 * segment's first published op and follows the capture op by op (spins, then sleeps on g_rec_wake); the capture waits
 * only at a segment end (ov_flush_to) and at a Vulkan call of its own (mt_catchup). */
static HANDLE g_rec_go, g_rec_done, g_rec_thread;
static LONG64 g_mts_walks, g_mts_viol, g_mts_sleeps, g_mts_drain_tk, g_mts_catch_tk, g_mts_rec_tk;
static DWORD WINAPI rec_thread_main(void *arg) {
    (void)arg; t_rn = &g_rn_rec; g_ov_phase = 2;
    for (;;) {
        WaitForSingleObject(g_rec_go, INFINITE);
        LONG64 i = g_rec_lo, hi;
        for (;;) {
            hi = g_rec_hi;
            if (i >= hi) break;
            if (i >= g_cap_pub) {      /* caught up with the capture: spin a little, then sleep until it publishes or ends the segment */
                int k = 0; while (k < 4000 && i >= g_cap_pub && i < g_rec_hi) { YieldProcessor(); k++; }
                if (i < g_cap_pub || i >= g_rec_hi) continue;
                InterlockedExchange(&g_rec_sleep, 1);
                if (i >= g_cap_pub && i < g_rec_hi) { g_mts_sleeps++; WaitForSingleObject(g_rec_wake, 2); }
                InterlockedExchange(&g_rec_sleep, 0);
                continue;
            }
            _ReadWriteBarrier();
            LONG64 t0 = tk();
            g_ov_seq = i; exec_ov(g_ovq[i].m, g_ovq[i].depth); g_ov_rec_seq = i;
            if (!(i & 31) && g_ov_tcap > g_ov_rel) ov_try_release(1);
            g_mts_rec_tk += tk() - t0;
            i++; InterlockedExchange64(&g_rec_pos, i);
        }
        up_flush_upto(hi - 1);
        SetEvent(g_rec_done);
    }
    return 0;
}
static int mtrec_on(void) {
    if (g_mtrec < 0) {
        const char *e = getenv("SPLAT_MTREC"); g_mtrec = e ? atoi(e) : 2;      /* 2026-12-17: on by default (A07 / A04b / Mission04 checked); SPLAT_MTREC=0 off, =1 synchronous */
        if (g_mtrec > 0) {
            g_rec_go = CreateEventA(NULL, FALSE, FALSE, NULL); g_rec_done = CreateEventA(NULL, FALSE, FALSE, NULL); g_rec_wake = CreateEventA(NULL, FALSE, FALSE, NULL);
            g_rec_thread = g_rec_go && g_rec_done && g_rec_wake ? CreateThread(NULL, 1 << 20, rec_thread_main, NULL, 0, &g_rec_tid) : NULL;
            if (!g_rec_thread) { g_mtrec = 0; printf("splat_mtrec: no record thread (off)%c", 10); }
            else { SetThreadPriority(g_rec_thread, GetThreadPriority(GetCurrentThread())); printf("splat_mtrec: on (mode %d: %s)%c", g_mtrec, g_mtrec > 1 ? "the record thread follows the capture" : "record walks on the record thread, capture waits", 10); }
            fflush(stdout);
        }
    }
    return g_mtrec > 0;
}
static void rec_poke(void) { if (g_rec_sleep && InterlockedExchange(&g_rec_sleep, 0)) SetEvent(g_rec_wake); }
static void ov_publish(LONG64 n) {      /* capture thread: ops below n are captured */
    if (n <= g_cap_pub) return;
    if (!g_seg_live) {      /* the segment's first op: the record thread starts from the segment's start state */
        memcpy(&g_rn_rec, g_ov_snap, OV_STN); g_rec_lo = g_ov_lo; g_rec_hi = 0x7fffffffffffffffLL; g_rec_pos = g_ov_lo;
        g_seg_live = 1; t_cap_live = 1;
        InterlockedExchange64(&g_cap_pub, n); SetEvent(g_rec_go); return;
    }
    InterlockedExchange64(&g_cap_pub, n); rec_poke();
}
static void mt_catchup(int line) {      /* capture thread, a Vulkan call while the record thread walks: let it record what is published first */
    LONG64 t0 = tk();
    g_mts_viol++;
    { static int nl; if (nl++ < 40) { printf("splat_mtrec: capture-side Vulkan call at line %d (op %d, frame %lld): waits for the record thread%c", line, g_ov_op, (long long)g_rframe, 10); fflush(stdout); } }
    while (g_rec_pos < g_cap_pub) YieldProcessor();
    g_mts_catch_tk += tk() - t0;
}
static void ov_flush_to(LONG64 hi) {      /* the record walk of the segment [g_ov_lo, hi); then hi starts a new one */
    if (g_ov_phase != 1) return;
    if (hi > g_ov_lo) {
        LONG64 seq = g_ov_seq, cur = g_ov_cur;
        int mt = mtrec_on();
        char *cap, *rec;      /* the state the capture walk has now; the state the record walk ended in */
        if (mt) { cap = OV_ST0; rec = (char *)&g_rn_rec; }
        else { memcpy(g_ov_keep, OV_ST0, OV_STN); memcpy(OV_ST0, g_ov_snap, OV_STN); cap = g_ov_keep; rec = OV_ST0; g_ov_phase = 2; }
        g_ov_hi = hi;
        LONG64 rt0_ = tk();
        if (mt) {
            if (!g_seg_live) { memcpy(&g_rn_rec, g_ov_snap, OV_STN); g_rec_lo = g_ov_lo; g_rec_pos = g_ov_lo; g_rec_hi = hi; g_seg_live = 1; InterlockedExchange64(&g_cap_pub, hi); SetEvent(g_rec_go); }
            else { InterlockedExchange64(&g_rec_hi, hi); if (g_cap_pub < hi) InterlockedExchange64(&g_cap_pub, hi); rec_poke(); }
            WaitForSingleObject(g_rec_done, INFINITE);
            g_seg_live = 0; t_cap_live = 0; g_mts_walks++;
            g_mts_drain_tk += tk() - rt0_;
        }
        else {
            for (LONG64 i = g_ov_lo; i < hi; i++) {
                g_ov_seq = i; exec_ov(g_ovq[i].m, g_ovq[i].depth); g_ov_rec_seq = i;
                if (!(i & 31) && g_ov_tcap > g_ov_rel) ov_try_release(1);
            }
            up_flush_upto(hi - 1);
        }
        g_ovs_rec_tk += tk() - rt0_;
        g_ov_phase = 1; g_ov_seq = seq; g_ov_cur = cur;
        if (memcmp(cap, rec, OV_STN)) {      /* the record walk must end in the state the capture walk had */
            g_ovs_bad++;
            static int nl; if (nl++ < 12) {
                size_t o = 0; while (o < OV_STN && cap[o] == rec[o]) o++;
                #define OFS(f) (long)((char *)&RN.f - OV_ST0)
                printf("splat_overlap: state differs after a record walk (batch %u, segment to %lld, op %d) at byte %zu; fields: prog %ld ubo %ld ssbo %ld vbuf %ld nvn_tex %ld c2 %ld tex_int %ld vattr %ld vstream %ld ds %ld sref %ld blend %ld viewport %ld scissor %ld ncol %ld col %ld depth %ld row_stride %ld%c",
                       g_ov_batch, (long long)hi, g_ov_op, o, OFS(prog), OFS(ubo), OFS(ssbo), OFS(vbuf), OFS(nvn_tex), OFS(c2), OFS(tex_int), OFS(vattr), OFS(vstream), OFS(ds), OFS(sref), OFS(blend), OFS(viewport), OFS(scissor), OFS(ncol), OFS(col), OFS(depth), OFS(row_stride), 10);
                #undef OFS
            }
        }
        if (!mt) memcpy(OV_ST0, g_ov_keep, OV_STN);
        g_ovs_walks++;
    }
    ov_seg_reset(hi);
}
/* OVERLAP 5 (SPLAT_OVERLAP=2): the game's SyncWait on a fence is answered (nvn_gl.c sync_wait, game thread) once the
 * render thread has published a release ticket >= the submit jobs posted before that fence. A ticket is released when its
 * batch has been CAPTURED (every guest read done; the record walk may still run) and the GPU results the lag rule of
 * SPLAT_SYNC_LAG (1 + 32) makes the game wait for are in: every submission of earlier frames finished and collected, and
 * this frame's write-back passes (E026 SH: linear targets) recorded, submitted and collected. Asked at the capture's end,
 * every 32 commands of the record walk and at the batch end. */
LONG64 nvn_vk_ov_rel_now(void) { return g_ov_rel; }
static HANDLE g_ov_ev; static volatile LONG64 g_ov_jobdone; static volatile LONG g_ov_live;
/* game thread (nvn_gl.c sync_wait): 1 = the ticket is released (its batch captured); 0 = take the queue (its job finished
 * without a release, release mode off, or 200 ms passed) */
int nvn_vk_ov_wait(LONG64 need) {
    if (!g_ov_live || !g_ov_ev || need == 0x7fffffffffffffffLL) return 0;
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        if (need <= *(volatile LONG64 *)&g_ov_rel) return 1;
        if (need <= *(volatile LONG64 *)&g_ov_jobdone) return need <= *(volatile LONG64 *)&g_ov_rel;
        if (GetTickCount64() - t0 > 200) return 0;
        WaitForSingleObject(g_ov_ev, 2);
    }
}
int nvn_vk_ov_released(LONG64 need) { return need <= *(volatile LONG64 *)&g_ov_rel; }
static void vk_poll_done(void);
static void ov_try_release(int where) {
    if (!g_ov_relmode || g_ov_tcap <= g_ov_rel) return;
    if ((nvn_sync_lag_bits() & 33) != 33) { g_ovs_norel[0]++; return; }      /* only with the lag rule it was written for */
    if (!(g_seg_live && GetCurrentThreadId() != g_rec_tid)) vk_poll_done();      /* (MTREC: the fences are the record thread's while it walks) */
    if (R.done < g_ov_base) { g_ovs_norel[1]++; return; }
    if (!(g_ov_wbguard && g_wbg_render_opens == g_ov_ropen0)) for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && g_wb[i].n) { g_ovs_norel[2]++; return; }
    if (g_ov_wbguard && g_wbg_render_opens == g_ov_ropen0) goto release;      /* OVERLAP 3: the game waits at the guarded pages instead */
    if ((R.recording && g_wb[R.cur].n) || g_wb_ntgt || (g_ov_wb_seq >= 0 && g_ov_rec_seq < g_ov_wb_end)) { g_ovs_norel[3]++; return; }
release:
    InterlockedExchange64(&g_ov_rel, g_ov_tcap); if (g_ov_ev) SetEvent(g_ov_ev);
    g_ovs_rel[where]++; g_ovs_rel_tk += tk() - g_ov_t0;
}
static int ov_batch_on(void) {
    static int on = -1;
    if (on < 0) { int mt_ = !getenv("SPLAT_MTREC") || atoi(getenv("SPLAT_MTREC")) > 1; on = getenv("SPLAT_OVERLAP") ? atoi(getenv("SPLAT_OVERLAP")) : mt_ ? 3 : 0;      /* 2026-12-17: with the streaming record thread, release mode 3 by default (A07 / A04b 2 pairs: frame -2.4..-7.4 %); SPLAT_OVERLAP=0: walks only */
        if (!on && (!getenv("SPLAT_MTREC") || atoi(getenv("SPLAT_MTREC")) > 0)) on = 1; g_ov_relmode = on >= 2; g_ov_wbguard = on >= 3; if (g_ov_relmode) { g_ov_ev = CreateEventA(NULL, FALSE, FALSE, NULL); InterlockedExchange(&g_ov_live, 1); } if (on > 0) { printf("splat_overlap: on (each batch: capture walk, then record walk)%s%c", g_ov_relmode ? "; the game's fence wait is answered after the capture" : "", 10); fflush(stdout); } }
    return on && !D.has_ckpt && !splat_passlog_on() && !nvn_front_draw_tag() && !g_szf_w;
}
static void ov_batch(const uint64_t *h, int n, LONG64 ticket) {
    if (!g_ov_snap) { g_ov_snap = malloc(OV_STN); g_ov_keep = malloc(OV_STN); if (!g_ov_snap || !g_ov_keep) vkd_fail("overlap: out of memory"); }
    g_ov_batch++; g_ovs_batches++; g_ov_t0 = tk(); g_ov_tcur = g_ov_relmode ? ticket : 0;
    if ((LONG64)g_rframe != g_ov_bframe) { g_ov_bframe = (LONG64)g_rframe; g_ov_base = R.serial + (R.recording ? 1 : 0); }      /* earlier frames: everything submitted or recorded so far */
    g_ov_wb_seq = -1; g_ov_wb_end = 0x7fffffffffffffffLL; g_ov_rec_seq = -1; g_ov_ropen0 = g_wbg_render_opens;
    g_ov_h = h; g_ov_hn = n; g_ov_seq = 0; g_pk_n = g_pk_rd = 0; g_rsa_n = g_dta_n = g_bfa_n = 0; g_ovt_n = g_ovt_rd = 0; g_otx_n = g_otx_rd = 0; g_cpk_n = g_cpk_rd = 0;
    mtrec_on(); g_cap_pub = 0; g_seg_live = 0;
    if (g_upq_n) up_flush();
    g_ov_phase = 1; g_up_defer++;
    ov_seg_reset(0);
    for (int i = 0; i < n; i++) replay(h[i], 0);
    g_ovs_ops += g_ov_seq; g_ovs_last_ops += g_ov_seq - g_ov_lo;
    if (g_ov_wb_seq >= 0) { g_ovs_wb_n++; g_ovs_wb_pos += g_ov_seq ? 1000 * g_ov_wb_seq / g_ov_seq : 0; if (g_ov_wb_end == 0x7fffffffffffffffLL) g_ovs_wb_open++; else g_ovs_wb_endpos += g_ov_seq ? 1000 * g_ov_wb_end / g_ov_seq : 0; }      /* (the last segment's share: what can overlap) */
    if (ticket > 0) { g_ov_tcap = ticket; ov_try_release(0); }
    ov_flush_to(g_ov_seq);
    g_up_defer--; g_ov_phase = 0;
    ov_try_release(2);
    g_ovs_batch_tk += tk() - g_ov_t0;
    g_ovs_pk += g_pk_n;
    if (g_pk_rd != g_pk_n || g_ovt_rd != g_ovt_n || g_otx_rd != g_otx_n || g_cpk_rd != g_cpk_n) { static int nl; if (nl++ < 10) printf("splat_overlap: batch %u: %d packets made, %d used%c", g_ov_batch, g_pk_n, g_pk_rd, 10); g_ovs_bad++; }
    g_pk_n = g_pk_rd = 0; g_rsa_n = g_dta_n = g_bfa_n = 0;
    if (g_upq_n) up_flush();
}

/* ---------------------------------------------------------------- the RBackend members */
static void prewarm_wait(void);
static void vk_poll_done(void);
static void vk_submit(void *arg) {
    if (V.alive) vk_poll_done();                   /* 2026-12-02: finished submissions collected, for the game's SyncWait fast path */
    SubmitJob *j = arg;
    if (!V.alive) return;                          /* after the shutdown at exit: the device is gone */
    prewarm_wait();
    LONG64 t0 = tk();
    cb_sync_batch_start();                         /* what the last batch's dispatches wrote is in guest memory before this batch reads it */
    g_cb_batch++;
    if (g_cb_nkept) cb_kept_age();
    cb_kept_index();
    LONG64 t1 = tk();
    if (g_in_fight) { g_tl_t0 = t0; g_tl_first = g_tl_last = 0; } else g_tl_t0 = 0;
    { LONG64 tb = tk(); nvn_front_batch_begin(); g_be_tk[2] += tk() - tb; }
    R.gen++;                                       /* guest memory may have changed since the last batch */
    if (g_rww < 0) { const char *e = getenv("SPLAT_RING_WW"); g_rww = e ? atoi(e) : 2; }      /* 2026-12-01: 2 (once a frame) by default: Tentakeel Outpost 35-47 -> 50-60 fps, vertex copies 16 -> 1 MB/frame; 0 = off, 1 = every batch */
    {   /* SPLAT_RING_WW=1: refresh every batch; =2 (2026-12-01): once a frame (the first batch of each frame), or after the
         * render thread wrote guest memory it could not name (rww_unknown). A refresh failure turns the cache off until the next. */
        LONG64 tr = tk(); long long fr = nvn_front_frame_next();
        if (g_rww == 1 || (g_rww == 2 && (fr != g_rww_frame || g_rww_need || !g_rww_ok))) { g_rww_ok = g_rww && nvn_front_mem_refresh(); g_rww_frame = fr; g_rww_need = 0; }
        g_rww_ref_tk += tk() - tr; }   /* SPLAT_RING_WW: which heap pages were written since the last batch */
    if (g_scan_on) { LONG64 ts = tk(); Scan s; scan_begin(&s); for (int i = 0; i < j->count; i++) scan_list(j->handles[i], 0, &s); g_tm[9] += tk() - ts; }      /* session 4: what this batch will need goes to the workers before it is replayed */
    { void nvn_front_racechk(const uint64_t *handles, int count, int phase); nvn_front_racechk(j->handles, j->count, 1);      /* round 18, TEST (SSBU_RACECHK) */
      if (ov_batch_on()) ov_batch(j->handles, j->count, j->ticket);      /* OVERLAP 4 (SPLAT_OVERLAP=1) */
      else for (int i = 0; i < j->count; i++) replay(j->handles[i], 0);
      if (g_ov_live && j->ticket > 0) { InterlockedExchange64(&g_ov_jobdone, j->ticket); if (g_ov_ev) SetEvent(g_ov_ev); }      /* OVERLAP 5: a game wait for it takes the queue now */
      nvn_front_racechk(j->handles, j->count, 2); }
    { LONG64 tb = tk(); cb_batch_end(); g_be_tk[1] += tk() - tb; }
    {   /* TEST 2026-12-04, SPLAT_DETERMINISM=1 (with SSBU_SYNC_SUBMIT=1): every batch is finished by the GPU and its results are
         * in guest memory before the game goes on, so what the game reads back never depends on GPU timing (input replays) */
        static int det = -1; if (det < 0) { det = getenv("SPLAT_DETERMINISM") && atoi(getenv("SPLAT_DETERMINISM")); if (det) printf("splat_determinism: on%c", 10); }
        if (det) { cmd_wait_all(); cb_poll(); cb_landing_poll(); }
    }
    g_tm[7] += t1 - t0; g_tm[3] += tk() - t1;
    nvn_front_count(3, 1);
}
static void vk_submit_async(void *arg) { SubmitJob *j = arg; j->handles = (const uint64_t *)(j + 1); vk_submit(j); }
/* Splat2nRecomp (E016): dropping finalized objects whenever the render thread runs dry freed textures that the game was still
 * recording commands for (it runs ahead): a game that calls nvnDeviceApplyDeferredFinalizes (the housekeeping job, in
 * command order) gets its drops only there; the idle drop stays for games that never call it (none seen in 300 frames).
 * SPLAT_IDLE_DROP=1: the old rule. */
static LONG64 g_idle_drops, g_idle_skips;
static void vk_idle(void) {
    if (!V.alive) return;
    cb_poll();
    static int force = -1; static long long seen_n = -1; static LONG64 seen_at;
    if (force < 0) force = getenv("SPLAT_IDLE_DROP") && atoi(getenv("SPLAT_IDLE_DROP"));
    long long n = nvn_front_apply_deferred_count();
    if (n != seen_n) { seen_n = n; seen_at = g_rframe; }
    if (force || n == 0 || g_rframe - seen_at > 300) { g_idle_drops++; nvn_front_take_dead(vk_drop); } else g_idle_skips++;
}
static void vk_housekeeping(void *arg) { (void)arg; if (V.alive) nvn_front_take_dead(vk_drop); }
static void vk_flush(void *arg) { (void)arg; if (V.alive) cmd_submit(NULL, NULL); }
static void vk_finish(void *arg) { (void)arg; if (V.alive) cmd_wait_all(); }
static void vk_fence(void *arg) { SyncJob *j = arg; if (!j->o->dead && V.alive) j->o->s = (void *)(uintptr_t)(cmd_submit(NULL, NULL) + 1); InterlockedDecrement(&j->o->pend); }
/* 2026-12-02: the game thread's SyncWait fast path (nvn_gl.c sync_wait): R.done is raised only after a submission's write-backs
 * and reports are collected (slot_wait_, vk_sync_wait). vk_poll_done (batch start): finished submissions are collected in
 * serial order without waiting, so the fast path sees them. */
int nvn_vk_serial_done(uint64_t serial) { return serial <= *(volatile uint64_t *)&R.done; }
static void vk_poll_done(void) {
    for (;;) {
        int best = -1;
        for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && (best < 0 || R.slot[i].serial < R.slot[best].serial)) best = i;
        if (best < 0 || vkGetFenceStatus(V.device, R.slot[best].fence) != VK_SUCCESS) return;
        slot_wait(&R.slot[best]);
    }
}
/* 2026-12-01, SPLAT_EARLY_SYNC (default 0 = off, test): the game's SyncWait on a fence whose commands are all REPLAYED
 * (recorded and submitted) is answered at once, without waiting for the GPU, when nothing the GPU does for those batches
 * reaches guest memory (no linear-target write-backs, no query reports, no compute buffer waiting to be copied back).
 * Everything else the GPU reads was copied out of guest memory during the replay (stream ring, texture uploads), so the
 * game may reuse its memory. Why: the game waits on the last frame's fence at the start of each frame; that wait made the
 * game, our replay and the GPU run one after another (level 3, slow seconds: SyncWait fence 3.7 ms/frame). Not for
 * QueueWaitSync (server waits). Counts: splat_esync line every 600 waits. */
static int g_esync = -1, g_esync_server;
static LONG64 g_lag_n;
static LONG64 g_esync_early, g_esync_waited;
static int esync_ok(uint64_t want) {
    if (g_cb_pending) return 0;
    for (int i = 0; i < NSLOT; i++) {
        if (!R.slot[i].pending || R.slot[i].serial > want) continue;
        if (g_wb[i].n || (g_oq_on > 0 && g_oq[i].nev)) return 0;
    }
    return 1;
}
static void vk_sync_wait(void *arg) {
    SyncJob *j = arg;
    uint64_t want = (uint64_t)(uintptr_t)j->o->s;
    if (!want || !V.alive) { j->result = 3; return; }       /* never fenced */
    want--;
    { static int wl = -1; if (wl < 0) wl = getenv("SPLAT_WBLOG") != NULL; if (wl) wbd_check(); }
    if (want <= R.done) { j->result = 0; return; }
    if (g_esync < 0) { const char *e = getenv("SPLAT_EARLY_SYNC"); g_esync = e && atoi(e); if (g_esync) { printf("splat_esync: on%c", 10); fflush(stdout); } }
    if (g_esync && !g_esync_server) {
        int ok = esync_ok(want);
        if (ok) g_esync_early++; else g_esync_waited++;
        if ((g_esync_early + g_esync_waited) % 600 == 0) { printf("splat_esync: frame %lld: game SyncWaits answered early %lld, waited for the GPU %lld (write-back / query / compute copy-back)%c", (long long)nvn_front_frame_next(), (long long)g_esync_early, (long long)g_esync_waited, 10); fflush(stdout); }
        if (ok) { j->result = 1; return; }
    }
    /* 2026-12-04, SPLAT_SYNC_LAG=1 (off by default): splat_swait showed the game waiting, at the start of each frame, on the newest
     * fence (made the previous frame, nothing submitted after it): game, replay and GPU ran in series. Such a wait now waits
     * only for the submissions of the frames BEFORE that fence's frame: one frame of GPU work stays in flight, and what the
     * GPU writes back for the guest (linear targets, query reports) reaches the game one frame later. */
    static int said;
    if (!said && sync_lag_on()) { said = 1; printf("splat_synclag: on%c", 10); fflush(stdout); }
    if (sync_lag_on() && !g_esync_server && want == R.serial && g_sub_frame[want & 255] < nvn_front_frame_next()) {
        long long f = g_sub_frame[want & 255]; uint64_t upto = 0;
        for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial < want && g_sub_frame[R.slot[i].serial & 255] < f && R.slot[i].serial > upto) upto = R.slot[i].serial;
        /* E055 hunt (2026-12-05): bit 8 = no lag when a skipped submission writes linear targets back (E026 SH), bit 16 = none
         * when one carries query reports; splat_synclag line every 600 lagged-or-refused waits */
        /* bit 32: instead of refusing, wait up to the newest skipped submission with write-backs (bit 32 also submits those early) */
        int bits = nvn_sync_lag_bits(), refuse = 0;
        uint64_t wbmax = 0;
        static LONG64 n_wb, n_oq, n_ok, n_part, n_part_left;
        for (int i = 0; i < NSLOT; i++) {
            if (!R.slot[i].pending || R.slot[i].serial <= upto || R.slot[i].serial > want) continue;
            if (g_wb[i].n) { n_wb++; if (bits & 8) refuse = 1; if (R.slot[i].serial > wbmax) wbmax = R.slot[i].serial; }
            if (g_oq_on > 0 && g_oq[i].nev) { n_oq++; if (bits & 16) refuse = 1; }
        }
        if (refuse && (bits & 32) && wbmax) {
            int oq_late = 0;      /* a query report after the write-back submission still needs the full wait with bit 16 */
            if (bits & 16) for (int i = 0; i < NSLOT; i++) if (R.slot[i].pending && R.slot[i].serial > wbmax && R.slot[i].serial <= want && g_oq_on > 0 && g_oq[i].nev) oq_late = 1;
            if (!oq_late) { refuse = 0; if (wbmax > upto) { upto = wbmax; n_part++; n_part_left += (LONG64)(want - wbmax); } }
        }
        if (!refuse) n_ok++;
        if ((g_lag_n + 1) % 600 == 0) { printf("splat_synclag: frame %lld: waits %lld lagged %lld (%lld only up to the write-back submission, %.2f submissions left in flight each; early submits %lld); skipped submissions with write-backs %lld, with query reports %lld%c", (long long)nvn_front_frame_next(), (long long)g_lag_n + 1, (long long)n_ok, (long long)n_part, n_part ? (double)n_part_left / (double)n_part : 0.0, (long long)g_wb_splits, (long long)n_wb, (long long)n_oq, 10); fflush(stdout); }
        g_lag_n++;
        if (!refuse) {
            if (!upto) { j->result = 1; return; }
            want = upto;
        }
    }
    for (int i = 0; i < NSLOT; i++) {
        Slot *s = &R.slot[i];
        if (!s->pending || s->serial != want) continue;
        j->gpu_waited = 1; j->gap_frames = (int)(nvn_front_frame_next() - g_sub_frame[want & 255]); j->gap_subs = (int)(R.serial - want); j->unsubmitted = R.recording;
        LONG64 tw0 = tk();
        VkResult r = vkWaitForFences(V.device, 1, &s->fence, VK_TRUE, j->timeout);
        g_rw[RW_SYNCFENCE] += tk() - tw0;
        if (g_tl_t0 && j->timeout) { LONG64 now = tk(); g_tl_sum[3]++; g_tl_sum[4] += now - tw0; g_tl_sum[5] += now - g_tl_t0; }
        if (r == VK_SUCCESS) { for (int k = 0; k < NSLOT; k++) if (R.slot[k].pending && R.slot[k].serial <= s->serial) wb_collect_slot(k); oq_collect_upto(s->serial); if (s->serial > R.done) R.done = s->serial; j->result = 1; cb_poll(); } else j->result = r == VK_TIMEOUT ? 2 : 3;
        return;
    }
    j->result = 0;                                  /* its command buffer was reused: finished long ago */
}
static void vk_server_wait(void *arg) { SyncJob *j = arg; j->timeout = ~0ull; g_esync_server = 1; if (j->o->s) vk_sync_wait(j); g_esync_server = 0; j->result = j->o->s != NULL; }
static void vk_sync_drop(void *arg) { SyncObj *o = arg; o->s = NULL; }
static void vk_reset_status(void *arg) { *(int *)arg = 0; }       /* NVN_QUEUE_GET_ERROR_RESULT_GPU_NO_ERROR: a lost device ends the process with its own message */
static void vk_no_grid(void *arg) { nvn_vk_missing("nvnMultisampleStateGetSampleLocationsGrid"); ((int *)arg)[0] = ((int *)arg)[1] = 1; }

/* The window texture as a 24-bit BMP, the file save_bmp of the OpenGL path writes (row 0 of the texture is the top row). */
/* Splat2nRecomp, SPLAT_SHOT_OFF=1: with every SSBU_SHOT frame, also the colour target of the frame's last offscreen pass
 * (off_<frame>.bmp): 8-bit RGBA, RGBA16F and R11G11B10F are converted (floats clamped to 0..1), with the channel maxima */
static float half_f(uint16_t h) { int e = (h >> 10) & 31, m = h & 1023; float v = e == 0 ? m / 16777216.0f : e == 31 ? 65504.0f : (float)(1024 + m) * (float)(1u << e) / 33554432.0f; return (h & 0x8000) ? -v : v; }
static float uf_f(uint32_t v, int mb) { int e = (int)(v >> mb) & 31, m = (int)(v & ((1u << mb) - 1)); float f = e == 0 ? (float)m / (float)(1 << mb) / 16384.0f : (float)((1 << mb) + m) / (float)(1 << mb) * (e >= 15 ? (float)(1u << (e - 15)) : 1.0f / (float)(1u << (15 - e))); return f; }
/* SPLAT_TEXCMP_AT=<render frame> (2026-12-22, texture safety net after E081): at that frame, every texture the game filled
 * from its files (uploaded, never drawn into by the GPU, not waiting for a new upload) is read back from the GPU and compared
 * byte for byte, every mip level and layer, with its guest memory de-swizzled by the runtime's own layout code. A difference
 * = what the shaders sample is not what the game wrote (upload / layout / image-sharing bugs we have not met yet).
 * Lines: splat_texcmp: DIFF ... (at most 40) and one splat_texcmp: SUMMARY. */
typedef struct { Tex *t; uint64_t gh, ch; } TcSeen;
static TcSeen g_tc_prev[256], g_tc_cur[256]; static int g_tc_nprev = -1, g_tc_ncur;      /* the DIFFs of the previous pass, to sort the next pass's */
static uint64_t tc_hash(const uint8_t *p, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }
static void tc_bmp(const char *path, const uint8_t *px, int w, int h, int bpb) {      /* raw uncompressed texels -> BMP (R8 grey, RG8 red/green, RGBA8) */
    FILE *f = fopen(path, "wb"); if (!f) return;
    uint8_t head[54] = {'B', 'M'}; uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, size = 54 + row * (uint32_t)h, v;
    memcpy(head + 2, &size, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
    fwrite(head, 1, 54, f); uint8_t *rb = calloc(1, row);
    for (int y = h - 1; y >= 0; y--) { for (int x = 0; x < w; x++) { const uint8_t *q = px + ((size_t)y * w + x) * bpb; uint8_t r = q[0], g = bpb >= 2 ? q[1] : q[0], b = bpb >= 3 ? q[2] : bpb == 2 ? 0 : q[0]; rb[x * 3] = b; rb[x * 3 + 1] = g; rb[x * 3 + 2] = r; } fwrite(rb, 1, row, f); }
    free(rb); fclose(f);
}
static void tt_watch_frame(void) {      /* E082 trace: level 0 of each watched texture against its guest memory, a line when the count changes */
    for (int i = 0; i < g_tt_n; i++) { Tex *t = g_tt[i]; VTex *vt = (VTex *)t->vk; TexLayout TL;
        if (!vt || t->dead || !t->mem || t->gpu_written || tex_layout(&TL, t->b.target, t->b.format, (int)t->b.width, (int)t->b.height, 1, 1, t->b.flags & ~0x50, 0, t->b.has_layout && t->b.layout[0] <= 4 ? t->b.layout[0] : -1)) continue;
        size_t ls = TL.lvl_linear_size[0]; uint8_t *g = malloc(ls), *c = malloc(ls + 64); if (!g || !c) { free(g); free(c); continue; }
        tex_deswizzle_level(&TL, 0, t->mem, g); View v; memset(&v, 0, sizeof v); v.set = 0x83; int rr[6] = {0, 0, 0, TL.lvl_w[0], TL.lvl_h[0], 1};
        if (read_region(t, &v, rr, c, 0, 0)) { int d = 0; size_t first = 0, z = 0; for (size_t k = 0; k < ls; k++) { if (g[k] != c[k]) { if (!d) first = k; d++; } z += c[k] == 0; }
            if (d != g_tt_last[i]) printf("splat_textrace: frame %lld: watched %dx%d mem %p (image block %d +0x%llx): %d of %zu bytes differ from memory (first at %zu), zero bytes on the GPU %zu%c", (long long)g_rframe, t->b.width, t->b.height, (void *)t->mem, vt->mem.block, (unsigned long long)vt->mem.off, d, ls, first, z, 10);
            if (d != g_tt_last[i] && g_tt_len[i] == ls) { const uint8_t *rg = (const uint8_t *)R.ring_mem.map + g_tt_off[i]; int dr = 0, dm = 0; for (size_t k = 0; k < ls; k++) { dr += rg[k] != c[k]; dm += rg[k] != g[k]; }
                printf("splat_textrace:   GPU vs the bytes put in the ring: %d differ; ring vs memory now: %d differ; guest memory %s since the upload%c", dr, dm, tt_hash(t->mem, t->data_size) == g_tt_mh[i] ? "UNCHANGED" : "CHANGED", 10); }
            g_tt_last[i] = d; }
        free(g); free(c); }
}
/* SPLAT_TEXCMP_OTHER (2026-12-22): 1 = the normal pass also compares ASTC-decoded and 3-component textures (read back raw:
 * read_region refuses them); 2 = ONLY those kinds, one pass (tools/76 -OnlyOther: a fast extra check). Scaled, multisample,
 * depth and buffer textures are still counted, not compared (scaled ones are resampled: no exact copy to compare with). */
static int g_tc_other = -1;
static int tc_read_raw(VTex *vt, int level, int layer, int w, int h, int d, void *out) {
    uint64_t size = (uint64_t)w * h * d * vt->bpb; if (!size) return 0;
    VMem mem; VkBuffer buf = vbuf_new(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &mem);
    pass_end(); cmd_begin();
    VkImageLayout was = vt->layout; vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c; memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = vt->aspect; c.imageSubresource.mipLevel = (uint32_t)level; c.imageSubresource.baseArrayLayer = vt->is3d ? 0 : (uint32_t)layer; c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w; c.imageExtent.height = (uint32_t)h; c.imageExtent.depth = (uint32_t)(vt->is3d ? d : 1);
    vkCmdCopyImageToBuffer(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
    if (was != VK_IMAGE_LAYOUT_UNDEFINED) vt_layout(vt, was);
    cmd_wait_all();
    memcpy(out, mem.map, (size_t)size);
    vkDestroyBuffer(V.device, buf, NULL); vmem_free(mem);
    return 1;
}
static void tex_cmp_all(void) {
    if (g_tc_other < 0) g_tc_other = getenv("SPLAT_TEXCMP_OTHER") ? atoi(getenv("SPLAT_TEXCMP_OTHER")) : 0;
    long long n_kind[6] = {0}, n_kind_done[6] = {0}, n_kind_fail = 0;
    long long n_tex = 0, n_lvl = 0, n_diff = 0, n_skip_gpu = 0, n_skip_kind = 0, n_skip_mem = 0, n_pkg_moved = 0, n_dyn = 0, n_stale = 0, n_pers = 0, n_new = 0, n_reup = 0; int nl = 0; g_tc_ncur = 0;
    LONG64 t0 = tk(); LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    for (Tex *t = nvn_front_tex_first(); t; t = t->all_next) {
        VTex *vt = (VTex *)t->vk;
        if (!vt || t->dead || t->zombie || !t->uploaded || !t->mem) continue;
        if (t->gpu_written || t->dirty || vt->blk_imgs) { n_skip_gpu++; continue; }      /* GPU-made: the health checks + validation cover those */
        {   int ok_other = g_tc_other && !vt->rs && vt->samples == 1 && vt->aspect == VK_IMAGE_ASPECT_COLOR_BIT && t->b.target != TEX_TARGET_BUFFER && (vt->decode ? !vt->is3d : 1);
            int other = vt->decode || vt->expand || vt->rs || vt->samples > 1 || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT || t->b.target == TEX_TARGET_BUFFER;
            if (g_tc_other == 2 && !other) continue;      /* SPLAT_TEXCMP_OTHER=2: only the kinds the normal pass leaves out */
            if (other) { int k = vt->decode ? 0 : vt->expand ? 1 : vt->rs ? 2 : vt->samples > 1 ? 3 : vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT ? 4 : 5;
                if (!ok_other || k >= 2) { n_skip_kind++; n_kind[k]++; continue; }
                n_kind_done[k]++; } }
        TexLayout TL;
        int pitch = (t->b.flags & 0x10) || ((t->b.flags & 0x40) && t->b.stride > 0);      /* the upload's rule (nvn_gl.c tex_pitch / tex_lay) */
        if (tex_layout(&TL, t->b.target, t->b.format, (int)t->b.width, (int)t->b.height, (int)t->b.depth, (int)t->b.levels, pitch ? t->b.flags : t->b.flags & ~0x50, pitch ? (size_t)(t->b.stride > 0 ? t->b.stride : 0) : 0, t->b.has_layout && t->b.layout[0] <= 4 ? t->b.layout[0] : -1) != 0) { n_skip_kind++; continue; }
        int nlev = TL.levels < vt->levels ? TL.levels : vt->levels, nlay = TL.is3d ? 1 : (TL.layers < vt->layers ? TL.layers : vt->layers);
        if (nlay > 64) nlay = 64;
        if ((t->storage && TL.data_size > t->storage) || (t->limit && t->mem + TL.data_size > t->limit)) { n_skip_mem++; continue; }
        n_tex++; int bad = 0;
        for (int lay = 0; lay < nlay && !bad; lay++) for (int l = 0; l < nlev && !bad; l++) {
            size_t ls = TL.lvl_linear_size[l];
            int odd = vt->decode || vt->expand;      /* ASTC decoded on the CPU / 3 components made 4: compared as the upload made them */
            size_t gs = vt->decode ? (size_t)TL.lvl_w[l] * TL.lvl_h[l] * 4 : ls;
            uint8_t *g = malloc(odd ? ls + gs : ls), *c = malloc((vt->decode ? gs : ls / 3 * 4 + 64) + 64);
            if (!g || !c) { free(g); free(c); continue; }
            /* packaged textures are uploaded once from the data handed over at creation (b.packaged), not from the pool memory */
            const uint8_t *base = t->b.packaged ? (const uint8_t *)P(t->b.packaged) : t->mem;
            tex_deswizzle_level(&TL, l, tex_level_ptr(&TL, base, l, lay), g);
            View v; memset(&v, 0, sizeof v); v.set = 0x83; v.lvl0 = (int16_t)l; v.lay0 = (int16_t)lay;
            int rr[6] = {0, 0, 0, TL.lvl_w[l], TL.lvl_h[l], TL.is3d ? TL.lvl_d[l] : 1};
            int got = 0;
            if (odd) {
                got = tc_read_raw(vt, l, lay, TL.lvl_w[l], TL.lvl_h[l], TL.is3d ? TL.lvl_d[l] : 1, c);
                if (got && vt->decode) { if (tex_decode_rgba8((int)t->b.format, g, TL.lvl_w[l], TL.lvl_h[l], g + ls) < 0) got = 0; else { memmove(g, g + ls, gs); ls = gs; } }
                else if (got) { int cs = vt->bpb / 4; size_t n = ls / (3 * (size_t)cs); for (size_t i = 0; i < n; i++) memmove(c + i * 3 * cs, c + i * 4 * cs, 3 * (size_t)cs); }      /* the fourth component is the upload's constant */
                if (!got) n_kind_fail++;
            } else got = read_region(t, &v, rr, c, 0, 0) != 0;
            if (got) {
                n_lvl++;
                size_t d = 0, first = 0; for (size_t i = 0; i < ls; i++) if (g[i] != c[i]) { if (!d) first = i; d++; }
                if (d) {
                    bad = 1; n_diff++;
                    int pool_same = 0;      /* packaged: does the pool memory hold what the GPU has (the source buffer was freed / reused)? */
                    if (t->b.packaged && !odd && (const uint8_t *)P(t->b.packaged) != t->mem) { tex_deswizzle_level(&TL, l, tex_level_ptr(&TL, t->mem, l, lay), g); pool_same = !memcmp(g, c, ls); }
                    if (pool_same) { bad = 0; n_diff--; n_pkg_moved++; goto next_lvl; }
                    if (getenv("SPLAT_TEXCMP_REUP") && g_tc_nprev < 0) { t->dirty = 1; t->checked = 0; vt_get(t); n_reup++; }      /* test aid: upload it again now (the second pass shows whether that fixed it) */
                    if (t->b.packaged && !odd) tex_deswizzle_level(&TL, l, tex_level_ptr(&TL, base, l, lay), g);
                    uint64_t gh = tc_hash(g, ls), ch = tc_hash(c, ls); const char *kind = g_tc_other == 2 ? " [one pass: not sorted]" : ""; int nvn_front_tex_hash_same(const Tex *); int hs_same = nvn_front_tex_hash_same(t);
                    { static int ns; const TexFormat *ff = tex_format((int)t->b.format); const char *sd = getenv("SSBU_SHOT_DIR");      /* pictures of both, for a look */
                      int bb = vt->decode ? 4 : TL.bpb; if ((g_tc_nprev >= 0 || g_tc_other == 2) && ns < 16 && ff && (vt->decode || !ff->compressed) && !vt->expand && (bb == 1 || bb == 2 || bb == 4) && TL.lvl_d[l] == 1) { char pa[400]; ns++;
                        snprintf(pa, sizeof pa, "%s/texcmp_%02d_%dx%d_f%x_game.bmp", sd ? sd : "logs", ns, TL.lvl_w[l], TL.lvl_h[l], (unsigned)t->b.format); tc_bmp(pa, g, TL.lvl_w[l], TL.lvl_h[l], bb);
                        snprintf(pa, sizeof pa, "%s/texcmp_%02d_%dx%d_f%x_gpu.bmp", sd ? sd : "logs", ns, TL.lvl_w[l], TL.lvl_h[l], (unsigned)t->b.format); tc_bmp(pa, c, TL.lvl_w[l], TL.lvl_h[l], bb); } }
                    if (g_tc_ncur < 256) { g_tc_cur[g_tc_ncur].t = t; g_tc_cur[g_tc_ncur].gh = gh; g_tc_cur[g_tc_ncur].ch = ch; g_tc_ncur++; }
                    if (g_tc_nprev >= 0) {      /* second pass: what changed since the first? */
                        int k = 0; while (k < g_tc_nprev && g_tc_prev[k].t != t) k++;
                        if (k == g_tc_nprev) { kind = " [new since the last pass]"; n_new++; }
                        else if (g_tc_prev[k].gh != gh && g_tc_prev[k].ch != ch) { kind = " [dynamic: the game keeps changing it and the GPU copy follows - timing only]"; n_dyn++; }
                        else if (g_tc_prev[k].gh != gh) { kind = " [STALE: the game changed it, the GPU copy did not follow]"; n_stale++; }
                        else if (g_tc_prev[k].ch == ch) { kind = " [PERSISTENT: nothing changed and they still differ]"; n_pers++; }
                        else { kind = " [GPU copy changed, game memory did not]"; n_stale++; }
                    }
                    if (nl++ < 60) printf("splat_texcmp: DIFF %dx%dx%d format 0x%x target %d levels %d flags 0x%x stride %lld: level %d layer %d: %zu of %zu bytes differ (first at %zu)%s mem %p source %p%s; uploaded-hash %s\n",
                                          (int)t->b.width, (int)t->b.height, (int)t->b.depth, (unsigned)t->b.format, (int)t->b.target, (int)t->b.levels, (unsigned)t->b.flags, (long long)t->b.stride, l, lay, d, ls, first,
                                          t->b.packaged || t->b.has_layout ? " packaged" : "", (void *)t->mem, P(t->b.packaged), kind, hs_same > 0 ? "MATCHES memory (the GPU image lost data after the upload)" : hs_same == 0 ? "differs (memory changed after the upload; re-read at the next draw)" : "n/a (big)");
                }
            }
        next_lvl:
            free(g); free(c);
        }
    }
    if (n_reup) printf("splat_texcmp: uploaded again: %lld textures\n", n_reup);
    if (g_tc_nprev >= 0) printf("splat_texcmp: SORTED frame %lld: %lld PERSISTENT, %lld STALE, %lld dynamic (timing only), %lld new since the last pass\n", (long long)g_rframe, n_pers, n_stale, n_dyn, n_new);
    memcpy(g_tc_prev, g_tc_cur, sizeof g_tc_prev); g_tc_nprev = g_tc_ncur;
    printf("splat_texcmp: SUMMARY frame %lld: %lld textures compared (%lld levels), %lld DIFFER; skipped: %lld drawn into by the GPU, %lld other kinds (ASTC / scaled / depth / multisample), %lld memory out of range; %lld packaged whose source buffer was reused (pool copy matches); %.0f ms\n",
           (long long)g_rframe, n_tex, n_lvl, n_diff, n_skip_gpu, n_skip_kind, n_skip_mem, n_pkg_moved, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    printf("splat_texcmp: KINDS%s: compared: ASTC decoded on the CPU %lld, 3 components made 4 %lld (read back failed %lld) | not compared: ASTC %lld, 3-component %lld, scaled (resampled) %lld, multisample %lld, depth/stencil %lld, buffer %lld\n",
           g_tc_other == 2 ? " (only these kinds)" : g_tc_other ? "" : " (SPLAT_TEXCMP_OTHER off)", n_kind_done[0], n_kind_done[1], n_kind_fail, n_kind[0], n_kind[1], n_kind[2], n_kind[3], n_kind[4], n_kind[5]);
    fflush(stdout);
}
static int g_save_layer;                           /* save_off_bmp: the array layer read (E035: each layer of the ink map) */
static void save_off_bmp(const char *path, Tex *t) {
    VTex *vt = t ? t->vk : NULL;
    if (!vt || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { printf("splat_shot_off: no offscreen colour target\n"); return; }
    { const TexFormat *cf = tex_format((int)t->b.format);      /* E081: a compressed texture: decode its GUEST memory (level 0, layer 0), what we upload */
      if (cf && cf->compressed) {
        TexLayout TL; const uint8_t *src = t->mem; int w = (int)t->b.width, h = (int)t->b.height;
        uint8_t *lin = NULL, *px = NULL;
        if (src && tex_layout(&TL, t->b.target, t->b.format, w, h, t->b.depth, t->b.levels, t->b.flags & ~0x50, 0, t->b.has_layout && t->b.layout[0] <= 4 ? t->b.layout[0] : -1) == 0
            && (!t->storage || TL.lvl_offset[0] + TL.lvl_size[0] <= t->storage)
            && (lin = malloc(TL.lvl_linear_size[0])) && (px = malloc((size_t)w * h * 4))) {
            tex_deswizzle_level(&TL, 0, src + TL.lvl_offset[0], lin);
            int r = tex_decode_rgba8((int)t->b.format, lin, w, h, px);
            FILE *f = r >= 0 ? fopen(path, "wb") : NULL;
            if (f) {
                uint8_t head[54] = {'B', 'M'}; uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, size = 54 + row * (uint32_t)h, v;
                memcpy(head + 2, &size, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
                fwrite(head, 1, 54, f); uint8_t *rowb = calloc(1, row);
                for (int y = h - 1; y >= 0; y--) { for (int x = 0; x < w; x++) { const uint8_t *s = px + ((size_t)y * w + x) * 4; rowb[x * 3] = s[2]; rowb[x * 3 + 1] = s[1]; rowb[x * 3 + 2] = s[0]; } fwrite(rowb, 1, row, f); }
                free(rowb); fclose(f);
            }
            if (r >= 0 && !vt->decode && !vt->rs) {      /* E081: the same texture as the GPU holds it (level 0 blocks, packed) -> <path>_gpu.bmp */
                uint8_t *gb = malloc((size_t)w * h * 16); int rr[6] = {0, 0, 0, w, h, 1};
                if (gb && read_region(t, NULL, rr, gb, 0, 0) && tex_decode_rgba8((int)t->b.format, gb, w, h, px) >= 0) {
                    char gp[400]; snprintf(gp, sizeof gp, "%.*s_gpu.bmp", (int)(strlen(path) > 4 ? strlen(path) - 4 : strlen(path)), path);
                    size_t diff = 0; for (size_t i = 0; i < TL.lvl_linear_size[0] && i < (size_t)w * h * 16; i++) diff += gb[i] != lin[i];
                    FILE *g = fopen(gp, "wb");
                    if (g) {
                        uint8_t head[54] = {'B', 'M'}; uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, size = 54 + row * (uint32_t)h, v;
                        memcpy(head + 2, &size, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
                        fwrite(head, 1, 54, g); uint8_t *rowb = calloc(1, row);
                        for (int y = h - 1; y >= 0; y--) { for (int x = 0; x < w; x++) { const uint8_t *q = px + ((size_t)y * w + x) * 4; rowb[x * 3] = q[2]; rowb[x * 3 + 1] = q[1]; rowb[x * 3 + 2] = q[0]; } fwrite(rowb, 1, row, g); }
                        free(rowb); fclose(g);
                    }
                    printf("splat_gpucmp: %s: GPU level 0 vs guest memory: %zu of %zu bytes differ%s\n", gp, diff, TL.lvl_linear_size[0], diff ? "  <-- E081" : "");
                }
                free(gb);
            }
            printf("splat_shot_off: %s %dx%d nvn format 0x%x (compressed: guest memory %p decoded, levels %d, block height log2 %d%s)\n", path, w, h, (unsigned)t->b.format, (void *)src, (int)t->b.levels, TL.lvl_bh_log2[0], t->b.has_layout ? ", packaged layout" : "");
        } else printf("splat_shot_off: %s: compressed texture, guest memory not readable\n", path);
        free(lin); free(px);
        return;
      } }
    int w = vt->rs ? (int)t->b.width : vt->w, h = vt->rs ? (int)t->b.height : vt->h, bpb = vt->bpb, k = vt->fmt;
    int rr[6] = {0, 0, g_save_layer, w, h, 1};
    uint8_t *px = malloc((size_t)w * h * bpb), *o = malloc((size_t)w * h * 3);
    if (!px || !o || !read_region(t, NULL, rr, px, 0, 0)) { free(px); free(o); printf("splat_shot_off: read failed\n"); return; }
    float mx[3] = {0, 0, 0};
    for (size_t i = 0; i < (size_t)w * h; i++) {
        float c[3] = {0, 0, 0};
        if (k == VK_FORMAT_R16G16B16A16_SFLOAT) { uint16_t *s = (uint16_t *)(px + i * 8); for (int j = 0; j < 3; j++) c[j] = half_f(s[j]); }
        else if (k == VK_FORMAT_B10G11R11_UFLOAT_PACK32) { uint32_t v; memcpy(&v, px + i * 4, 4); c[0] = uf_f(v & 0x7ff, 6); c[1] = uf_f((v >> 11) & 0x7ff, 6); c[2] = uf_f(v >> 22, 5); }
        else if (k == VK_FORMAT_A2B10G10R10_UNORM_PACK32) { uint32_t v; memcpy(&v, px + i * 4, 4); c[0] = (v & 1023) / 1023.0f; c[1] = ((v >> 10) & 1023) / 1023.0f; c[2] = ((v >> 20) & 1023) / 1023.0f; }
        /* 2026-11-26: float formats of 32 bits a channel and the 1-2 channel formats (before, RGBA32F read as 0: the
         * "empty" histogram / exposure of E016 came from here) */
        else if (k == VK_FORMAT_R32G32B32A32_SFLOAT || k == VK_FORMAT_R32G32B32_SFLOAT || k == VK_FORMAT_R32G32_SFLOAT || k == VK_FORMAT_R32_SFLOAT) {
            int nc = k == VK_FORMAT_R32_SFLOAT ? 1 : k == VK_FORMAT_R32G32_SFLOAT ? 2 : 3; for (int j = 0; j < nc; j++) memcpy(&c[j], px + i * bpb + j * 4, 4); }
        else if (k == VK_FORMAT_R16G16_SFLOAT || k == VK_FORMAT_R16_SFLOAT) { uint16_t *s = (uint16_t *)(px + i * bpb); c[0] = half_f(s[0]); if (bpb == 4) c[1] = half_f(s[1]); }
        else if (k == VK_FORMAT_R16_UNORM) { uint16_t s; memcpy(&s, px + i * 2, 2); c[0] = s / 65535.0f; }
        else if (k == VK_FORMAT_R8G8_UNORM || k == VK_FORMAT_R8_UNORM) { c[0] = px[i * bpb] / 255.0f; if (bpb == 2) c[1] = px[i * 2 + 1] / 255.0f; }
        else if (bpb == 4) { for (int j = 0; j < 3; j++) c[j] = px[i * 4 + j] / 255.0f; }
        else if (bpb == 8) { uint16_t *s = (uint16_t *)(px + i * 8); for (int j = 0; j < 3; j++) c[j] = s[j] / 65535.0f; }
        for (int j = 0; j < 3; j++) { if (c[j] > mx[j]) mx[j] = c[j]; float v = c[j] < 0 ? 0 : c[j] > 1 ? 1 : c[j]; o[i * 3 + j] = (uint8_t)(v * 255.0f + 0.5f); }
    }
    FILE *f = fopen(path, "wb");
    if (f) {
        uint8_t head[54] = {'B', 'M'}; uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, size = 54 + row * (uint32_t)h, v;
        memcpy(head + 2, &size, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
        fwrite(head, 1, 54, f);
        uint8_t *rowb = calloc(1, row);
        for (int y = h - 1; y >= 0; y--) { for (int x = 0; x < w; x++) { const uint8_t *s = o + ((size_t)y * w + x) * 3; rowb[x * 3] = s[2]; rowb[x * 3 + 1] = s[1]; rowb[x * 3 + 2] = s[0]; } fwrite(rowb, 1, row, f); }
        free(rowb); fclose(f);
    }
    printf("splat_shot_off: %s %dx%d nvn format 0x%x VkFormat %d bpb %d, max r %.3f g %.3f b %.3f\n", path, w, h, (unsigned)t->b.format, k, bpb, mx[0], mx[1], mx[2]);
    if (k == VK_FORMAT_R32G32B32A32_SFLOAT && (size_t)w * h <= 65536) {      /* E035: float tables (the wall-ink tile table): every value, <path>.txt */
        char tp[320]; snprintf(tp, sizeof tp, "%s.txt", path); FILE *tf = fopen(tp, "w");
        if (tf) { for (int y = 0; y < h; y++) { fprintf(tf, "row %d:", y); for (int x = 0; x < w; x++) { const float *v = (const float *)(px + ((size_t)y * w + x) * 16); fprintf(tf, " (%g,%g,%g,%g)", v[0], v[1], v[2], v[3]); } fprintf(tf, "%c", 10); } fclose(tf); }
        /* the same bytes in guest memory, read as a LINEAR table (E035: is our GPU copy stale?) */
        snprintf(tp, sizeof tp, "%s.guest.txt", path); tf = t->mem ? fopen(tp, "w") : NULL;
        if (tf) { const float *g = (const float *)t->mem; MEMORY_BASIC_INFORMATION mi;
            if (VirtualQuery(g, &mi, sizeof mi) && mi.State == MEM_COMMIT && (const uint8_t *)mi.BaseAddress + mi.RegionSize >= (const uint8_t *)g + (size_t)w * h * 16)
                for (int y = 0; y < h; y++) { fprintf(tf, "row %d:", y); for (int x = 0; x < w; x++) { const float *v = g + ((size_t)y * w + x) * 4; fprintf(tf, " (%g,%g,%g,%g)", v[0], v[1], v[2], v[3]); } fprintf(tf, "%c", 10); }
            fclose(tf); }
    }
    if ((size_t)w * h <= 256 && (k == VK_FORMAT_R32G32B32A32_SFLOAT || k == VK_FORMAT_R16G16B16A16_SFLOAT)) {      /* small float targets (histogram, exposure): the values, all 4 channels */
        printf("splat_tiny: %dx%d f%x rgba:", w, h, (unsigned)t->b.format);
        for (size_t i = 0; i < (size_t)w * h; i++) for (int j = 0; j < 4; j++) {
            float v; if (bpb == 16) memcpy(&v, px + i * 16 + j * 4, 4); else { uint16_t s; memcpy(&s, px + i * 8 + j * 2, 2); v = half_f(s); }
            printf("%s%g", j ? "," : " ", v); }
        printf("\n");
    }
    free(px); free(o);
}
static void save_bmp_vk(const char *path, VTex *vt) {
    VMem mem;
    int w = vt->w, h = vt->h, bgr = vt->fmt == VK_FORMAT_B8G8R8A8_UNORM || vt->fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (vt->rs && getenv("SSBU_VK_SHOT_NATIVE") && atoi(getenv("SSBU_VK_SHOT_NATIVE"))) {      /* track O: the scaled image itself, texel for texel (the default below is the game's size, filtered up as the window shows it) */
        VMem m2;
        uint64_t size = (uint64_t)w * h * 4;
        VkBuffer buf = vbuf_new(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &m2);
        VkBufferImageCopy c;
        if (vt->bpb != 4 || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { vkDestroyBuffer(V.device, buf, NULL); vmem_free(m2); return; }
        pass_end(); cmd_begin();
        VkImageLayout was = vt->layout;
        vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        memset(&c, 0, sizeof c);
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; c.imageSubresource.layerCount = 1; c.imageExtent.width = (uint32_t)w; c.imageExtent.height = (uint32_t)h; c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
        if (was != VK_IMAGE_LAYOUT_UNDEFINED) vt_layout(vt, was);
        cmd_wait_all();
        FILE *f = fopen(path, "wb");
        if (f) {
            uint8_t head[54] = {'B', 'M'};
            uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, fsize = 54 + row * (uint32_t)h, v;
            uint8_t *rowb = calloc(1, row);
            memcpy(head + 2, &fsize, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
            fwrite(head, 1, 54, f);
            for (int y = h - 1; y >= 0; y--) {
                const uint8_t *s = (const uint8_t *)m2.map + (size_t)y * w * 4;
                for (int x = 0; x < w; x++) { rowb[x * 3] = s[x * 4 + (bgr ? 0 : 2)]; rowb[x * 3 + 1] = s[x * 4 + 1]; rowb[x * 3 + 2] = s[x * 4 + (bgr ? 2 : 0)]; }
                fwrite(rowb, 1, row, f);
            }
            free(rowb); fclose(f);
            printf("nvn_gl: saved %s (%dx%d)\n", path, w, h);
        }
        vkDestroyBuffer(V.device, buf, NULL); vmem_free(m2);
        return;
    }
    if (vt->rs) { w = vt->t->b.width; h = vt->t->b.height; }      /* track O: read_region takes the game's rectangle */
    if (vt->bpb != 4 || vt->aspect != VK_IMAGE_ASPECT_COLOR_BIT) { printf("nvn_vk: screenshot: the window texture's format %d is not an 8-bit RGBA one; not saved\n", (int)vt->fmt); return; }
    /* session 5: through read_region, the path of ReadTexels / CopyTextureToBuffer (so every screenshot exercises it) */
    int rr[6] = {0, 0, 0, w, h, 1};
    uint8_t *px = malloc((size_t)w * h * 4);
    (void)mem;
    if (!px || !read_region(vt->t, NULL, rr, px, 0, 0)) { free(px); return; }
    uint8_t head[54] = {'B', 'M'}, *rowb;
    uint32_t row = ((uint32_t)w * 3 + 3) & ~3u, size = 54 + row * (uint32_t)h, v;
    FILE *f = fopen(path, "wb");
    if (f) {
        memcpy(head + 2, &size, 4); v = 54; memcpy(head + 10, &v, 4); v = 40; memcpy(head + 14, &v, 4); memcpy(head + 18, &w, 4); memcpy(head + 22, &h, 4); head[26] = 1; head[28] = 24;
        fwrite(head, 1, 54, f);
        rowb = calloc(1, row);
        for (int y = h - 1; y >= 0; y--) {
            const uint8_t *s = px + (size_t)y * w * 4;
            for (int x = 0; x < w; x++) { rowb[x * 3] = s[x * 4 + (bgr ? 0 : 2)]; rowb[x * 3 + 1] = s[x * 4 + 1]; rowb[x * 3 + 2] = s[x * 4 + (bgr ? 2 : 0)]; }
            fwrite(rowb, 1, row, f);
        }
        free(rowb); fclose(f);
        printf("nvn_gl: saved %s (%dx%d)\n", path, w, h);      /* the front end's line, word for word: tests/ref/port_capture.py and the shot tools look for it */
    }
    free(px);
}
static VkSemaphore g_sem[8][2];
static VkSemaphore g_sem_img[16];                  /* session 11: the "rendering finished" semaphore, one per swapchain image */
static int g_isem;
/* Session 11, the PROGRESS BAR: our own overlay, drawn over the swapchain image after the blit of the game's picture (never
 * into the game's textures, so pictures saved by SSBU_SHOT* do not have it). A bar at the bottom of the window:
 *   - while the loading barrier holds a loading screen: the same picture is presented again about ten times a second with
 *     the bar growing (jobs done of jobs queued when the hold began), so the screen is not a still picture;
 *   - while the container store is read from data.arc (first start) and while the preparation runs: a thinner bar on every
 *     presented frame, NOT near a fight.
 * SSBU_VK_PROGRESS=0 turns it off. The image: 8x8, two layers (bar colour, track colour), cleared once; drawn by two blits. */
static struct { VkImage img; VMem mem; int made, on; float frac; int thick; void *bar_arg; int screen; char text[10][64]; } g_ovl = {.on = -1};      /* text 0-3: the screen; 4-9: the debug lines (SPLAT_PREP_DEBUG) */
/* Session 14: text of the first-run preparation screen. A built-in 5x7 dot font (digits, capitals, % / : . -), each lit dot
 * one blit of the overlay's light layer; no game asset. */
static void ovl_text(uint32_t index, int x, int y, int dot, const char *s) {
    static const char k_ch[] = "0123456789%/:.-ABCDEFGHIKLMNOPRSTUVWXYJQZ_=(),";      /* lower case is drawn as capitals */
    static const uint8_t k_gl[][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, {0x01,0x01,0x02,0x04,0x08,0x10,0x10}, {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}, {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, {0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, {0x11,0x11,0x11,0x0A,0x04,0x04,0x04},
        {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, {0x00,0x00,0x00,0x00,0x00,0x00,0x1F},
        {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, {0x00,0x00,0x00,0x00,0x0C,0x04,0x08}};
    int W = (int)V.extent.width, H = (int)V.extent.height;
    for (; *s; s++, x += 6 * dot) {
        char ch = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
        const char *q = ch ? strchr(k_ch, ch) : NULL;
        if (!q || ch == ' ') continue;
        const uint8_t *g = k_gl[q - k_ch];
        for (int r = 0; r < 7; r++) for (int c = 0; c < 5; c++) {
            if (!(g[r] >> (4 - c) & 1)) continue;
            int run = 1;
            while (c + run < 5 && (g[r] >> (4 - c - run) & 1)) run++;      /* one blit per run of lit dots */
            VkImageBlit b;
            memset(&b, 0, sizeof b);
            b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.dstSubresource = b.srcSubresource;
            b.srcOffsets[1].x = 8; b.srcOffsets[1].y = 8; b.srcOffsets[1].z = 1;
            b.dstOffsets[0].x = x + c * dot; b.dstOffsets[0].y = y + r * dot; b.dstOffsets[1].x = x + (c + run) * dot; b.dstOffsets[1].y = y + (r + 1) * dot; b.dstOffsets[1].z = 1;
            if (b.dstOffsets[0].x >= 0 && b.dstOffsets[0].y >= 0 && b.dstOffsets[1].x <= W && b.dstOffsets[1].y <= H)
                vkCmdBlitImage(R.cmd, g_ovl.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
            c += run - 1;
        }
    }
}
/* The on-screen keyboard (osk.c): its picture, drawn there with GDI, copied over the presented frame (inside the
 * picture's 16:9 rectangle). Three staging buffers in turn, so that a new picture is never written into one a frame
 * still in flight reads. The image takes the swapchain's format (UNORM or SRGB) so the blit keeps the values. */
int osk_active(void); int osk_take(uint32_t *dst, LONG *seen); void osk_size(int *w, int *h);      /* osk.c */
static struct { VkImage img; VMem mem; VkFormat fmt; int made, w, h, cur; LONG seen; VkBuffer buf[3]; VMem bmem[3]; } g_osk;
static PresentJob g_osk_job;                       /* the last real present: shown again under the keyboard */
static int g_osk_job_ok;
static volatile LONG64 g_real_present_ms;      /* menu_pick_wait: the game itself presented (GetTickCount64) */
long long nvn_vk_last_present_ms(void) { return (long long)g_real_present_ms; }
long long nvn_vk_presents(void) { return (long long)g_vk_frames; }
static void vk_present2(void *arg, int progress);
void nvn_vk_osk_redraw_job(void *arg) { (void)arg; if (V.alive && g_osk_job_ok) vk_present2(&g_osk_job, 1); }
static void osk_draw(uint32_t index) {
    if (!osk_active()) return;
    VkFormat fmt = V.format.format;
    if (!g_osk.buf[0]) {
        osk_size(&g_osk.w, &g_osk.h);
        for (int i = 0; i < 3; i++) g_osk.buf[i] = vbuf_new((uint64_t)g_osk.w * g_osk.h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &g_osk.bmem[i]);
    }
    if (g_osk.made && g_osk.fmt != fmt) { cmd_wait_all(); vkDestroyImage(V.device, g_osk.img, NULL); vmem_free(g_osk.mem); g_osk.made = 0; }
    int fresh = 0;
    if (!g_osk.made) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        VkMemoryRequirements rq;
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = fmt; ci.extent.width = (uint32_t)g_osk.w; ci.extent.height = (uint32_t)g_osk.h; ci.extent.depth = 1;
        ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VKC(vkCreateImage(V.device, &ci, NULL, &g_osk.img));
        vkGetImageMemoryRequirements(V.device, g_osk.img, &rq);
        g_osk.mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VKC(vkBindImageMemory(V.device, g_osk.img, g_osk.mem.mem, g_osk.mem.off));
        g_osk.made = 1; g_osk.fmt = fmt; g_osk.seen = -1; fresh = 1;
    }
    int next = (g_osk.cur + 1) % 3;
    if (osk_take((uint32_t *)g_osk.bmem[next].map, &g_osk.seen)) {
        g_osk.cur = next;
        image_barrier(g_osk.img, VK_IMAGE_ASPECT_COLOR_BIT, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy cp;
        memset(&cp, 0, sizeof cp);
        cp.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; cp.imageSubresource.layerCount = 1;
        cp.imageExtent.width = (uint32_t)g_osk.w; cp.imageExtent.height = (uint32_t)g_osk.h; cp.imageExtent.depth = 1;
        vkCmdCopyBufferToImage(R.cmd, g_osk.buf[next], g_osk.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        image_barrier(g_osk.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else if (fresh) return;                      /* nothing to show yet */
    void display_fit(int sw, int sh, int dw, int dh, int out[4]);
    int d4[4];
    display_fit(16, 9, (int)V.extent.width, (int)V.extent.height, d4);
    VkImageBlit b;
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.dstSubresource = b.srcSubresource;
    b.srcOffsets[1].x = g_osk.w; b.srcOffsets[1].y = g_osk.h; b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = d4[0]; b.dstOffsets[0].y = d4[1]; b.dstOffsets[1].x = d4[0] + d4[2]; b.dstOffsets[1].y = d4[1] + d4[3]; b.dstOffsets[1].z = 1;
    vkCmdBlitImage(R.cmd, g_osk.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
}
static void menu_vk_draw(uint32_t index);          /* U1: the settings menu (nvn_vk_menu.c, included below) */
static void overlay_draw(uint32_t index) {
    osk_draw(index);
    menu_vk_draw(index);                           /* U1: over the keyboard; returns at once unless SSBU_MENU / graphics.ini menu = on */
    if (g_ovl.on < 0) g_ovl.on = !(getenv("SSBU_VK_PROGRESS") && !atoi(getenv("SSBU_VK_PROGRESS")));
    if ((!g_ovl.on && !g_ovl.screen) || g_ovl.thick <= 0) return;
    if (g_ovl.thick < 8) g_ovl_frames++;
    VkImageSubresourceRange sr2 = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (!g_ovl.made) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        VkMemoryRequirements rq;
        VkClearColorValue c0 = {{0.92f, 0.92f, 0.92f, 1.0f}}, c1 = {{0.06f, 0.06f, 0.06f, 1.0f}};
        ci.imageType = VK_IMAGE_TYPE_2D; ci.format = VK_FORMAT_B8G8R8A8_UNORM; ci.extent.width = 8; ci.extent.height = 8; ci.extent.depth = 1; ci.mipLevels = 1; ci.arrayLayers = 2;
        ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VKC(vkCreateImage(V.device, &ci, NULL, &g_ovl.img));
        vkGetImageMemoryRequirements(V.device, g_ovl.img, &rq);
        g_ovl.mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        VKC(vkBindImageMemory(V.device, g_ovl.img, g_ovl.mem.mem, g_ovl.mem.off));
        image_barrier(g_ovl.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(R.cmd, g_ovl.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c0, 1, &sr2);
        sr2.baseArrayLayer = 1;
        vkCmdClearColorImage(R.cmd, g_ovl.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c1, 1, &sr2);
        image_barrier(g_ovl.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        g_ovl.made = 1;
    }
    int W = (int)V.extent.width, H = (int)V.extent.height, th = g_ovl.thick * H / 720, x0 = W / 10, x1 = W - W / 10, y1 = H - H / 40, y0;
    float f = g_ovl.frac < 0 ? 0 : g_ovl.frac > 1 ? 1 : g_ovl.frac;
    if (th < 2) th = 2;
    y0 = y1 - th;
    if (x1 - x0 < 8 || y0 < 0) return;
    for (int pass = 0; pass < 2; pass++) {          /* the track, then the bar over it */
        VkImageBlit b;
        int xe = pass ? x0 + (int)((float)(x1 - x0) * f) : x1;
        if (xe <= x0) continue;
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.srcSubresource.baseArrayLayer = pass ? 0 : 1;
        b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.dstSubresource.layerCount = 1;
        b.srcOffsets[1].x = 8; b.srcOffsets[1].y = 8; b.srcOffsets[1].z = 1;
        b.dstOffsets[0].x = pass ? x0 : x0 - 2; b.dstOffsets[0].y = pass ? y0 : y0 - 2; b.dstOffsets[1].x = pass ? xe : x1 + 2; b.dstOffsets[1].y = pass ? y1 : y1 + 2; b.dstOffsets[1].z = 1;
        CKPT_OP("progress bar blit (swapchain image, index)", V.images[index], index, 0, 0);
        vkCmdBlitImage(R.cmd, g_ovl.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_NEAREST);
    }
    if (g_ovl.screen) {                             /* session 14: the first-run preparation screen: four lines of text over the bar */
        int dot = H / 180 > 1 ? H / 180 : 2, dbg = 0, y = 0;
        for (int i = 4; i < 10; i++) if (g_ovl.text[i][0]) dbg = 1;
        y = dbg ? H / 10 : H / 4;
        for (int i = 0; i < 4; i++) if (g_ovl.text[i][0]) { int d = i ? dot : dot * 2; ovl_text(index, (W - (int)strlen(g_ovl.text[i]) * 6 * d) / 2, y, d, g_ovl.text[i]); y += dot * 22; }
        {   int d = dot / 2 > 2 ? dot / 2 : 2, x = W / 10;      /* the debug lines: smaller, left-aligned */
            for (int i = 4; i < 10; i++) if (g_ovl.text[i][0]) { ovl_text(index, x, y, d, g_ovl.text[i]); y += d * 12; }
        }
    }
}
static void vk_present2(void *arg, int progress);
/* Session 14: THE KEPT PRESENT. vk_present2 has blitted and submitted the frame; when display.c says the frame is to be shown
 * at the next tick, vkQueuePresentKHR is not called there: what it needs is kept here and the vsync thread posts
 * nvn_vk_present_flush_job at the tick (render thread, between two other jobs). An out-of-date swapchain found here is
 * made again at the next present (not in the middle of a frame's commands). */
int display_present_defer(void); int display_present_due(void); void display_present_flushed(void); void display_present_done(int fight);      /* display.c */
static struct { int on, suboptimal, fight, recreate; VkSwapchainKHR sc; uint32_t index; VkSemaphore rend; } g_pend;
static volatile LONG64 g_gap_prev, g_gap_max, g_wd_beat;
static void present_flush(void) {
    if (!g_pend.on) return;
    g_pend.on = 0;
    display_present_flushed();
    if (g_pend.sc != V.swapchain || !V.swapchain) return;      /* the swapchain was made again meanwhile: the image went with it */
    VkPresentInfoKHR pr = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pr.waitSemaphoreCount = 1; pr.pWaitSemaphores = &g_pend.rend; pr.swapchainCount = 1; pr.pSwapchains = &g_pend.sc; pr.pImageIndices = &g_pend.index;
    LONG64 tq = tk(); VkResult r = vkQueuePresentKHR(V.queue, &pr); g_rw[RW_QPRESENT] += tk() - tq;
    display_present_done(g_pend.fight);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR || g_pend.suboptimal) g_pend.recreate = 1;
    else vk_ok("vkQueuePresentKHR", r);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) { LONG64 nowt = tk(); if (g_gap_prev && nowt - g_gap_prev > g_gap_max) g_gap_max = nowt - g_gap_prev; g_gap_prev = nowt; g_wd_beat = nowt; }
}
void nvn_vk_present_flush_job(void *arg) { (void)arg; if (V.alive) present_flush(); }
#include "nvn_vk_menu.c"                          /* U1: the settings menu over the picture (menu.cpp builds it) */
#include "nvn_vk_flash.c"                         /* session 13: the white-flash detector (fl_pass, fl_capture, fl_shutdown) */
/* nvn_vk_m4.c m4_barrier, render thread, g_sh_lock NOT held: the held loading screen once more, with the bar at `frac` */
static void present_progress(float frac) { if (!g_ovl.bar_arg) return; g_ovl.frac = frac; g_ovl.thick = 8; vk_present2(g_ovl.bar_arg, 1); g_ovl.thick = 0; }
/* Session 14, THE FIRST-RUN PREPARATION (the owner's order: "all at the first launch, then never again, with a percentage").
 * graphics.ini shader_prepare = first_run (default) | background | off; SSBU_VK_PREPARE=<the same words> wins.
 * At the game's FIRST present of a start without the preparation's marker (first start on this GPU + driver + version of
 * ours, or new game data: prep_main removed the marker), the render thread keeps that present and shows a screen of its
 * own ten times a second (dark picture, "PREPARING SHADERS NN %", stages done / known so far, time left, the bar) while
 * the preparation runs with EVERY worker at normal priority (g_prep_urgent): the container store, every stage of every
 * container, every stage library into the driver's pipeline cache. The game's main thread stands in its present. At the
 * end the pipeline cache and the marker are written here (a thread of its own writes the file), then the game goes on.
 * The window closed meanwhile: the hold ends at once, the exit path saves the pipeline cache (what was added), no marker:
 * the next start shows the screen again and finds the stage records and the cache of the part already done.
 * NOT covered (said in the log line at the end): pipelines of pairs never drawn on this PC are still linked at their first
 * loading screen or draw (a link is 0.011 ms on NVIDIA, up to 3.9 ms on Intel). */
extern volatile LONG g_display_close;              /* display.c */
/* Splat2nRecomp 2026-12-06: the debug lines of the preparation screens (lines 4-9; SPLAT_PREP_DEBUG=0 hides them) */
static void pdbg_lines(double el, LONG64 dn, LONG64 qd) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        static const char *const sn[] = {"VS", "FS", "S2", "S3", "S4", "S5"};
        LONG64 cs = g_pdbg_busy > 0 ? (tk() - g_pdbg_cur_t0) * 10 / fq.QuadPart : 0, lst = g_pdbg_last_stage, mst = g_pdbg_max_stage;
        PROCESS_MEMORY_COUNTERS_EX pm; memset(&pm, 0, sizeof pm); pm.cb = sizeof pm;
        K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
        snprintf(g_ovl.text[4], sizeof g_ovl.text[4], "FILE %d / %d  %.36s", g_prep_read, g_prep_nfiles, g_pdbg_file);
        snprintf(g_ovl.text[5], sizeof g_ovl.text[5], "STAGES %lld  FROM RECORDS %lld  LIBRARIES %lld  FAILED %lld", (long long)g_prep_stages, (long long)g_prep_fromrec, (long long)g_prep_libs, (long long)g_pdbg_fail);
        snprintf(g_ovl.text[6], sizeof g_ovl.text[6], "WORKERS %d  BUSY %lld  JOBS %lld / %lld  SEEN %lld", g_pw_nthread, (long long)g_pdbg_busy, (long long)dn, (long long)qd, (long long)(g_prep_dup + g_prep_had));
        snprintf(g_ovl.text[7], sizeof g_ovl.text[7], "NOW %016llX %lld.%lldS  LAST %016llX %s %.2fS", (unsigned long long)g_pdbg_cur_hb, (long long)(cs / 10), (long long)(cs % 10),
                 (unsigned long long)g_pdbg_last_hb, lst >= 0 && lst < 6 ? sn[lst] : "-", (double)g_pdbg_last_us / 1e6);
        snprintf(g_ovl.text[8], sizeof g_ovl.text[8], "SLOWEST %016llX %s %.1fS", (unsigned long long)g_pdbg_max_hb, mst >= 0 && mst < 6 ? sn[mst] : "-", (double)g_pdbg_max_us / 1e6);
        snprintf(g_ovl.text[9], sizeof g_ovl.text[9], "ELAPSED %d:%02d  RATE %.1f /S  MEMORY %llu MB  BIG LEFT OUT %lld", (int)el / 60, (int)el % 60, el > 1 ? (double)g_prep_stages / el : 0.0, (unsigned long long)(pm.PrivateUsage >> 20), (long long)g_pdbg_bigskip);
}
/* Splat2nRecomp 2026-12-07, THE AREA HOLD (user: "we need the shaders behind loading screens"; run 5: 79 containers queued at
 * their files' opening, 38 done when the game drew them = black flashes while their stages compiled at the draw). While
 * work of the area mode is left (g_area_pending: the containers of files the game opened, nvn_vk_m4.c area_queue), the
 * render thread keeps the present and shows "PREPARING SHADERS" over the last picture, ten times a second, every worker at
 * normal priority. Only that work is waited for (not the game's own programs: the old barrier held every loading frame
 * and made them ~5 fps), so a known area never holds. At the end the pipeline cache is written if the periodic save asked
 * (area mode never writes it during play). SPLAT_AREA_HOLD=0: no hold (the work runs in the background as before). */
/* Splat2nRecomp 2026-12-07 (later): the giant stages being made, on two lines: their time so far against the time expected for
 * their size (nvn_vk_m4.c big_secs_per_wt: learned from the giants finished; an ESTIMATE, the driver reports nothing) */
static void big_lines(int row) {
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    double k = big_secs_per_wt();
    int shown = 0, more = 0;
    char *o[2] = {g_ovl.text[row], g_ovl.text[row + 1]};
    for (int i = 0; i < 8; i++) if (g_bigslot[i].on == 1) {
        if (shown >= 2) { more++; continue; }
        int el = (int)((tk() - g_bigslot[i].t0) / fq.QuadPart), ex = (int)((double)g_bigslot[i].w * k), kb = (int)(g_bigslot[i].len / 1024);
        if (el > ex) snprintf(o[shown], 64, "LARGE SHADER %d KB  %d:%02d  (EXPECTED ABOUT %d:%02d)", kb, el / 60, el % 60, ex / 60, ex % 60);
        else snprintf(o[shown], 64, "LARGE SHADER %d KB  %d %%  %d:%02d OF ABOUT %d:%02d", kb, ex > 0 ? el * 100 / ex : 0, el / 60, el % 60, ex / 60, ex % 60);
        shown++;
    }
    for (int i = shown; i < 2; i++) o[i][0] = 0;
    if (more && shown == 2) { size_t L = strlen(o[1]); snprintf(o[1] + L, 64 - L, "  +%d", more); }
}
/* the weighted progress since d0 (done weight at the screen's start) of `total` weight: fraction and smoothed time left */
static void wt_progress(double d0, double total, double el, double *f, int *eta, double *eta_s) {
    double d = wt_done_eff() - d0;
    *f = total > 0 ? d / total : 0.0;
    if (*f < 0) *f = 0;
    if (*f > 0.999) *f = 0.999;
    *eta = -1;
    if (el > 5 && *f > 0.01) {
        double e = el * (1.0 - *f) / *f;
        *eta_s = *eta_s < 0 ? e : *eta_s * 0.95 + e * 0.05;      /* smoothed: the rate jumps when a giant ends */
        if (*eta_s > e * 1.5 || *eta_s < e / 1.5) *eta_s = e;   /* but follows a real change */
        *eta = (int)*eta_s;
    }
}
static LONG64 g_area_hold_n, g_area_hold_tk;
static void area_hold(LONG64 frame) {
    static int mode = -1;
    if (mode < 0) mode = getenv("SPLAT_AREA_HOLD") ? atoi(getenv("SPLAT_AREA_HOLD")) : 1;
    /* 2026-12-07 (later): our own screen only at boot (frame < 60: no game picture to extend yet) or with SPLAT_AREA_HOLD=2;
     * otherwise the game's own loading screen goes on and a draw that needs a missing stage waits (nvn_vk_m4.c area_draw_wait) */
    /* 2026-12-08 (user: "it showed that custom shader loading screen and progress bar I thought we got rid of"): shaders are
     * prepared in the launcher now (the save picker's shader panel). Default: never our screen; a draw that needs a missing
     * stage still waits (area_draw_wait), so the game's own picture stays up. SPLAT_AREA_HOLD=2 = the old screen. */
    if (mode == 1) return;
    if (!mode || !area_on() || g_area_pending <= 0 || !g_ovl.bar_arg || g_ovl.screen) return;      /* 2026-12-07 (later): and whenever a mode pack is prepared */
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk(), tlog = t0, base = g_area_queued_all - g_area_pending, stages0 = g_prep_stages;
    double wd0 = wt_done_eff(), eta_s = -1;
    int pack = g_pack_active;
    int stopped = 0;
    printf("nvn_vk_area: frame %lld: HOLD: %lld jobs of newly loaded containers left; the picture waits until they are made\n", (long long)frame, (long long)g_area_pending);
    fflush(stdout);
    g_ovl.screen = 1;
    for (;;) {
        LONG64 pend = g_area_pending;
        if (pend <= 0) break;
        if (g_display_close || g_m4_quit) { stopped = 1; break; }
        g_prep_urgent = 1;
        WakeAllConditionVariable(&g_jq_cv);
        LONG64 tot = g_area_queued_all - base, dn = tot - pend;
        double el = (double)(tk() - t0) / (double)fq.QuadPart, f;
        int eta;
        wt_progress(wd0, (double)g_wt_queued - wd0, el, &f, &eta, &eta_s);      /* by weight (stage size), not job count */
        if (g_ann_left > 0) { f = 0; eta = -1; eta_s = -1; }      /* the containers are still being read: the total is not known yet */
        int pct = (int)(f * 100.0);
        if (g_ann_left > 0) snprintf(g_ovl.text[0], sizeof g_ovl.text[0], "READING SHADER DATA (%ld FILES LEFT)", (long)g_ann_left);
        else snprintf(g_ovl.text[0], sizeof g_ovl.text[0], "PREPARING SHADERS %d %%", pct);
        snprintf(g_ovl.text[1], sizeof g_ovl.text[1], "JOBS %lld / %lld", (long long)dn, (long long)tot);
        if (eta >= 0) snprintf(g_ovl.text[2], sizeof g_ovl.text[2], "ABOUT %d:%02d LEFT", eta / 60, eta % 60); else snprintf(g_ovl.text[2], sizeof g_ovl.text[2], "TIME LEFT: MEASURING...");
        if (pack) snprintf(g_ovl.text[3], sizeof g_ovl.text[3], "%s - FIRST TIME ONLY", g_pack_title); else snprintf(g_ovl.text[3], sizeof g_ovl.text[3], "NEW AREA - FIRST VISIT ONLY");
        if (pdbg_on()) { pdbg_lines(el, dn, tot); big_lines(7); } else big_lines(4);
        present_progress((float)f);
        if (tk() - tlog > 10 * fq.QuadPart) { tlog = tk(); printf("nvn_vk_area: hold at frame %lld: %d %%, %lld of %lld jobs, %.0f s so far\n", (long long)frame, pct, (long long)dn, (long long)tot, el); fflush(stdout); }
        Sleep(100);
    }
    g_prep_urgent = 0;
    if (!stopped && InterlockedExchange(&g_area_save_want, 0)) {      /* the periodic save's turn, while the picture is held anyway */
        snprintf(g_ovl.text[0], sizeof g_ovl.text[0], "SAVING SHADERS");
        g_ovl.text[1][0] = g_ovl.text[2][0] = g_ovl.text[3][0] = 0;
        present_progress(1.0f);
        pcache_save_at(1, 0);
    }
    g_ovl.screen = 0;
    for (int i = 0; i < 10; i++) g_ovl.text[i][0] = 0;
    if (!stopped) InterlockedExchange(&g_pack_active, 0);
    LONG64 dt = tk() - t0;
    g_area_hold_n++; g_area_hold_tk += dt;
    printf("nvn_vk_area: frame %lld: hold %s after %.1f s (%lld stages made in it)\n", (long long)frame, stopped ? "STOPPED (window closed)" : "ended", (double)dt / (double)fq.QuadPart, (long long)(g_prep_stages - stages0));
    fflush(stdout);
}
static void prep_first_hold(LONG64 frame) {
    static int done, mode = -1;
    if (done) return;
    if (mode < 0) { const char *e = getenv("SSBU_VK_PREPARE"); mode = e ? (!_stricmp(e, "background") ? 1 : !_stricmp(e, "off") ? 2 : 0) : gfx_options()->shader_prepare; }
    /* 2026-10-16: on a PREPARED start with shader_load = start (g_prep_loadall, nvn_vk_m4.c prep_start) the same screen
     * says "LOADING SHADERS": the game's first present waits until every container is in memory (the work began at the
     * device's creation, during the white screen of the game's own boot; this shows what is left) */
    int loadall = g_prep_marked && g_prep_loadall;
    if ((mode && !loadall) || !g_prep_thread || (g_prep_marked && !loadall) || g_prep_limited || !g_ovl.bar_arg) { done = 1; if (frame < 3) printf("nvn_vk_prep: first-run screen not shown: %s\n", mode == 1 ? "shader_prepare = background" : mode == 2 ? "shader_prepare = off" : !g_prep_thread ? "no preparation on this device (no stage libraries)" : g_prep_marked ? "the marker of an earlier run is there: everything was prepared for this GPU, driver and version; straight to the game (shader_load = loading)" : "test limit"); return; }
    if (g_prep_state == 2 || g_prep_state == 3) { done = 1; if (loadall) printf("nvn_vk_prep: SHADERS LOADED AT START: everything was in memory before the game's first frame (%lld): no wait\n", (long long)frame); return; }
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk(), tlog = t0, tprog = t0, dn_last = -1;
    int stopped = 0, stuck = 0;
    double eta_s = -1;
    done = 1;
    if (loadall) printf("nvn_vk_prep: LOADING SHADERS: the game is held at its first frame (%lld) until every container of the game's data is in memory (%lld of %lld stage jobs done, %d of %d files read so far); %d workers at normal priority\n", (long long)frame, (long long)g_pq_done, (long long)g_pq_queued, g_prep_read, g_prep_nfiles, g_pw_nthread);
    else printf("nvn_vk_prep: FIRST-RUN PREPARATION: no marker %s for this GPU, driver and version (first start here, a new driver, or new game data): the game is held at its first frame (%lld) until every shader is prepared; %d workers at normal priority\n", g_prep_marker, (long long)frame, g_pw_nthread);
    fflush(stdout);
    g_ovl.screen = 1;
    for (;;) {
        int st = g_prep_state;
        if (st == 2 || st == 3) break;
        if (g_display_close || g_m4_quit) { stopped = 1; break; }
        g_prep_urgent = 1;
        WakeAllConditionVariable(&g_jq_cv);
        LONG64 dn = g_pq_done, qd = g_pq_queued, left_files = g_prep_nfiles - g_prep_read;
        if (g_prep_total > 0) { left_files = 0; if (qd < g_prep_total) qd = g_prep_total; }      /* Splat2nRecomp: the index's real count, not 90 a file */
        double el = (double)(tk() - t0) / (double)fq.QuadPart, f;
        if (loadall) {   /* a safety net, never seen: no job done and no file read for 30 s = let the game go on (the loading screens make the rest) */
            if (dn + g_prep_read != dn_last) { dn_last = dn + g_prep_read; tprog = tk(); }
            else if (tk() - tprog > 30 * fq.QuadPart) { stuck = 1; break; }
        }
        /* the store (reading data.arc) is the first tenth; then jobs done of jobs known + about 90 a file not read yet */
        if (st == 5 || !g_prep_nfiles) f = 0.10 * (double)g_store_pct / 100.0;
        else f = 0.10 + 0.90 * (qd > 0 ? (double)dn / (double)(qd + left_files * 90) : 0.0);
        if (f > 0.999) f = 0.999;
        int pct = (int)(f * 100.0), eta = f > 0.03 && el > 3 ? (int)(el * (1.0 - f) / f) : -1;
        if (loadall) f = qd > 0 ? (double)dn / (double)(qd + left_files * 90) : 0.0;
        if (f > 0.999) f = 0.999;
        pct = (int)(f * 100.0); eta = f > 0.03 && el > 3 ? (int)(el * (1.0 - f) / f) : -1;
        if (!loadall && g_wt_plan > 0 && st != 5) {      /* Splat2nRecomp 2026-12-07: by weight (stage size) against the plan of the list */
            double tot = (double)(g_wt_plan > g_wt_queued ? g_wt_plan : g_wt_queued);
            wt_progress(0.0, tot, el, &f, &eta, &eta_s);
            pct = (int)(f * 100.0);
        }
        snprintf(g_ovl.text[0], sizeof g_ovl.text[0], loadall ? "LOADING SHADERS %d %%" : "PREPARING SHADERS %d %%", pct);
        if (st == 5 || !g_prep_nfiles) snprintf(g_ovl.text[1], sizeof g_ovl.text[1], "READING THE GAME DATA");
        else snprintf(g_ovl.text[1], sizeof g_ovl.text[1], "%lld / %lld", (long long)dn, (long long)(qd + left_files * 90));
        if (eta >= 0) snprintf(g_ovl.text[2], sizeof g_ovl.text[2], "ABOUT %d:%02d LEFT", eta / 60, eta % 60); else snprintf(g_ovl.text[2], sizeof g_ovl.text[2], "TIME LEFT: ...");
        snprintf(g_ovl.text[3], sizeof g_ovl.text[3], loadall ? "NO SHADER LOADING BEFORE A FIGHT" : "FIRST START ONLY");
        if (eta < 0) snprintf(g_ovl.text[2], sizeof g_ovl.text[2], "TIME LEFT: MEASURING...");
        if (pdbg_on()) { pdbg_lines(el, dn, qd); big_lines(7); } else big_lines(4);
        present_progress((float)f);
        if (tk() - tlog > 10 * fq.QuadPart) { tlog = tk(); printf("nvn_vk_prep: %s screen: %d %%, %lld of about %lld stages, %.0f s so far, about %d s left\n", loadall ? "loading" : "first-run", pct, (long long)dn, (long long)(qd + left_files * 90), el, eta); fflush(stdout); }
        Sleep(100);
    }
    g_prep_urgent = 0;
    g_ovl.screen = 0;
    for (int i = 4; i < 10; i++) g_ovl.text[i][0] = 0;
    double el = (double)(tk() - t0) / (double)fq.QuadPart;
    if (loadall) {
        if (stopped) printf("nvn_vk_prep: LOADING SHADERS stopped after %.1f s (the window was closed)\n", el);
        else if (stuck) printf("nvn_vk_prep: LOADING SHADERS: no progress for 30 s (%lld of %lld jobs, %d of %d files): the game goes on, the rest is made at the loading screens\n", (long long)g_pq_done, (long long)g_pq_queued, g_prep_read, g_prep_nfiles);
        else printf("nvn_vk_prep: SHADERS LOADED AT START: the game's first frame waited %.1f s; %lld stage jobs, every container of the game's data in memory (memory: the FINISHED line above)\n", el, (long long)g_pq_done);
        fflush(stdout);
        return;
    }
    if (stopped) printf("nvn_vk_prep: FIRST-RUN PREPARATION STOPPED after %.1f s (the window was closed): the pipeline cache is saved on the exit path, no marker: the next start goes on from the stage records and the cache\n", el);
    else {
        printf("nvn_vk_prep: FIRST-RUN PREPARATION FINISHED in %.1f s on %d workers (state %d): %lld stage jobs; the pipeline cache and the marker are written now; pipelines of pairs never drawn on this PC are NOT made here (linked at their first loading screen)\n", el, g_pw_nthread, g_prep_state, (long long)g_pq_done);
        if (InterlockedExchange(&g_pcsave_want, 0)) pcache_save_at(1, 1);
    }
    fflush(stdout);
}
/* E035 (SPLAT_CPUTEX_LOG / _FORCE): every 150 frames, our GPU copy of the wall-ink tile table read back and compared with the
 * guest memory (a pitch table: plain rows). Logs the differing texels and rows; the first mismatch saves both copies
 * (logs/e035_gpu.bin, logs/e035_guest.bin). Wall cells whose rows differ are the ones that will not show ink. */
static void e035_compare(LONG64 frame) {
    Tex *t = g_e035_tex;
    VTex *vt = t ? (VTex *)t->vk : NULL;
    if (!vt || !t->mem || !nvn_front_tex_alive(t) || vt->decode || vt->expand || vt->rs) return;
    int w = vt->w, h = vt->h, bpb = vt->bpb; size_t row = (size_t)w * bpb, n = row * (size_t)h;
    int64_t gstride = t->b.stride > 0 ? t->b.stride : (int64_t)row;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(t->mem, &mi, sizeof mi) || mi.State != MEM_COMMIT || (const uint8_t *)mi.BaseAddress + mi.RegionSize < (const uint8_t *)t->mem + (size_t)gstride * h) return;
    uint8_t *px = malloc(n); int rr[6] = {0, 0, 0, w, h, 1};
    if (!px || !read_region(t, NULL, rr, px, 0, 0)) { free(px); return; }
    size_t bad = 0; int r0 = -1, r1 = -1, nrows = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *g = (const uint8_t *)t->mem + (size_t)y * gstride, *q = px + (size_t)y * row; int rb = 0;
        for (int x = 0; x < w; x++) if (memcmp(g + (size_t)x * bpb, q + (size_t)x * bpb, (size_t)bpb)) { bad++; rb = 1; }
        if (rb) { if (r0 < 0) r0 = y; r1 = y; nrows++; }
    }
    static int nsame, saved;
    if (bad) {
        printf("splat_e035c: frame %lld GPU COPY DIFFERS from guest memory: %zu of %d texels, %d rows (first %d, last %d), gpu_written %d%c", frame, bad, w * h, nrows, r0, r1, (int)t->gpu_written, 10);
        if (!saved) { saved = 1; FILE *f = fopen("logs/e035_gpu.bin", "wb"); if (f) { fwrite(px, 1, n, f); fclose(f); }
            f = fopen("logs/e035_guest.bin", "wb"); if (f) { for (int y = 0; y < h; y++) fwrite((const uint8_t *)t->mem + (size_t)y * gstride, 1, row, f); fclose(f); }
            printf("splat_e035c: both copies saved: logs/e035_gpu.bin, logs/e035_guest.bin (%dx%d, %d bytes a texel)%c", w, h, bpb, 10); }
    } else if (nsame++ % 20 == 0) printf("splat_e035c: frame %lld GPU copy matches guest memory%c", frame, 10);
    fflush(stdout); free(px);
}
static void vk_present(void *arg) { vk_present2(arg, 0); }
static void vk_present2(void *arg, int progress) {
    PresentJob *j = arg;
    static int shot = -2, every, shot_from;
    if (!V.alive) return;
    LONG64 t_present = tk();
    LONG64 tp[8] = {0, 0, 0, 0, 0, 0, 0, 0};      /* round 17: the present job timed in parts ("nvn_vk_presentlong:"): after the barrier, before / after the kept present of the last frame, after the acquire, after the blit's submission, after the present call, after the front end's frame end */
    Tex *t = j->win && j->index >= 0 && j->index < j->win->count ? j->win->tex[j->index] : NULL;
    VTex *vt = t && !t->dead ? t->vk : NULL;
    LONG64 frame = nvn_front_frame_next();
    {   /* session 12, TEST ONLY: SSBU_VK_WD_TEST=<frame>[,<seconds>] holds the render thread at that frame (default 12 s), to see the watchdog's report */
        static int wt = -2, ws = 12;
        if (wt == -2) { const char *e = getenv("SSBU_VK_WD_TEST"); wt = e ? atoi(e) : -1; if (e && strchr(e, ',')) ws = atoi(strchr(e, ',') + 1); }
        if (wt > 0 && frame == wt && !progress) { printf("nvn_vk_watchdog: TEST: the render thread is held %d s at frame %lld (SSBU_VK_WD_TEST)\n", ws, (long long)frame); fflush(stdout); wt = -1; Sleep((DWORD)ws * 1000); }
    }
    if (progress) goto swap;
    if (j != &g_osk_job) { g_osk_job = *j; g_osk_job_ok = 1; InterlockedExchange64(&g_real_present_ms, (LONG64)GetTickCount64()); }      /* osk.c: what to show again under the keyboard */
    if (g_tl_t0 && g_tl_first) { LONG64 now = tk(); g_tl_sum[0] += g_tl_first - g_tl_t0; g_tl_sum[1] += g_tl_last - g_tl_t0; g_tl_sum[2] += now - g_tl_t0; g_tl_n++; g_tl_first = 0; }
    if (g_pt_on > 0 && g_in_fight) g_pt_frames++;
    if (j->win) for (int i = 0; i < j->win->count && i < 8; i++) wintex_note(j->win->tex[i]);
    g_ovl.bar_arg = arg;
    g_wd_where = 1;
    m4_barrier(frame, R.frame_draws);
    prep_first_hold(frame);                        /* session 14: the first-run preparation screen (returns at once on every later present) */
    area_hold(frame);                              /* Splat2nRecomp 2026-12-07: a newly loaded area's shaders, before its picture goes on */
    g_wd_where = 0;
    g_ovl.bar_arg = NULL;
    tp[0] = tk();
    /* the thin bar of a normal frame: the store being read, or the preparation running, and no fight near */
    g_ovl.thick = 0;
    static LONG64 area_base = -1;                  /* g_area_queued_all when this run of area work began */
    static int area_bar = -1;                      /* 2026-12-08: off by default (shaders belong to the launcher now); SPLAT_AREA_BAR=1 shows it */
    if (area_bar < 0) area_bar = getenv("SPLAT_AREA_BAR") && atoi(getenv("SPLAT_AREA_BAR"));
    if (area_bar && area_on() && g_area_pending > 0) {         /* Splat2nRecomp 2026-12-07: a newly loaded area's shaders: the thin bar over the game's own loading screen */
        LONG64 pend = g_area_pending, all = g_area_queued_all;
        if (area_base < 0 || all - area_base < pend) area_base = all - pend;
        g_ovl.thick = 4;
        g_ovl.frac = all - area_base > 0 ? (float)(all - area_base - pend) / (float)(all - area_base) : 0.0f;
    } else if ((area_base = -1), (g_prep_state == 5 || g_prep_state == 1) && !fight_recent()) {
        g_ovl.thick = 4;
        g_ovl.frac = g_prep_state == 5 ? (float)g_store_pct / 100.0f : g_prep_nfiles ? (float)g_pq_done / (float)(g_pq_queued > 0 ? g_pq_queued + (LONG64)(g_prep_nfiles - g_prep_read) * 90 : 1) : 0;      /* about 90 variations a file */
    }
    g_render_tid = GetCurrentThreadId();
    if (g_skip_fr_n) { g_skip_frames++; printf("nvn_vk_skipf: frame %lld (%s): %lld draws left out (shader_wait = skip)\n", (long long)frame, g_in_fight ? "fight" : "no fight", (long long)g_skip_fr_n); g_skip_fr_n = 0; }
    if (shot == -2) { shot = getenv("SSBU_SHOT") ? atoi(getenv("SSBU_SHOT")) : -1; every = getenv("SSBU_SHOT_EVERY") ? atoi(getenv("SSBU_SHOT_EVERY")) : 0; shot_from = getenv("SSBU_SHOT_FROM") ? atoi(getenv("SSBU_SHOT_FROM")) : 0; }
    pass_end();
    { int step = nvn_front_take_step_shot(); if (step && vt) { char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%sstep_%03d.bmp", dir ? dir : "", dir ? "/" : "", step - 1); save_bmp_vk(path, vt); } }
    nvn_front_draw_tag_clear();
    if (j->shot_fight && vt) { char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%sfight_%05d.bmp", dir ? dir : "", dir ? "/" : "", j->shot_fight); save_bmp_vk(path, vt); printf("shot: fight frame %d saved at presented frame %lld (Vulkan)\n", j->shot_fight, (long long)frame); }      /* session 13, SSBU_SHOT_FIGHT */
    if (vt && g_passlog_shot > 0 && g_rframe >= g_passlog_shot) {      /* Splat2nRecomp: window + last offscreen target of the pass-logged frame */
        char path[300]; const char *dir = getenv("SSBU_SHOT_DIR");
        snprintf(path, sizeof path, "%s%spasslog_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)frame); save_bmp_vk(path, vt);
        if (g_last_off) { snprintf(path, sizeof path, "%s%spasslog_off_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)frame); save_off_bmp(path, g_last_off); }
        for (int k = 0; k < g_pl_ntgt; k++) { Tex *ct = g_pl_tgt[k]; snprintf(path, sizeof path, "%s%spasslog_t%02d_%dx%d_f%x.bmp", dir ? dir : "", dir ? "/" : "", k, ct->b.width, ct->b.height, ct->b.format); save_off_bmp(path, ct);
            int nl = nvn_front_tex_layers(ct);          /* E035 2026-11-29: array targets (the ink map): every layer */
            for (int l = 1; l < nl && l < 8; l++) { snprintf(path, sizeof path, "%s%spasslog_t%02d_%dx%d_f%x_layer%d.bmp", dir ? dir : "", dir ? "/" : "", k, ct->b.width, ct->b.height, ct->b.format, l); g_save_layer = l; save_off_bmp(path, ct); g_save_layer = 0; }
        }
        g_pl_ntgt = 0;
        g_passlog_shot = 0;
    }
    if (vt && (frame == shot || (every > 0 && frame >= shot_from && frame % every == 0))) {
        char path[300];
        const char *dir = getenv("SSBU_SHOT_DIR");
        snprintf(path, sizeof path, "%s%sframe_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)frame);
        if (getenv("SPLAT_SHOT_OFF") && g_last_off) { char op[300]; snprintf(op, sizeof op, "%s%soff_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)frame); save_off_bmp(op, g_last_off); }
        save_bmp_vk(path, vt);
        printf("shot: frame_%lld.bmp = front frame %lld\n", (long long)frame, nvn_front_frame_next());
    }
    {   /* round 18, TEST: SSBU_SHOT_BURST=<period>,<length>[,<from>]: of the presented frames with a fight in them (counted
         * here), <length> consecutive ones every <period> are saved as burst_<fight present>_<presented frame>.bmp */
        static int bper = -2, blen, bfrom;
        static LONG64 ffn;
        if (bper == -2) { const char *e = getenv("SSBU_SHOT_BURST"); bper = -1; if (e) sscanf(e, "%d,%d,%d", &bper, &blen, &bfrom); }
        if (bper > 0 && g_in_fight) {
            ffn++;
            if (vt && ffn >= bfrom && ffn % bper < blen) { char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%sburst_%06lld_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)ffn, (long long)frame); save_bmp_vk(path, vt); }
        }
    }
    {   /* round 18: SSBU_VK_CAPKEY=1 (F9) or =<virtual key code>: when the key goes down the next 12 presented frames are
         * saved as cap_<press>_<presented frame>.bmp in SSBU_SHOT_DIR, and with SSBU_DRAWTAG=1 the draws of those frames are
         * printed (DT / DTV lines, tag = the presented frame modulo 100000 + 100000). For the player who SEES a picture fault
         * that scripted runs do not show: press while it is on screen. One GetAsyncKeyState per frame, only with the variable. */
        static int ck = -2, left, was_down;
        static LONG64 press;
        if (ck == -2) { const char *e = getenv("SSBU_VK_CAPKEY"); ck = e ? (atoi(e) > 1 ? atoi(e) : 0x78) : 0; if (ck) printf("nvn_vk_capture: key 0x%x saves 12 consecutive frames (SSBU_VK_CAPKEY)\n", ck); }
        if (ck) {
            int down = (GetAsyncKeyState(ck) & 0x8000) != 0;
            if (down && !was_down && !left) { left = 12; press++; printf("nvn_vk_capture: press %lld at presented frame %lld (%s): 12 frames follow\n", (long long)press, (long long)frame, g_in_fight ? "fight" : "no fight"); }
            was_down = down;
            if (left && vt) {
                char path[300]; const char *dir = getenv("SSBU_SHOT_DIR");
                snprintf(path, sizeof path, "%s%scap_%02lld_%lld.bmp", dir ? dir : "", dir ? "/" : "", (long long)press, (long long)frame);
                save_bmp_vk(path, vt);
                if (--left) { extern volatile LONG g_drawtag_next; InterlockedExchange(&g_drawtag_next, (LONG)((frame + 1) % 100000) + 100000); }
            }
        }
    }
    {   /* session 9, SSBU_SHOT_BATTLE=<n>: one picture at the n-th battle frame (dispatches and more than 120 draws), i.e. at the
         * same moment of the fight whatever the loading took: battle_<n>.bmp in SSBU_SHOT_DIR */
        static int bshot = -2;
        if (bshot == -2) bshot = getenv("SSBU_SHOT_BATTLE") ? atoi(getenv("SSBU_SHOT_BATTLE")) : -1;
        if (vt && bshot > 0 && g_battle_frames == bshot) {
            char path[300];
            const char *dir = getenv("SSBU_SHOT_DIR");
            snprintf(path, sizeof path, "%s%sbattle_%d.bmp", dir ? dir : "", dir ? "/" : "", bshot);
            save_bmp_vk(path, vt);
            printf("nvn_vk: picture of battle frame %d saved at frame %lld: %s\n", bshot, (long long)frame, path);
            bshot = -1;
        }
    }
swap: ;
    pass_end();
    tp[1] = tk();
    present_flush();
    tp[2] = tk();                               /* session 14: a present still kept for its tick goes out before the next one is made */
    if (g_pend.recreate) { g_pend.recreate = 0; cmd_wait_all(); swapchain_destroy(); InterlockedIncrement64(&g_vk_recreated); }
    /* an extra present of a held loading screen: everything submitted so far is waited for first, so that the semaphore pair
     * taken below has no pending operation (validation run s11v2: VUID-vkAcquireNextImageKHR-semaphore-01779, three times,
     * all at such presents: with one submission a present the pair came round before its command buffer had been waited for) */
    if (progress) cmd_wait_all();
    /* The swapchain has the window texture's colour class: a blit between them then keeps the stored values (the OpenGL
     * path blits with FRAMEBUFFER_SRGB off). */
    VkFormat want = vt && (vt->fmt == VK_FORMAT_R8G8B8A8_SRGB || vt->fmt == VK_FORMAT_B8G8R8A8_SRGB) ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
    if (want != V.format.format) { cmd_wait_all(); swapchain_destroy(); V.format.format = want; printf("nvn_vk: swapchain format %d (the window texture's colour class)\n", (int)want); }
    uint32_t index = 0;
    VkResult r = VK_SUCCESS;
    /* one pair of semaphores per present, 8 in turn: a semaphore handed to vkAcquireNextImageKHR must not still be waited
     * for by an earlier submission (validation layer: VUID-vkAcquireNextImageKHR-semaphore-01779) */
    g_isem = (g_isem + 1) % 8;
    if (!g_sem[g_isem][0]) { VkSemaphoreCreateInfo smi = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VKC(vkCreateSemaphore(V.device, &smi, NULL, &g_sem[g_isem][0])); VKC(vkCreateSemaphore(V.device, &smi, NULL, &g_sem[g_isem][1])); }
    VkSemaphore acq = g_sem[g_isem][0], rend = g_sem[g_isem][1];
    int ok = V.swapchain || swapchain_create();
    InterlockedIncrement64(&g_wd_try);
    if (ok) {
        g_wd_where = 2;
        { LONG64 ta = tk(); r = vkAcquireNextImageKHR(V.device, V.swapchain, 1000000000ull, acq, NULL, &index); g_rw[RW_ACQUIRE] += tk() - ta; }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { cmd_wait_all(); swapchain_destroy(); InterlockedIncrement64(&g_vk_recreated); ok = swapchain_create(); if (ok) r = vkAcquireNextImageKHR(V.device, V.swapchain, 1000000000ull, acq, NULL, &index); }
        if (ok && r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { vk_ok("vkAcquireNextImageKHR", r); ok = 0; }
    }
    tp[7] = tk();
    if (!ok) { InterlockedIncrement64(&g_vk_skipped); cmd_submit(NULL, NULL); }
    else {
        int suboptimal = r == VK_SUBOPTIMAL_KHR;
        VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        {   /* session 11: the semaphore a present waits for is one PER SWAPCHAIN IMAGE (validation run s11v3, twice in 9,783
             * frames: VUID-vkQueueSubmit-pSignalSemaphores-00067, "may still be in use by the swapchain", when the driver
             * hands out the same image many times in a row and the ring of 8 comes round); the acquire semaphore stays in the ring */
            if (index < 16) {
                if (!g_sem_img[index]) { VkSemaphoreCreateInfo smi2 = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO}; VKC(vkCreateSemaphore(V.device, &smi2, NULL, &g_sem_img[index])); }
                rend = g_sem_img[index];
            }
        }
        cmd_begin();
        int fl_layout = vt ? (int)vt->layout : -1, fl_s4[4] = {0, 0, vt ? vt->w : 0, vt ? vt->h : 0};
        if (vt) vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        cmd_begin();
        image_barrier(V.images[index], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        if (vt && vt->samples == 1 && !(progress && g_ovl.screen)) {      /* the first-run screen is ours: a dark picture, not the game's frame */
            VkImageBlit b;
            int s4[4] = {0, 0, vt->w, vt->h};
            if (j->win->crop[2] > 0 && j->win->crop[3] > 0) memcpy(s4, j->win->crop, sizeof s4);
            if (vt->rs && j->win->crop[2] > 0 && j->win->crop[3] > 0) {      /* track O: the crop is in the game's pixels */
                int x1 = rs_edge(s4[0] + s4[2], vt->sx, vt->w), y1 = rs_edge(s4[1] + s4[3], vt->sy, vt->h);
                s4[0] = rs_edge(s4[0], vt->sx, vt->w); s4[1] = rs_edge(s4[1], vt->sy, vt->h); s4[2] = x1 - s4[0]; s4[3] = y1 - s4[1];
            }
            memcpy(fl_s4, s4, sizeof fl_s4);           /* PR #8: taken BEFORE rs_reduce: fl_capture reads this rectangle of vt itself, not of a reduction step */
            VTex *src = vt;
            /* PR #24 (v1Ta44): the picture keeps its shape (display.c display_fit): black bars when the window is not 16:9 */
            void display_fit(int sw, int sh, int dw, int dh, int out[4]);
            int d4[4];
            display_fit(16, 9, (int)V.extent.width, (int)V.extent.height, d4);
            if (vt->rs && vt->sx > 1.0f) rs_reduce(&src, s4, d4[2], d4[3]);      /* PR #8 (stephenjayakar): track O, supersampling: halved in 2:1 steps to at most twice the picture */
            memset(&b, 0, sizeof b);
            b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.srcSubresource.layerCount = 1; b.dstSubresource = b.srcSubresource;
            b.srcOffsets[0].x = s4[0]; b.srcOffsets[0].y = s4[1]; b.srcOffsets[1].x = s4[0] + s4[2]; b.srcOffsets[1].y = s4[1] + s4[3]; b.srcOffsets[1].z = 1;
            if (d4[2] != (int)V.extent.width || d4[3] != (int)V.extent.height) {
                VkClearColorValue z; memset(&z, 0, sizeof z); z.float32[3] = 1.0f;
                vkCmdClearColorImage(R.cmd, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr);
                VkImageMemoryBarrier ib; memset(&ib, 0, sizeof ib);      /* the clear is written before the blit writes over it */
                ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; ib.srcAccessMask = ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                ib.oldLayout = ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.image = V.images[index]; ib.subresourceRange = sr;
                vkCmdPipelineBarrier(cmd_live(__LINE__), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
            }
            b.dstOffsets[0].x = d4[0]; b.dstOffsets[0].y = d4[1]; b.dstOffsets[1].x = d4[0] + d4[2]; b.dstOffsets[1].y = d4[1] + d4[3]; b.dstOffsets[1].z = 1;
            if (g_pt_on > 0) pt_mark((int)V.extent.width, (int)V.extent.height, 0, 0, 0, 1, 2);
            CKPT_OP("present blit (swapchain image, index, w)", V.images[index], index, vt->w, 0);
            vkCmdBlitImage(R.cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);      /* PR #8: src = vt, or the last reduction step */
        } else { VkClearColorValue z; memset(&z, 0, sizeof z); z.float32[3] = 1.0f; vkCmdClearColorImage(R.cmd, V.images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr); }
        fl_capture(vt, fl_s4, frame, fl_layout);      /* session 13: 16x9 copy of what is presented, for the flash detector */
        overlay_draw(index);
        {   int sc_read = fl_capture_sc(index, frame);      /* E090: what goes to the window, after the overlay */
            image_barrier(V.images[index], VK_IMAGE_ASPECT_COLOR_BIT, sc_read ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR); }
        tp[3] = tk();
        cmd_submit(acq, rend);
        tp[4] = tk();
        VkPresentInfoKHR pr = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pr.waitSemaphoreCount = 1; pr.pWaitSemaphores = &rend; pr.swapchainCount = 1; pr.pSwapchains = &V.swapchain; pr.pImageIndices = &index;
        g_wd_where = 4;
        if (!progress && display_present_defer()) {      /* session 14: the finished frame goes to the window AT THE TICK (display.c): kept here, presented by present_flush */
            g_pend.sc = V.swapchain; g_pend.index = index; g_pend.rend = rend; g_pend.suboptimal = suboptimal; g_pend.fight = g_in_fight; g_pend.on = 1;
            if (display_present_due()) present_flush();
            r = VK_SUCCESS;
        } else {
        { LONG64 tq = tk(); r = vkQueuePresentKHR(V.queue, &pr); g_rw[RW_QPRESENT] += tk() - tq; }
        if (!progress) display_present_done(g_in_fight);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR || suboptimal) { cmd_wait_all(); swapchain_destroy(); InterlockedIncrement64(&g_vk_recreated); }
        else vk_ok("vkQueuePresentKHR", r);
        }
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) { LONG64 nowt = tk(); if (g_gap_prev && nowt - g_gap_prev > g_gap_max) g_gap_max = nowt - g_gap_prev; g_gap_prev = nowt; g_wd_beat = nowt; }      /* session 12: the watchdog's heartbeat = a frame reached the window */
        if (!progress) InterlockedIncrement64(&g_vk_frames);
    }
    g_wd_where = 0;
    if (progress) { g_ovl_presents++; return; }
    tp[5] = tk();
    g_tm[4] += tp[5] - t_present;
    nvn_front_frame_end(R.frame_draws, R.frame_skipped, R.frame_clears);
    dtm_frame_end();
    tp[6] = tk();
    { static LONG64 disp_prev; g_in_fight = R.dispatches != disp_prev; disp_prev = R.dispatches; if (g_in_fight) { g_fight_last = frame; if (g_prep_state == 1) g_prep_fight_frames++; } }      /* a frame with compute dispatches (skinning): fighters are on screen */
    {   /* session 9: per-frame record for the "nvn_vk_gpu_fight:" line */
        static LONG64 t_prev;
        LONG64 t_now = tk();
        int battle = g_in_fight && R.frame_draws > 120;      /* the fight draws 126..450 a frame (entrance over 205), loading screens 38..45 */
        if (battle) g_battle_frames++;
        {   /* how long the way to the fight took (menus are scripted by polls, so two runs differ by their loading) */
            static LONG64 t_first, t_load; static int said;
            LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
            if (!t_first) t_first = t_now;
            if (!battle && R.frame_draws <= 60 && frame > 600) { if (!t_load) t_load = t_now; } else if (!battle && R.frame_draws > 60) t_load = 0;      /* t_load: the start of the run of loading-screen frames before the battle */
            if (battle && !said) { said = 1; printf("nvn_vk: first battle frame is frame %lld, %.1f s after the first present; the loading screen before it lasted %.1f s\n", (long long)frame, (double)(t_now - t_first) / (double)fq.QuadPart, t_load ? (double)(t_now - t_load) / (double)fq.QuadPart : 0.0); }
        }
        if (frame >= 0 && frame < FRSTAT_N) {
            LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
            g_fr_fight[frame] = (uint8_t)battle;
            g_fr_wall[frame] = t_prev ? (float)((double)(t_now - t_prev) * 1000.0 / (double)fq.QuadPart) : 0.0f;
            if (battle && g_battle_frames > 30) {  /* round 16: first draws of a pipeline in this frame against the frame's time */
                static int fl = -1;
                double wall = (double)g_fr_wall[frame], k = 1000.0 / (double)fq.QuadPart;
                if (fl < 0) fl = getenv("SSBU_VK_FIRSTLOG") && atoi(getenv("SSBU_VK_FIRSTLOG"));
                g_fu_fight_frames++; if (wall > 20.0) g_fu_fight_slow++;
                if (g_fu_fr_n) {
                    g_fu_frames++; g_fu_total += g_fu_fr_n; g_fu_linked += g_fu_fr_linked; g_fu_made += g_fu_fr_made; g_fu_newsig += g_fu_fr_newsig; g_fu_tk += g_fu_fr_tk;
                    if (wall > 20.0) { g_fu_slow++; if (g_up_fr_n) g_fu_slow_tex++; }
                    if (fl) printf("nvn_vk_first: frame %lld: %lld pipelines drawn for the first time (%lld linked at the draw from ready stage libraries, %lld compiled or waited for, %lld in a pass signature never seen), %.3f ms making them | textures made or read at their use in this frame: %d (%.2f ms, %.0f KB) | %.1f ms since the previous present%s\n",
                                   (long long)frame, (long long)g_fu_fr_n, (long long)g_fu_fr_linked, (long long)g_fu_fr_made, (long long)g_fu_fr_newsig, (double)g_fu_fr_tk * k, g_up_fr_n, (double)g_up_fr_tk * k, (double)g_up_fr_bytes / 1024.0, wall, wall > 20.0 ? "  OVER 20 ms" : "");
                }
            }
            {   /* SPLAT_SPIKELOG=<ms> (2026-11-29, big-moment dips): every frame slower than <ms>, with what the render thread
                 * spent in it on first-use pipelines and textures made / read at their use; the rest = other work or waiting for the game */
                static int sl = -1; if (sl < 0) sl = getenv("SPLAT_SPIKELOG") ? atoi(getenv("SPLAT_SPIKELOG")) : 0;
                double wall = (double)g_fr_wall[frame], k = 1000.0 / (double)fq.QuadPart;
                if (sl > 0 && wall > (double)sl) { static int ns; if (ns++ < 2000) {
                    double pms = (double)g_fu_fr_tk * k, ums = (double)g_up_fr_tk * k;
                    printf("splat_spike: frame %lld %.0f ms | pipelines first drawn %lld (%lld compiled/waited) %.0f ms | textures at use %d, %.1f MB, %.0f ms | other %.0f ms | draws %d\n",
                           (long long)frame, wall, (long long)g_fu_fr_n, (long long)g_fu_fr_made, pms, g_up_fr_n, (double)g_up_fr_bytes / 1048576.0, ums, wall - pms - ums, (int)R.frame_draws);
                    if (g_up_fr_n) {   /* 2026-11-29: why those textures were not made ahead (uc_note), age = frames since tex_ahead found the record */
                        char buf[600]; int o = snprintf(buf, sizeof buf, "splat_spiketex: frame %lld | make-ahead list %d |", (long long)frame, g_ta_npend);
                        for (int c = 0; c < UC_N; c++) if (g_uc[c].n && o < (int)sizeof buf - 100)
                            o += snprintf(buf + o, sizeof buf - (size_t)o, " %s %d (%.1f MB, %.0f ms, age %lld-%lld)", k_uc_name[c], g_uc[c].n, (double)g_uc[c].bytes / 1048576.0, (double)g_uc[c].tk * k, (long long)g_uc[c].age_min, (long long)g_uc[c].age_max);
                        printf("%s%c", buf, 10);
                    }
                    fflush(stdout); } }
                memcpy(g_uc_dip, g_uc, sizeof g_uc_dip); memset(g_uc, 0, sizeof g_uc);
            }
            {   /* SPLAT_SECLOG=1 (2026-11-29): once a second, where the frame time goes: game thread CPU, render thread CPU, GPU
                 * (needs SSBU_VK_GPUTIME=1). The biggest of the three against the frame time says what limits the frame rate. */
                static int on = -1; static LONG64 t0; static int n; static double sum, mx, gpu0, rend0; static LONG64 gw0, pc0, fw0; static LONG64 draws; static LONG64 rw0[RW_N]; static ULONG64 cyc0, tsc0;
                if (on < 0) on = getenv("SPLAT_SECLOG") && atoi(getenv("SPLAT_SECLOG"));
                if (on) {
                    void nvn_front_cpu_split(DWORD skip, double *busiest, double *all, DWORD *busiest_tid); double bz, al; DWORD btid; void nvn_front_waits(LONG64 *game_wait, LONG64 *pace); LONG64 gw, pc;
                    double wall = (double)g_fr_wall[frame];
                    if (!t0) { t0 = t_now; gpu0 = g_ts_ns; nvn_front_waits(&gw0, &pc0); fw0 = g_tm[0]; nvn_front_cpu_split(GetCurrentThreadId(), &bz, &al, &btid); FILETIME c, e, k, u; GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
                               rend0 = (double)((((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000.0;
                               memcpy(rw0, g_rw, sizeof rw0); QueryThreadCycleTime(GetCurrentThread(), &cyc0); tsc0 = __rdtsc(); }
                    else { n++; sum += wall; if (wall > mx) mx = wall; draws += R.frame_draws; }
                    if (n && t_now - t0 >= fq.QuadPart) {
                        FILETIME c, e, k, u; GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
                        double rend = (double)((((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 10000.0;
                        nvn_front_cpu_split(GetCurrentThreadId(), &bz, &al, &btid); nvn_front_waits(&gw, &pc); double secs = (double)(t_now - t0) / (double)fq.QuadPart;
                        double kq = 1000.0 / (double)fq.QuadPart, gwm = (double)(gw - gw0) * kq / n, pcm = (double)(pc - pc0) * kq / n, fwm = (double)(g_tm[0] - fw0) * kq / n;
                        double gm = bz / n, oth = (al - bz) / n, rm = (rend - rend0) / n, gp = (g_ts_ns - gpu0) / 1e6 / n, avg = sum / n;
                        double top3 = gp > gm ? (gp > rm ? gp : rm) : (gm > rm ? gm : rm);
                        const char *lim = g_ts_on <= 0 ? "?" : top3 < 0.6 * avg ? "nothing near the frame time (paced / waiting)" : gp >= gm && gp >= rm ? "GPU" : gm >= rm ? "GAME CPU" : "RENDER CPU";
                        printf("splat_sec: frame %lld | %.0f fps | frame avg %.1f max %.0f ms | busiest game thread %.1f (tid %lu; other threads %.1f) | render cpu %.1f | gpu %.1f ms/frame | WAITS: game on render %.1f, pacing sleep %.1f, render on GPU %.1f | draws %lld | most: %s%c",
                               (long long)frame, n / secs, avg, mx, gm, (unsigned long)btid, oth, rm, gp, gwm, pcm, fwm, (long long)(draws / n), lim, 10);
                        {   /* 2026-11-29 render split: the render thread's WALL time per frame, by where it went. idle + the four job
                             * kinds = its whole wall time. cpu = QueryThreadCycleTime (cycles; ms via the TSC rate over this second).
                             * blocked = job time - cpu; the named blocking calls are part of it; 'unexplained' = the rest (locks,
                             * Sleep, or the thread descheduled because the CPU is full). A fence that the driver spins on counts as cpu. */
                            ULONG64 cyc, tsc = __rdtsc(); QueryThreadCycleTime(GetCurrentThread(), &cyc);
                            double tsc_hz = (double)(tsc - tsc0) / secs, cpu = tsc_hz > 0 ? (double)(cyc - cyc0) * 1000.0 / tsc_hz / n : 0;
                            double w[RW_N]; for (int q = 0; q < RW_N; q++) w[q] = (double)(g_rw[q] - rw0[q]) * kq / n;
                            double jobs = w[RW_SUBMIT] + w[RW_PRESENT] + w[RW_SYNCJOB] + w[RW_OTHER], named = w[RW_FENCE] + w[RW_SYNCFENCE] + w[RW_QSUBMIT] + w[RW_ACQUIRE] + w[RW_QPRESENT];
                            double nw = (double)(g_rw[RW_NWAITED] - rw0[RW_NWAITED]), unexp = jobs - cpu - named;
                            printf("splat_rsec: frame %lld | render wall ms/frame: idle %.1f, jobs %.1f (submit %.1f, present %.1f, SyncWait %.1f, other %.1f) | cpu %.1f, blocked %.1f = GPU fence %.1f + SyncWait fence %.1f + vkQueueSubmit %.1f + acquire %.1f + vkQueuePresent %.1f + unexplained %.1f | game-waited jobs %.1f/frame: queued %.2f + running %.2f ms each | posted jobs %.1f/frame%c",
                                   (long long)frame, w[RW_IDLE], jobs, w[RW_SUBMIT], w[RW_PRESENT], w[RW_SYNCJOB], w[RW_OTHER], cpu, jobs - cpu, w[RW_FENCE], w[RW_SYNCFENCE], w[RW_QSUBMIT], w[RW_ACQUIRE], w[RW_QPRESENT], unexp,
                                   nw / n, nw ? (double)(g_rw[RW_QLAT] - rw0[RW_QLAT]) * kq / nw : 0.0, nw ? (double)(g_rw[RW_WAITEDRUN] - rw0[RW_WAITEDRUN]) * kq / nw : 0.0,
                                   (double)(g_rw[RW_NASYNC] - rw0[RW_NASYNC]) / n, 10);
                            memcpy(rw0, g_rw, sizeof rw0); cyc0 = cyc; tsc0 = tsc;
                        }
                        {   /* 2026-11-29 splat_ring: the stream ring's copies per frame by kind (copied MB, ranges, largest KB; cache hits) */
                            static const char *const kn[RK_N] = {"ubo", "ssbo", "vertex", "index", "const", "other"};
                            static LONG64 b0[RK_N], n0[RK_N], h0[RK_N], hb0[RK_N], wh0[RK_N], whb0[RK_N], w0;
                            char buf[700]; int o = snprintf(buf, sizeof buf, "splat_ring: frame %lld | MB/frame copied (ranges, largest KB; batch-cache hits MB, kept across batches MB):", (long long)frame);
                            for (int q = 0; q < RK_N; q++) {
                                o += snprintf(buf + o, sizeof buf - (size_t)o, " %s %.2f (%.0f, %.0f; %.0f hits %.2f, kept %.0f %.2f)", kn[q], (double)(g_rk_bytes[q] - b0[q]) / 1048576.0 / n, (double)(g_rk_n[q] - n0[q]) / n,
                                              (double)g_rk_max[q] / 1024.0, (double)(g_rk_hit[q] - h0[q]) / n, (double)(g_rk_hitb[q] - hb0[q]) / 1048576.0 / n,
                                              (double)(g_rk_whit[q] - wh0[q]) / n, (double)(g_rk_whitb[q] - whb0[q]) / 1048576.0 / n);
                                b0[q] = g_rk_bytes[q]; n0[q] = g_rk_n[q]; h0[q] = g_rk_hit[q]; hb0[q] = g_rk_hitb[q]; wh0[q] = g_rk_whit[q]; whb0[q] = g_rk_whitb[q]; g_rk_max[q] = 0;
                            }
                            static LONG64 rf0, st0;
                            printf("%s | ring wraps %lld this second | write-watch refresh %.2f, stamp lookups %.2f ms/frame%c", buf, (long long)(R.ring_wraps - w0), (double)(g_rww_ref_tk - rf0) * kq / n, (double)(g_rww_stamp_tk - st0) * kq / n, 10);
                            w0 = R.ring_wraps; rf0 = g_rww_ref_tk; st0 = g_rww_stamp_tk;
                        }
                        fflush(stdout);
                        t0 = t_now; n = 0; sum = mx = 0; draws = 0; gpu0 = g_ts_ns; rend0 = rend; gw0 = gw; pc0 = pc; fw0 = g_tm[0];
                    }
                }
            }
            g_fu_fr_n = g_fu_fr_linked = g_fu_fr_made = g_fu_fr_tk = g_fu_fr_newsig = 0;
        }
        t_prev = t_now;
        g_cur_frame = frame + 1;
    }
    dip_frame(frame);                              /* 2026-12-09: the dip report (logs/play/dips.txt) */
    {   /* session 8: what this frame paid for textures made or read at their use (hold log), then the textures made ahead */
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        if (holdlog_on() && g_up_fr_tk * 1000 > 3 * fq.QuadPart) { static int nl; if (nl++ < 300) printf("nvn_vk_upl: frame %lld (%s): %d textures made or read at their use, %.1f MB, %.1f ms\n", (long long)frame, g_in_fight ? "fight" : "no fight", g_up_fr_n, (double)g_up_fr_bytes / 1048576.0, (double)g_up_fr_tk * 1000.0 / (double)fq.QuadPart); }
        g_up_fr_tk = g_up_fr_bytes = 0; g_up_fr_n = 0;
        tex_ahead(frame);
    }
    if (frame % 150 == 75 && g_e035_tex) e035_compare(frame);
    if (frame % 300 == 0) {                      /* where the render thread's time went, per frame, in the last 300 frames */
        LONG64 rpt_t0 = tk(), rpt_t = rpt_t0; static double rpt_ms[16]; static int rpt_ln[16]; int rpt_n = 0;
        static LONG64 last[12], last_sets, last_flush, last_reused, last_disp;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        double k = 1000.0 / (double)fq.QuadPart / 300.0;
        RPT_CK(4773);
        if (g_ts_on > 0) { static double ts_last; static LONG64 n_last; printf("nvn_vk_gpu: frames %lld..%lld: GPU time %.2f ms per frame (first to last command of %lld command buffers finished in the window)\n", (long long)frame - 300, (long long)frame, (g_ts_ns - ts_last) / 1e6 / 300.0, (long long)(g_ts_n - n_last)); ts_last = g_ts_ns; n_last = g_ts_n; }
        RPT_CK(4774);
        printf("nvn_vk_perf: frames %lld..%lld ms/frame: batch replay %.2f (of it: dispatch %.2f, draw preparation %.2f, pipelines %.2f, shader modules %.2f), wait for the GPU %.2f, copy-back %.2f (waiting at batch start %.2f), present %.2f | per frame: %.1f dispatches, %.0f descriptor sets allocated, %.0f reused, %.1f submissions | pipelines not made ahead so far: %lld | holds so far: %lld, %.1f ms, longest %.1f ms\n",
               (long long)frame - 300, (long long)frame, (double)(g_tm[3] - last[3]) * k, (double)(g_tm[2] - last[2]) * k, (double)(g_tm[8] - last[8]) * k, (double)(g_tm[5] - last[5]) * k, (double)(g_tm[6] - last[6]) * k,
               (double)(g_tm[0] - last[0]) * k, (double)(g_tm[1] - last[1]) * k, (double)(g_tm[7] - last[7]) * k, (double)(g_tm[4] - last[4]) * k, (double)(R.dispatches - last_disp) / 300.0, (double)(R.sets - last_sets) / 300.0, (double)(R.sets_reused - last_reused) / 300.0, (double)(R.flushes - last_flush) / 300.0, (long long)g_pipe_miss,
               (long long)(g_hold_n[0] + g_hold_n[1] + g_hold_n[2] + g_hold_n[3]), (double)(g_hold_tk[0] + g_hold_tk[1] + g_hold_tk[2] + g_hold_tk[3]) * k * 300.0, (double)g_hold_max * k * 300.0);
        RPT_CK(4778);
        {   /* 2026-12-09: the costliest command types of the batch replay in this window */
            const char *const *nvn_front_op_names(void); const char *const *nm = nvn_front_op_names();
            static LONG64 lo_tk[OP_COUNT], lo_n[OP_COUNT], lb[3]; int top[6] = {-1, -1, -1, -1, -1, -1};
            for (int o = 0; o < OP_COUNT; o++) { LONG64 d = g_op_tk[o] - lo_tk[o]; for (int q = 0; q < 6; q++) if (top[q] < 0 || d > g_op_tk[top[q]] - lo_tk[top[q]]) { for (int r = 5; r > q; r--) top[r] = top[r - 1]; top[q] = o; break; } }
            printf("nvn_vk_ops: frames %lld..%lld ms/frame: replay commands:", (long long)frame - 300, (long long)frame);
            for (int q = 0; q < 6; q++) if (top[q] >= 0) printf(" %s %.2f (%.1f)", nm ? nm[top[q]] : "?", (double)(g_op_tk[top[q]] - lo_tk[top[q]]) * k, (double)(g_op_n[top[q]] - lo_n[top[q]]) / 300.0);
            printf(" | front batch begin %.2f, batch end %.2f, heap page refresh so far %.0f ms\n", (double)(g_be_tk[2] - lb[2]) * k, (double)(g_be_tk[1] - lb[1]) * k, (double)g_rww_ref_tk * k * 300.0);
            memcpy(lo_tk, g_op_tk, sizeof lo_tk); memcpy(lo_n, g_op_n, sizeof lo_n); memcpy(lb, g_be_tk, sizeof lb);
        }        if (g_dp_n) {
            printf("nvn_vk_prep: frames %lld..%lld ms/frame: textures %.2f (handle %.2f, vt_get %.2f [check %.2f x%.0f, upload %.2f x%.1f], view+layout %.2f, sampler %.2f), buffers %.2f, pass+pipeline+state %.2f, vertex input %.2f, descriptors+push %.2f (%.1f draws/frame)%c",
                   (long long)frame - 300, (long long)frame, g_dp[0] * k, g_rsx[0] * k, g_rsx[1] * k, g_vtc[0] * k, g_vtc[2] / 300.0, g_vtc[1] * k, g_vtc[3] / 300.0, g_rsx[2] * k, g_rsx[3] * k, g_dp[1] * k, g_dp[2] * k, g_dp[3] * k, g_dp[4] * k, g_dp_n / 300.0, 10);
        if (g_ovs_batches) { const char *const *nvn_front_op_names(void); const char *const *nm = nvn_front_op_names(); printf("nvn_vk_mtrec_ends: so far, segment ends per command:");
            for (int o = 0; o < OP_COUNT; o++) if (g_ovs_fop[o]) printf(" %s %lld", nm ? nm[o] : "?", (long long)g_ovs_fop[o]);
            printf(" (batches %lld)%c", (long long)g_ovs_batches, 10); }
        { static LONG64 a0, b0; printf("nvn_vk_ringcopy: frames %lld..%lld: memcpy into the ring %.2f ms/frame, %.2f MB/frame%c", (long long)frame - 300, (long long)frame, (g_rr_tk - a0) * k, (double)(g_rr_b - b0) / 1048576.0 / 300.0, 10); a0 = g_rr_tk; b0 = g_rr_b; }
        if (g_ovs_batches) { static LONG64 lb_tk, lr_tk, lm[3]; printf("nvn_vk_mtrec: frames %lld..%lld ms/frame: batch %.2f = capture %.2f + record %.2f; segments on the record thread so far %lld | mode 2: record thread busy %.2f, drain waits %.2f, catch-up waits %.2f (%lld so far), record-thread sleeps %lld so far%c", (long long)frame - 300, (long long)frame, (g_ovs_batch_tk - lb_tk) * k, (g_ovs_batch_tk - lb_tk - (g_ovs_rec_tk - lr_tk)) * k, (g_ovs_rec_tk - lr_tk) * k, (long long)g_mts_walks, (g_mts_rec_tk - lm[0]) * k, (g_mts_drain_tk - lm[1]) * k, (g_mts_catch_tk - lm[2]) * k, (long long)g_mts_viol, (long long)g_mts_sleeps, 10); lb_tk = g_ovs_batch_tk; lr_tk = g_ovs_rec_tk; lm[0] = g_mts_rec_tk; lm[1] = g_mts_drain_tk; lm[2] = g_mts_catch_tk; }
        if (g_ovs_batches) { printf("nvn_vk_overlap: so far %lld batches, %lld record walks, %lld packets; segment ends: ring wrap %lld, compute sync %lld, compute assembly %lld, command %lld, wrap in a record walk %lld; images first asked in a record walk %lld, not captured this batch %lld; mismatches %lld | last segment %.0f %% of the commands; released %lld at the capture end, %lld in the record walk, %lld at the batch end, %.2f ms after the batch start (batch %.2f ms); not yet: lag bits %lld, earlier frames %lld, write-back in flight %lld, write-back not recorded %lld | memo hits redone at record %lld; guards %lld, game waits at a guard %lld, render-thread opens %lld; batches with linear targets %lld: the last such pass starts at %.0f %%, ends at %.0f %% of the commands (%lld end with it open)%c",
            (long long)g_ovs_batches, (long long)g_ovs_walks, (long long)g_ovs_pk, (long long)g_ovs_flush[0], (long long)g_ovs_flush[1], (long long)g_ovs_flush[2], (long long)g_ovs_flush[3], (long long)g_ovs_flush[4], (long long)g_ov_late, (long long)g_ov_uncap, (long long)g_ovs_bad, g_ovs_ops ? 100.0 * g_ovs_last_ops / g_ovs_ops : 0.0,
            (long long)g_ovs_rel[0], (long long)g_ovs_rel[1], (long long)g_ovs_rel[2], (g_ovs_rel[0] + g_ovs_rel[1] + g_ovs_rel[2]) ? g_ovs_rel_tk * 1000.0 / tkf_uc() / (g_ovs_rel[0] + g_ovs_rel[1] + g_ovs_rel[2]) : 0.0,
            g_ovs_batches ? g_ovs_batch_tk * 1000.0 / tkf_uc() / g_ovs_batches : 0.0, (long long)g_ovs_norel[0], (long long)g_ovs_norel[1], (long long)g_ovs_norel[2], (long long)g_ovs_norel[3], (long long)g_ovs_memo_redo, (long long)g_wbg_guards, (long long)g_wbg_waits, (long long)g_wbg_render_opens, (long long)g_ovs_wb_n, g_ovs_wb_n ? g_ovs_wb_pos / 10.0 / g_ovs_wb_n : 0.0, g_ovs_wb_n > g_ovs_wb_open ? g_ovs_wb_endpos / 10.0 / (g_ovs_wb_n - g_ovs_wb_open) : 0.0, (long long)g_ovs_wb_open, 10); }
            { static const char *wn[] = {"empty", "other handle", "pools", "dim", "image dropped", "pool gen", "dead/new image", "layout/upload", "not checked this batch", "depth target", "bound target"};
              printf("nvn_vk_rsm_why: (rechecked %.0f)", g_rsm_rck / 300.0); g_rsm_rck = 0; for (int q = 0; q < 11; q++) printf(" %s %.0f", wn[q], g_rsm_why[q] / 300.0); printf("%c", 10); memset(g_rsm_why, 0, sizeof g_rsm_why); }
            if (g_rsm_hit + g_rsm_miss) printf("nvn_vk_rsm: frames %lld..%lld: sampler memo %.0f hits + %.0f misses per frame (%.0f %%)%c", (long long)frame - 300, (long long)frame, g_rsm_hit / 300.0, g_rsm_miss / 300.0, 100.0 * (double)g_rsm_hit / (double)(g_rsm_hit + g_rsm_miss), 10);
            g_rsm_hit = g_rsm_miss = 0;
            if (g_pw_on > 0 && frame % 600 == 0) { char b[600]; int o = snprintf(b, sizeof b, "splat_passwhy: frames ..%lld: small passes ended at lines:", (long long)frame);
                for (int k = 0; k < 6; k++) { int best = 0; for (int l = 1; l < 8192; l++) if (g_pw_line[l] > g_pw_line[best]) best = l; if (!g_pw_line[best]) break; o += snprintf(b + o, sizeof b - o, " %d x%lld", best, (long long)g_pw_line[best]); g_pw_line[best] = -g_pw_line[best]; }
                for (int l = 0; l < 8192; l++) g_pw_line[l] = 0; printf("%s%c", b, 10); }
            if (g_ubo_trim > 0) printf("nvn_vk_ubo: frames %lld..%lld: uniform ranges trimmed to what the stage reads: %.0f per frame, %.2f MB per frame not copied; stages so far %lld (%lld from module time, %lld file scans; %.0f ms)%c", (long long)frame - 300, (long long)frame, g_ubo_trim_n / 300.0, (double)g_ubo_trim_saved / 300.0 / 1048576.0, (long long)g_cbn_scans, (long long)g_cbn_cached, (long long)g_cbn_fallback, (double)g_cbn_tk * 1000.0 / tkf_uc(), 10);
            g_ubo_trim_n = 0; g_ubo_trim_saved = 0;
            printf("nvn_vk_push: frames %lld..%lld: set-0 writes %.0f per frame; set 0 %.2f ms, set 1 %.2f ms per frame%c", (long long)frame - 300, (long long)frame, g_pd_writes / 300.0, (double)g_pd_tk0 * 1000.0 / tkf_uc() / 300.0, (double)g_pd_tk1 * 1000.0 / tkf_uc() / 300.0, 10);
            g_pd_writes = 0; g_pd_tk0 = g_pd_tk1 = 0;
            if (ov_on()) { char b[900]; int o = snprintf(b, sizeof b, "nvn_vk_overlap: frames %lld..%lld ms/frame (calls/frame, misses):", (long long)frame - 300, (long long)frame); double sum = 0;
                for (int k = 0; k < OVK_N; k++) { double ms = (double)g_ov_tk[k] * 1000.0 / tkf_uc() / 300.0; if (k != OVK_TEX) sum += ms; o += snprintf(b + o, sizeof b - o, " %s %.2f (%.1f, %lld);", g_ov_name[k], ms, g_ov_n[k] / 300.0, (long long)g_ov_miss[k]); g_ov_tk[k] = g_ov_n[k] = 0; }
                printf("%s without textures %.2f%c", b, sum, 10); }
            memset(g_dp, 0, sizeof g_dp); memset(g_rsx, 0, sizeof g_rsx); memset(g_vtc, 0, sizeof g_vtc); { void nvn_front_texprot_report(void); nvn_front_texprot_report(); } g_dp_n = 0;
        }
        RPT_CK(4783);
        if (g_sw_n) {                                /* where the render thread waited for fences (source line of nvn_vk_draw.c) */
            printf("nvn_vk_waits: frames %lld..%lld ms/frame by line:", (long long)frame - 300, (long long)frame);
            for (int i = 0; i < g_sw_n; i++) if (g_sw[i].tk * k >= 0.05) printf(" L%d %.2f (%.1f/frame)", g_sw[i].line, (double)g_sw[i].tk * k, (double)g_sw[i].n / 300.0);
            printf(" | guest-memory commands: %lld synced, %lld without a sync (no compute buffer in range)%c", (long long)g_gcmd_sync, (long long)g_gcmd_skip, 10); g_sw_n = 0;
        }
        RPT_CK(4788);
        if (g_tl_n) {
            double q = 1000.0 / (double)fq.QuadPart / (double)g_tl_n;
            printf("nvn_vk_arena: descriptor arenas: %lld advances, %lld waits for the GPU so far; sets made %lld, reused %lld; cache dropped by image destroys %lld, cache full %lld; texture-set misses: new %lld, collision %lld; buffer sets %lld; dynamic state calls sent %lld, left out (same value) %lld\n", (long long)g_ar_advances, (long long)g_ar_waits, (long long)R.sets, (long long)R.sets_reused, (long long)g_ar_vtdrop, (long long)g_ar_full, (long long)g_tset_miss_kind[0], (long long)g_tset_miss_kind[1], (long long)g_tset_miss_kind[2], (long long)g_dsh_sent, (long long)g_dsh_kept);
            printf("nvn_vk_timeline: frames %lld..%lld, %lld frames with fighters, ms after the start of the batch replay: first submission to the GPU %.2f, last (the frame is complete on the GPU's queue) %.2f, present job begins %.2f | per frame %.2f submissions between passes (SSBU_VK_SPLIT=%d) | the game's fence waits that had to wait: %.2f per frame, %.2f ms each, ending %.2f ms after the batch start\n",
                   (long long)frame - 300, (long long)frame, (long long)g_tl_n, (double)g_tl_sum[0] * q, (double)g_tl_sum[1] * q, (double)g_tl_sum[2] * q, (double)g_splits / (double)g_tl_n, g_split,
                   (double)g_tl_sum[3] / (double)g_tl_n, g_tl_sum[3] ? (double)g_tl_sum[4] * 1000.0 / (double)fq.QuadPart / (double)g_tl_sum[3] : 0.0, g_tl_sum[3] ? (double)g_tl_sum[5] * 1000.0 / (double)fq.QuadPart / (double)g_tl_sum[3] : 0.0);
            memset(g_tl_sum, 0, sizeof g_tl_sum); g_tl_n = 0; g_splits = 0;
        }
        RPT_CK(4795);
        if (g_cb_keep > 0) {
            static LONG64 lh, lf, lfb, ll[5], llb;
            printf("nvn_vk_cbkeep: frames %lld..%lld per frame: %.1f dispatch targets taken from a kept buffer (no copy), %.1f filled from guest memory (%.0f KB), landings: %.2f unused for two batches, %.2f read of an overlapping range, %.2f other extent, %.2f guest-memory command, %.2f the game wrote into the range (%.0f KB copied back; all landings so far %.1f ms of the render thread, the longest %.2f ms; so far %lld through a GPU copy, %lld of them made to finish early, %lld dropped unwritten; %lld ranges read by a draw or dispatch straight from a kept buffer) | kept now %d | write check %s: so far %lld takes of a range that is not write-watched, %lld words the game had changed at a landing (%lld also changed by compute) | SSBU_VK_CBKEEP=%d: trapped accesses so far: %lld reads, %lld writes (%lld of them by the render thread), %lld ranges that could not be protected\n",
                   (long long)frame - 300, (long long)frame, (double)(g_ck_hits - lh) / 300.0, (double)(g_ck_fills - lf) / 300.0, (double)(g_ck_fill_bytes - lfb) / 300.0 / 1024.0, (double)(g_ck_land[0] - ll[0]) / 300.0, (double)(g_ck_land[1] - ll[1]) / 300.0,
                   (double)(g_ck_land[2] - ll[2]) / 300.0, (double)(g_ck_land[3] - ll[3]) / 300.0, (double)(g_ck_land[4] - ll[4]) / 300.0, (double)(g_ck_land_bytes - llb) / 300.0 / 1024.0, (double)g_ck_land_tk * 1000.0 / (double)fq.QuadPart, (double)g_ck_land_max * 1000.0 / (double)fq.QuadPart, (long long)g_ck_async, (long long)g_ck_async_forced, (long long)g_ck_dropped, (long long)g_ck_drawn, g_cb_nkept, g_cb_ww > 0 ? "on" : "off", (long long)g_ck_unwatched, (long long)g_ck_gwords, (long long)g_ck_conflicts,
                   g_cb_keep, (long long)g_cg_reads, (long long)g_cg_writes, (long long)g_cg_render, (long long)g_ck_guard_fail);
            lh = g_ck_hits; lf = g_ck_fills; lfb = g_ck_fill_bytes; memcpy(ll, g_ck_land, sizeof ll); llb = g_ck_land_bytes;
            {   /* V 2026-10-21: landings INSIDE a batch (cb_sync with live buffers) by cause, and ranges put together on the GPU */
                static LONG64 lm[CBW_N], lmb, la, lab;
                LONG64 tot = 0, d[CBW_N];
                for (int w = 0; w < CBW_N; w++) { d[w] = g_ck_mid[w] - lm[w]; tot += d[w]; }
                if (tot || g_ck_asm != la)
                    printf("nvn_vk_cbmid: frames %lld..%lld per frame: %.2f landings of the batch's compute buffers INSIDE the batch (%.0f KB; read of an overlapping range %.2f, offset a descriptor cannot take %.2f, dispatch write over another buffer %.2f, guest-memory command %.2f, texture copy or read-back %.2f, 2048 dispatches %.2f, memory given back %.2f, other %.2f; so far %lld buffers copied by the GPU for them) | %.2f ranges put together on the GPU (%.0f KB) instead (SSBU_VK_CBASM=%d)\n",
                           (long long)frame - 300, (long long)frame, (double)tot / 300.0, (double)(g_ck_mid_bytes - lmb) / 300.0 / 1024.0, (double)d[CBW_READ] / 300.0, (double)d[CBW_ALIGN] / 300.0, (double)d[CBW_WRITE] / 300.0, (double)d[CBW_GCMD] / 300.0,
                           (double)d[CBW_TEX] / 300.0, (double)d[CBW_FULL] / 300.0, (double)d[CBW_RETIRE] / 300.0, (double)d[CBW_OTHER] / 300.0, (long long)g_ck_mid_gpu, (double)(g_ck_asm - la) / 300.0, (double)(g_ck_asm_bytes - lab) / 300.0 / 1024.0, g_cb_asm);
                memcpy(lm, g_ck_mid, sizeof lm); lmb = g_ck_mid_bytes; la = g_ck_asm; lab = g_ck_asm_bytes;
                if (g_mid_reported && g_cur_frame - g_mid_last_frame > 60) {
                    printf("nvn_vk_cbkeep: SLOW PATH ended: the last landing inside a batch was at frame %lld (%lld frames with one since frame %lld)\n", (long long)g_mid_last_frame, (long long)g_mid_run_n, (long long)g_mid_run_start);
                    g_mid_reported = 0;
                }
            }
        }
        RPT_CK(4817);
        {   /* Round 16: the long report every 3000 frames cost the present job 17.5-18.4 ms (runs p16t_bf_g, p16t_zt_g,
             * and the owner's logged sessions: frame 3001 late each time): it now waits for a frame without fighters.
             * SSBU_VK_REPORT_FIGHT=1: at the frame, as before. */
            static int due, infight = -1;
            if (infight < 0) infight = getenv("SSBU_VK_REPORT_FIGHT") && atoi(getenv("SSBU_VK_REPORT_FIGHT"));
            if (frame % 3000 == 0) due = 1;
            if (due && (infight || !g_in_fight)) { m4_report(); due = 0; }
        }
        RPT_CK(4825);
        memcpy(last, g_tm, sizeof last); last_sets = R.sets; last_flush = R.flushes; last_reused = R.sets_reused; last_disp = R.dispatches;
        RPT_CK(4826);
        {   double tot = 0; LARGE_INTEGER fq2; QueryPerformanceFrequency(&fq2); double km = 1000.0 / (double)fq2.QuadPart;
            for (int i = 0; i < rpt_n; i++) tot += rpt_ms[i] * km;
            if (tot > 20) { printf("nvn_vk_rptcost: frame %lld: report block %.1f ms:", (long long)frame, tot);
                for (int i = 0; i < rpt_n; i++) if (rpt_ms[i] * km > 2) printf(" before L%d %.1f", rpt_ln[i], rpt_ms[i] * km);
                printf("%c", 10); }
        }
    }
    if (frame % 600 == 0) { LONG64 v0 = tk(); vmem_report(); LARGE_INTEGER fq3; QueryPerformanceFrequency(&fq3); double vm = (double)(tk() - v0) * 1000.0 / (double)fq3.QuadPart; if (vm > 5) printf("nvn_vk_rptcost: frame %lld: vmem_report %.1f ms%c", (long long)frame, vm, 10); }
    if (frame % 600 == 0)
        printf("nvn_vk: totals at frame %lld: %lld images made (%lld live, %lld views), %lld uploads (%lld MB), %lld shader modules, %lld pipelines, %lld descriptor sets, %lld command buffers, %lld ring wraps, %lld feedback passes, %lld MB device memory\n",
               (long long)frame, (long long)R.images, (long long)R.images_live, (long long)R.views, (long long)R.uploads, (long long)(R.upload_bytes >> 20), (long long)R.modules, (long long)R.pipelines, (long long)R.sets,
               (long long)R.flushes, (long long)R.ring_wraps, (long long)R.feedback, (long long)(g_mem_total >> 20));
    if (frame % 600 == 0 && R.dispatches) {
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        printf("nvn_vk: compute at frame %lld: %lld dispatches, %lld KB copied back to guest memory, draws using a vertex buffer written by compute in the same batch: %lld, copy-backs forced inside a batch: %lld, waits for the GPU before a copy-back: %lld (%.1f ms in all), %lld buffers made; words the guest wrote into a range pending copy-back: %lld (also written by compute: %lld)\n",
               (long long)frame, (long long)R.dispatches, (long long)(R.cb_bytes >> 10), (long long)R.cb_draws, (long long)R.cb_syncs, (long long)R.cb_waits, (double)R.cb_wait_ticks * 1000.0 / (double)fq.QuadPart, (long long)R.cb_made,
               (long long)R.cb_guest_words, (long long)R.cb_conflict_words);
    }
    if (frame % 600 == 0) { printf("nvn_vk: images made per NVN texture format (format:count):"); for (int i = 0; i < 256; i++) if (g_fmt_hist[i]) printf(" 0x%x:%u", i, g_fmt_hist[i]); printf("\n"); }
    if (frame % 600 == 300 && g_oq_on > 0) { printf("nvn_vk_oq: samples-passed: %lld queries, %lld with pixels, %lld reports written, %lld not counted (full), total now %llu\n", (long long)g_oq_nq, (long long)g_oq_nonzero, (long long)g_oq_nrep, (long long)g_oq_overflow, (unsigned long long)g_oq_total); fflush(stdout); }
    if (frame % 120 == 60) rtread_arm();      /* SPLAT_RTREAD=1 (E031 diagnostic) */
    {   /* Splat2nRecomp, SPLAT_PASSLOG_DRAWS=<n>: request the pass log once 120 frames in a row had n draws or more;
         * SPLAT_PASSLOG_QUIT=1 then ends the run 60 frames later (scripted runs) */
        static int n = -2, run, fired, left = -1, delay = -1;      /* SPLAT_PASSLOG_DELAY=<frames> (2026-11-26): after the 120-frame
                                                                  * streak, wait that many frames more, then fire at the next frame with n draws
                                                                  * (lets autopress skip the tutorial's opening cutscene) */
        if (n == -2) { n = getenv("SPLAT_PASSLOG_DRAWS") ? atoi(getenv("SPLAT_PASSLOG_DRAWS")) : -1; delay = getenv("SPLAT_PASSLOG_DELAY") ? atoi(getenv("SPLAT_PASSLOG_DELAY")) : 0; }
        if (n > 0 && !fired) { run = R.frame_draws >= n ? run + 1 : run > 120 ? run + 1 : 0;
            if (run >= 120 + delay && R.frame_draws >= n) { fired = 1; printf("splat_pass: SPLAT_PASSLOG_DRAWS: snapshot requested at render frame %lld (%lld draws)\n", (long long)g_rframe, (long long)R.frame_draws); g_passlog_nodelay = 1; splat_passlog_request(); if (getenv("SPLAT_PASSLOG_QUIT")) left = 60; } }
        if (left > 0 && --left == 0) { printf("splat_pass: SPLAT_PASSLOG_QUIT: ending the run\n"); fflush(stdout); CloseHandle(CreateThread(NULL, 0, passlog_quit, NULL, 0, NULL)); }
        /* SPLAT_QUIT_AT=<render frame> (2026-11-27): end the run at that frame (short character-creation tests) */
        static long long quit_at = -2;
        if (quit_at == -2) quit_at = getenv("SPLAT_QUIT_AT") ? atoll(getenv("SPLAT_QUIT_AT")) : -1;
        {   /* 2026-11-28: SPLAT_INPUT_REPLAY: the run ends 60 frames after the recording is played out (perf replays) */
            int hid_input_replay_done(void); static long long done_at;
            int dn = hid_input_replay_done();
            if (!dn) done_at = 0;                                          /* a new segment started: keep going */
            else if (!done_at) done_at = g_rframe + (dn == 1 ? 60 : 900);  /* 2: wait ~15 s for the next scene of the recording */
            if (done_at && g_rframe == done_at && !getenv("SPLAT_REPLAY_KEEP")) { printf("input_replay: recording played out: ending the run at frame %lld%c", (long long)g_rframe, 10); fflush(stdout); CloseHandle(CreateThread(NULL, 0, passlog_quit, NULL, 0, NULL)); }
        }
        if (quit_at > 0 && g_rframe == quit_at) { printf("splat_pass: SPLAT_QUIT_AT: ending the run at frame %lld\n", (long long)g_rframe); fflush(stdout); CloseHandle(CreateThread(NULL, 0, passlog_quit, NULL, 0, NULL)); }
    }
    if (splat_passlog_on()) { printf("splat_pass: frame %lld done: %lld draws; finalized targets so far: %lld kept, %lld replaced by the live texture over their memory, %lld left out; ApplyDeferredFinalizes %lld, idle drops %lld / skipped %lld; images shared %lld\n", (long long)g_rframe, (long long)R.frame_draws, (long long)g_tgt_kept, (long long)g_tgt_alias, (long long)g_tgt_lost, nvn_front_apply_deferred_count(), (long long)g_idle_drops, (long long)g_idle_skips, (long long)g_vsh_shared); fflush(stdout); }
    R.frame_draws = R.frame_skipped = R.frame_clears = 0; g_rframe++;
    {   /* TEST aid: SPLAT_RENDERDOC_AT=<frame> (with SPLAT_RENDERDOC=1) captures that frame to logs/rdoc, for unattended runs */
        static long long rd_at = -2;
        if (rd_at == -2) rd_at = getenv("SPLAT_RENDERDOC_AT") ? atoll(getenv("SPLAT_RENDERDOC_AT")) : -1;
        if (rd_at > 0 && g_rframe == rd_at) rdoc_capture(1);
        static long long tc_at = -2;      /* texture safety net: SPLAT_TEXCMP_AT=<frame> (tex_cmp_all) */
        if (tc_at == -2) tc_at = getenv("SPLAT_TEXCMP_AT") ? atoll(getenv("SPLAT_TEXCMP_AT")) : -1;
        if (tc_at > 0 && (g_rframe == tc_at || g_rframe == tc_at + 300)) tex_cmp_all();      /* twice, 5 s apart: sorts timing from real */
        if (g_tt_n && g_rframe < 600) tt_watch_frame();
        { static long long pb_at = -2; if (pb_at == -2) pb_at = getenv("SPLAT_PBIN_BENCH") ? (getenv("SPLAT_PBIN_BENCH_AT") ? atoll(getenv("SPLAT_PBIN_BENCH_AT")) : 900) : -1;
          if (pb_at > 0 && g_rframe == pb_at) pbin_bench(atoi(getenv("SPLAT_PBIN_BENCH"))); }
        { static long long au_at = -2; if (au_at == -2) au_at = getenv("SPLAT_STAGE_AUDIT") ? (getenv("SPLAT_STAGE_AUDIT_AT") ? atoll(getenv("SPLAT_STAGE_AUDIT_AT")) : 300) : -1;
          if (au_at > 0 && g_rframe == au_at) { stage_audit(); CloseHandle(CreateThread(NULL, 0, passlog_quit, NULL, 0, NULL)); } }      /* the shader builder audit (nvn_vk_m4.c), then the run ends */
    }
    vk_drop_due();
    {   /* Round 17: a present job that took long, in parts (default: 4 ms and more, at most 400 lines a run;
         * SSBU_VK_PRESENTLOG=<ms>, 0 = off). tp[3] is 0 when no swapchain image could be acquired. */
        static int lim = -1, nl;
        LONG64 t_end = tk();
        if (lim < 0) { const char *e = getenv("SSBU_VK_PRESENTLOG"); lim = e ? atoi(e) : 4; }
        if (lim > 0 && tp[3] && nl < 400) {
            LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
            double k = 1000.0 / (double)fq.QuadPart;
            if ((double)(t_end - t_present) * k >= (double)lim) {
                nl++;
                printf("nvn_vk_presentlong: frame %lld (%s): present job %.2f ms = barrier and first-run hold %.2f + pictures %.2f + the kept present of the frame before (queue-present) %.2f + acquire %.2f + blit recorded %.2f + its submission %.2f + defer or queue-present %.2f + front end frame end (frame marks, hitch table, log flush, list collect) %.2f + our reports and look-ahead %.2f\n",
                       (long long)frame, g_in_fight ? "fight" : "no fight", (double)(t_end - t_present) * k, (double)(tp[0] - t_present) * k, (double)(tp[1] - tp[0]) * k, (double)(tp[2] - tp[1]) * k,
                       (double)(tp[7] - tp[2]) * k, (double)(tp[3] - tp[7]) * k, (double)(tp[4] - tp[3]) * k, (double)(tp[5] - tp[4]) * k, (double)(tp[6] - tp[5]) * k, (double)(t_end - tp[6]) * k);
            }
        }
    }
}
/* L1 round 2 (pipe, test): save the picture of a window texture without presenting it (SSBU_SHOT_FIGHT with SSBU_L1_PIPE) */
void nvn_vk_shot_job(void *arg) {
    PresentJob *j = arg;
    Tex *t = j->win && j->index >= 0 && j->index < j->win->count ? j->win->tex[j->index] : NULL;
    VTex *vt = t && !t->dead ? t->vk : NULL;
    if (j->shot_fight && vt) { char path[300]; const char *dir = getenv("SSBU_SHOT_DIR"); snprintf(path, sizeof path, "%s%sfight_%05d.bmp", dir ? dir : "", dir ? "/" : "", j->shot_fight); save_bmp_vk(path, vt); printf("shot: fight frame %d saved from window texture %d (pipe, not presented again)%c", j->shot_fight, j->index, 10); }
}
const RBackend rb_vk = {"vk", vk_submit, vk_submit_async, vk_present, vk_present_movie, vk_fence, vk_sync_wait, vk_server_wait, vk_sync_drop, vk_flush, vk_finish, vk_write_texels, vk_read_texels, vk_housekeeping,
                        vk_reset_status, vk_no_grid, vk_idle};

/* ---------------------------------------------------------------- start and end */
static VTex *dummy_image(VkImageType type, uint32_t layers, VkFlags flags) {
    VTex *vt = calloc(1, sizeof *vt);
    VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkMemoryRequirements rq;
    VkClearColorValue z;
    VkImageSubresourceRange sr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS};
    vt->magic = 0x56544558; vt->fmt = VK_FORMAT_R8G8B8A8_UNORM; vt->aspect = VK_IMAGE_ASPECT_COLOR_BIT; vt->w = vt->h = vt->d = 1; vt->levels = 1; vt->layers = (int)layers; vt->samples = 1;
    ci.imageType = type; ci.format = vt->fmt; ci.extent.width = ci.extent.height = ci.extent.depth = 1; ci.mipLevels = 1; ci.arrayLayers = layers; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; ci.flags = flags;
    VKC(vkCreateImage(V.device, &ci, NULL, &vt->img));
    vkGetImageMemoryRequirements(V.device, vt->img, &rq);
    vt->mem = vmem_alloc(rq, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VKC(vkBindImageMemory(V.device, vt->img, vt->mem.mem, vt->mem.off));
    vt_layout(vt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&z, 0, sizeof z);
    vkCmdClearColorImage(R.cmd, vt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &sr);
    vt_layout(vt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VTL_LOCK(); vt->next = g_vtex_all; if (g_vtex_all) g_vtex_all->prev = vt; g_vtex_all = vt; VTL_UNLOCK();
    return vt;
}
static VkImageView dummy_view(VTex *vt, VkImageViewType type, uint32_t layers) {
    VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VView *n = calloc(1, sizeof *n);
    ci.image = vt->img; ci.viewType = type; ci.format = vt->fmt; ci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; ci.subresourceRange.levelCount = 1; ci.subresourceRange.layerCount = layers;
    VKC(vkCreateImageView(V.device, &ci, NULL, &n->view));
    n->vtype = 100 + (int)type; n->next = vt->views; vt->views = n;
    return n->view;
}
/* ---------------------------------------------------------------- M4: pipelines made before they are needed (design section 5, step 1)
 * At start the worker threads read ..\cache\vk\pipes.bin and make every pipeline listed there (stages from their records and
 * SPIR-V files, pipelines through the driver's pipeline cache kept in ..\cache\vk\pipelines_<gpu>.bin). The render thread
 * waits for them before it replays its first batch, so the tables are never shared with a running worker. */
#if 0   /* SUPERSEDED by nvn_vk_m4.c (session 3's start-up workers) */
static HANDLE g_pw_thread[16];
static int g_pw_nthread, g_pw_n, g_pw_waited;
static PipeRec *g_pw_rec;
static volatile LONG g_pw_next;
static LONG64 g_pw_t0, g_pw_t1;
static char g_pcache_path[160];
static VStage *pw_stage(int s, uint64_t h) {      /* g_sh_lock held */
    for (VStage *v = g_vstage[h & 4095]; v; v = v->next) if (v->h == h && v->stage == s) return v;
    VStage *v = vstage_from_rec(s, h);
    if (v) InterlockedIncrement64(&g_pw_stages);
    return v;
}
static DWORD WINAPI pw_main(void *arg) {
    (void)arg;
    for (;;) {
        LONG i = InterlockedIncrement(&g_pw_next) - 1;
        if (i >= g_pw_n) break;
        PipeRec *r = &g_pw_rec[i];
        EnterCriticalSection(&g_sh_lock);
        VStage *vs = pw_stage(r->compute ? 5 : 0, r->vs_h), *fs = r->fs_h ? pw_stage(1, r->fs_h) : NULL;
        LeaveCriticalSection(&g_sh_lock);
        if (!vs || (r->fs_h && !fs)) { InterlockedIncrement64(&g_pw_failed); continue; }      /* a stage record or SPIR-V file is gone: made at the draw as on a first run */
        if (r->compute) { compute_pipe_make(vs); InterlockedIncrement64(&g_pw_pipes); continue; }
        double ms;
        r->k.vs = vs->id; r->k.fs = fs ? fs->id : 0;
        Pipe *p = pipe_make(&r->k, vs, fs, &ms);
        uint64_t h = fnv(0xcbf29ce484222325ULL, &r->k, sizeof r->k);
        EnterCriticalSection(&g_sh_lock);
        p->next = g_pipes[h & 1023]; g_pipes[h & 1023] = p;
        LeaveCriticalSection(&g_sh_lock);
        InterlockedIncrement64(&g_pw_pipes);
    }
    InterlockedExchange64(&g_pw_t1, tk());
    return 0;
}
static int piperec_cmp(const void *a, const void *b) { return memcmp(a, b, sizeof(PipeRec)); }
static void prewarm_start(void) {
    InitializeCriticalSection(&g_sh_lock);
    {   /* the driver's pipeline cache, ours on disk: keyed by GPU and driver version (the driver checks its own header too) */
        VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        void *data = NULL;
        snprintf(g_pcache_path, sizeof g_pcache_path, "%s/pipelines_%04x_%04x_%08x.bin", vkc_dir(),      /* 2026-12-22: with the records (SSBU_VK_CACHE), not always cache/vk */ (unsigned)V.props.vendorID, (unsigned)V.props.deviceID, (unsigned)V.props.driverVersion);
        FILE *fp = fopen(g_pcache_path, "rb");
        if (fp) { fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET); if (n > 0 && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, fp) == (size_t)n) { ci.initialDataSize = (size_t)n; ci.pInitialData = data; } fclose(fp); }
        if (vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache) != VK_SUCCESS) { ci.initialDataSize = 0; ci.pInitialData = NULL; VKC(vkCreatePipelineCache(V.device, &ci, NULL, &g_pcache)); }
        printf("nvn_vk: pipeline cache %s: %llu KB read\n", g_pcache_path, (unsigned long long)(ci.initialDataSize >> 10));
        free(data);
    }
    if (getenv("SSBU_VK_PREWARM") && !atoi(getenv("SSBU_VK_PREWARM"))) { printf("nvn_vk: SSBU_VK_PREWARM=0: no pipeline is made ahead\n"); return; }
    FILE *fp = fopen(vkc_file("pipes.bin"), "rb");
    if (!fp) { printf("nvn_vk: no ../cache/vk/pipes.bin: a first run on this PC, every pipeline is made at the draw that first needs it\n"); return; }
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    g_pw_rec = malloc((size_t)n + 1);
    g_pw_n = (int)(fread(g_pw_rec, sizeof(PipeRec), (size_t)n / sizeof(PipeRec), fp));
    fclose(fp);
    int kept = 0;
    qsort(g_pw_rec, (size_t)g_pw_n, sizeof(PipeRec), piperec_cmp);
    for (int i = 0; i < g_pw_n; i++) if (g_pw_rec[i].magic == PIPEREC_MAGIC && (!kept || memcmp(&g_pw_rec[kept - 1], &g_pw_rec[i], sizeof(PipeRec)))) g_pw_rec[kept++] = g_pw_rec[i];
    g_pw_n = kept;
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_pw_nthread = (int)si.dwNumberOfProcessors - 2;
    if (g_pw_nthread < 1) g_pw_nthread = 1;
    if (g_pw_nthread > 16) g_pw_nthread = 16;
    if (getenv("SSBU_VK_WORKERS") && atoi(getenv("SSBU_VK_WORKERS")) > 0 && atoi(getenv("SSBU_VK_WORKERS")) <= 16) g_pw_nthread = atoi(getenv("SSBU_VK_WORKERS"));
    g_pw_t0 = tk();
    for (int i = 0; i < g_pw_nthread; i++) g_pw_thread[i] = CreateThread(NULL, 0, pw_main, NULL, 0, NULL);
    printf("nvn_vk: %d pipelines listed in ../cache/vk/pipes.bin: %d worker threads make them now\n", g_pw_n, g_pw_nthread);
}
static void prewarm_wait(void) {                   /* render thread, before its first batch */
    if (g_pw_waited) return;
    g_pw_waited = 1;
    if (!g_pw_nthread) return;
    LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
    LONG64 t0 = tk();
    WaitForMultipleObjects((DWORD)g_pw_nthread, g_pw_thread, TRUE, INFINITE);
    for (int i = 0; i < g_pw_nthread; i++) CloseHandle(g_pw_thread[i]);
    printf("nvn_vk: pipelines made ahead: %lld of %d listed (%lld stages from their records, %lld entries without their stage files) in %.0f ms on %d threads; the first batch waited %.0f ms for them\n",
           (long long)g_pw_pipes, g_pw_n, (long long)g_pw_stages, (long long)g_pw_failed, (double)(g_pw_t1 - g_pw_t0) * 1000.0 / (double)fq.QuadPart, g_pw_nthread, (double)(tk() - t0) * 1000.0 / (double)fq.QuadPart);
    fflush(stdout);
    free(g_pw_rec); g_pw_rec = NULL;
}
static void pcache_save(void) {
    size_t n = 0;
    if (!g_pcache || vkGetPipelineCacheData(V.device, g_pcache, &n, NULL) != VK_SUCCESS || !n) return;
    void *data = malloc(n);
    if (data && vkGetPipelineCacheData(V.device, g_pcache, &n, data) == VK_SUCCESS) {
        char tmp[176];
        snprintf(tmp, sizeof tmp, "%s.tmp", g_pcache_path);
        FILE *fp = fopen(tmp, "wb");
        if (fp) { fwrite(data, 1, n, fp); fclose(fp); MoveFileExA(tmp, g_pcache_path, MOVEFILE_REPLACE_EXISTING); printf("nvn_vk: pipeline cache saved: %llu KB\n", (unsigned long long)(n >> 10)); }
    }
    free(data);
}
#endif
#include "nvn_vk_wd.c"                             /* session 12: the freeze watchdog (wd_start / wd_stop) */
static void vkd_init(void) {
#define X(n) n = (PFN_##n)vkGetDeviceProcAddr(V.device, #n); if (!n) vkd_fail("the device has no " #n);
    VKD(X)
#undef X
    vkCmdSetVertexInputEXT = (PFN_vkCmdSetVertexInputEXT)vkGetDeviceProcAddr(V.device, "vkCmdSetVertexInputEXT");
    vkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)vkGetDeviceProcAddr(V.device, "vkCmdBindVertexBuffers2");
    if (!D.has_vids && !vkCmdBindVertexBuffers2) vkd_fail("the device has neither VK_EXT_vertex_input_dynamic_state nor vkCmdBindVertexBuffers2");
    if (D.has_push) { vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(V.device, "vkCmdPushDescriptorSetKHR"); if (!vkCmdPushDescriptorSetKHR) D.has_push = 0; }
    if (D.has_fault) { vkGetDeviceFaultInfoEXT = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(V.device, "vkGetDeviceFaultInfoEXT"); D.has_fault = vkGetDeviceFaultInfoEXT != NULL; }
    if (D.has_ckpt) {
        vkCmdSetCheckpointNV = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr(V.device, "vkCmdSetCheckpointNV"); vkGetQueueCheckpointDataNV = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(V.device, "vkGetQueueCheckpointDataNV");
        D.has_ckpt = vkCmdSetCheckpointNV && vkGetQueueCheckpointDataNV;
    }
    printf("nvn_vk: device loss report: fault information %s, a marker before most commands %s\n", D.has_fault ? "yes (VK_EXT_device_fault)" : "no", D.has_ckpt ? "YES (SSBU_VK_CHECKPOINTS=1)" : "no (SSBU_VK_CHECKPOINTS=1)");
    if (D.has_eds3) {
#define X3(n) n = (PFN_##n)vkGetDeviceProcAddr(V.device, #n); if (!n) vkd_fail("the device has VK_EXT_extended_dynamic_state3 but no " #n);
        X3(vkCmdSetColorBlendEnableEXT) X3(vkCmdSetColorBlendEquationEXT) X3(vkCmdSetColorWriteMaskEXT) X3(vkCmdSetPolygonModeEXT) X3(vkCmdSetAlphaToCoverageEnableEXT) X3(vkCmdSetSampleMaskEXT)
        if (D.f2.features.depthClamp) { X3(vkCmdSetDepthClampEnableEXT) }
#undef X3
    }
    printf("nvn_vk: descriptors: buffers (set 0) %s, textures (set 1) one set per distinct binding list per command buffer\n", D.has_push ? "pushed (VK_KHR_push_descriptor)" : "one allocated set per draw");
    vkGetPhysicalDeviceMemoryProperties(V.gpu, &D.mp);
    for (int i = 0; i < NSLOT; i++) {
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        ai.commandPool = V.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
        VKC(vkAllocateCommandBuffers(V.device, &ai, &R.slot[i].cmd));
        VKC(vkCreateFence(V.device, &fi, NULL, &R.slot[i].fence));
    }
    R.ring_size = 256ull << 20;
    R.ring = vbuf_new(R.ring_size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &R.ring_mem);      /* TRANSFER_DST: cb_assemble */
    R.zero = vbuf_new(65536 + 64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &R.zero_mem);
    memset(R.zero_mem.map, 0, 65536 + 64);
    { float f1 = 1.0f; uint32_t i1 = 1; memcpy((uint8_t *)R.zero_mem.map + 65536 + 12, &f1, 4); memcpy((uint8_t *)R.zero_mem.map + 65536 + 28, &i1, 4); }
    R.gen = 1; RN.point_size = 1.0f; RN.line_width = 1.0f; RN.drange[1] = 1.0f; RN.sample_mask = 0xffffffffu; RN.chanmask = 0xffffffffu; RN.logic = 3; RN.poly[2] = 2; RN.poly[1] = 1;
    RN.svmask[0] = RN.svmask[1] = RN.swmask[0] = RN.swmask[1] = 0xff; RN.ds = 0x10 * 2;
    for (int i = 0; i < 8; i++) { RN.blend[i][0] = 2; RN.blend[i][1] = 1; RN.blend[i][2] = 2; RN.blend[i][3] = 1; RN.blend[i][4] = 1; RN.blend[i][5] = 1; }
    if ((nvn_front_clip_modes() & 0xff) != 1) nvn_vk_missing("a window origin other than upper left (nvnDeviceSetWindowOriginMode)");      /* Splat2nRecomp: depth mode 0 (-w..w) is done in the vertex stage (mx_translate depth_minus_w) */
    cmd_begin();
    g_dummy.d2 = dummy_image(VK_IMAGE_TYPE_2D, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT); g_dummy.d1 = dummy_image(VK_IMAGE_TYPE_1D, 1, 0); g_dummy.d3 = dummy_image(VK_IMAGE_TYPE_3D, 1, 0);
    g_dummy.v[DIM_1D] = dummy_view(g_dummy.d1, VK_IMAGE_VIEW_TYPE_1D, 1); g_dummy.v[DIM_1DA] = dummy_view(g_dummy.d1, VK_IMAGE_VIEW_TYPE_1D_ARRAY, 1);
    g_dummy.v[DIM_2D] = dummy_view(g_dummy.d2, VK_IMAGE_VIEW_TYPE_2D, 1); g_dummy.v[DIM_2DA] = dummy_view(g_dummy.d2, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1);
    g_dummy.v[DIM_CUBE] = dummy_view(g_dummy.d2, VK_IMAGE_VIEW_TYPE_CUBE, 6); g_dummy.v[DIM_CUBEA] = D.f2.features.imageCubeArray ? dummy_view(g_dummy.d2, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 6) : g_dummy.v[DIM_CUBE];
    g_dummy.v[DIM_3D] = dummy_view(g_dummy.d3, VK_IMAGE_VIEW_TYPE_3D, 1);
    {   /* a texture bound without a sampler: the texture's own OpenGL parameters (nearest, nearest mip, repeat) */
        VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.maxLod = 1000.0f; ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        VKC(vkCreateSampler(V.device, &ci, NULL, &g_smp_default));
    }
    cmd_wait_all();
    CreateDirectoryA("cache", NULL); CreateDirectoryA("cache/vk", NULL);
#ifndef __APPLE__
    if (!D.has_vids) nvk_vl_load();                /* V_novids: the layout numbers of pipes_novi.bin, before the prewarm reads it */
#endif
    prewarm_start();
    /* PR #33, SSBU_VK_PREWARM_BENCH=1 (a measurement, tests\prewarm_bench.py): the prewarm of pipes.bin alone, read-only; the
     * process ends here, before the watchdog, the preparation and the game: no cache is written */
    if (getenv("SSBU_VK_PREWARM_BENCH") && atoi(getenv("SSBU_VK_PREWARM_BENCH"))) {
        prewarm_wait();
        printf("nvn_vk_prewarm_bench: complete; no game started, no cache saved\n");
        fflush(stdout); ExitProcess(0);
    }
    wd_start();
    printf("nvn_vk: drawing part ready: %d command buffers in flight, stream ring %llu MB, %u memory types; debug checks %s\n", NSLOT, (unsigned long long)(R.ring_size >> 20), (unsigned)D.mp.memoryTypeCount, D.debug ? "on" : "off (SSBU_VK_DEBUG=1)");
    if (RS_ON) printf("nvn_vk_scale: internal resolution scale %.3f (%s): screen-class targets are made at %d x %d instead of 1920 x 1080; fragment stages are another translation\n",
                      (double)rs_scale(), getenv("SSBU_VK_SCALE") ? "SSBU_VK_SCALE" : "graphics.ini", (int)(1920.0f * rs_scale() + 0.5f), (int)(1080.0f * rs_scale() + 0.5f));
    if (rs_scale() > 1.0f) {                       /* PR #8 review: above 1.0 the scaled targets take scale^2 times their memory; a failed allocation is fatal */
        VkDeviceSize heap = 0;
        for (uint32_t i = 0; i < D.mp.memoryHeapCount; i++) if ((D.mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && D.mp.memoryHeaps[i].size > heap) heap = D.mp.memoryHeaps[i].size;
        printf("nvn_vk_scale: supersampling (scale above 1.0, at most %.1f): the screen-class targets take %.1f times their memory at 1.0 (the device's largest local heap: %llu MB; what they took is printed at exit); a GPU with little memory may stop at an allocation\n",
               (double)RS_MAX, (double)(rs_scale() * rs_scale()), (unsigned long long)(heap >> 20));
    }
    fflush(stdout);
}
static int frstat_cmp(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
/* Session 9: battle frames only (dispatches and more than 120 draws: the fight and the result screen's fighters); the first 30 are left out (their buffers were recorded
 * while the stage was still being set up). GPU ms = sum of the spans of the frame's command buffers (SSBU_VK_GPUTIME=1). */
static void frstat_report(void) {
    static float g[FRSTAT_N], w[FRSTAT_N];
    int n = 0, seen = 0, slow = 0;
    double wsum = 0, gsum = 0;
    for (int f = 0; f < FRSTAT_N; f++) {
        if (!g_fr_fight[f] || seen++ < 30) continue;
        g[n] = g_fr_gpu[f]; w[n] = g_fr_wall[f]; wsum += w[n]; gsum += g[n]; if (w[n] > 33.4f) slow++; n++;
    }
    if (n < 100) return;
    qsort(g, (size_t)n, sizeof g[0], frstat_cmp); qsort(w, (size_t)n, sizeof w[0], frstat_cmp);
    printf("nvn_vk_gpu_fight: %d battle frames: GPU ms per frame median %.2f, p99 %.2f, max %.2f, mean %.2f%s | time between presents: median %.2f ms, p99 %.2f, max %.2f, %d frames over 33.4 ms | %.1f frames per second over the battle\n",
           n, (double)g[n / 2], (double)g[n * 99 / 100], (double)g[n - 1], gsum / n, g_ts_on > 0 ? "" : " (SSBU_VK_GPUTIME not set: no GPU times)",
           (double)w[n / 2], (double)w[n * 99 / 100], (double)w[n - 1], slow, wsum > 0 ? 1000.0 * n / wsum : 0.0);
    {   LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        printf("nvn_vk_first: %lld battle frames, %lld of them over 20 ms between presents | frames in which a pipeline was drawn for the first time: %lld (%lld pipelines: %lld linked at the draw from ready stage libraries, %lld compiled or waited for, %lld in a pass signature never seen; %.2f ms in all making them) | of those frames over 20 ms: %lld (%lld of them also made or read a texture at its use)\n",
               (long long)g_fu_fight_frames, (long long)g_fu_fight_slow, (long long)g_fu_frames, (long long)g_fu_total, (long long)g_fu_linked, (long long)g_fu_made, (long long)g_fu_newsig, (double)g_fu_tk * 1000.0 / (double)fq.QuadPart, (long long)g_fu_slow, (long long)g_fu_slow_tex);
    }
    if (g_pt_on > 0 && g_pt_frames) {             /* SSBU_VK_PASSTIME */
        double tot = 0;
        for (int k = 0; k < g_pt_nkind; k++) tot += g_pt_ns[k];
        printf("nvn_vk_pass: %lld frames with fighters, %.2f ms of GPU time per frame in marked segments; per kind (in the order of first use):\n", (long long)g_pt_frames, tot / 1e6 / (double)g_pt_frames);
        for (int k = 0; k < g_pt_nkind; k++) {
            PtKind *q = &g_pt_kind[k];
            char name[160];
            if (q->what == 1) snprintf(name, sizeof name, "compute dispatches");
            else if (q->what == 2) snprintf(name, sizeof name, "present blit to the window %dx%d (and what follows it)", q->w, q->h);
            else snprintf(name, sizeof name, "pass %dx%d, %d colour (format 0x%x)%s%s", q->w, q->h, q->ncol, q->cf, q->depth ? " + depth" : "", q->win ? ", WINDOW TEXTURE" : "");
            printf("nvn_vk_pass:   %6.3f ms per frame (%4.1f %%), %5.1f segments and %6.1f draws per frame: %s\n", g_pt_ns[k] / 1e6 / (double)g_pt_frames, tot > 0 ? 100.0 * g_pt_ns[k] / tot : 0.0, (double)g_pt_cnt[k] / (double)g_pt_frames, (double)g_pt_draws[k] / (double)g_pt_frames, name);
        }
    }
}
static void vkd_shutdown(void) {
    wd_stop();
    if (!R.ring) return;
    {   LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        double k = 1000.0 / (double)fq.QuadPart;
        printf("nvn_vk_tex: textures made ahead of their first use: %lld (%.0f MB, %.0f ms in all, at most %.1f ms after one present); made or read at their use: %lld times, %.0f ms (of them in fight frames: %lld, %.0f ms)\n",
               (long long)g_ta_n, (double)g_ta_bytes / 1048576.0, (double)g_ta_tk * k, (double)g_ta_max_tk * k, (long long)g_late_n, (double)g_late_tk * k, (long long)g_late_fight_n, (double)g_late_fight_tk * k);
    }
    frstat_report();
    if (RS_ON && rs_ui_native()) printf("nvn_vk_scale: SSBU_VK_UI_NATIVE=1: the window's textures are kept at the game's size; passes with such a colour target and a SCALED depth target (drawn without depth): %lld\n", (long long)g_rs_mixed);
    if (RS_ON) printf("nvn_vk_scale: resolution scale %.3f: %lld images made scaled, %lld fragment stages translated in this run for it (%lld of them read the pixel position, %lld fetch texels by integer position), %lld uploads into and %lld read-backs from a scaled image, %lld copies / blits touching one\n",
                      (double)rs_scale(), (long long)g_rs_images, (long long)g_rs_stages, (long long)g_rs_fcs, (long long)g_rs_tf, (long long)g_rs_up, (long long)g_rs_down, (long long)g_rs_blits);
    if (RS_ON) printf("nvn_vk_scale: the scaled images made took %.0f MB of device memory in all\n", (double)g_rs_bytes / 1048576.0);      /* PR #8 review */
    if (RS_ON && rs_scale() > 1.0f) printf("nvn_vk_scale: supersampling: %lld 2:1 reduction steps at the present (rs_reduce, PR #8), %lld presents without them (format cannot be blitted linearly)\n", (long long)g_rs_reduce_steps, (long long)g_rs_reduce_skipped);
    m4_stop();
    pcache_save();
    if (g_pcache) { vkDestroyPipelineCache(V.device, g_pcache, NULL); g_pcache = NULL; }
    for (int i = 0; i < NSLOT; i++) slot_wait(&R.slot[i]);
    R.done = ~0ull; garbage_collect();
    while (g_vtex_all) { VTex *vt = g_vtex_all; if (vt->t) vt->t->vk = NULL; vt_destroy(vt); }
    for (unsigned i = 0; i < PIPE_BUCKETS; i++) for (Pipe *p = g_pipes[i], *n; p; p = n) { n = p->next; vkDestroyPipeline(V.device, p->p, NULL); if (p->p_fast) vkDestroyPipeline(V.device, p->p_fast, NULL); if (!p->libbed) { vkDestroyPipelineLayout(V.device, p->layout, NULL); vkDestroyDescriptorSetLayout(V.device, p->dl[0], NULL); vkDestroyDescriptorSetLayout(V.device, p->dl[1], NULL); } free(p); }
    gpl_destroy();
    for (int i = 0; i < 8; i++) for (int k = 0; k < 2; k++) if (g_sem[i][k]) { vkDestroySemaphore(V.device, g_sem[i][k], NULL); g_sem[i][k] = NULL; }
    for (int i = 0; i < 16; i++) if (g_sem_img[i]) { vkDestroySemaphore(V.device, g_sem_img[i], NULL); g_sem_img[i] = NULL; }
    fl_shutdown();
    if (g_ovl.made) { vkDestroyImage(V.device, g_ovl.img, NULL); g_ovl.made = 0; }      /* the progress bar's image; its memory goes with the blocks */
    for (int i = 0; i < 256; i++) if (g_cb[i].buf) { vkDestroyBuffer(V.device, g_cb[i].buf, NULL); g_cb[i].buf = NULL; g_cb[i].state = 0; }
    g_cb_live = g_cb_pending = g_ncdisp = 0;
    for (int i = 0; i < 4096; i++) for (VStage *v = g_vstage[i], *n; v; v = n) {
        n = v->next;
        if (v->cp) { vkDestroyPipeline(V.device, v->cp, NULL); vkDestroyPipelineLayout(V.device, v->cl, NULL); vkDestroyDescriptorSetLayout(V.device, v->cdl[0], NULL); vkDestroyDescriptorSetLayout(V.device, v->cdl[1], NULL); }
        if (v->mod) vkDestroyShaderModule(V.device, v->mod, NULL);
        free(v);
    }
    for (int i = 0; i < g_nsmp; i++) vkDestroySampler(V.device, g_smp[i].s, NULL);
    vkDestroySampler(V.device, g_smp_default, NULL);
    if (g_ts_pool) { vkDestroyQueryPool(V.device, g_ts_pool, NULL); g_ts_pool = NULL; g_ts_on = 0; }
    for (int i = 0; i < NARENA; i++) for (int k = 0; k < g_ar[i].npool; k++) vkDestroyDescriptorPool(V.device, g_ar[i].pool[k], NULL);
    for (int i = 0; i < NSLOT; i++) { for (int k = 0; k < R.slot[i].npool; k++) vkDestroyDescriptorPool(V.device, R.slot[i].pool[k], NULL); vkDestroyFence(V.device, R.slot[i].fence, NULL); }
    vkDestroyBuffer(V.device, R.ring, NULL); vkDestroyBuffer(V.device, R.zero, NULL);
    for (int b = 0; b < g_nblk; b++) if (g_blk[b]) { vkFreeMemory(V.device, g_blk[b]->mem, NULL); free(g_blk[b]); g_blk[b] = NULL; }
    R.ring = NULL;
    printf("nvn_vk: %lld uploads left out (all-zero memory over a freshly cleared image, %.1f MB; SPLAT_ZERO_SKIP=0 = off)\n", (long long)g_zero_skip_n, g_zero_skip_bytes / 1048576.0);
    printf("nvn_vk: drawing part shut down: %lld images, %lld pipelines, %lld shader modules, %d samplers destroyed; %lld bytes of block space lost to fragmentation records\n", (long long)R.images, (long long)R.pipelines, (long long)R.modules, g_nsmp, (long long)g_mem_leak);
}

/* 2026-12-15 (user: "extend the game's own loading screen to cover shader loading and other work"): the work the render
 * side still has queued that a game could wait for while ITS loading screen stays up. Game-agnostic: the game decides
 * where it waits (Splatoon 2: games/splat2/load_hold.c, the scene loader's "close the loading screen" call).
 * Returns the number of pending items; tex / jobs (if not NULL) get the split: textures the ahead-of-use list still holds
 * (made during loading frames, tex_ahead) and stage / pipeline jobs the shader workers still have (handed over by the
 * game, not done). Read from any thread (counters only). */
void nvn_vk_load_hold(int on) { InterlockedExchange(&g_load_hold, on ? 1 : 0); }      /* the game's loading screen is held: tex_ahead takes everything, 25 ms a frame */
long long nvn_vk_load_taken(void) { return (long long)(g_ta_n + g_bh_made); }      /* textures tex_ahead has made so far (progress of a hold) */
int nvn_vk_load_work(int *tex, int *jobs) {
    int t = (g_ta_ready > 0 ? g_ta_ready : 0) + g_bh_pending;      /* only what tex_ahead will take (not kinds it keeps for later rules) + big blocks still to reserve */
    LONG64 j = (g_jq_queued - g_jq_done) + (g_bq_queued - g_bq_done);
    if (j < 0) j = 0;
    if (tex) *tex = t;
    if (jobs) *jobs = (int)j;
    return t + (int)j;
}
