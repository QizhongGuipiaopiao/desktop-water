// DesktopWater - pure particle fluid (SPH) on Vulkan, Blender-style
// particle->surface reconstruction via metaball density field iso-surface.
//   compute: spatial hash grid -> SPH density -> pressure/viscosity/integrate
//   graphics: gaussian splats into R32F field -> iso-surface water shading
// Mouse interaction via global cursor polling (no hooks, no input stealing).
// Overlay window: layered + click-through + no-activate -> never interferes
// with normal desktop applications.
//
// Exit: tray icon right-click -> Exit, or global hotkey Ctrl+Shift+Q.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <wbemidl.h>
#include <comdef.h>
#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
using std::min;
using std::max;
#include <gdiplus.h>
#include <dwmapi.h>
#include <vulkan/vulkan.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "model.h"
#include "objects.h"

#pragma comment(lib, "vulkan-1.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "dwmapi.lib")

#define IDI_APP 1   // application icon resource (src/app.rc)
static const wchar_t* kClassName = L"DesktopWaterOverlay";
static const UINT WM_TRAYICON = WM_APP + 1;
static const int   kMaxParticles = 1004096;  // 100w active + parked reserve
static const int   kMaxBubbles = 2048;
static const int   kMaxResidue = 1024;  // rain-on-glass droplets + wet trails
static const int   kCellK = 24;          // fixed cell list capacity
static const float kH = 10.0f;           // SPH kernel radius (px)
static const int   kSubsteps = 5;

static HWND  g_hwnd = nullptr;
static bool  g_running = true;
static int   g_screenW = 0, g_screenH = 0;
static float g_targetH = 64.0f;          // settled water level = taskbar top
static int   g_activeN = 0;              // particle count for target volume
static int   g_gridW = 0, g_gridH = 0;
static int   g_fieldW = 0, g_fieldH = 0;
static volatile LONG readyStage = 0;
static volatile LONG stageSeq = 0;
static volatile float g_heat = 0.0f;        // 0..1 smoothed CPU heat
static float g_heatOverride = -1.0f;        // WATER_HEAT env for testing

// user-tunable water parameters (left control panel)
struct UserParams {
    float visc = 0.30f;                 // XSPH viscosity 0..0.9
    float alpha = 0.93f;                // opacity 0.5..1
    float refr = 1.0f;                  // refraction strength 0..2
    float refl = 1.0f;                  // fresnel reflection 0..1.5
    float bubMul = 1.0f;                // bubble nucleation multiplier 0..2
    float heatSet = 0.0f;               // manual heat when not following CPU
    bool  followCPU = true;
    float tint[3] = { 1.0f, 1.0f, 1.0f };
};
static UserParams g_user;
static HWND g_panel = nullptr;
static bool g_panelOpen = true;
static bool g_panelFlow = true;           // stream pouring from the panel bottom
static bool g_toolFlow = true;            // stream pouring from the toolbox bottom
static float g_panelFlowAcc = 0, g_toolFlowAcc = 0;
static uint32_t g_flowSeed = 0x9E3779B9u;   // rng for random drip spots along window bottoms
struct ResidueDrop {
    float x, y, r, age, ttl;
    float type;        // 0 = glass drop, 1 = wet trail
    float vy;          // slide speed (px/s), 0 = clinging
    float wait;        // countdown until it may break loose again
    float trailAcc;    // distance accumulator for trail dots
};
static ResidueDrop g_residue[kMaxResidue];
static int g_residueN = 0;
static float g_panelResAcc = 0, g_toolResAcc = 0;
static int  g_panelW = 272, g_panelH = 530;
static const int kPanelH0 = 530;          // panel height without a model
static const int kPanelH1 = 664;          // panel height with the model section
static float g_ps = 1.0f;                 // panel ui scale = dpi/96
static float g_slider[9] = { 33, 86, 50, 67, 50, 0, 24, 35, 0 };
static int  g_hover = -1, g_drag = -1;    // hit ids: 0-5 water slider,6 switch,7 color,8 collapse,
                                          // 9 close,10 pill,11 dropzone,12/13 model slider,14 redrop,15 clear,
                                          // 16 particle-cap slider,17 panel flow switch
static ULONG_PTR g_gdip = 0;
static Model g_model;
static Body  g_body;
static std::wstring g_modelMsg;
static void TogglePanel();
static void SpawnModelBody();
static HWND g_tool = nullptr;
static bool g_toolOpen = true;
static int  g_toolW = 252, g_toolH = 492;
static float g_tslider[6] = { 50, 50, 50, 35, 0, 25 };
static int  g_thover = -1, g_tdrag = -1;   // toolbar hit ids (see ToolHit)
static int  g_pipeStage = 0;               // 1 = pipe start anchored, awaiting end click
static M2   g_pipeStart{ 0, 0 };
static int  g_dragEnd = -1;                // 0/1 = dragging pipe start/end handle
static M2   g_hosePos{ 0, 0 };             // toolbox hose nozzle (desktop drag)
static M2   g_hoseAim{ -1, 0 };            // spray direction = last drag direction
static bool g_hoseDrag = false, g_hoseParked = true;
static float g_hoseAcc = 0;
// hose coupling on the toolbox left edge; hidden together with the toolbox
static bool HoseAnchor(M2& a) {
    if (!g_tool || !IsWindowVisible(g_tool)) return false;
    RECT wr{}; GetWindowRect(g_tool, &wr);
    a = { (float)wr.left - 4, (float)(wr.top + wr.bottom) * 0.5f };
    return true;
}
static void ToggleTool();
static void ToolSyncSliders();

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------
static void Fatal(const char* msg) {
    MessageBoxA(nullptr, msg, "DesktopWater", MB_ICONERROR | MB_OK);
    ExitProcess(1);
}
#define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    char b_[256]; sprintf_s(b_, "Vulkan error %d at %s:%d", (int)r_, __FILE__, __LINE__); Fatal(b_); } } while (0)

static uint32_t FindMemoryType(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return i;
    Fatal("no suitable Vulkan memory type");
    return 0;
}

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* mapped = nullptr;
    VkDeviceSize size = 0;
};
struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

// ---------------------------------------------------------------------------
// Vulkan state
// ---------------------------------------------------------------------------
struct Vk {
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    Buffer partBuf;      // vec4 pv + vec4 aux per particle
    Buffer countsBuf;    // per-cell particle count
    Buffer cellsBuf;     // per-cell fixed capacity index list
    Buffer sphParams;
    Buffer fieldParams;
    Buffer renderParams;
    Buffer bubbleBuf;
    Buffer bubbleParams;
    Buffer siteBuf, siteCntBuf;
    Buffer bodyParams;
    Buffer bodiesBuf, objsBuf, objParams, spawnQBuf, cursorBuf;
    Buffer staging[2];
    Buffer readback;
    Buffer dbgBuf;
    Buffer bubDbg;
    Buffer residueBuf;

    Image desktop;       // BGRA8 full-res background
    Image field;         // R32F metaball density field (quarter res)
    Image offscreen;     // BGRA8 final overlay
    VkSampler sampler = VK_NULL_HANDLE;
    VkRenderPass fieldPass = VK_NULL_HANDLE, mainPass = VK_NULL_HANDLE;
    VkFramebuffer fieldFB = VK_NULL_HANDLE, mainFB = VK_NULL_HANDLE;

    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSetLayout sphLayout = VK_NULL_HANDLE, fieldGfxLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout waterGfxLayout = VK_NULL_HANDLE, sprayGfxLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout residueGfxLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout bubCompLayout = VK_NULL_HANDLE, bubGfxLayout = VK_NULL_HANDLE;
    VkDescriptorSet sphSet = VK_NULL_HANDLE, fieldGfxSet = VK_NULL_HANDLE;
    VkDescriptorSet waterGfxSet = VK_NULL_HANDLE, sprayGfxSet = VK_NULL_HANDLE;
    VkDescriptorSet residueGfxSet = VK_NULL_HANDLE;
    VkDescriptorSet bubCompSet = VK_NULL_HANDLE, bubGfxSet = VK_NULL_HANDLE;
    VkPipelineLayout sphPipeLayout = VK_NULL_HANDLE, fieldPipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout waterPipeLayout = VK_NULL_HANDLE, sprayPipeLayout = VK_NULL_HANDLE;
        VkPipelineLayout residuePipeLayout = VK_NULL_HANDLE;
    VkPipelineLayout bubCompPipeLayout = VK_NULL_HANDLE, bubGfxPipeLayout = VK_NULL_HANDLE;
    VkPipeline gridPipe = VK_NULL_HANDLE, densityPipe = VK_NULL_HANDLE, forcePipe = VK_NULL_HANDLE;
    VkPipeline spawnPipe = VK_NULL_HANDLE;
    VkPipeline fieldPipe = VK_NULL_HANDLE, waterPipe = VK_NULL_HANDLE, sprayPipe = VK_NULL_HANDLE;
    VkPipeline residuePipe = VK_NULL_HANDLE;
    VkPipeline bubCompPipe = VK_NULL_HANDLE, bubGfxPipe = VK_NULL_HANDLE;
};
static Vk vk;

// std140 scalar packing: keep C++ and GLSL declaration order identical
struct SphParams {
    float dt, g, h, h2, stiff, xsph, mass, W, H;
    float mouseX, mouseY, mouseVX, mouseVY;
    float clickX, clickY, clickImp;
    int32_t emitStart, emitEnd;
    float emitLevel, time;
    int32_t gridW, gridH, cellK, activeN;
    float heat;
    float waterY;
    float damp;
    float totalN;
};
struct FieldParams { float fieldW, fieldH, amp, sigma, pointSize; };
struct RenderParams { float w, h, time, targetH, fieldW, fieldH, heat;
                      float alpha, refr, refl, tintR, tintG, tintB; };
struct BubbleParams { float dt, time, heat, W, H, waterY, spawnProb, seed; };

static void CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage,
                         VkMemoryPropertyFlags props, Buffer& b, bool map) {
    b.size = size;
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(vk.dev, &bi, nullptr, &b.buf));
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(vk.dev, b.buf, &mr);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = FindMemoryType(vk.pd, mr.memoryTypeBits, props);
    VK_CHECK(vkAllocateMemory(vk.dev, &ai, nullptr, &b.mem));
    VK_CHECK(vkBindBufferMemory(vk.dev, b.buf, b.mem, 0));
    if (map) VK_CHECK(vkMapMemory(vk.dev, b.mem, 0, size, 0, &b.mapped));
}

static void CreateImage(int w, int h, VkFormat fmt, VkImageUsageFlags usage, Image& im) {
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = { (uint32_t)w, (uint32_t)h, 1 };
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(vk.dev, &ii, nullptr, &im.img));
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(vk.dev, im.img, &mr);
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = FindMemoryType(vk.pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(vk.dev, &ai, nullptr, &im.mem));
    VK_CHECK(vkBindImageMemory(vk.dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = im.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VK_CHECK(vkCreateImageView(vk.dev, &vi, nullptr, &im.view));
}

static std::string ExeDir() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring ws(path);
    size_t pos = ws.find_last_of(L"\\/");
    std::string dir;
    for (size_t i = 0; i < pos; i++) dir.push_back((char)ws[i]);
    return dir;
}

static VkShaderModule LoadShader(const char* name) {
    std::string path = ExeDir() + "\\" + name;
    FILE* f = nullptr;
    fopen_s(&f, path.c_str(), "rb");
    if (!f) Fatal(("missing shader: " + path).c_str());
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint32_t> code(sz / 4);
    fread(code.data(), 1, sz, f);
    fclose(f);
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = code.size() * 4;
    ci.pCode = code.data();
    VkShaderModule m{};
    VK_CHECK(vkCreateShaderModule(vk.dev, &ci, nullptr, &m));
    return m;
}

// blend: 0 = off, 1 = premultiplied over, 2 = additive
static VkPipeline MakeGraphicsPipeline(VkPipelineLayout layout, const char* vs, const char* fs,
                                       VkPrimitiveTopology topo, int blend,
                                       VkRenderPass pass, int vw, int vh) {
    VkShaderModule vert = LoadShader(vs);
    VkShaderModule frag = LoadShader(fs);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1] = stages[0];
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = topo;
    VkViewport vp{ 0, 0, (float)vw, (float)vh, 0, 1 };
    VkRect2D sc{ {0, 0}, {(uint32_t)vw, (uint32_t)vh} };
    VkPipelineViewportStateCreateInfo vps{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1;
    vps.pViewports = &vp;
    vps.scissorCount = 1;
    vps.pScissors = &sc;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (blend) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = blend == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstAlphaBlendFactor = blend == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cbs{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cbs.attachmentCount = 1;
    cbs.pAttachments = &cba;
    VkGraphicsPipelineCreateInfo gpi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vps;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cbs;
    gpi.layout = layout;
    gpi.renderPass = pass;
    VkPipeline pipe{};
    VK_CHECK(vkCreateGraphicsPipelines(vk.dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipe));
    vkDestroyShaderModule(vk.dev, vert, nullptr);
    vkDestroyShaderModule(vk.dev, frag, nullptr);
    return pipe;
}

static VkPipeline MakeComputePipeline(VkPipelineLayout layout, const char* cs) {
    VkShaderModule comp = LoadShader(cs);
    VkComputePipelineCreateInfo cpi{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = comp;
    cpi.stage.pName = "main";
    cpi.layout = layout;
    VkPipeline pipe{};
    VK_CHECK(vkCreateComputePipelines(vk.dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe));
    vkDestroyShaderModule(vk.dev, comp, nullptr);
    return pipe;
}

static VkRenderPass MakeRenderPass(VkFormat fmt, VkImageLayout finalLayout,
                                   VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkAttachmentDescription att{};
    att.format = fmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = finalLayout;
    VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = dstStage;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = dstAccess;
    VkRenderPassCreateInfo rpci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sp;
    rpci.dependencyCount = 2;
    rpci.pDependencies = dep;
    VkRenderPass rp{};
    VK_CHECK(vkCreateRenderPass(vk.dev, &rpci, nullptr, &rp));
    return rp;
}

// ---------------------------------------------------------------------------
// Vulkan init
// ---------------------------------------------------------------------------
static void InitVulkan() {
    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "DesktopWater";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &vk.inst));

    uint32_t n = 0;
    vkEnumeratePhysicalDevices(vk.inst, &n, nullptr);
    if (!n) Fatal("no Vulkan GPU found");
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(vk.inst, &n, devs.data());
    for (int pass = 0; pass < 2 && vk.pd == VK_NULL_HANDLE; pass++) {
        for (auto d : devs) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(d, &props);
            bool discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
            if ((pass == 0) != discrete) continue;
            uint32_t qn = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> qs(qn);
            vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qs.data());
            for (uint32_t i = 0; i < qn; i++) {
                if ((qs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                    (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                    vk.pd = d;
                    vk.queueFamily = i;
                    break;
                }
            }
            if (vk.pd) break;
        }
    }
    if (!vk.pd) Fatal("no graphics+compute queue");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = vk.queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VK_CHECK(vkCreateDevice(vk.pd, &dci, nullptr, &vk.dev));
    vkGetDeviceQueue(vk.dev, vk.queueFamily, 0, &vk.queue);

    VkCommandPoolCreateInfo cpci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = vk.queueFamily;
    VK_CHECK(vkCreateCommandPool(vk.dev, &cpci, nullptr, &vk.cmdPool));
    VkCommandBufferAllocateInfo cbai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = vk.cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VK_CHECK(vkAllocateCommandBuffers(vk.dev, &cbai, &vk.cmd));
    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vkCreateFence(vk.dev, &fci, nullptr, &vk.fence));

    const VkDeviceSize pixBytes = (VkDeviceSize)g_screenW * g_screenH * 4;
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    CreateBuffer((VkDeviceSize)kMaxParticles * 32,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev, vk.partBuf, false);
    CreateBuffer((VkDeviceSize)g_gridW * g_gridH * 4,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev, vk.countsBuf, false);
    CreateBuffer((VkDeviceSize)g_gridW * g_gridH * kCellK * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dev, vk.cellsBuf, false);
    CreateBuffer(sizeof(SphParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.sphParams, true);
    CreateBuffer(sizeof(FieldParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.fieldParams, true);
    CreateBuffer(sizeof(RenderParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.renderParams, true);
    CreateBuffer((VkDeviceSize)kMaxBubbles * 32,
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev, vk.bubbleBuf, false);
    CreateBuffer(sizeof(BubbleParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.bubbleParams, true);
    CreateBuffer(256 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, dev, vk.siteBuf, false);
    CreateBuffer(8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 dev, vk.siteCntBuf, false);
    CreateBuffer(sizeof(BodyU), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.bodyParams, true);
    memset(vk.bodyParams.mapped, 0, sizeof(BodyU));
    CreateBuffer(sizeof(BodyU) * kMaxBodies, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, vk.bodiesBuf, true);
    memset(vk.bodiesBuf.mapped, 0, sizeof(BodyU) * kMaxBodies);
    CreateBuffer(sizeof(ObjU) * kMaxWorld, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, vk.objsBuf, true);
    memset(vk.objsBuf.mapped, 0, sizeof(ObjU) * kMaxWorld);
    CreateBuffer(sizeof(ObjParams), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, host, vk.objParams, true);
    CreateBuffer(256 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, vk.spawnQBuf, true);
    CreateBuffer(4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, dev, vk.cursorBuf, false);
    CreateBuffer((VkDeviceSize)kMaxResidue * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, vk.residueBuf, true);
    CreateBuffer(pixBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, vk.staging[0], true);
    CreateBuffer(pixBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, vk.staging[1], true);
    CreateBuffer(pixBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, vk.readback, true);
    CreateBuffer((VkDeviceSize)kMaxParticles * 32, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, vk.dbgBuf, true);
    CreateBuffer((VkDeviceSize)kMaxBubbles * 32, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, vk.bubDbg, true);

    // park all particles offscreen until emitted
    {
        float park = -1000.0f;
        uint32_t parkBits;
        memcpy(&parkBits, &park, 4);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(vk.cmd, &bi));
        vkCmdFillBuffer(vk.cmd, vk.partBuf.buf, 0, vk.partBuf.size, parkBits);
        vkCmdFillBuffer(vk.cmd, vk.bubbleBuf.buf, 0, vk.bubbleBuf.size, parkBits);
        vkCmdFillBuffer(vk.cmd, vk.siteCntBuf.buf, 0, 8, 0);
        vkCmdFillBuffer(vk.cmd, vk.cursorBuf.buf, 0, 4, 0);
        VK_CHECK(vkEndCommandBuffer(vk.cmd));
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &vk.cmd;
        VK_CHECK(vkQueueSubmit(vk.queue, 1, &si, vk.fence));
        VK_CHECK(vkWaitForFences(vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX));
        VK_CHECK(vkResetFences(vk.dev, 1, &vk.fence));
    }

    CreateImage(g_screenW, g_screenH, VK_FORMAT_B8G8R8A8_UNORM,
                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, vk.desktop);
    CreateImage(g_fieldW, g_fieldH, VK_FORMAT_R32_SFLOAT,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, vk.field);
    CreateImage(g_screenW, g_screenH, VK_FORMAT_B8G8R8A8_UNORM,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, vk.offscreen);

    VkSamplerCreateInfo sci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(vk.dev, &sci, nullptr, &vk.sampler));

    vk.fieldPass = MakeRenderPass(VK_FORMAT_R32_SFLOAT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    vk.mainPass = MakeRenderPass(VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);

    VkFramebufferCreateInfo fbi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fbi.renderPass = vk.fieldPass;
    fbi.attachmentCount = 1;
    fbi.pAttachments = &vk.field.view;
    fbi.width = g_fieldW;
    fbi.height = g_fieldH;
    fbi.layers = 1;
    VK_CHECK(vkCreateFramebuffer(vk.dev, &fbi, nullptr, &vk.fieldFB));
    fbi.renderPass = vk.mainPass;
    fbi.pAttachments = &vk.offscreen.view;
    fbi.width = g_screenW;
    fbi.height = g_screenH;
    VK_CHECK(vkCreateFramebuffer(vk.dev, &fbi, nullptr, &vk.mainFB));

    // descriptor layouts
    VkDescriptorSetLayoutBinding sb[11]{};
    sb[0] = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[1] = { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[2] = { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[3] = { 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[4] = { 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[5] = { 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[6] = { 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[7] = { 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[8] = { 8, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[9] = { 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    sb[10] = { 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    lci.bindingCount = 11;
    lci.pBindings = sb;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.sphLayout));

    VkDescriptorSetLayoutBinding fb[2]{};
    fb[0] = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
    fb[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
              VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    lci.bindingCount = 2;
    lci.pBindings = fb;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.fieldGfxLayout));

    VkDescriptorSetLayoutBinding wb[5]{};
    wb[0] = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    wb[1] = { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    wb[2] = { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    wb[3] = { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    wb[4] = { 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    lci.bindingCount = 5;
    lci.pBindings = wb;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.waterGfxLayout));

    VkDescriptorSetLayoutBinding pb[2]{};
    pb[0] = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
    pb[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
    lci.bindingCount = 2;
    lci.pBindings = pb;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.sprayGfxLayout));
    
        // rain-on-glass residue: storage + params + desktop sampler (lens refraction)
        VkDescriptorSetLayoutBinding rlb[3]{};
        rlb[0] = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };
        rlb[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
                   VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        rlb[2] = { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        lci.bindingCount = 3;
        lci.pBindings = rlb;
        VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.residueGfxLayout));
    
    VkDescriptorSetLayoutBinding bb[4]{};
    bb[0] = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    bb[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    bb[2] = { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    bb[3] = { 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    lci.bindingCount = 4;
    lci.pBindings = bb;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.bubCompLayout));
    bb[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    bb[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    lci.bindingCount = 2;
    VK_CHECK(vkCreateDescriptorSetLayout(vk.dev, &lci, nullptr, &vk.bubGfxLayout));

    VkDescriptorPoolSize sizes[3]{};
    sizes[0] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 19 };
    sizes[1] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8 };
    sizes[2] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 };
    VkDescriptorPoolCreateInfo dpci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = 7;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = sizes;
    VK_CHECK(vkCreateDescriptorPool(vk.dev, &dpci, nullptr, &vk.descPool));

    VkDescriptorSetLayout layouts[7] = { vk.sphLayout, vk.fieldGfxLayout, vk.waterGfxLayout,
                                         vk.sprayGfxLayout, vk.bubCompLayout, vk.bubGfxLayout,
                                         vk.residueGfxLayout };
    VkDescriptorSetAllocateInfo dsai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = vk.descPool;
    dsai.descriptorSetCount = 7;
    dsai.pSetLayouts = layouts;
    VkDescriptorSet sets[7]{};
    VK_CHECK(vkAllocateDescriptorSets(vk.dev, &dsai, sets));
    vk.sphSet = sets[0];
    vk.fieldGfxSet = sets[1];
    vk.waterGfxSet = sets[2];
    vk.sprayGfxSet = sets[3];
    vk.bubCompSet = sets[4];
    vk.bubGfxSet = sets[5];
    vk.residueGfxSet = sets[6];

    VkDescriptorBufferInfo partInfo{ vk.partBuf.buf, 0, vk.partBuf.size };
    VkDescriptorBufferInfo cntInfo{ vk.countsBuf.buf, 0, vk.countsBuf.size };
    VkDescriptorBufferInfo cellInfo{ vk.cellsBuf.buf, 0, vk.cellsBuf.size };
    VkDescriptorBufferInfo sphInfo{ vk.sphParams.buf, 0, sizeof(SphParams) };
    VkDescriptorBufferInfo fldInfo{ vk.fieldParams.buf, 0, sizeof(FieldParams) };
    VkDescriptorBufferInfo rpInfo{ vk.renderParams.buf, 0, sizeof(RenderParams) };
    VkDescriptorBufferInfo bubInfo{ vk.bubbleBuf.buf, 0, vk.bubbleBuf.size };
    VkDescriptorBufferInfo bpInfo{ vk.bubbleParams.buf, 0, sizeof(BubbleParams) };
    VkDescriptorBufferInfo siteInfo{ vk.siteBuf.buf, 0, vk.siteBuf.size };
    VkDescriptorBufferInfo siteCntInfo{ vk.siteCntBuf.buf, 0, vk.siteCntBuf.size };
    VkDescriptorBufferInfo bodyInfo{ vk.bodyParams.buf, 0, sizeof(BodyU) };
    VkDescriptorBufferInfo bodiesInfo{ vk.bodiesBuf.buf, 0, vk.bodiesBuf.size };
    VkDescriptorBufferInfo objsInfo{ vk.objsBuf.buf, 0, vk.objsBuf.size };
    VkDescriptorBufferInfo opInfo{ vk.objParams.buf, 0, sizeof(ObjParams) };
    VkDescriptorBufferInfo sqInfo{ vk.spawnQBuf.buf, 0, vk.spawnQBuf.size };
    VkDescriptorBufferInfo curInfo{ vk.cursorBuf.buf, 0, vk.cursorBuf.size };
    VkDescriptorBufferInfo resInfo{ vk.residueBuf.buf, 0, vk.residueBuf.size };
    VkDescriptorImageInfo deskInfo{ vk.sampler, vk.desktop.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorImageInfo fieldInfo{ vk.sampler, vk.field.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w[22]{};
    for (auto& x : w) x = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w[0].dstSet = vk.sphSet; w[0].dstBinding = 0; w[0].descriptorCount = 1;
    w[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[0].pBufferInfo = &partInfo;
    w[1] = w[0]; w[1].dstBinding = 1; w[1].pBufferInfo = &cntInfo;
    w[2] = w[0]; w[2].dstBinding = 2; w[2].pBufferInfo = &cellInfo;
    w[3] = w[0]; w[3].dstBinding = 3; w[3].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w[3].pBufferInfo = &sphInfo;
    w[4] = w[0]; w[4].dstSet = vk.fieldGfxSet; w[4].dstBinding = 0; w[4].pBufferInfo = &partInfo;
    w[5] = w[3]; w[5].dstSet = vk.fieldGfxSet; w[5].dstBinding = 1; w[5].pBufferInfo = &fldInfo;
    w[6] = w[0]; w[6].dstSet = vk.waterGfxSet; w[6].dstBinding = 0;
    w[6].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[6].pBufferInfo = nullptr; w[6].pImageInfo = &deskInfo;
    w[7] = w[6]; w[7].dstBinding = 1; w[7].pImageInfo = &fieldInfo;
    w[8] = w[3]; w[8].dstSet = vk.waterGfxSet; w[8].dstBinding = 2; w[8].pBufferInfo = &rpInfo;
    w[9] = w[0]; w[9].dstSet = vk.sprayGfxSet; w[9].dstBinding = 0; w[9].pBufferInfo = &partInfo;
    w[10] = w[0]; w[10].dstBinding = 4; w[10].pBufferInfo = &siteInfo;
    w[11] = w[0]; w[11].dstBinding = 5; w[11].pBufferInfo = &siteCntInfo;
    w[12] = w[0]; w[12].dstSet = vk.waterGfxSet; w[12].dstBinding = 3; w[12].pBufferInfo = &siteInfo;
    w[13] = w[0]; w[13].dstSet = vk.waterGfxSet; w[13].dstBinding = 4; w[13].pBufferInfo = &siteCntInfo;
    w[14] = w[0]; w[14].dstBinding = 6; w[14].pBufferInfo = &bodiesInfo;
    w[15] = w[0]; w[15].dstBinding = 7; w[15].pBufferInfo = &objsInfo;
    w[16] = w[3]; w[16].dstBinding = 8; w[16].pBufferInfo = &opInfo;
    w[17] = w[0]; w[17].dstBinding = 9; w[17].pBufferInfo = &sqInfo;
    w[18] = w[0]; w[18].dstBinding = 10; w[18].pBufferInfo = &curInfo;
    w[19] = w[0]; w[19].dstSet = vk.residueGfxSet; w[19].dstBinding = 0; w[19].pBufferInfo = &resInfo;
    w[20] = w[3]; w[20].dstSet = vk.residueGfxSet; w[20].dstBinding = 1; w[20].pBufferInfo = &rpInfo;
    w[21] = w[6]; w[21].dstSet = vk.residueGfxSet; w[21].dstBinding = 2; w[21].pImageInfo = &deskInfo;
    vkUpdateDescriptorSets(vk.dev, 22, w, 0, nullptr);
    VkWriteDescriptorSet w2{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w2.dstSet = vk.sprayGfxSet;
    w2.dstBinding = 1;
    w2.descriptorCount = 1;
    w2.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w2.pBufferInfo = &rpInfo;
    vkUpdateDescriptorSets(vk.dev, 1, &w2, 0, nullptr);
    VkWriteDescriptorSet w3[6]{};
    for (auto& x : w3) x = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w3[0].dstSet = vk.bubCompSet; w3[0].dstBinding = 0; w3[0].descriptorCount = 1;
    w3[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w3[0].pBufferInfo = &bubInfo;
    w3[1] = w3[0]; w3[1].dstBinding = 1; w3[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w3[1].pBufferInfo = &bpInfo;
    w3[2] = w3[0]; w3[2].dstSet = vk.bubGfxSet;
    w3[3] = w3[1]; w3[3].dstSet = vk.bubGfxSet;
    w3[4] = w3[0]; w3[4].dstBinding = 2; w3[4].pBufferInfo = &siteInfo;
    w3[5] = w3[0]; w3[5].dstBinding = 3; w3[5].pBufferInfo = &siteCntInfo;
    vkUpdateDescriptorSets(vk.dev, 6, w3, 0, nullptr);

    // pipelines
    VkPipelineLayoutCreateInfo plci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &vk.sphLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.sphPipeLayout));
    plci.pSetLayouts = &vk.fieldGfxLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.fieldPipeLayout));
    plci.pSetLayouts = &vk.waterGfxLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.waterPipeLayout));
    plci.pSetLayouts = &vk.sprayGfxLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.sprayPipeLayout));
    plci.pSetLayouts = &vk.residueGfxLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.residuePipeLayout));
    plci.pSetLayouts = &vk.bubCompLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.bubCompPipeLayout));
    plci.pSetLayouts = &vk.bubGfxLayout;
    VK_CHECK(vkCreatePipelineLayout(vk.dev, &plci, nullptr, &vk.bubGfxPipeLayout));

    vk.gridPipe = MakeComputePipeline(vk.sphPipeLayout, "sph_grid.comp.spv");
    vk.densityPipe = MakeComputePipeline(vk.sphPipeLayout, "sph_density.comp.spv");
    vk.forcePipe = MakeComputePipeline(vk.sphPipeLayout, "sph_force.comp.spv");
    vk.spawnPipe = MakeComputePipeline(vk.sphPipeLayout, "spawn.comp.spv");
    vk.fieldPipe = MakeGraphicsPipeline(vk.fieldPipeLayout, "field.vert.spv", "field.frag.spv",
                                        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 2, vk.fieldPass, g_fieldW, g_fieldH);
    vk.waterPipe = MakeGraphicsPipeline(vk.waterPipeLayout, "water.vert.spv", "water.frag.spv",
                                        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0, vk.mainPass, g_screenW, g_screenH);
    vk.sprayPipe = MakeGraphicsPipeline(vk.sprayPipeLayout, "particle.vert.spv", "particle.frag.spv",
                                        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 1, vk.mainPass, g_screenW, g_screenH);
    vk.residuePipe = MakeGraphicsPipeline(vk.residuePipeLayout, "residue.vert.spv", "residue.frag.spv",
                                          VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 1, vk.mainPass, g_screenW, g_screenH);
    vk.bubCompPipe = MakeComputePipeline(vk.bubCompPipeLayout, "bubbles.comp.spv");
    vk.bubGfxPipe = MakeGraphicsPipeline(vk.bubGfxPipeLayout, "bubble.vert.spv", "bubble.frag.spv",
                                         VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 1, vk.mainPass, g_screenW, g_screenH);
}

// ---------------------------------------------------------------------------
// per-frame GPU work
// ---------------------------------------------------------------------------
struct FrameInput {
    float time, dtRaw;
    float mouseX, mouseY, mouseVX, mouseVY;
    float clickX, clickY, clickImp;
    int   emitStart, emitEnd;
    float emitLevel;
    float heat;
    bool  capture;
};

static void BarrierBuffers(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                           const VkBuffer* bufs, int n) {
    VkBufferMemoryBarrier b[3]{};
    for (int i = 0; i < n; i++) {
        b[i] = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        b[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].buffer = bufs[i];
        b[i].size = VK_WHOLE_SIZE;
    }
    vkCmdPipelineBarrier(cmd, src, dst, 0, 0, nullptr, n, b, 0, nullptr);
}

static uint32_t FlowRand() {
    g_flowSeed ^= g_flowSeed << 13;
    g_flowSeed ^= g_flowSeed >> 17;
    g_flowSeed ^= g_flowSeed << 5;
    return g_flowSeed;
}
static void RenderFrame(const FrameInput& in) {
    float dt = in.dtRaw;
    if (dt > 1.0f / 30.0f) dt = 1.0f / 30.0f;
    if (dt < 1.0f / 240.0f) dt = 1.0f / 240.0f;
    const float spacing = kH / 2.5f;
    SphParams sp{};
    sp.dt = dt / kSubsteps;
    sp.g = 1500.0f;
    sp.h = kH;
    sp.h2 = kH * kH;
    sp.stiff = 1200000.0f;
    sp.xsph = g_user.visc;
    sp.damp = 0.2f + g_user.visc * 1.6f;
    sp.totalN = (float)(g_activeN + kReserve);
    sp.mass = spacing * spacing;
    sp.W = (float)g_screenW;
    sp.H = (float)g_screenH;
    sp.mouseX = in.mouseX;
    sp.mouseY = in.mouseY;
    sp.mouseVX = in.mouseVX;
    sp.mouseVY = in.mouseVY;
    sp.clickX = in.clickX;
    sp.clickY = in.clickY;
    sp.clickImp = in.clickImp;
    sp.emitStart = in.emitStart;
    sp.emitEnd = in.emitEnd;
    sp.emitLevel = in.emitLevel;
    sp.time = in.time;
    sp.gridW = g_gridW;
    sp.gridH = g_gridH;
    sp.cellK = kCellK;
    sp.activeN = g_activeN;
    sp.heat = in.heat;
    sp.waterY = (float)g_screenH - g_targetH;
    memcpy(vk.sphParams.mapped, &sp, sizeof(sp));

    FieldParams fp{ (float)g_fieldW, (float)g_fieldH, 0.1316f, 2.2f, 16.0f };
    memcpy(vk.fieldParams.mapped, &fp, sizeof(fp));
    RenderParams rp{ (float)g_screenW, (float)g_screenH, in.time, g_targetH,
                     (float)g_fieldW, (float)g_fieldH, in.heat,
                     g_user.alpha, g_user.refr, g_user.refl,
                     g_user.tint[0], g_user.tint[1], g_user.tint[2] };
    memcpy(vk.renderParams.mapped, &rp, sizeof(rp));
    BubbleParams bp{};
    bp.dt = dt;
    bp.time = in.time;
    bp.heat = in.heat;
    bp.W = (float)g_screenW;
    bp.H = (float)g_screenH;
    bp.waterY = (float)g_screenH - g_targetH;
    bp.spawnProb = (6.0f + in.heat * 26.0f + in.heat * in.heat * 120.0f) * dt / (float)kMaxBubbles;
    bp.spawnProb *= g_user.bubMul;
    bp.seed = in.time;
    memcpy(vk.bubbleParams.mapped, &bp, sizeof(bp));

    // imported OBJ body: CPU buoyancy/drag step, then hand the hull to the fluid
    BodyStep(g_body, g_model, dt, (float)g_screenW, (float)g_screenH, sp.waterY,
             (const float*)vk.dbgBuf.mapped, g_activeN);
    BodyU barr[kMaxBodies];
    BodyFillU(g_body, g_model, barr[0]);
    for (int i = 0; i < kMaxTBodies; i++) {
        if (g_tb[i].used) {
            TBody& t = g_tb[i];
            if (t.mode == 0)
                BodyStep(t.body, t.model, dt, (float)g_screenW, (float)g_screenH, sp.waterY,
                         (const float*)vk.dbgBuf.mapped, g_activeN);
            else if (t.mode == 1) { t.body.vel = { 0, 0 }; t.body.va = 0; }
            else { t.body.vel = { 0, 0 }; t.body.ang += t.body.va * dt; }
            BodyFillU(t.body, t.model, barr[1 + i]);
        } else {
            memset(&barr[1 + i], 0, sizeof(BodyU));
        }
    }
    // dynamic bodies are pushed out of every other solid (static / spinner included)
    for (int i = 0; i < kMaxTBodies; i++) {
        if (!g_tb[i].used || g_tb[i].mode != 0) continue;
        if (g_body.active) BodySeparate(g_tb[i].body, g_tb[i].model, g_body, g_model);
        for (int j = 0; j < kMaxTBodies; j++)
            if (j != i && g_tb[j].used)
                BodySeparate(g_tb[i].body, g_tb[i].model, g_tb[j].body, g_tb[j].model);
    }
    if (g_body.active && g_model.loaded)
        for (int j = 0; j < kMaxTBodies; j++)
            if (g_tb[j].used) BodySeparate(g_body, g_model, g_tb[j].body, g_tb[j].model);
    memcpy(vk.bodiesBuf.mapped, barr, sizeof(barr));

    // toolbar world objects -> GPU; faucets fill the spawn queue (CPU rate limit)
    ObjU ou[kMaxWorld];
    int on = 0;
    float sq[256][4];
    int qn = 0;
    for (int i = 0; i < kMaxWorld; i++) {
        WorldObj& o = g_world[i];
        if (o.type < 0) continue;
        WorldFillU(o, ou[on++]);
        if (o.type == OT_FAUCET && o.on) {
            // laminar stream: lay particles at rest spacing along dir with a
            // uniform velocity -- no jitter, no over-dense clump to explode
            int lanes = 1 + (int)(o.flow / 250.0f);
            if (lanes > 3) lanes = 3;
            o.acc += o.speed / spacing * dt;
            int n = (int)o.acc;
            o.acc -= (float)n;
            float px = -o.dir.y, py = o.dir.x;
            for (int e = 0; e < n && qn < 256; e++) {
                float back = (o.acc + (n - 1 - e)) * spacing;
                for (int l = 0; l < lanes && qn < 256; l++) {
                    float off = (l - (lanes - 1) * 0.5f) * spacing;
                    sq[qn][0] = o.pos.x + o.dir.x * (o.r * 0.9f + back) + px * off;
                    sq[qn][1] = o.pos.y + o.dir.y * (o.r * 0.9f + back) + py * off;
                    sq[qn][2] = o.dir.x * o.speed;
                    sq[qn][3] = o.dir.y * o.speed;
                    qn++;
                }
            }
        }
        // pipe is a passive open trough: it catches and transports water only,
        // never spawns any (walls + pump live in the force shader)
    }
    memcpy(vk.objsBuf.mapped, ou, sizeof(ObjU) * on);
    // toolbox hose: a coherent stream while held, aim = pull direction from the box
    if (g_hoseDrag) {
        M2 ha;
        if (HoseAnchor(ha)) {
            M2 aim = g_hoseAim;
            const float hv = 380.0f;
            g_hoseAcc += hv / spacing * dt;
            int n = (int)g_hoseAcc;
            g_hoseAcc -= (float)n;
            float px = -aim.y, py = aim.x;
            for (int e = 0; e < n && qn < 256; e++) {
                float back = (g_hoseAcc + (n - 1 - e)) * spacing;
                for (int l = 0; l < 2 && qn < 256; l++) {
                    float off = (l - 0.5f) * spacing;
                    sq[qn][0] = g_hosePos.x + aim.x * (14.0f + back) + px * off;
                    sq[qn][1] = g_hosePos.y + aim.y * (14.0f + back) + py * off;
                    sq[qn][2] = aim.x * hv;
                    sq[qn][3] = aim.y * hv;
                    qn++;
                }
            }
        }
    } else g_hoseAcc = 0;
    // control windows drip water along their whole bottom edge at random spots;
    // these trailing entries recycle pool particles (op.pad) so it never runs dry
    const float fv = 380.0f;
    int flowN = 0;
    // rain-on-glass: droplets cling to the screen where the water ran down;
    // fat ones break loose and slide, leaving faint wet trails behind them
    float surfY = (float)g_screenH - g_targetH;
    auto wetSpot = [&](float lx, float rx, float by, float& acc) {
        acc += 12.0f * dt;
        while (acc >= 1.0f) {
            acc -= 1.0f;
            if (g_residueN >= kMaxResidue) break;
            float span = surfY - by - 24.0f;
            if (span < 12.0f) continue;
            float r1 = FlowRand() * (1.0f / 4294967296.0f);
            float r2 = FlowRand() * (1.0f / 4294967296.0f);
            float r3 = FlowRand() * (1.0f / 4294967296.0f);
            ResidueDrop& d = g_residue[g_residueN++];
            d.x = lx + r1 * (rx - lx);
            d.y = by + 12.0f + r2 * span;
            d.r = 1.5f + r3 * r3 * 9.0f;   // many tiny beads, few fat drops
            d.age = 0.0f;
            d.ttl = 9.0f + r2 * 10.0f;
            d.type = 0.0f;
            d.vy = 0.0f;
            d.wait = 0.5f + r3 * 3.0f;
            d.trailAcc = 0.0f;
        }
    };
    if (g_panelFlow && g_panelOpen && g_panel && IsWindowVisible(g_panel)) {
        RECT wr{}; GetWindowRect(g_panel, &wr);
        float lx = wr.left + 16.0f, rx = wr.right - 16.0f, by = (float)wr.bottom;
        int lanes = (int)((rx - lx) / (2 * spacing));
        if (lanes < 2) lanes = 2;
        g_panelFlowAcc += fv / spacing * dt;
        int n = (int)g_panelFlowAcc;
        g_panelFlowAcc -= (float)n;
        for (int e = 0; e < n && qn < 256; e++) {
            float back = (g_panelFlowAcc + (n - 1 - e)) * spacing;
            for (int l = 0; l < lanes && qn < 256; l++) {
                float r1 = FlowRand() * (1.0f / 4294967296.0f);
                float r2 = FlowRand() * (1.0f / 4294967296.0f);
                float r3 = FlowRand() * (1.0f / 4294967296.0f);
                sq[qn][0] = lx + r1 * (rx - lx);
                sq[qn][1] = by + 2.0f + back + r2 * 6.0f;
                sq[qn][2] = (r3 - 0.5f) * 30.0f;
                sq[qn][3] = fv * (0.75f + 0.5f * r2);
                qn++; flowN++;
            }
        }
        wetSpot(lx, rx, by, g_panelResAcc);
    } else { g_panelFlowAcc = 0; g_panelResAcc = 0; }
    if (g_toolFlow && g_toolOpen && g_tool && IsWindowVisible(g_tool)) {
        RECT wr{}; GetWindowRect(g_tool, &wr);
        float lx = wr.left + 16.0f, rx = wr.right - 16.0f, by = (float)wr.bottom;
        int lanes = (int)((rx - lx) / (2 * spacing));
        if (lanes < 2) lanes = 2;
        g_toolFlowAcc += fv / spacing * dt;
        int n = (int)g_toolFlowAcc;
        g_toolFlowAcc -= (float)n;
        for (int e = 0; e < n && qn < 256; e++) {
            float back = (g_toolFlowAcc + (n - 1 - e)) * spacing;
            for (int l = 0; l < lanes && qn < 256; l++) {
                float r1 = FlowRand() * (1.0f / 4294967296.0f);
                float r2 = FlowRand() * (1.0f / 4294967296.0f);
                float r3 = FlowRand() * (1.0f / 4294967296.0f);
                sq[qn][0] = lx + r1 * (rx - lx);
                sq[qn][1] = by + 2.0f + back + r2 * 6.0f;
                sq[qn][2] = (r3 - 0.5f) * 30.0f;
                sq[qn][3] = fv * (0.75f + 0.5f * r2);
                qn++; flowN++;
            }
        }
        wetSpot(lx, rx, by, g_toolResAcc);
    } else { g_toolFlowAcc = 0; g_toolResAcc = 0; }
    // rain-on-glass behaviour: fat drops randomly break loose, slide down with
    // a wobble while shrinking and dotting a wet trail, then merge into the pool
    for (int i = 0; i < g_residueN; i++) {
        ResidueDrop& d = g_residue[i];
        d.age += dt;
        bool dead = d.age >= d.ttl;
        if (d.type < 0.5f) {
            if (d.vy > 0.0f) {
                d.vy += 7.0f * dt;
                if (d.vy > 48.0f) d.vy = 48.0f;
                d.y += d.vy * dt;
                d.x += sinf(d.age * 6.0f + d.r * 3.0f) * 3.0f * dt;
                d.r -= 0.12f * dt;
                d.trailAcc += d.vy * dt;
                while (d.trailAcc >= 3.0f && g_residueN < kMaxResidue) {
                    d.trailAcc -= 3.0f;
                    ResidueDrop& tr = g_residue[g_residueN++];
                    tr.x = d.x; tr.y = d.y - d.r;
                    tr.r = d.r * 0.30f;
                    if (tr.r < 0.8f) tr.r = 0.8f;
                    tr.age = 0.0f; tr.ttl = 2.2f;
                    tr.type = 1.0f; tr.vy = 0.0f; tr.wait = 1e9f; tr.trailAcc = 0.0f;
                }
                if (d.y >= surfY - 2.0f || d.r < 1.2f) dead = true;
            } else if (d.wait > 0.0f) {
                d.wait -= dt;
            } else {
                float r4 = FlowRand() * (1.0f / 4294967296.0f);
                float pSlide = (d.r - 2.5f) * 0.10f;
                if (pSlide < 0.02f) pSlide = 0.02f;
                if (pSlide > 0.6f) pSlide = 0.6f;
                if (r4 < pSlide && d.y < surfY - 40.0f) {
                    d.vy = 8.0f + r4 * 60.0f;
                    d.wait = 1.5f + r4 * 3.0f;
                } else {
                    d.wait = 1.0f + r4 * 2.5f;
                }
            }
        }
        if (dead) {
            g_residue[i] = g_residue[g_residueN - 1];
            g_residueN--; i--;
        }
    }
    float* rb = (float*)vk.residueBuf.mapped;
    for (int i = 0; i < kMaxResidue; i++) {
        float* pv = rb + i * 4;
        float* ax = rb + (kMaxResidue + i) * 4;
        if (i < g_residueN) {
            const ResidueDrop& d = g_residue[i];
            float t = d.age / d.ttl;
            float fade, rr = d.r;
            if (d.type > 0.5f) {
                fade = 1.0f - t;                       // trails dry out linearly
            } else {
                fade = t < 0.05f ? t / 0.05f : (t > 0.8f ? (1.0f - t) / 0.2f : 1.0f);
                if (t > 0.8f) rr = d.r * (0.4f + 0.6f * (1.0f - t) / 0.2f);
            }
            pv[0] = d.x; pv[1] = d.y; pv[2] = 0; pv[3] = 0;
            ax[0] = d.type; ax[1] = 0; ax[2] = rr; ax[3] = fade;
        } else {
            pv[0] = -1000.0f;
            ax[3] = 0;
        }
    }
    ObjParams op{ (uint32_t)on, (uint32_t)qn, (uint32_t)kReserve, (uint32_t)flowN };
    memcpy(vk.objParams.mapped, &op, sizeof(op));
    if (qn) memcpy(vk.spawnQBuf.mapped, sq, sizeof(float) * 4 * qn);

    VK_CHECK(vkResetCommandBuffer(vk.cmd, 0));
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(vk.cmd, &bi));

    const VkImageSubresourceRange colorRange{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    static bool firstCapture = true;
    if (in.capture) {
        VkImageMemoryBarrier b0{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b0.srcAccessMask = firstCapture ? 0 : VK_ACCESS_SHADER_READ_BIT;
        b0.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b0.oldLayout = firstCapture ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b0.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b0.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b0.image = vk.desktop.img;
        b0.subresourceRange = colorRange;
        vkCmdPipelineBarrier(vk.cmd,
            firstCapture ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b0);
        firstCapture = false;
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { (uint32_t)g_screenW, (uint32_t)g_screenH, 1 };
        vkCmdCopyBufferToImage(vk.cmd, vk.staging[readyStage].buf, vk.desktop.img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        VkImageMemoryBarrier b1 = b0;
        b1.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b1.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b1.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b1.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
    }

    // ---- SPH substeps ----
    const uint32_t groups = (g_activeN + kReserve + 255) / 256;
    const VkBuffer sphBufs[3] = { vk.partBuf.buf, vk.countsBuf.buf, vk.cellsBuf.buf };
    // site list written by last frame's bubble pass -> read by this frame's force
    VkBufferMemoryBarrier siteBar[2]{};
    for (int i = 0; i < 2; i++) {
        siteBar[i] = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        siteBar[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        siteBar[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        siteBar[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        siteBar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        siteBar[i].size = VK_WHOLE_SIZE;
    }
    siteBar[0].buffer = vk.siteBuf.buf;
    siteBar[1].buffer = vk.siteCntBuf.buf;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 2, siteBar, 0, nullptr);
    if (qn) {
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.spawnPipe);
        vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.sphPipeLayout,
                                0, 1, &vk.sphSet, 0, nullptr);
        vkCmdDispatch(vk.cmd, 1, 1, 1);
        BarrierBuffers(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, sphBufs, 1);
    }
    for (int s = 0; s < kSubsteps; s++) {
        vkCmdFillBuffer(vk.cmd, vk.countsBuf.buf, 0, vk.countsBuf.size, 0);
        VkBufferMemoryBarrier fb{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        fb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        fb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        fb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        fb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        fb.buffer = vk.countsBuf.buf;
        fb.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &fb, 0, nullptr);
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.gridPipe);
        vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.sphPipeLayout,
                                0, 1, &vk.sphSet, 0, nullptr);
        vkCmdDispatch(vk.cmd, groups, 1, 1);
        BarrierBuffers(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, sphBufs, 3);
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.densityPipe);
        vkCmdDispatch(vk.cmd, groups, 1, 1);
        BarrierBuffers(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, sphBufs, 3);
        vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.forcePipe);
        vkCmdDispatch(vk.cmd, groups, 1, 1);
        BarrierBuffers(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, sphBufs, 3);
    }
    BarrierBuffers(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                   sphBufs, 1);

    // ---- bubbles (heat driven) ----
    vkCmdFillBuffer(vk.cmd, vk.siteCntBuf.buf, 0, 8, 0);
    VkBufferMemoryBarrier cntBar{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    cntBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    cntBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    cntBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cntBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    cntBar.buffer = vk.siteCntBuf.buf;
    cntBar.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &cntBar, 0, nullptr);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.bubCompPipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vk.bubCompPipeLayout,
                            0, 1, &vk.bubCompSet, 0, nullptr);
    vkCmdDispatch(vk.cmd, (kMaxBubbles + 255) / 256, 1, 1);
    VkBufferMemoryBarrier bubBar[3]{};
    for (int i = 0; i < 3; i++) {
        bubBar[i] = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
        bubBar[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bubBar[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        bubBar[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bubBar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bubBar[i].size = VK_WHOLE_SIZE;
    }
    bubBar[0].buffer = vk.bubbleBuf.buf;
    bubBar[1].buffer = vk.siteBuf.buf;
    bubBar[2].buffer = vk.siteCntBuf.buf;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 3, bubBar, 0, nullptr);

    // ---- metaball density field ----
    VkClearValue fclear{};
    VkRenderPassBeginInfo frp{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    frp.renderPass = vk.fieldPass;
    frp.framebuffer = vk.fieldFB;
    frp.renderArea = { {0, 0}, {(uint32_t)g_fieldW, (uint32_t)g_fieldH} };
    frp.clearValueCount = 1;
    frp.pClearValues = &fclear;
    vkCmdBeginRenderPass(vk.cmd, &frp, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.fieldPipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.fieldPipeLayout,
                            0, 1, &vk.fieldGfxSet, 0, nullptr);
    vkCmdDraw(vk.cmd, g_activeN + kReserve, 1, 0, 0);
    vkCmdEndRenderPass(vk.cmd);

    // ---- water shading + spray ----
    VkClearValue clear{};
    VkRenderPassBeginInfo mrp{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    mrp.renderPass = vk.mainPass;
    mrp.framebuffer = vk.mainFB;
    mrp.renderArea = { {0, 0}, {(uint32_t)g_screenW, (uint32_t)g_screenH} };
    mrp.clearValueCount = 1;
    mrp.pClearValues = &clear;
    vkCmdBeginRenderPass(vk.cmd, &mrp, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.waterPipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.waterPipeLayout,
                            0, 1, &vk.waterGfxSet, 0, nullptr);
    vkCmdDraw(vk.cmd, 3, 1, 0, 0);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.sprayPipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.sprayPipeLayout,
                            0, 1, &vk.sprayGfxSet, 0, nullptr);
    vkCmdDraw(vk.cmd, g_activeN + kReserve, 1, 0, 0);
    vkCmdBindPipeline(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.residuePipe);
    vkCmdBindDescriptorSets(vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.residuePipeLayout,
                            0, 1, &vk.residueGfxSet, 0, nullptr);
    vkCmdDraw(vk.cmd, kMaxResidue, 1, 0, 0);
    // bubble sprites removed: cavities in the metaball field ARE the bubbles
    vkCmdEndRenderPass(vk.cmd);

    // ---- readback ----
    VkImageMemoryBarrier b2{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b2.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b2.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b2.image = vk.offscreen.img;
    b2.subresourceRange = colorRange;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b2);
    VkBufferImageCopy dl{};
    dl.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    dl.imageExtent = { (uint32_t)g_screenW, (uint32_t)g_screenH, 1 };
    vkCmdCopyImageToBuffer(vk.cmd, vk.offscreen.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vk.readback.buf, 1, &dl);
    VkBufferCopy bc[2]{};
    bc[0].srcOffset = 0;
    bc[0].dstOffset = 0;
    bc[0].size = (VkDeviceSize)g_activeN * 16;
    bc[1].srcOffset = (VkDeviceSize)kMaxParticles * 16;
    bc[1].dstOffset = (VkDeviceSize)kMaxParticles * 16;
    bc[1].size = (VkDeviceSize)g_activeN * 16;
    VkBufferMemoryBarrier db{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    db.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    db.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    db.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    db.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    db.buffer = vk.partBuf.buf;
    db.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(vk.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &db, 0, nullptr);
    vkCmdCopyBuffer(vk.cmd, vk.partBuf.buf, vk.dbgBuf.buf, 2, bc);
    VkBufferCopy bbc{ 0, 0, (VkDeviceSize)kMaxBubbles * 32 };
    vkCmdCopyBuffer(vk.cmd, vk.bubbleBuf.buf, vk.bubDbg.buf, 1, &bbc);
    VkBufferCopy sbc{ 0, 0, 4096 };
    vkCmdCopyBuffer(vk.cmd, vk.siteBuf.buf, vk.bubDbg.buf, 1, &sbc);
    VkBufferCopy cbc{ 0, 4096, 8 };
    vkCmdCopyBuffer(vk.cmd, vk.siteCntBuf.buf, vk.bubDbg.buf, 1, &cbc);
    VK_CHECK(vkEndCommandBuffer(vk.cmd));

    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &vk.cmd;
    VK_CHECK(vkQueueSubmit(vk.queue, 1, &si, vk.fence));
    VK_CHECK(vkWaitForFences(vk.dev, 1, &vk.fence, VK_TRUE, 2000000000ULL));
    VK_CHECK(vkResetFences(vk.dev, 1, &vk.fence));

    static int dbgCounter = 0;
    if (++dbgCounter >= 30) {
        dbgCounter = 0;
        const float* pv = (const float*)vk.dbgBuf.mapped;
        const float* aux = pv + (size_t)kMaxParticles * 4;
        int air = 0, right = 0, left = 0;
        double sumY = 0, sumRho = 0;
        for (int i = 0; i < g_activeN; i++) {
            float x = pv[i * 4], y = pv[i * 4 + 1];
            float rho = aux[i * 4];
            if (x < -500) continue;
            sumY += y; sumRho += rho;
            if (y < g_screenH - 120) air++;
            if (x > g_screenW - 30) right++;
            if (x < 30) left++;
        }
        const float* bs = (const float*)vk.bubDbg.mapped + (size_t)kMaxBubbles * 4;
        const uint32_t* cntDbg = (const uint32_t*)((const char*)vk.bubDbg.mapped + 4096);
        int aliveB = 0, fresh = 0, old = 0;
        float minL = 1e9f, maxL = -1e9f;
        for (int i = 0; i < kMaxBubbles; i++) {
            float L = bs[i * 4];
            if (L > 0.0f) {
                aliveB++;
                if (L > 1.3f) fresh++;
                if (L < 0.3f) old++;
                if (L < minL) minL = L;
                if (L > maxL) maxL = L;
            }
        }
        FILE* dbg = nullptr;
        fopen_s(&dbg, (ExeDir() + "\\water_debug.log").c_str(), "a");
        if (dbg) {
            fprintf(dbg, "t=%.2f fps=%.1f heat=%.2f bub=%d fresh=%d old=%d life[%.2f,%.2f] prob=%.2e spawn=%u air=%d meanY=%.1f rho=%.2f\n",
                    in.time, 1.0f / in.dtRaw, in.heat, aliveB, fresh, old,
                    aliveB ? minL : 0.0f, aliveB ? maxL : 0.0f, bp.spawnProb, cntDbg[1], air,
                    sumY / g_activeN, sumRho / g_activeN);
            fclose(dbg);
        }
        FILE* dbg2 = nullptr;
        fopen_s(&dbg2, (ExeDir() + "\\water_debug.log").c_str(), "a");
        if (dbg2) {
            fprintf(dbg2, "  body=%d tris=%d hull=%d pos=(%.1f,%.1f) ang=%.2f v=(%.1f,%.1f) va=%.2f sub=%.3f scale=%.1f dens=%.2f col=(%.2f,%.2f,%.2f)\n",
                    g_body.active ? 1 : 0, (int)g_model.tris.size(), (int)g_model.hull.size(),
                    g_body.pos.x, g_body.pos.y, g_body.ang, g_body.vel.x, g_body.vel.y,
                    g_body.va, g_body.subFrac, g_body.scalePx, g_body.density,
                    g_model.col[0], g_model.col[1], g_model.col[2]);
            fclose(dbg2);
        }
    }
}

// ---------------------------------------------------------------------------
// GDI capture + layered composition
// ---------------------------------------------------------------------------
struct Gdi {
    HDC screenDC = nullptr;
    HDC captureDC = nullptr, layeredDC = nullptr;
    HBITMAP captureBmp = nullptr, layeredBmp = nullptr;
    void* captureBits = nullptr;
    void* layeredBits = nullptr;
};
static Gdi gdi;

static HBITMAP MakeTopDownDib(HDC dc, int w, int h, void** bits) {
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, bits, nullptr, 0);
}

static void InitGdi() {
    gdi.screenDC = GetDC(nullptr);
    gdi.captureDC = CreateCompatibleDC(gdi.screenDC);
    gdi.captureBmp = MakeTopDownDib(gdi.screenDC, g_screenW, g_screenH, &gdi.captureBits);
    SelectObject(gdi.captureDC, gdi.captureBmp);
    gdi.layeredDC = CreateCompatibleDC(gdi.screenDC);
    gdi.layeredBmp = MakeTopDownDib(gdi.screenDC, g_screenW, g_screenH, &gdi.layeredBits);
    SelectObject(gdi.layeredDC, gdi.layeredBmp);
}

static void CaptureDesktop() {
    BitBlt(gdi.captureDC, 0, 0, g_screenW, g_screenH, gdi.screenDC, 0, 0, SRCCOPY);
    int back = 1 - readyStage;
    memcpy(vk.staging[back].mapped, gdi.captureBits, (size_t)g_screenW * g_screenH * 4);
    InterlockedExchange(&readyStage, back);
    InterlockedIncrement(&stageSeq);
}

static DWORD WINAPI CaptureThread(LPVOID) {
    while (g_running) {
        CaptureDesktop();
        Sleep(30);
    }
    return 0;
}

// CPU heat: ACPI thermal zones via WMI (root\wmi); falls back to CPU load
// as a temperature proxy when no thermal zone is exposed. 45C->0, 95C->1.
static DWORD WINAPI TempThread(LPVOID) {
    if (g_heatOverride >= 0.0f) return 0;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT,
                         RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);
    IWbemLocator* loc = nullptr;
    CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                     IID_IWbemLocator, (void**)&loc);
    IWbemServices* svc = nullptr;
    if (loc) {
        loc->ConnectServer(_bstr_t(L"ROOT\\WMI"), nullptr, nullptr, nullptr,
                           0, nullptr, nullptr, &svc);
        loc->Release();
    }
    if (svc)
        CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                          RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                          nullptr, EOAC_NONE);
    ULARGE_INTEGER pi{}, pk{}, pu{};
    bool havePrev = false;
    while (g_running) {
        float target = -1.0f;
        if (svc) {
            IEnumWbemClassObject* en = nullptr;
            svc->ExecQuery(_bstr_t(L"WQL"),
                           _bstr_t(L"SELECT CurrentTemperature FROM MSAcpi_ThermalZoneTemperature"),
                           WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                           nullptr, &en);
            if (en) {
                IWbemClassObject* obj = nullptr;
                ULONG ret = 0;
                float maxC = -1.0f;
                while (en->Next(WBEM_INFINITE, 1, &obj, &ret) == S_OK && ret) {
                    VARIANT v;
                    VariantInit(&v);
                    if (obj->Get(L"CurrentTemperature", 0, &v, nullptr, nullptr) == S_OK &&
                        v.vt == VT_I4) {
                        float c = v.lVal / 10.0f - 273.15f;
                        if (c > maxC && c > 0.0f && c < 120.0f) maxC = c;
                    }
                    VariantClear(&v);
                    obj->Release();
                }
                en->Release();
                if (maxC > 0.0f)
                    target = fminf(fmaxf((maxC - 45.0f) / 50.0f, 0.0f), 1.0f);
            }
        }
        if (target < 0.0f) {
            FILETIME idle, kern, user;
            GetSystemTimes(&idle, &kern, &user);
            ULARGE_INTEGER i, k, u;
            i.LowPart = idle.dwLowDateTime; i.HighPart = idle.dwHighDateTime;
            k.LowPart = kern.dwLowDateTime; k.HighPart = kern.dwHighDateTime;
            u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
            if (havePrev) {
                double di = (double)(i.QuadPart - pi.QuadPart);
                double dk = (double)(k.QuadPart - pk.QuadPart);
                double du = (double)(u.QuadPart - pu.QuadPart);
                double busy = 1.0 - di / fmax(dk + du, 1.0);
                float pseudoC = 35.0f + (float)busy * 55.0f;
                target = fminf(fmaxf((pseudoC - 45.0f) / 50.0f, 0.0f), 1.0f);
            }
            pi = i; pk = k; pu = u;
            havePrev = true;
        }
        if (target >= 0.0f) {
            float cur = g_heat;
            g_heat = cur + (target - cur) * 0.25f;
        }
        Sleep(2000);
    }
    if (svc) svc->Release();
    CoUninitialize();
    return 0;
}

using namespace Gdiplus;

// ---- environment reflection source: sky wallpaper (left) + live camera (right) ----
static std::vector<BYTE> g_envPix;          // 512x256 BGRA panorama sampled by BodyDraw
static std::vector<BYTE> g_camPix;          // latest camera frame (BGRA, top-down)
static int g_camW = 0, g_camH = 0;
static volatile bool g_camReady = false, g_camRun = true;
static CRITICAL_SECTION g_camCs;
static HANDLE g_camThread = nullptr;

static DWORD WINAPI CamThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) { CoUninitialize(); return 0; }
    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 1);
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devs = nullptr; UINT32 dn = 0;
    MFEnumDeviceSources(attr, &devs, &dn);
    IMFMediaSource* src = nullptr;
    if (dn > 0) devs[0]->ActivateObject(IID_IMFMediaSource, (void**)&src);
    if (attr) attr->Release();
    if (devs) { for (UINT32 i = 0; i < dn; i++) devs[i]->Release(); CoTaskMemFree(devs); }
    if (!src) { MFShutdown(); CoUninitialize(); return 0; }   // no camera / permission denied
    IMFSourceReader* rd = nullptr;
    if (FAILED(MFCreateSourceReaderFromMediaSource(src, nullptr, &rd))) {
        src->Release(); MFShutdown(); CoUninitialize(); return 0;
    }
    IMFMediaType* mt = nullptr; MFCreateMediaType(&mt);
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    bool rgb = SUCCEEDED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt));
    if (!rgb) {
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (FAILED(rd->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt))) {
            mt->Release(); rd->Release(); src->Release(); MFShutdown(); CoUninitialize(); return 0;
        }
    }
    mt->Release();
    IMFMediaType* cur = nullptr;
    rd->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur);
    UINT32 fw = 0, fh = 0;
    MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &fw, &fh);
    // NV12 Y plane is 1 byte/pixel, RGB32 is 4: a wrong default puts the UV plane out of bounds
    UINT32 stride = MFGetAttributeUINT32(cur, MF_MT_DEFAULT_STRIDE, rgb ? fw * 4 : fw);
    cur->Release();
    if (fw == 0 || fh == 0) { rd->Release(); src->Release(); MFShutdown(); CoUninitialize(); return 0; }
    EnterCriticalSection(&g_camCs);
    g_camPix.resize((size_t)fw * fh * 4);
    g_camW = (int)fw; g_camH = (int)fh;
    LeaveCriticalSection(&g_camCs);
    while (g_camRun) {
        DWORD si = 0, fl = 0; LONGLONG ts = 0; IMFSample* sm = nullptr;
        HRESULT hr = rd->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &si, &fl, &ts, &sm);
        if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (sm) {
            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sm->ConvertToContiguousBuffer(&buf))) {
                BYTE* p = nullptr; DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&p, nullptr, &len))) {
                    UINT32 as = stride > 0 ? stride : (UINT32)-(INT32)stride;
                    size_t need = rgb ? (size_t)as * fh : (size_t)as * fh * 3 / 2;
                    if (len >= need) {
                        EnterCriticalSection(&g_camCs);
                        if (rgb) {
                            for (UINT32 y = 0; y < fh; y++) {
                                const BYTE* srow = p + (size_t)(stride > 0 ? (fh - 1 - y) : y) * as;
                                memcpy(g_camPix.data() + (size_t)y * fw * 4, srow, (size_t)fw * 4);
                            }
                        } else {
                            const BYTE* Y = p; const BYTE* UV = p + (size_t)as * fh;
                            for (UINT32 y = 0; y < fh; y++) {
                                BYTE* drow = g_camPix.data() + (size_t)y * fw * 4;
                                for (UINT32 x = 0; x < fw; x++) {
                                    int yy = Y[(size_t)y * as + x];
                                    int uu = UV[(size_t)(y / 2) * as + (x / 2) * 2] - 128;
                                    int vv = UV[(size_t)(y / 2) * as + (x / 2) * 2 + 1] - 128;
                                    int r = yy + (int)(1.402f * vv);
                                    int gg = yy - (int)(0.344f * uu + 0.714f * vv);
                                    int b = yy + (int)(1.772f * uu);
                                    drow[x * 4 + 0] = (BYTE)std::clamp(b, 0, 255);
                                    drow[x * 4 + 1] = (BYTE)std::clamp(gg, 0, 255);
                                    drow[x * 4 + 2] = (BYTE)std::clamp(r, 0, 255);
                                    drow[x * 4 + 3] = 255;
                                }
                            }
                        }
                        g_camReady = true;
                        LeaveCriticalSection(&g_camCs);
                    }
                    buf->Unlock();
                }
                buf->Release();
            }
            sm->Release();
        }
        Sleep(33);
    }
    rd->Release(); src->Release();
    MFShutdown(); CoUninitialize();
    return 0;
}

static void EnvInit() {
    const int EW = 512, EH = 256;
    InitializeCriticalSection(&g_camCs);
    g_envPix.assign((size_t)EW * EH * 4, 0);
    WCHAR wp[MAX_PATH] = L"";
    SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, wp, 0);
    Bitmap sky(wp);
    Bitmap env(EW, EH, PixelFormat32bppARGB);
    Graphics g(&env);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    if (sky.GetLastStatus() == Ok) {
        // the wallpaper is half sky: crop its top (sky) half as the sky side
        REAL sw = (REAL)sky.GetWidth(), sh = (REAL)sky.GetHeight() * 0.5f;
        g.DrawImage(&sky, RectF(0, 0, 256, 256), 0, 0, sw, sh, UnitPixel);
        g.DrawImage(&sky, RectF(256, 0, 256, 256), 0, 0, sw, sh, UnitPixel);   // until the camera opens
    } else {
        LinearGradientBrush sb(RectF(0, 0, (float)EW, (float)EH),
                               Color(255, 110, 175, 240), Color(255, 225, 242, 255), LinearGradientModeVertical);
        g.FillRectangle(&sb, 0, 0, EW, EH);
    }
    Rect lr(0, 0, EW, EH);
    BitmapData bd;
    env.LockBits(&lr, ImageLockModeRead, PixelFormat32bppARGB, &bd);
    for (int y = 0; y < EH; y++)
        memcpy(g_envPix.data() + (size_t)y * EW * 4, (BYTE*)bd.Scan0 + (size_t)y * bd.Stride, (size_t)EW * 4);
    env.UnlockBits(&bd);
    g_envBits = g_envPix.data(); g_envW = EW; g_envH = EH;
    g_camThread = CreateThread(nullptr, 0, CamThread, nullptr, 0, nullptr);
}

// blit the mirrored camera frame into the right half of the panorama each frame
static void EnvUpdate() {
    g_reflK = g_user.refl > 1.0f ? 1.0f : g_user.refl;
    if (!g_camReady) return;
    EnterCriticalSection(&g_camCs);
    if (g_camW > 0 && g_camH > 0) {
        const int EW = 512, EH = 256, HW = 256;
        for (int y = 0; y < EH; y++) {
            int sy = y * g_camH / EH;
            BYTE* drow = g_envPix.data() + ((size_t)y * EW + HW) * 4;
            const BYTE* srow = g_camPix.data() + (size_t)sy * g_camW * 4;
            for (int x = 0; x < HW; x++) {
                int sx = (HW - 1 - x) * g_camW / HW;
                const BYTE* s = srow + (size_t)sx * 4;
                BYTE* d = drow + (size_t)x * 4;
                d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
            }
        }
    }
    LeaveCriticalSection(&g_camCs);
}

// ---- water-park hardware art: 3D glass tube / glass dome port / steel spray nozzle ----
static void ArtPipe(Graphics& g, const WorldObj& o, float tt) {
    GraphicsState st = g.Save();
    g.TranslateTransform(o.pos.x, o.pos.y);
    g.RotateTransform(atan2f(o.dir.y, o.dir.x) * 57.29578f);
    float L = o.halfLen, r = o.r;
    float depth = r * 0.55f;          // trough floor line (local +y); top side open
    float lip = -r * 0.45f;           // back-wall rim height
    float slab = r * 0.30f;           // floor glass thickness
    // back wall: faint glass panel, water renders in front of it
    RectF br(-L, lip, 2 * L, depth - lip);
    LinearGradientBrush tb(br, Color(70, 190, 225, 245), Color(110, 120, 170, 200), LinearGradientModeVertical);
    g.FillRectangle(&tb, br);
    // shimmer riding the floor while the pump carries water
    if (o.on && L > 30) {
        for (int k = 0; k < 3; k++) {
            float ph = fmodf(tt * 0.5f + k / 3.0f, 1.0f);
            float x = -L + 10 + ph * (2 * L - 40);
            int al = (int)(150 * sinf(ph * 3.14159f));
            Pen sp(Color(al, 235, 248, 255), 2.5f);
            sp.SetStartCap(LineCapRound); sp.SetEndCap(LineCapRound);
            g.DrawLine(&sp, x, depth - 5, x + 16, depth - 5);
        }
    }
    // coupling collars along the channel
    float seg = 5 * r; if (seg < 80) seg = 80;
    for (float x = -L + seg; x < L - seg * 0.5f; x += seg) {
        SolidBrush cb2(Color(60, 235, 245, 255));
        g.FillRectangle(&cb2, x - 3, lip, 6.0f, depth + slab - lip);
        Pen ce(Color(120, 250, 252, 255), 1.0f);
        g.DrawRectangle(&ce, x - 3, lip, 6.0f, depth + slab - lip);
    }
    // floor slab: solid glass base that catches the water
    RectF fr2(-L, depth, 2 * L, slab);
    LinearGradientBrush fb(fr2, Color(210, 205, 232, 250), Color(170, 120, 170, 200), LinearGradientModeVertical);
    g.FillRectangle(&fb, fr2);
    // closed inlet end A: glass cap wall
    RectF cap(-L - r * 0.22f, lip, r * 0.30f, depth + slab - lip);
    SolidBrush cb(Color(190, 205, 232, 250));
    g.FillRectangle(&cb, cap);
    Pen cep(Color(230, 245, 250, 255), 1.2f);
    g.DrawRectangle(&cep, cap);
    // open outlet end B: small pouring lip, no wall
    Pen bl(Color(200, 235, 245, 255), 1.6f);
    bl.SetStartCap(LineCapRound); bl.SetEndCap(LineCapRound);
    g.DrawLine(&bl, L, depth + slab, L + r * 0.2f, depth + slab + r * 0.12f);
    // rim highlights: back-wall top edge + floor top edge
    Pen ol(Color(200, 235, 245, 255), 1.5f);
    g.DrawLine(&ol, -L, lip, L, lip);
    Pen fe(Color(235, 248, 252, 255), 1.3f);
    g.DrawLine(&fe, -L, depth, L, depth);
    g.Restore(st);
}

// identical semicircular glass port: outlet spouts, inlet sucks (behavior differs, look same)
static void ArtGlassDome(Graphics& g, const WorldObj& o) {
    GraphicsState st = g.Save();
    g.TranslateTransform(o.pos.x, o.pos.y);
    g.RotateTransform(atan2f(o.dir.y, o.dir.x) * 57.29578f);
    float r = o.r;
    GraphicsPath dome;
    dome.AddArc(-r, -r, 2 * r, 2 * r, 270, 180);
    dome.CloseFigure();
    RectF br(-r, -r, 2 * r, 2 * r);
    LinearGradientBrush gb(br, Color(150, 190, 225, 245), Color(160, 120, 170, 200), LinearGradientModeVertical);
    Color ic[5] = { Color(150, 190, 225, 245), Color(60, 215, 238, 252), Color(175, 255, 255, 255), Color(50, 200, 230, 246), Color(160, 120, 170, 200) };
    REAL ip[5] = { 0.0f, 0.18f, 0.32f, 0.55f, 1.0f };
    gb.SetInterpolationColors(ic, ip, 5);
    g.FillPath(&gb, &dome);
    // specular spot on the curved glass
    SolidBrush sp(Color(160, 255, 255, 255));
    g.FillEllipse(&sp, 0.12f * r, -0.62f * r, 0.5f * r, 0.3f * r);
    // glass rim + flat mounting base
    Pen rim(Color(230, 240, 248, 255), 2.0f);
    g.DrawPath(&rim, &dome);
    SolidBrush mb(Color(255, 150, 158, 170));
    g.FillRectangle(&mb, -0.16f * r, -r, 0.16f * r, 2 * r);
    Pen me(Color(200, 20, 26, 34), 1.2f);
    g.DrawRectangle(&me, -0.16f * r, -r, 0.16f * r, 2 * r);
    g.Restore(st);
}

static void ArtNozzle(Graphics& g, const WorldObj& o, float tt) {
    GraphicsState st = g.Save();
    g.TranslateTransform(o.pos.x, o.pos.y);
    g.RotateTransform(atan2f(o.dir.y, o.dir.x) * 57.29578f);
    float r = o.r;
    Color mc[4] = { Color(255, 96, 104, 116), Color(255, 226, 232, 238), Color(255, 128, 138, 150), Color(255, 48, 54, 62) };
    REAL mp[4] = { 0.0f, 0.3f, 0.6f, 1.0f };
    // mount flange with bolts
    RectF fr(-1.55f * r, -1.15f * r, 0.55f * r, 2.3f * r);
    LinearGradientBrush mb(fr, mc[0], mc[3], LinearGradientModeVertical);
    mb.SetInterpolationColors(mc, mp, 4);
    GraphicsPath fpath; fpath.AddRectangle(fr);
    g.FillPath(&mb, &fpath);
    SolidBrush bolt(Color(255, 40, 46, 54));
    g.FillEllipse(&bolt, -1.38f * r, -0.95f * r, 0.22f * r, 0.22f * r);
    g.FillEllipse(&bolt, -1.38f * r, 0.73f * r, 0.22f * r, 0.22f * r);
    // tapered stainless nozzle body
    GraphicsPath cone;
    cone.AddLine(-1.0f * r, -0.95f * r, 0.55f * r, -0.62f * r);
    cone.AddLine(0.55f * r, -0.62f * r, 0.55f * r, 0.62f * r);
    cone.AddLine(0.55f * r, 0.62f * r, -1.0f * r, 0.95f * r);
    cone.CloseFigure();
    RectF cr(-1.0f * r, -0.95f * r, 1.55f * r, 1.9f * r);
    LinearGradientBrush cb(cr, mc[0], mc[3], LinearGradientModeVertical);
    cb.SetInterpolationColors(mc, mp, 4);
    g.FillPath(&cb, &cone);
    // blue accent band clipped to the cone
    g.SetClip(&cone);
    SolidBrush band(Color(230, 38, 132, 214));
    g.FillRectangle(&band, -0.35f * r, -0.95f * r, 0.28f * r, 1.9f * r);
    g.ResetClip();
    // tip rim + dark opening (+ pulsing jet glow when on)
    SolidBrush rimB(Color(255, 170, 180, 192));
    g.FillEllipse(&rimB, 0.42f * r, -0.68f * r, 0.34f * r, 1.36f * r);
    SolidBrush hole(Color(255, 10, 16, 24));
    g.FillEllipse(&hole, 0.5f * r, -0.5f * r, 0.24f * r, 1.0f * r);
    if (o.on) {
        int al = 150 + (int)(60 * sinf(tt * 6.0f));
        SolidBrush jet(Color(al, 150, 215, 255));
        g.FillEllipse(&jet, 0.54f * r, -0.34f * r, 0.18f * r, 0.68f * r);
    }
    Pen gl(Color(120, 255, 255, 255), 2.0f);
    gl.SetStartCap(LineCapRound); gl.SetEndCap(LineCapRound);
    g.DrawLine(&gl, -0.9f * r, -0.68f * r, 0.4f * r, -0.44f * r);
    Pen ol(Color(200, 20, 26, 34), 1.3f);
    g.DrawPath(&ol, &cone);
    g.DrawPath(&ol, &fpath);
    g.Restore(st);
}

static bool ImportHit(M2 p) {
    if (!g_body.active || !g_model.loaded) return false;
    float dx = p.x - g_body.pos.x, dy = p.y - g_body.pos.y;
    float R = g_model.radius * g_body.scalePx + 6;
    return dx * dx + dy * dy < R * R;
}

// flexible hose from the toolbox side coupling to the draggable spray nozzle
static void DrawHose(Graphics& g, float tt) {
    M2 a;
    if (!HoseAnchor(a)) return;
    M2 aim = g_hoseAim;
    float r = 13;
    M2 back{ g_hosePos.x - aim.x * 1.55f * r, g_hosePos.y - aim.y * 1.55f * r };
    float dx = back.x - a.x, dy = back.y - a.y;
    float dist = sqrtf(dx * dx + dy * dy);
    float sag = dist * 0.22f; if (sag > 110) sag = 110;
    PointF p0(a.x, a.y), p3(back.x, back.y);
    PointF c1(a.x + dx * 0.25f, a.y + dy * 0.25f + sag * 0.9f);
    PointF c2(a.x + dx * 0.75f, a.y + dy * 0.75f + sag);
    GraphicsPath hp;
    hp.AddBezier(p0, c1, c2, p3);
    Pen outer(Color(255, 176, 180, 186), 13.0f);
    outer.SetStartCap(LineCapRound); outer.SetEndCap(LineCapRound);
    g.DrawPath(&outer, &hp);
    Pen mid(Color(255, 246, 247, 249), 9.0f);
    mid.SetStartCap(LineCapRound); mid.SetEndCap(LineCapRound);
    g.DrawPath(&mid, &hp);
    GraphicsPath gl;
    gl.AddBezier(PointF(p0.X, p0.Y - 2.5f), PointF(c1.X, c1.Y - 2.5f),
                 PointF(c2.X, c2.Y - 2.5f), PointF(p3.X, p3.Y - 2.5f));
    Pen gloss(Color(170, 255, 255, 255), 2.5f);
    g.DrawPath(&gloss, &gl);
    GraphicsPath sh;
    sh.AddBezier(PointF(p0.X, p0.Y + 3.0f), PointF(c1.X, c1.Y + 3.0f),
                 PointF(c2.X, c2.Y + 3.0f), PointF(p3.X, p3.Y + 3.0f));
    Pen shade(Color(80, 150, 155, 162), 2.0f);
    g.DrawPath(&shade, &sh);
    // steel coupling flange plugged into the toolbox side
    SolidBrush fb(Color(255, 150, 158, 170));
    g.FillRectangle(&fb, a.x - 3, a.y - 10, 10.0f, 20.0f);
    Pen fe(Color(200, 20, 26, 34), 1.2f);
    g.DrawRectangle(&fe, a.x - 3, a.y - 10, 10.0f, 20.0f);
    // spray nozzle (steel gun) + grab affordance ring
    WorldObj no;
    no.type = OT_FAUCET; no.pos = g_hosePos; no.dir = aim; no.r = r; no.on = g_hoseDrag;
    ArtNozzle(g, no, tt);
    POINT cp; GetCursorPos(&cp);
    float hx = cp.x - g_hosePos.x, hy = cp.y - g_hosePos.y;
    if (g_hoseDrag || hx * hx + hy * hy < 26 * 26) {
        Pen ring(Color(200, 255, 214, 90), 1.5f);
        ring.SetDashStyle(DashStyleDash);
        g.DrawEllipse(&ring, g_hosePos.x - 24, g_hosePos.y - 24, 48.0f, 48.0f);
    }
}

static void DrawWorldObjects() {
    Graphics g(gdi.layeredDC);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    float tt = (float)(GetTickCount64() % 600000) * 0.001f;
    for (int i = 0; i < kMaxWorld; i++) {
        const WorldObj& o = g_world[i];
        if (o.type < 0) continue;
        if (o.type == OT_FAUCET || o.type == OT_SINK) ArtGlassDome(g, o);
        else ArtPipe(g, o, tt);
        if (g_selWorld == i) {
            Pen sp(Color(255, 255, 214, 90), 1.5f);
            sp.SetDashStyle(DashStyleDash);
            float R = (o.type == OT_PIPE ? o.halfLen + o.r : o.r) + 10;
            g.DrawEllipse(&sp, o.pos.x - R, o.pos.y - R, 2 * R, 2 * R);
            if (o.type == OT_PIPE) {
                M2 ab[2] = { PipeA(o), PipeB(o) };
                for (int e = 0; e < 2; e++) {
                    SolidBrush hb(Color(255, 245, 247, 250));
                    g.FillEllipse(&hb, ab[e].x - 5, ab[e].y - 5, 10.0f, 10.0f);
                    Pen hp(Color(255, 76, 194, 255), 2.0f);
                    g.DrawEllipse(&hp, ab[e].x - 7, ab[e].y - 7, 14.0f, 14.0f);
                }
            }
        }
    }
    if (g_pipeStage == 1) {
        POINT cp; GetCursorPos(&cp);
        Pen pv(Color(200, 76, 194, 255), 2.0f);
        pv.SetDashStyle(DashStyleDash);
        g.DrawLine(&pv, g_pipeStart.x, g_pipeStart.y, (float)cp.x, (float)cp.y);
        SolidBrush sb2(Color(255, 245, 247, 250));
        g.FillEllipse(&sb2, g_pipeStart.x - 5, g_pipeStart.y - 5, 10.0f, 10.0f);
    }
    for (int i = 0; i < kMaxTBodies; i++) {
        if (!g_tb[i].used || g_selBody != i) continue;
        Pen sp(Color(255, 255, 214, 90), 1.5f);
        sp.SetDashStyle(DashStyleDash);
        float R = g_tb[i].model.radius * g_tb[i].body.scalePx + 8;
        g.DrawEllipse(&sp, g_tb[i].body.pos.x - R, g_tb[i].body.pos.y - R, 2 * R, 2 * R);
    }
    if (g_selImport && g_body.active && g_model.loaded) {
        Pen sp(Color(255, 255, 214, 90), 1.5f);
        sp.SetDashStyle(DashStyleDash);
        float R = g_model.radius * g_body.scalePx + 8;
        g.DrawEllipse(&sp, g_body.pos.x - R, g_body.pos.y - R, 2 * R, 2 * R);
    }
    DrawHose(g, tt);
}

static void CompositeToScreen() {
    memcpy(gdi.layeredBits, vk.readback.mapped, (size_t)g_screenW * g_screenH * 4);
    EnvUpdate();
    BodyDraw(g_body, g_model, gdi.layeredDC, gdi.layeredBits, g_screenW, g_screenH);
    for (int i = 0; i < kMaxTBodies; i++)
        if (g_tb[i].used)
            BodyDraw(g_tb[i].body, g_tb[i].model, gdi.layeredDC, gdi.layeredBits, g_screenW, g_screenH);
    DrawWorldObjects();
    POINT ptZero{ 0, 0 };
    SIZE size{ g_screenW, g_screenH };
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_hwnd, gdi.screenDC, &ptZero, &size, gdi.layeredDC, &ptZero,
                        0, &bf, ULW_ALPHA);
}

// ---------------------------------------------------------------------------
// window / tray / hotkey
// ---------------------------------------------------------------------------
static NOTIFYICONDATAW g_tray{};

static void AddTrayIcon() {
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = g_hwnd;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_tray.uCallbackMessage = WM_TRAYICON;
    g_tray.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
    wcscpy_s(g_tray.szTip, L"桌面粒子水 - 右键退出 (Ctrl+Shift+Q)");
    Shell_NotifyIconW(NIM_ADD, &g_tray);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY:
        if (wp == 1) g_running = false;
        if (wp == 2) TogglePanel();
        if (wp == 3) ToggleTool();
        return 0;
    case WM_TRAYICON:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, 1, L"退出桌面粒子水(&X)");
            AppendMenuW(menu, MF_STRING, 2, L"显示/隐藏水参数面板(&P)");
            AppendMenuW(menu, MF_STRING, 3, L"显示/隐藏工具箱(&T)");
            SetForegroundWindow(hwnd);
            POINT pt;
            GetCursorPos(&pt);
            UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
            if (cmd == 1) g_running = false;
            if (cmd == 2) TogglePanel();
            if (cmd == 3) ToggleTool();
            DestroyMenu(menu);
        }
        return 0;
    case WM_DISPLAYCHANGE:
        g_running = false;
        return 0;
    case WM_DESTROY:
        g_running = false;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---------------------------------------------------------------------------
// left control panel: modern dark rounded GDI+ self-drawn UI (collapsible)
// ---------------------------------------------------------------------------
using namespace Gdiplus;

static void PanelRoundRect(GraphicsPath& p, float x, float y, float w, float h, float r) {
    r = min(r, min(w, h) / 2);
    p.AddArc(x, y, 2 * r, 2 * r, 180, 90);
    p.AddArc(x + w - 2 * r, y, 2 * r, 2 * r, 270, 90);
    p.AddArc(x + w - 2 * r, y + h - 2 * r, 2 * r, 2 * r, 0, 90);
    p.AddArc(x, y + h - 2 * r, 2 * r, 2 * r, 90, 90);
    p.CloseFigure();
}
static bool PanelIn(float px, float py, float x, float y, float w, float h) {
    return px >= x && px <= x + w && py >= y && py <= y + h;
}
static int PanelHit(float px, float py, float w, float h, float s) {
    if (!g_panelOpen || w < 120 * s) return 10;
    if (PanelIn(px, py, w - 30 * s, 10 * s, 22 * s, 22 * s)) return 9;
    if (PanelIn(px, py, w - 56 * s, 10 * s, 22 * s, 22 * s)) return 8;
    for (int i = 0; i < 7; i++) {
        float y = (56 + i * 44) * s;
        if (PanelIn(px, py, 16 * s, y + 12 * s, w - 32 * s, 26 * s)) return i == 6 ? 16 : i;
    }
    if (PanelIn(px, py, w - 56 * s, 358 * s, 40 * s, 22 * s)) return 6;
    if (PanelIn(px, py, 16 * s, 394 * s, 120 * s, 30 * s)) return 7;
    if (PanelIn(px, py, 16 * s, 472 * s, w - 32 * s, 34 * s)) return 11;
    if (g_model.loaded) {
        for (int i = 0; i < 2; i++) {
            float y = (518 + i * 44) * s;
            if (PanelIn(px, py, 16 * s, y + 12 * s, w - 32 * s, 26 * s)) return 12 + i;
        }
        if (PanelIn(px, py, 16 * s, 604 * s, 116 * s, 30 * s)) return 14;
        if (PanelIn(px, py, 140 * s, 604 * s, 116 * s, 30 * s)) return 15;
    }
    float ffy = (g_model.loaded ? 640 : 514) * s;
    if (PanelIn(px, py, w - 56 * s, ffy - 6 * s, 40 * s, 22 * s)) return 17;
    return -1;
}
// particle-cap slider (1w..100w) sets the settled water volume
static void ApplyParticleCap() {
    const float spacing = kH / 2.5f;
    float cap = 10000.0f + 990000.0f * g_slider[8] / 100.0f;
    float h = cap * spacing * spacing / g_screenW;
    if (h < 8.0f) h = 8.0f;
    if (h > g_screenH * 0.85f) h = g_screenH * 0.85f;
    g_targetH = h;
    int n = (int)(g_screenW * h / (spacing * spacing));
    if (n > (int)cap) n = (int)cap;
    if (n < 2048) n = 2048;
    if (n > kMaxParticles - kReserve) n = kMaxParticles - kReserve;
    g_activeN = n;
}
static void PanelApplySlider(int i) {
    float p = g_slider[i];
    if (i == 0) g_user.visc = p / 100 * 0.9f;
    else if (i == 1) g_user.alpha = 0.5f + p / 100 * 0.5f;
    else if (i == 2) g_user.refr = p / 50;
    else if (i == 3) g_user.refl = p / 100 * 1.5f;
    else if (i == 4) g_user.bubMul = p / 50;
    else if (i == 5) g_user.heatSet = p / 100;
    else if (i == 6) g_body.density = 0.15f + p / 100 * 1.85f;
    else if (i == 7) g_body.scalePx = 30.0f + p / 100 * 170.0f;
    else if (i == 8) ApplyParticleCap();
}
static void PanelSliderFromX(int i, float px, float w, float s) {
    float f = (px - 16 * s) / (w - 32 * s);
    f = f < 0 ? 0 : (f > 1 ? 1 : f);
    if (i == 0 && f < 0.2f) f = 0.2f;   // viscosity floor: 20%
    g_slider[i] = f * 100;
    PanelApplySlider(i);
}
static int PanelSliderIndex(int hit) {
    if (hit >= 0 && hit <= 5) return hit;
    if (hit == 12) return 6;
    if (hit == 13) return 7;
    if (hit == 16) return 8;
    return -1;
}
static void ApplyModelParams() {
    g_body.density = 0.15f + g_slider[6] / 100 * 1.85f;
    g_body.scalePx = 30.0f + g_slider[7] / 100 * 170.0f;
}
// drop the model out from behind the control window: the panel stays above the
// water overlay, so the body is hidden until it falls past the panel's bottom edge
static void SpawnModelBody() {
    if (!g_model.loaded) return;
    ApplyModelParams();
    M2 at{ 150.0f, 220.0f };
    bool vis = g_panel && IsWindowVisible(g_panel);
    if (vis) {
        RECT wr{}; GetWindowRect(g_panel, &wr);
        at = { (wr.left + wr.right) * 0.5f, wr.top + (wr.bottom - wr.top) * 0.30f };
    }
    BodySpawn(g_body, at);
    if (vis) SetWindowPos(g_panel, HWND_TOPMOST, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
static void LoadModelFile(const wchar_t* path) {
    const wchar_t* ext = wcsrchr(path, L'.');
    Model m;
    bool ok = ext && lstrcmpiW(ext, L".obj") == 0 && LoadObjModel(path, m);
    FILE* lf = nullptr;
    fopen_s(&lf, (ExeDir() + "\\water_debug.log").c_str(), "a");
    if (lf) {
        fwprintf(lf, L"load: ok=%d tris=%d hull=%d path=%s\n", ok ? 1 : 0,
                 (int)m.tris.size(), (int)m.hull.size(), path);
        fclose(lf);
    }
    if (!ok) {
        g_modelMsg = L"无法解析该 OBJ 文件";
        if (g_panel) InvalidateRect(g_panel, nullptr, FALSE);
        return;
    }
    g_model = m;
    g_modelMsg.clear();
    SpawnModelBody();
    if (g_panel) { SetTimer(g_panel, 1, 15, nullptr); InvalidateRect(g_panel, nullptr, FALSE); }
}
static void ClearModel() {
    g_model = Model();
    g_body.active = false;
    g_modelMsg.clear();
    if (g_panel) { SetTimer(g_panel, 1, 15, nullptr); InvalidateRect(g_panel, nullptr, FALSE); }
}

// ---------------------------------------------------------------------------
// session persistence: settings + placed objects + water snapshot in one file
// ---------------------------------------------------------------------------
static bool g_waterRestored = false;
static std::string StatePath() { return ExeDir() + "\\DesktopWater.state"; }
struct SaveHead { uint32_t magic, ver; int32_t w, h, activeN; };

static void SaveState() {
    FILE* f = nullptr;
    if (fopen_s(&f, StatePath().c_str(), "wb") != 0 || !f) return;
    SaveHead hd{ 0x52545744u, 3, g_screenW, g_screenH, g_activeN };
    fwrite(&hd, sizeof(hd), 1, f);
    fwrite(&g_user, sizeof(g_user), 1, f);
    fwrite(&g_targetH, sizeof(g_targetH), 1, f);
    fwrite(g_slider, sizeof(g_slider), 1, f);
    int32_t ui[2] = { g_panelOpen ? 1 : 0, g_toolOpen ? 1 : 0 };
    fwrite(ui, sizeof(ui), 1, f);
    int32_t fl[2] = { g_panelFlow ? 1 : 0, g_toolFlow ? 1 : 0 };
    fwrite(fl, sizeof(fl), 1, f);
    fwrite(g_world, sizeof(g_world), 1, f);
    for (int i = 0; i < kMaxTBodies; i++) {
        const TBody& t = g_tb[i];
        int32_t meta[4] = { t.used ? 1 : 0, t.kind, t.mode, t.subdiv };
        fwrite(meta, sizeof(meta), 1, f);
        fwrite(&t.body, sizeof(Body), 1, f);
        fwrite(t.model.col, sizeof(float) * 3, 1, f);
    }
    int32_t loaded = g_model.loaded ? 1 : 0;
    fwrite(&loaded, 4, 1, f);
    uint32_t pl = (uint32_t)g_model.path.size();
    fwrite(&pl, 4, 1, f);
    if (pl) fwrite(g_model.path.data(), sizeof(wchar_t) * pl, 1, f);
    fwrite(&g_body, sizeof(Body), 1, f);
    fwrite(g_model.col, sizeof(float) * 3, 1, f);
    fwrite(vk.dbgBuf.mapped, sizeof(float) * 4, g_activeN, f);
    fclose(f);
}

static void RestoreState() {
    FILE* f = nullptr;
    if (fopen_s(&f, StatePath().c_str(), "rb") != 0 || !f) return;
    SaveHead hd{};
    bool ok = fread(&hd, sizeof(hd), 1, f) == 1 && hd.magic == 0x52545744u && hd.ver == 3;
    UserParams up{}; float th = 64; float sl[9]; int32_t ui[2]; int32_t fl[2] = { 1, 1 };
    WorldObj wo[kMaxWorld];
    struct TBRec { int32_t meta[4]; Body body; float col[3]; };
    TBRec tr[kMaxTBodies];
    int32_t loaded = 0; uint32_t pl = 0; std::wstring path;
    Body ib{}; float ic[3] = { 0.86f, 0.62f, 0.36f };
    if (ok) ok = fread(&up, sizeof(up), 1, f) == 1 && fread(&th, 4, 1, f) == 1 &&
                 fread(sl, sizeof(sl), 1, f) == 1 && fread(ui, sizeof(ui), 1, f) == 1 &&
                 fread(fl, sizeof(fl), 1, f) == 1 && fread(wo, sizeof(wo), 1, f) == 1;
    for (int i = 0; i < kMaxTBodies && ok; i++) ok = fread(&tr[i], sizeof(TBRec), 1, f) == 1;
    if (ok) {
        ok = fread(&loaded, 4, 1, f) == 1 && fread(&pl, 4, 1, f) == 1 && pl < 4096;
        if (ok && pl) { path.resize(pl); ok = fread(&path[0], sizeof(wchar_t) * pl, 1, f) == 1; }
        ok = ok && fread(&ib, sizeof(Body), 1, f) == 1 && fread(ic, 12, 1, f) == 1;
    }
    // the water snapshot only fits when the screen size is unchanged
    bool sameScreen = hd.w == g_screenW && hd.h == g_screenH;
    int an = hd.activeN;
    if (an < 2048) an = 2048; if (an > kMaxParticles - kReserve) an = kMaxParticles - kReserve;
    std::vector<float> pv;
    if (ok && sameScreen) {
        pv.resize((size_t)an * 4);
        ok = fread(pv.data(), sizeof(float) * 4, an, f) == (size_t)an;
        for (int i = 0; ok && i < an; i++) {
            float x = pv[i * 4], y = pv[i * 4 + 1];
            if (!(x >= -1001.0f && x <= g_screenW + 1.0f && y >= -1001.0f && y <= g_screenH + 1.0f)) ok = false;
        }
    }
    fclose(f);
    if (!ok) return;
    g_user = up;
    g_targetH = th < 8.0f ? 8.0f : (th > g_screenH * 0.5f ? g_screenH * 0.5f : th);
    memcpy(g_slider, sl, sizeof(sl));
    if (g_slider[0] < 20.0f) g_slider[0] = 20.0f;
    g_panelOpen = ui[0] != 0; g_toolOpen = ui[1] != 0;
    g_panelFlow = fl[0] != 0; g_toolFlow = fl[1] != 0;
    ApplyParticleCap();
    for (int i = 0; i < kMaxWorld; i++) {
        WorldObj o = wo[i];
        if (o.type < -1 || o.type > OT_SPHERE) o = WorldObj();
        o.pos.x = fmaxf(0.0f, fminf(o.pos.x, (float)g_screenW));
        o.pos.y = fmaxf(0.0f, fminf(o.pos.y, (float)g_screenH));
        g_world[i] = o;
    }
    for (int i = 0; i < kMaxTBodies; i++) {
        TBody& t = g_tb[i];
        t = TBody();
        if (!tr[i].meta[0]) continue;
        int kind = tr[i].meta[1], lv = tr[i].meta[3];
        if (kind != OT_BOX && kind != OT_SPHERE) continue;
        if (lv < 1) lv = 1; if (lv > 5) lv = 5;
        bool mok = (kind == OT_BOX) ? MakeBoxModel(t.model) : MakeSphereModel(t.model, lv);
        if (!mok) continue;
        t.used = true; t.kind = kind; t.mode = tr[i].meta[2]; t.subdiv = lv;
        t.body = tr[i].body;
        t.body.pos.x = fmaxf(0.0f, fminf(t.body.pos.x, (float)g_screenW));
        t.body.pos.y = fmaxf(0.0f, fminf(t.body.pos.y, (float)g_screenH));
        t.model.col[0] = tr[i].col[0]; t.model.col[1] = tr[i].col[1]; t.model.col[2] = tr[i].col[2];
    }
    if (loaded && !path.empty()) {
        Model m;
        if (LoadObjModel(path.c_str(), m)) {
            g_model = m;
            g_model.col[0] = ic[0]; g_model.col[1] = ic[1]; g_model.col[2] = ic[2];
            g_body = ib;
            if (g_panel) { SetTimer(g_panel, 1, 15, nullptr); InvalidateRect(g_panel, nullptr, FALSE); }
        }
    }
    if (!pv.empty()) {
        g_activeN = an;
        // dedicated upload buffer: a 100w snapshot can exceed the screen-sized staging
        Buffer up{};
        CreateBuffer((VkDeviceSize)an * 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, up, true);
        memcpy(up.mapped, pv.data(), sizeof(float) * 4 * an);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_CHECK(vkBeginCommandBuffer(vk.cmd, &bi));
        VkBufferCopy bc{ 0, 0, (VkDeviceSize)an * 16 };
        vkCmdCopyBuffer(vk.cmd, up.buf, vk.partBuf.buf, 1, &bc);
        VK_CHECK(vkEndCommandBuffer(vk.cmd));
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1; si.pCommandBuffers = &vk.cmd;
        VK_CHECK(vkQueueSubmit(vk.queue, 1, &si, vk.fence));
        VK_CHECK(vkWaitForFences(vk.dev, 1, &vk.fence, VK_TRUE, UINT64_MAX));
        VK_CHECK(vkResetFences(vk.dev, 1, &vk.fence));
        vkUnmapMemory(vk.dev, up.mem);
        vkDestroyBuffer(vk.dev, up.buf, nullptr);
        vkFreeMemory(vk.dev, up.mem, nullptr);
        g_waterRestored = true;
    }
    if (g_panel) { SetTimer(g_panel, 1, 15, nullptr); InvalidateRect(g_panel, nullptr, FALSE); }
    if (g_tool) { SetTimer(g_tool, 1, 15, nullptr); InvalidateRect(g_tool, nullptr, FALSE); }
}
static void PickModelFile(HWND owner) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{ sizeof(ofn) };
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"OBJ 模型 (*.obj)\0*.obj\0所有文件\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) LoadModelFile(file);
}

static void PanelDrawSlider(Graphics& g, Gdiplus::Font& fLab, Gdiplus::Font& fSmall,
                            int hit, int si, float y, float w, float s,
                            const wchar_t* label, const wchar_t* value, bool dis) {
    SolidBrush txt(Color(255, 232, 234, 237)), sub(Color(255, 154, 160, 166)), acc(Color(255, 76, 194, 255));
    RectF lr(16 * s, y, w - 90 * s, 18 * s);
    g.DrawString(label, -1, &fLab, lr, nullptr, dis ? &sub : &txt);
    StringFormat sfFar; sfFar.SetAlignment(StringAlignmentFar);
    RectF vr(w - 70 * s, y, 54 * s, 18 * s);
    g.DrawString(value, -1, &fSmall, vr, &sfFar, dis ? &sub : &acc);
    float tx = 16 * s, tw = w - 32 * s, ty = y + 24 * s, th = 4 * s;
    GraphicsPath tp; PanelRoundRect(tp, tx, ty, tw, th, 2 * s);
    SolidBrush tb(dis ? Color(255, 40, 42, 48) : Color(255, 51, 54, 62));
    g.FillPath(&tb, &tp);
    float f = g_slider[si] / 100;
    if (f > 0.01f) {
        GraphicsPath fp; PanelRoundRect(fp, tx, ty, max(tw * f, th), th, 2 * s);
        if (dis) g.FillPath(&tb, &fp);
        else {
            LinearGradientBrush fb(RectF(tx, ty, tw * f, th), Color(255, 76, 194, 255), Color(255, 127, 212, 255), LinearGradientModeHorizontal);
            g.FillPath(&fb, &fp);
        }
    }
    float cx = tx + tw * f, cy = ty + th / 2;
    float rr = (g_hover == hit || g_drag == hit) ? 7 * s : 6 * s;
    SolidBrush wh(Color(255, 245, 247, 250));
    g.FillEllipse(&wh, cx - rr, cy - rr, 2 * rr, 2 * rr);
    Pen rp(dis ? Color(255, 90, 94, 102) : Color(255, 76, 194, 255), 2 * s);
    g.DrawEllipse(&rp, cx - rr, cy - rr, 2 * rr, 2 * rr);
}
static void PanelDrawButton(Graphics& g, Gdiplus::Font& fLab, int hit,
                            float x, float y, float bw, float bh, float s, const wchar_t* text) {
    GraphicsPath bp; PanelRoundRect(bp, x, y, bw, bh, 8 * s);
    SolidBrush bb(Color(255, g_hover == hit ? 46 : 38, g_hover == hit ? 50 : 41, g_hover == hit ? 59 : 48));
    g.FillPath(&bb, &bp);
    Pen bd(Color(255, 62, 66, 74), 1.0f);
    g.DrawPath(&bd, &bp);
    StringFormat cen; cen.SetAlignment(StringAlignmentCenter); cen.SetLineAlignment(StringAlignmentCenter);
    SolidBrush txt(Color(255, 232, 234, 237));
    RectF r(x, y, bw, bh);
    g.DrawString(text, -1, &fLab, r, &cen, &txt);
}

static void PanelPaint(HWND hwnd, HDC hdc) {
    RECT rc; GetClientRect(hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    float s = g_ps;
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
    {
        Graphics g(mem);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.Clear(Color(0, 0, 0, 0));
        bool open = g_panelOpen && w > 120 * s;
        GraphicsPath bg; PanelRoundRect(bg, 0.5f, 0.5f, w - 1.0f, h - 1.0f, open ? 12 * s : 14 * s);
        SolidBrush bgB(Color(255, 27, 29, 34));
        g.FillPath(&bgB, &bg);
        Pen border(Color(255, 58, 61, 69), 1.0f);
        g.DrawPath(&border, &bg);
        Gdiplus::Font fTitle(L"Microsoft YaHei UI", 13 * s, FontStyleBold, UnitPixel);
        Gdiplus::Font fLab(L"Microsoft YaHei UI", 12 * s, FontStyleRegular, UnitPixel);
        Gdiplus::Font fSmall(L"Microsoft YaHei UI", 10 * s, FontStyleRegular, UnitPixel);
        SolidBrush txt(Color(255, 232, 234, 237));
        SolidBrush sub(Color(255, 154, 160, 166));
        SolidBrush acc(Color(255, 76, 194, 255));
        if (!open) {
            float cx = w / 2, cy = h / 2;
            PointF tri[3] = { { cx, cy - 11 * s }, { cx - 6.2f * s, cy + 1 * s }, { cx + 6.2f * s, cy + 1 * s } };
            g.FillPolygon(&acc, tri, 3);
            g.FillEllipse(&acc, cx - 7 * s, cy - 3 * s, 14 * s, 14 * s);
        } else {
            g.FillEllipse(&acc, 16 * s, 18 * s, 8 * s, 8 * s);
            RectF tr(34 * s, 12 * s, w - 100 * s, 24 * s);
            g.DrawString(L"水参数", -1, &fTitle, tr, nullptr, &txt);
            Pen glyph(Color(255, 200, 205, 212), 1.6f * s);
            glyph.SetStartCap(LineCapRound); glyph.SetEndCap(LineCapRound);
            // collapse chevron
            float bx = w - 56 * s, by = 10 * s;
            if (g_hover == 8) { GraphicsPath hp; PanelRoundRect(hp, bx, by, 22 * s, 22 * s, 6 * s); SolidBrush hb(Color(255, 46, 50, 59)); g.FillPath(&hb, &hp); }
            g.DrawLine(&glyph, bx + 13 * s, by + 6 * s, bx + 8 * s, by + 11 * s);
            g.DrawLine(&glyph, bx + 8 * s, by + 11 * s, bx + 13 * s, by + 16 * s);
            // close x
            float cx2 = w - 30 * s, cy2 = 10 * s;
            if (g_hover == 9) { GraphicsPath hp; PanelRoundRect(hp, cx2, cy2, 22 * s, 22 * s, 6 * s); SolidBrush hb(Color(255, 46, 50, 59)); g.FillPath(&hb, &hp); }
            g.DrawLine(&glyph, cx2 + 7 * s, cy2 + 7 * s, cx2 + 15 * s, cy2 + 15 * s);
            g.DrawLine(&glyph, cx2 + 15 * s, cy2 + 7 * s, cx2 + 7 * s, cy2 + 15 * s);
            const wchar_t* names[7] = { L"浓稠度", L"透明度", L"折射", L"反光", L"气泡量", L"温度", L"粒子上限" };
            for (int i = 0; i < 7; i++) {
                bool dis = (i == 5 && g_user.followCPU);
                wchar_t vb[16];
                if (dis) wcscpy_s(vb, L"CPU");
                else if (i == 6) swprintf_s(vb, L"%.1fw", (10000.0f + 990000.0f * g_slider[8] / 100.0f) / 10000.0f);
                else swprintf_s(vb, L"%d%%", (int)g_slider[i]);
                PanelDrawSlider(g, fLab, fSmall, i == 6 ? 16 : i, i == 6 ? 8 : i, (56 + i * 44) * s, w, s, names[i], vb, dis);
            }
            RectF slr(16 * s, 360 * s, w - 80 * s, 18 * s);
            g.DrawString(L"跟随 CPU 温度", -1, &fLab, slr, nullptr, &txt);
            float sx = w - 56 * s, sy = 358 * s, sw = 40 * s, sh = 22 * s;
            GraphicsPath sp; PanelRoundRect(sp, sx, sy, sw, sh, sh / 2);
            SolidBrush sb(g_user.followCPU ? Color(255, 76, 194, 255) : Color(255, 51, 54, 62));
            g.FillPath(&sb, &sp);
            float kx = g_user.followCPU ? sx + sw - sh + 3 * s : sx + 3 * s;
            SolidBrush kb(Color(255, 245, 247, 250));
            g.FillEllipse(&kb, kx, sy + 3 * s, sh - 6 * s, sh - 6 * s);
            GraphicsPath cb; PanelRoundRect(cb, 16 * s, 394 * s, 120 * s, 30 * s, 8 * s);
            SolidBrush cbb(Color(255, g_hover == 7 ? 46 : 38, g_hover == 7 ? 50 : 41, g_hover == 7 ? 59 : 48));
            g.FillPath(&cbb, &cb);
            StringFormat cen; cen.SetAlignment(StringAlignmentCenter); cen.SetLineAlignment(StringAlignmentCenter);
            RectF cr(16 * s, 394 * s, 120 * s, 30 * s);
            g.DrawString(L"水颜色…", -1, &fLab, cr, &cen, &txt);
            GraphicsPath swp; PanelRoundRect(swp, 144 * s, 394 * s, w - 160 * s, 30 * s, 8 * s);
            SolidBrush swb(Color(255, (int)(g_user.tint[0] * 255), (int)(g_user.tint[1] * 255), (int)(g_user.tint[2] * 255)));
            g.FillPath(&swb, &swp);
            Pen swborder(Color(90, 255, 255, 255), 1.0f);
            g.DrawPath(&swborder, &swp);
            // ---- OBJ model: drop target + physics parameters ----
            Pen div(Color(255, 48, 51, 58), 1.0f);
            g.DrawLine(&div, 16 * s, 444 * s, w - 16 * s, 444 * s);
            RectF mr(16 * s, 450 * s, w - 32 * s, 18 * s);
            g.DrawString(L"OBJ 模型 · 与水交互", -1, &fLab, mr, nullptr, &txt);
            GraphicsPath dz; PanelRoundRect(dz, 16 * s, 472 * s, w - 32 * s, 34 * s, 8 * s);
            SolidBrush dzb(Color(255, g_hover == 11 ? 44 : 34, g_hover == 11 ? 48 : 37, g_hover == 11 ? 56 : 44));
            g.FillPath(&dzb, &dz);
            Pen dzp(Color(255, 76, 194, 255), 1.2f * s);
            dzp.SetDashStyle(DashStyleDash);
            g.DrawPath(&dzp, &dz);
            StringFormat dzf;
            dzf.SetAlignment(StringAlignmentCenter);
            dzf.SetLineAlignment(StringAlignmentCenter);
            dzf.SetTrimming(StringTrimmingEllipsisPath);
            RectF dzr(22 * s, 472 * s, w - 44 * s, 34 * s);
            if (g_model.loaded)
                g.DrawString(g_model.name.c_str(), -1, &fLab, dzr, &dzf, &acc);
            else if (!g_modelMsg.empty())
                g.DrawString(g_modelMsg.c_str(), -1, &fSmall, dzr, &dzf, &acc);
            else
                g.DrawString(L"拖入 .obj 文件 / 点击选择", -1, &fSmall, dzr, &dzf, &sub);
            if (g_model.loaded) {
                wchar_t db[24], sb2[24];
                swprintf_s(db, L"%.2f", g_body.density);
                swprintf_s(sb2, L"%d px", (int)g_body.scalePx);
                PanelDrawSlider(g, fLab, fSmall, 12, 6, 518 * s, w, s, L"密度（水=1）", db, false);
                PanelDrawSlider(g, fLab, fSmall, 13, 7, 562 * s, w, s, L"模型大小", sb2, false);
                PanelDrawButton(g, fLab, 14, 16 * s, 604 * s, 116 * s, 30 * s, s, L"重新掉落");
                PanelDrawButton(g, fLab, 15, 140 * s, 604 * s, 116 * s, 30 * s, s, L"清除模型");
            }
            float ffy = (g_model.loaded ? 640 : 514) * s;
            RectF fr(16 * s, ffy, w - 120 * s, 16 * s);
            g.DrawString(L"Ctrl+Shift+P 显示 / 隐藏", -1, &fSmall, fr, nullptr, &sub);
            RectF flr(w - 104 * s, ffy, 44 * s, 16 * s);
            g.DrawString(L"流水", -1, &fSmall, flr, nullptr, g_panelFlow ? &acc : &sub);
            float fsx = w - 56 * s, fsy = ffy - 6 * s, fsw = 40 * s, fsh = 22 * s;
            GraphicsPath fsp; PanelRoundRect(fsp, fsx, fsy, fsw, fsh, fsh / 2);
            SolidBrush fsb(g_panelFlow ? Color(255, 76, 194, 255) : Color(255, 51, 54, 62));
            g.FillPath(&fsb, &fsp);
            float fkx = g_panelFlow ? fsx + fsw - fsh + 3 * s : fsx + 3 * s;
            SolidBrush fkb(Color(255, 245, 247, 250));
            g.FillEllipse(&fkb, fkx, fsy + 3 * s, fsh - 6 * s, fsh - 6 * s);
        }
    }
    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
}

static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    float s = g_ps;
    RECT rc; GetClientRect(hwnd, &rc);
    float w = (float)rc.right, h = (float)rc.bottom;
    switch (msg) {
    case WM_CREATE:
        g_ps = GetDpiForWindow(hwnd) / 96.0f;
        return 0;
    case WM_SIZE: {
        // clip the rounded corners so transparent GDI+ pixels don't show as black
        int w = LOWORD(lp), h = HIWORD(lp);
        bool open = g_panelOpen && w > 120 * g_ps;
        int r = (int)((open ? 12 : 14) * g_ps);
        HRGN rg = CreateRoundRectRgn(0, 0, w + 1, h + 1, r * 2, r * 2);
        SetWindowRgn(hwnd, rg, TRUE);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        if (g_panelOpen && w > 120 * s && pt.y < 44 * s && PanelHit(pt.x, pt.y, w, h, s) == -1)
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_LBUTTONDOWN: {
        int hit = PanelHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), w, h, s);
        if (hit == 9) { ShowWindow(hwnd, SW_HIDE); return 0; }
        if (hit == 8) { g_panelOpen = false; SetTimer(hwnd, 1, 15, nullptr); return 0; }
        if (hit == 10) { g_panelOpen = true; SetTimer(hwnd, 1, 15, nullptr); return 0; }
        if (hit == 6) { g_user.followCPU = !g_user.followCPU; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
        if (hit == 7) {
            static COLORREF cust[16]{};
            CHOOSECOLORW cc{ sizeof(cc) };
            cc.hwndOwner = hwnd;
            cc.lpCustColors = cust;
            cc.rgbResult = RGB((int)(g_user.tint[0] * 255), (int)(g_user.tint[1] * 255), (int)(g_user.tint[2] * 255));
            cc.Flags = CC_FULLOPEN | CC_RGBINIT;
            if (ChooseColorW(&cc)) {
                g_user.tint[0] = GetRValue(cc.rgbResult) / 255.0f;
                g_user.tint[1] = GetGValue(cc.rgbResult) / 255.0f;
                g_user.tint[2] = GetBValue(cc.rgbResult) / 255.0f;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (hit == 11) { PickModelFile(hwnd); return 0; }
        if (hit == 14) { SpawnModelBody(); return 0; }
        if (hit == 15) { ClearModel(); return 0; }
        if (hit == 17) { g_panelFlow = !g_panelFlow; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
        int si = PanelSliderIndex(hit);
        if (si >= 0) {
            g_drag = hit; SetCapture(hwnd);
            PanelSliderFromX(si, (float)GET_X_LPARAM(lp), w, s);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        wchar_t path[MAX_PATH];
        UINT n = DragQueryFileW(hd, 0, path, MAX_PATH);
        FILE* lf = nullptr;
        fopen_s(&lf, (ExeDir() + "\\water_debug.log").c_str(), "a");
        if (lf) { fwprintf(lf, L"drop: n=%u path=%s\n", n, n ? path : L"(none)"); fclose(lf); }
        DragFinish(hd);
        if (n) LoadModelFile(path);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_drag >= 0) {
            int si = PanelSliderIndex(g_drag);
            if (si >= 0) PanelSliderFromX(si, (float)GET_X_LPARAM(lp), w, s);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            int nh = PanelHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), w, h, s);
            if (nh != g_hover) { g_hover = nh; InvalidateRect(hwnd, nullptr, FALSE); }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hover = -1; InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (g_drag >= 0) { g_drag = -1; ReleaseCapture(); InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_TIMER:
        if (wp == 1) {
            int tw = (int)((g_panelOpen ? 272 : 44) * s);
            int th = (int)((g_panelOpen ? (g_model.loaded ? kPanelH1 : kPanelH0) : 44) * s);
            int step = (int)(26 * s);
            if (g_panelW < tw) g_panelW = min(g_panelW + step, tw);
            else if (g_panelW > tw) g_panelW = max(g_panelW - step, tw);
            if (g_panelH < th) g_panelH = min(g_panelH + step, th);
            else if (g_panelH > th) g_panelH = max(g_panelH - step, th);
            RECT wr{}; GetWindowRect(hwnd, &wr);
            MoveWindow(hwnd, wr.left, wr.top, g_panelW, g_panelH, TRUE);
            InvalidateRect(hwnd, nullptr, FALSE);
            if (g_panelW == tw && g_panelH == th) KillTimer(hwnd, 1);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        PanelPaint(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CreatePanel(HINSTANCE hInst) {
    g_ps = GetDeviceCaps(GetDC(nullptr), LOGPIXELSX) / 96.0f;
    g_panelW = (int)(272 * g_ps); g_panelH = (int)(kPanelH0 * g_ps);
    WNDCLASSW wc{};
    wc.lpfnWndProc = PanelProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"DesktopWaterPanel";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassW(&wc);
    g_panel = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"DesktopWaterPanel", L"水参数", WS_POPUP,
        10, 140, g_panelW, g_panelH,
        nullptr, nullptr, hInst, nullptr);
    DWORD pref = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(g_panel, 33, &pref, sizeof(pref));
    DragAcceptFiles(g_panel, TRUE);
    ShowWindow(g_panel, SW_SHOW);
    SetWindowPos(g_panel, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void TogglePanel() {
    if (!g_panel) return;
    if (IsWindowVisible(g_panel)) ShowWindow(g_panel, SW_HIDE);
    else { ShowWindow(g_panel, SW_SHOW); SetWindowPos(g_panel, HWND_TOPMOST, 0, 0, 0, 0,
             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
}

// ---------------------------------------------------------------------------
// right toolbox: place faucet / sink / pipe / box / sphere on the desktop
// ---------------------------------------------------------------------------
static const int kToolW0 = 252, kToolH0 = 492;   // open size (logical px)
static const int kToolWc = 28, kToolHc = 64;     // collapsed edge handle
static int ToolSliderCount();
static int ToolOpenH() {
    if (g_selBody >= 0 || g_selImport) return 270 + ToolSliderCount() * 44 + 166;
    return kToolH0;
}
// selected rigid body: toolbar slot or the imported OBJ
static Body* SelBody() {
    if (g_selBody >= 0) return &g_tb[g_selBody].body;
    if (g_selImport && g_body.active) return &g_body;
    return nullptr;
}

static int ToolChipCount() { return WorldCount() + TBodyCount(); }
static void ToolChipAt(int idx, int& wi, int& bi) {
    wi = -1; bi = -1;
    int k = 0;
    for (int i = 0; i < kMaxWorld; i++) if (g_world[i].type >= 0) { if (k++ == idx) { wi = i; return; } }
    for (int i = 0; i < kMaxTBodies; i++) if (g_tb[i].used) { if (k++ == idx) { bi = i; return; } }
}
static int ToolSliderCount() {
    if (g_selWorld >= 0) return g_world[g_selWorld].type == OT_SINK ? 2 : 3;
    if (SelBody()) return (g_selBody >= 0 && g_tb[g_selBody].kind == OT_SPHERE) ? 6 : 5;
    return 0;
}
static float ToolClampP(float v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }
static void ToolSyncSliders() {
    if (g_selWorld >= 0) {
        const WorldObj& o = g_world[g_selWorld];
        if (o.type == OT_FAUCET) {
            g_tslider[0] = ToolClampP((o.r - 4) / 26 * 100);
            g_tslider[1] = ToolClampP((o.flow - 40) / 560 * 100);
            g_tslider[2] = ToolClampP((o.speed - 80) / 520 * 100);
        } else if (o.type == OT_SINK) {
            g_tslider[0] = ToolClampP((o.r - 16) / 104 * 100);
            g_tslider[1] = ToolClampP((o.flow - 200) / 2200 * 100);
        } else {
            g_tslider[0] = ToolClampP((o.r - 10) / 50 * 100);
            g_tslider[1] = ToolClampP((o.flow - 200) / 1800 * 100);
            g_tslider[2] = ToolClampP((o.halfLen - 30) / 170 * 100);
        }
    } else if (const Body* bp = SelBody()) {
        const Body& b = *bp;
        float a = fmodf(b.ang, 6.2831853f); if (a < 0) a += 6.2831853f;
        int mode = g_selBody >= 0 ? g_tb[g_selBody].mode : 0;
        g_tslider[0] = ToolClampP((b.density - 0.15f) / 1.85f * 100);
        g_tslider[1] = ToolClampP((b.scalePx - 30) / 170 * 100);
        g_tslider[2] = (mode == 2) ? ToolClampP(b.va / 6 * 100) : a / 6.2831853f * 100;
        g_tslider[3] = ToolClampP(b.rough * 100);
        g_tslider[4] = ToolClampP((1.0f - b.opacity) * 100);
        g_tslider[5] = (g_selBody >= 0) ? ToolClampP((g_tb[g_selBody].subdiv - 1) * 25.0f) : 25;
    }
}
static void ToolApplySlider(int si) {
    float p = g_tslider[si];
    if (g_selWorld >= 0) {
        WorldObj& o = g_world[g_selWorld];
        if (o.type == OT_FAUCET) {
            if (si == 0) o.r = 4 + p / 100 * 26;
            else if (si == 1) o.flow = 40 + p / 100 * 560;
            else o.speed = 80 + p / 100 * 520;
        } else if (o.type == OT_SINK) {
            if (si == 0) o.r = 16 + p / 100 * 104;
            else o.flow = 200 + p / 100 * 2200;
        } else {
            if (si == 0) o.r = 10 + p / 100 * 50;
            else if (si == 1) o.flow = 200 + p / 100 * 1800;
            else o.halfLen = 30 + p / 100 * 170;
        }
    } else if (Body* bp = SelBody()) {
        Body& b = *bp;
        int mode = g_selBody >= 0 ? g_tb[g_selBody].mode : 0;
        if (si == 0) b.density = 0.15f + p / 100 * 1.85f;
        else if (si == 1) b.scalePx = 30 + p / 100 * 170;
        else if (si == 2) { if (mode == 2) b.va = p / 100 * 6; else { b.ang = p / 100 * 6.2831853f; b.va = 0; } }
        else if (si == 3) b.rough = p / 100;
        else if (si == 4) b.opacity = 1.0f - p / 100;
        else if (si == 5 && g_selBody >= 0 && g_tb[g_selBody].kind == OT_SPHERE) {
            TBody& t = g_tb[g_selBody];
            int lv = 1 + (int)(p / 25.0f + 0.5f);
            if (lv > 5) lv = 5;
            if (lv != t.subdiv) {
                t.subdiv = lv;
                float c0 = t.model.col[0], c1 = t.model.col[1], c2 = t.model.col[2];
                MakeSphereModel(t.model, lv);
                t.model.col[0] = c0; t.model.col[1] = c1; t.model.col[2] = c2;
            }
        }
    }
}
static void ToolSliderFromX(int si, float px, float w, float s) {
    float f = (px - 16 * s) / (w - 32 * s);
    g_tslider[si] = ToolClampP(f * 100);
    ToolApplySlider(si);
}
// hit ids: 0-4 type,5 collapse,6.. chips,40-45 sliders,28 delete,29 clear,
// 30 on/off,31 handle,32 rotate / redrop
static int ToolHit(float px, float py, float w, float h, float s) {
    if (!g_toolOpen || w < 120 * s) return 31;
    if (PanelIn(px, py, w - 56 * s, 10 * s, 22 * s, 22 * s)) return 5;
    for (int i = 0; i < 5; i++)
        if (PanelIn(px, py, (16 + i * 44) * s, 52 * s, 42 * s, 46 * s)) return i;
    int n = ToolChipCount();
    for (int i = 0; i < n; i++)
        if (PanelIn(px, py, (16 + (i % 5) * 44) * s, (126 + (i / 5) * 26) * s, 40 * s, 22 * s)) return 6 + i;
    bool sel = g_selWorld >= 0 || g_selBody >= 0 || g_selImport;
    if (sel && PanelIn(px, py, w - 56 * s, 240 * s, 40 * s, 22 * s)) return 30;
    int ns = ToolSliderCount();
    for (int i = 0; i < ns; i++)
        if (PanelIn(px, py, 16 * s, (278 + i * 44) * s, w - 32 * s, 26 * s)) return 40 + i;
    float modeY = (270 + ns * 44) * s, colorY = modeY + 32 * s;
    bool bodySel = g_selBody >= 0;
    if (bodySel) {
        for (int i = 0; i < 3; i++)
            if (PanelIn(px, py, (16 + i * 76) * s, modeY, 68 * s, 26 * s)) return 33 + i;
        if (PanelIn(px, py, 16 * s, colorY, 104 * s, 30 * s)) return 36;
    }
    bool bodyLike = bodySel || g_selImport;
    float by = bodyLike ? (270 + ns * 44 + 68) : 402, ey = bodyLike ? (270 + ns * 44 + 102) : 436;
    if (sel && PanelIn(px, py, 16 * s, by * s, 104 * s, 30 * s)) return 28;
    if (n > 0 && PanelIn(px, py, 128 * s, by * s, 108 * s, 30 * s)) return 29;
    if (sel && PanelIn(px, py, 16 * s, ey * s, w - 32 * s, 30 * s)) {
        if (g_selWorld >= 0 && g_world[g_selWorld].type == OT_SINK) return -1;
        if (bodySel && g_tb[g_selBody].mode != 0) return -1;
        return 32;
    }
    float ffy = (bodyLike ? (270 + ns * 44 + 138) : 470) * s;
    if (PanelIn(px, py, w - 56 * s, ffy - 6 * s, 40 * s, 22 * s)) return 46;
    return -1;
}
static void ToolDrawSlider(Graphics& g, Gdiplus::Font& fLab, Gdiplus::Font& fSmall,
                           int hit, int si, float y, float w, float s,
                           const wchar_t* label, const wchar_t* value) {
    SolidBrush txt(Color(255, 232, 234, 237)), acc(Color(255, 76, 194, 255));
    RectF lr(16 * s, y, w - 90 * s, 18 * s);
    g.DrawString(label, -1, &fLab, lr, nullptr, &txt);
    StringFormat sfFar; sfFar.SetAlignment(StringAlignmentFar);
    RectF vr(w - 70 * s, y, 54 * s, 18 * s);
    g.DrawString(value, -1, &fSmall, vr, &sfFar, &acc);
    float tx = 16 * s, tw = w - 32 * s, ty = y + 24 * s, th = 4 * s;
    GraphicsPath tp; PanelRoundRect(tp, tx, ty, tw, th, 2 * s);
    SolidBrush tb(Color(255, 51, 54, 62));
    g.FillPath(&tb, &tp);
    float f = g_tslider[si] / 100;
    if (f > 0.01f) {
        GraphicsPath fp; PanelRoundRect(fp, tx, ty, max(tw * f, th), th, 2 * s);
        LinearGradientBrush fb(RectF(tx, ty, tw * f, th), Color(255, 76, 194, 255), Color(255, 127, 212, 255), LinearGradientModeHorizontal);
        g.FillPath(&fb, &fp);
    }
    float cx = tx + tw * f, cy = ty + th / 2;
    float rr = (g_thover == hit || g_tdrag == hit) ? 7 * s : 6 * s;
    SolidBrush wh(Color(255, 245, 247, 250));
    g.FillEllipse(&wh, cx - rr, cy - rr, 2 * rr, 2 * rr);
    Pen rp(Color(255, 76, 194, 255), 2 * s);
    g.DrawEllipse(&rp, cx - rr, cy - rr, 2 * rr, 2 * rr);
}
static void ToolDrawButton(Graphics& g, Gdiplus::Font& fLab, int hit,
                           float x, float y, float bw, float bh, float s, const wchar_t* text) {
    GraphicsPath bp; PanelRoundRect(bp, x, y, bw, bh, 8 * s);
    SolidBrush bb(Color(255, g_thover == hit ? 46 : 38, g_thover == hit ? 50 : 41, g_thover == hit ? 59 : 48));
    g.FillPath(&bb, &bp);
    Pen bd(Color(255, 62, 66, 74), 1.0f);
    g.DrawPath(&bd, &bp);
    StringFormat cen; cen.SetAlignment(StringAlignmentCenter); cen.SetLineAlignment(StringAlignmentCenter);
    SolidBrush txt(Color(255, 232, 234, 237));
    RectF r(x, y, bw, bh);
    g.DrawString(text, -1, &fLab, r, &cen, &txt);
}

static void ToolPaint(HWND hwnd, HDC hdc) {
    RECT rc; GetClientRect(hwnd, &rc);
    int w = rc.right, h = rc.bottom;
    float s = g_ps;
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
    {
        Graphics g(mem);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.Clear(Color(0, 0, 0, 0));
        bool open = g_toolOpen && w > 120 * s;
        GraphicsPath bg; PanelRoundRect(bg, 0.5f, 0.5f, w - 1.0f, h - 1.0f, open ? 12 * s : 10 * s);
        SolidBrush bgB(Color(255, 27, 29, 34));
        g.FillPath(&bgB, &bg);
        Pen border(Color(255, 58, 61, 69), 1.0f);
        g.DrawPath(&border, &bg);
        Gdiplus::Font fTitle(L"Microsoft YaHei UI", 13 * s, FontStyleBold, UnitPixel);
        Gdiplus::Font fLab(L"Microsoft YaHei UI", 12 * s, FontStyleRegular, UnitPixel);
        Gdiplus::Font fSmall(L"Microsoft YaHei UI", 10 * s, FontStyleRegular, UnitPixel);
        SolidBrush txt(Color(255, 232, 234, 237));
        SolidBrush sub(Color(255, 154, 160, 166));
        SolidBrush acc(Color(255, 76, 194, 255));
        StringFormat cen; cen.SetAlignment(StringAlignmentCenter); cen.SetLineAlignment(StringAlignmentCenter);
        if (!open) {
            float cx = w / 2, cy = h / 2;
            PointF tri[3] = { { cx + 5 * s, cy - 9 * s }, { cx + 5 * s, cy + 9 * s }, { cx - 5 * s, cy } };
            g.FillPolygon(&acc, tri, 3);
        } else {
            g.FillEllipse(&acc, 16 * s, 18 * s, 8 * s, 8 * s);
            RectF tr(34 * s, 12 * s, w - 100 * s, 24 * s);
            g.DrawString(L"工具箱", -1, &fTitle, tr, nullptr, &txt);
            Pen glyph(Color(255, 200, 205, 212), 1.6f * s);
            glyph.SetStartCap(LineCapRound); glyph.SetEndCap(LineCapRound);
            float bx = w - 56 * s, by = 10 * s;
            if (g_thover == 5) { GraphicsPath hp; PanelRoundRect(hp, bx, by, 22 * s, 22 * s, 6 * s); SolidBrush hb(Color(255, 46, 50, 59)); g.FillPath(&hb, &hp); }
            g.DrawLine(&glyph, bx + 8 * s, by + 6 * s, bx + 13 * s, by + 11 * s);
            g.DrawLine(&glyph, bx + 13 * s, by + 11 * s, bx + 8 * s, by + 16 * s);
            const wchar_t* tn[5] = { L"出水", L"吸水", L"管道", L"方块", L"球体" };
            for (int i = 0; i < 5; i++) {
                float x = (16 + i * 44) * s, y = 52 * s, bw = 42 * s, bh = 46 * s;
                bool arm = g_armedType == i, hov = g_thover == i;
                GraphicsPath bp; PanelRoundRect(bp, x, y, bw, bh, 8 * s);
                SolidBrush bb(Color(255, arm ? 40 : hov ? 46 : 38, arm ? 60 : hov ? 50 : 41, arm ? 74 : hov ? 59 : 48));
                g.FillPath(&bb, &bp);
                Pen bd(arm ? Color(255, 76, 194, 255) : Color(255, 62, 66, 74), arm ? 1.6f * s : 1.0f);
                g.DrawPath(&bd, &bp);
                float cx = x + bw / 2;
                Pen ip(&acc, 2.0f * s); ip.SetStartCap(LineCapRound); ip.SetEndCap(LineCapRound);
                if (i == 0) {
                    g.DrawLine(&ip, cx - 7 * s, y + 9 * s, cx + 7 * s, y + 9 * s);
                    g.DrawLine(&ip, cx, y + 9 * s, cx, y + 20 * s);
                    g.DrawLine(&ip, cx - 4 * s, y + 16 * s, cx, y + 20 * s);
                    g.DrawLine(&ip, cx + 4 * s, y + 16 * s, cx, y + 20 * s);
                } else if (i == 1) {
                    g.DrawEllipse(&ip, cx - 7 * s, y + 8 * s, 14 * s, 14 * s);
                    g.FillEllipse(&acc, cx - 2 * s, y + 13 * s, 4 * s, 4 * s);
                } else if (i == 2) {
                    Pen pp(Color(255, 76, 194, 255), 6 * s); pp.SetStartCap(LineCapRound); pp.SetEndCap(LineCapRound);
                    g.DrawLine(&pp, cx - 8 * s, y + 15 * s, cx + 8 * s, y + 15 * s);
                } else if (i == 3) {
                    g.DrawRectangle(&ip, cx - 7 * s, y + 8 * s, 14 * s, 14 * s);
                } else {
                    g.DrawEllipse(&ip, cx - 7 * s, y + 8 * s, 14 * s, 14 * s);
                    g.FillEllipse(&acc, cx - 4 * s, y + 10 * s, 3 * s, 3 * s);
                }
                RectF lr(x, y + 27 * s, bw, 16 * s);
                g.DrawString(tn[i], -1, &fSmall, lr, &cen, arm ? &acc : &txt);
            }
            RectF hr(16 * s, 104 * s, w - 32 * s, 16 * s);
            const wchar_t* hint = L"选择类型后点击桌面放置";
            if (g_hoseDrag) hint = L"喷头喷水中 · 松手停喷";
            else if (g_armedType == OT_PIPE) hint = g_pipeStage ? L"再点击桌面设终点 · 再点类型取消" : L"点击桌面设起点";
            else if (g_armedType >= 0) hint = L"点击桌面放置 · 再点类型取消";
            else if (g_selWorld >= 0 && g_world[g_selWorld].type == OT_PIPE) hint = L"拖拽端点改起点 / 终点 · 拖中间整体移动";
            else if (g_selImport) hint = L"拖拽移动导入物体 · 下方调材质";
            else { M2 ha; if (g_hoseParked && HoseAnchor(ha)) hint = L"侧面喷头可拖拽 · 拖住即喷水"; }
            g.DrawString(hint, -1, &fSmall, hr, nullptr, &sub);
            const wchar_t* sn[5] = { L"出", L"吸", L"管", L"方", L"球" };
            int cnt[5] = { 0, 0, 0, 0, 0 };
            auto chip = [&](int idx, int type, bool selc) {
                float x = (16 + (idx % 5) * 44) * s, y = (126 + (idx / 5) * 26) * s;
                bool hov = g_thover == 6 + idx;
                GraphicsPath cp; PanelRoundRect(cp, x, y, 40 * s, 22 * s, 6 * s);
                SolidBrush cb(selc ? Color(255, 76, 194, 255) : Color(255, hov ? 46 : 38, hov ? 50 : 41, hov ? 59 : 48));
                g.FillPath(&cb, &cp);
                wchar_t lb[8]; swprintf_s(lb, L"%s%d", sn[type], ++cnt[type]);
                RectF cr(x, y, 40 * s, 22 * s);
                SolidBrush ct(selc ? Color(255, 16, 20, 26) : Color(255, 232, 234, 237));
                g.DrawString(lb, -1, &fSmall, cr, &cen, &ct);
            };
            int k = 0;
            for (int i = 0; i < kMaxWorld; i++) if (g_world[i].type >= 0) chip(k++, g_world[i].type, g_selWorld == i);
            for (int i = 0; i < kMaxTBodies; i++) if (g_tb[i].used) chip(k++, g_tb[i].kind, g_selBody == i);
            Pen div(Color(255, 48, 51, 58), 1.0f);
            g.DrawLine(&div, 16 * s, 236 * s, w - 16 * s, 236 * s);
            bool sel = g_selWorld >= 0 || g_selBody >= 0 || g_selImport;
            if (sel) {
                const wchar_t* fn[5] = { L"出水口", L"吸水口", L"管道", L"方块", L"球体" };
                const wchar_t* title = g_selWorld >= 0 ? fn[g_world[g_selWorld].type]
                                     : g_selBody >= 0 ? fn[g_tb[g_selBody].kind] : L"导入物体";
                RectF sr(16 * s, 242 * s, w - 80 * s, 18 * s);
                g.DrawString(title, -1, &fLab, sr, nullptr, &txt);
                bool on = g_selWorld >= 0 ? g_world[g_selWorld].on
                        : g_selBody >= 0 ? g_tb[g_selBody].body.active : g_body.active;
                float sx = w - 56 * s, sy = 240 * s, sw = 40 * s, sh = 22 * s;
                GraphicsPath sp; PanelRoundRect(sp, sx, sy, sw, sh, sh / 2);
                SolidBrush sb(on ? Color(255, 76, 194, 255) : Color(255, 51, 54, 62));
                g.FillPath(&sb, &sp);
                float kx = on ? sx + sw - sh + 3 * s : sx + 3 * s;
                SolidBrush kb(Color(255, 245, 247, 250));
                g.FillEllipse(&kb, kx, sy + 3 * s, sh - 6 * s, sh - 6 * s);
                wchar_t vb[24];
                int ns = ToolSliderCount();
                for (int i = 0; i < ns; i++) {
                    const wchar_t* lab = L"";
                    float y = (266 + i * 44) * s;
                    if (g_selWorld >= 0) {
                        const WorldObj& o = g_world[g_selWorld];
                        if (o.type == OT_FAUCET) {
                            if (i == 0) { lab = L"口径"; swprintf_s(vb, L"%d px", (int)o.r); }
                            else if (i == 1) { lab = L"流量"; swprintf_s(vb, L"%d /s", (int)o.flow); }
                            else { lab = L"初速"; swprintf_s(vb, L"%d px/s", (int)o.speed); }
                        } else if (o.type == OT_SINK) {
                            if (i == 0) { lab = L"半径"; swprintf_s(vb, L"%d px", (int)o.r); }
                            else { lab = L"吸力"; swprintf_s(vb, L"%d", (int)o.flow); }
                        } else {
                            if (i == 0) { lab = L"管径"; swprintf_s(vb, L"%d px", (int)o.r); }
                            else if (i == 1) { lab = L"推力"; swprintf_s(vb, L"%d", (int)o.flow); }
                            else { lab = L"半长"; swprintf_s(vb, L"%d px", (int)o.halfLen); }
                        }
                    } else {
                        const Body& b = *SelBody();
                        int mode = g_selBody >= 0 ? g_tb[g_selBody].mode : 0;
                        if (i == 0) { lab = L"密度（水=1）"; swprintf_s(vb, L"%.2f", b.density); }
                        else if (i == 1) { lab = L"大小"; swprintf_s(vb, L"%d px", (int)b.scalePx); }
                        else if (i == 2) {
                            if (mode == 2) { lab = L"转速"; swprintf_s(vb, L"%.1f r/s", b.va); }
                            else { lab = L"旋转"; swprintf_s(vb, L"%d°", (int)(b.ang * 57.29578f)); }
                        }
                        else if (i == 3) { lab = L"粗糙度"; swprintf_s(vb, L"%d%%", (int)(b.rough * 100)); }
                        else if (i == 4) { lab = L"透明度"; swprintf_s(vb, L"%d%%", (int)((1.0f - b.opacity) * 100)); }
                        else { lab = L"细分"; swprintf_s(vb, L"%d 级", g_selBody >= 0 ? g_tb[g_selBody].subdiv : 2); }
                    }
                    ToolDrawSlider(g, fLab, fSmall, 40 + i, i, y, w, s, lab, vb);
                }
                float modeY = (270 + ns * 44) * s, colorY = modeY + 32 * s;
                if (g_selBody >= 0) {
                    const wchar_t* mn[3] = { L"可动", L"固定", L"旋转" };
                    for (int i = 0; i < 3; i++) {
                        float x = (16 + i * 76) * s, y = modeY;
                        bool on = g_tb[g_selBody].mode == i, hov = g_thover == 33 + i;
                        GraphicsPath mp; PanelRoundRect(mp, x, y, 68 * s, 26 * s, 6 * s);
                        SolidBrush mb(on ? Color(255, 76, 194, 255) : Color(255, hov ? 46 : 38, hov ? 50 : 41, hov ? 59 : 48));
                        g.FillPath(&mb, &mp);
                        RectF mr(x, y, 68 * s, 26 * s);
                        SolidBrush mt(on ? Color(255, 16, 20, 26) : Color(255, 232, 234, 237));
                        g.DrawString(mn[i], -1, &fSmall, mr, &cen, &mt);
                    }
                    ToolDrawButton(g, fLab, 36, 16 * s, colorY, 104 * s, 30 * s, s, L"颜色…");
                    const float* cc = g_tb[g_selBody].model.col;
                    GraphicsPath swp; PanelRoundRect(swp, 128 * s, colorY, 108 * s, 30 * s, 8 * s);
                    SolidBrush swb(Color(255, (int)(cc[0] * 255), (int)(cc[1] * 255), (int)(cc[2] * 255)));
                    g.FillPath(&swb, &swp);
                    Pen swbd(Color(90, 255, 255, 255), 1.0f);
                    g.DrawPath(&swbd, &swp);
                }
                bool bodyLike = g_selBody >= 0 || g_selImport;
                float by = bodyLike ? colorY + 36 * s : 402 * s, ey = bodyLike ? by + 34 * s : 436 * s;
                ToolDrawButton(g, fLab, 28, 16 * s, by, 104 * s, 30 * s, s, L"删除");
                ToolDrawButton(g, fLab, 29, 128 * s, by, 108 * s, 30 * s, s, L"清空全部");
                bool canExtra = !(g_selWorld >= 0 && g_world[g_selWorld].type == OT_SINK) &&
                                !(g_selBody >= 0 && g_tb[g_selBody].mode != 0);
                if (canExtra)
                    ToolDrawButton(g, fLab, 32, 16 * s, ey, w - 32 * s, 30 * s, s,
                                   bodyLike ? L"重新掉落" : L"旋转方向 45°");
            } else {
                RectF nr(16 * s, 250 * s, w - 32 * s, 18 * s);
                g.DrawString(L"未选中对象 · 点击桌面物体可选中", -1, &fSmall, nr, nullptr, &sub);
                if (ToolChipCount() > 0)
                    ToolDrawButton(g, fLab, 29, 128 * s, 402 * s, 108 * s, 30 * s, s, L"清空全部");
            }
            float ffy = ((g_selBody >= 0 || g_selImport) ? (270 + ToolSliderCount() * 44 + 138) : 470) * s;
            RectF fr(16 * s, ffy, w - 120 * s, 16 * s);
            g.DrawString(L"Ctrl+Shift+T 显示 / 隐藏", -1, &fSmall, fr, nullptr, &sub);
            RectF flr(w - 104 * s, ffy, 44 * s, 16 * s);
            g.DrawString(L"流水", -1, &fSmall, flr, nullptr, g_toolFlow ? &acc : &sub);
            float fsx = w - 56 * s, fsy = ffy - 6 * s, fsw = 40 * s, fsh = 22 * s;
            GraphicsPath fsp; PanelRoundRect(fsp, fsx, fsy, fsw, fsh, fsh / 2);
            SolidBrush fsb(g_toolFlow ? Color(255, 76, 194, 255) : Color(255, 51, 54, 62));
            g.FillPath(&fsb, &fsp);
            float fkx = g_toolFlow ? fsx + fsw - fsh + 3 * s : fsx + 3 * s;
            SolidBrush fkb(Color(255, 245, 247, 250));
            g.FillEllipse(&fkb, fkx, fsy + 3 * s, fsh - 6 * s, fsh - 6 * s);
        }
    }
    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
}

static LRESULT CALLBACK ToolProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    float s = g_ps;
    RECT rc; GetClientRect(hwnd, &rc);
    float w = (float)rc.right, h = (float)rc.bottom;
    switch (msg) {
    case WM_CREATE:
        g_ps = GetDpiForWindow(hwnd) / 96.0f;
        return 0;
    case WM_SIZE: {
        int cw = LOWORD(lp), ch = HIWORD(lp);
        bool open = g_toolOpen && cw > 120 * g_ps;
        int r = (int)((open ? 12 : 10) * g_ps);
        HRGN rg = CreateRoundRectRgn(0, 0, cw + 1, ch + 1, r * 2, r * 2);
        SetWindowRgn(hwnd, rg, TRUE);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        if (g_toolOpen && w > 120 * s && pt.y < 44 * s && ToolHit(pt.x, pt.y, w, h, s) == -1)
            return HTCAPTION;
        return HTCLIENT;
    }
    case WM_LBUTTONDOWN: {
        int hit = ToolHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), w, h, s);
        if (hit == 31) { g_toolOpen = true; SetTimer(hwnd, 1, 15, nullptr); return 0; }
        if (hit == 5) { g_toolOpen = false; SetTimer(hwnd, 1, 15, nullptr); return 0; }
        if (hit >= 0 && hit <= 4) {
            g_armedType = (g_armedType == hit) ? -1 : hit;
            g_pipeStage = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (hit >= 6 && hit < 6 + ToolChipCount()) {
            int wi, bi; ToolChipAt(hit - 6, wi, bi);
            g_selWorld = wi; g_selBody = bi; g_armedType = -1; g_pipeStage = 0; g_selImport = false;
            ToolSyncSliders();
            SetTimer(hwnd, 1, 15, nullptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (hit >= 33 && hit <= 35) {
            if (g_selBody >= 0) {
                TBody& t = g_tb[g_selBody];
                t.mode = hit - 33;
                if (t.mode == 1) { t.body.vel = { 0, 0 }; t.body.va = 0; }
                if (t.mode == 2 && fabsf(t.body.va) < 0.5f) t.body.va = 2.0f;
                ToolSyncSliders();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (hit == 36) {
            if (g_selBody >= 0) {
                static COLORREF cust2[16]{};
                CHOOSECOLORW cc{ sizeof(cc) };
                cc.hwndOwner = hwnd;
                cc.lpCustColors = cust2;
                const float* mc = g_tb[g_selBody].model.col;
                cc.rgbResult = RGB((int)(mc[0] * 255), (int)(mc[1] * 255), (int)(mc[2] * 255));
                cc.Flags = CC_FULLOPEN | CC_RGBINIT;
                if (ChooseColorW(&cc)) {
                    float* c = g_tb[g_selBody].model.col;
                    c[0] = GetRValue(cc.rgbResult) / 255.0f;
                    c[1] = GetGValue(cc.rgbResult) / 255.0f;
                    c[2] = GetBValue(cc.rgbResult) / 255.0f;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        if (hit == 30) {
            if (g_selWorld >= 0) g_world[g_selWorld].on = !g_world[g_selWorld].on;
            else if (g_selBody >= 0) g_tb[g_selBody].body.active = !g_tb[g_selBody].body.active;
            else if (g_selImport) g_body.active = !g_body.active;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (hit == 46) { g_toolFlow = !g_toolFlow; InvalidateRect(hwnd, nullptr, FALSE); return 0; }
        if (hit == 28) {
            if (g_selImport) { ClearModel(); g_selImport = false; }
            else if (g_selWorld >= 0) { g_world[g_selWorld] = WorldObj(); g_selWorld = -1; }
            else if (g_selBody >= 0) { g_tb[g_selBody] = TBody(); g_selBody = -1; }
            g_pipeStage = 0; g_dragEnd = -1;
            SetTimer(hwnd, 1, 15, nullptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (hit == 29) {
            for (int i = 0; i < kMaxWorld; i++) g_world[i] = WorldObj();
            for (int i = 0; i < kMaxTBodies; i++) g_tb[i] = TBody();
            g_selWorld = g_selBody = g_armedType = -1;
            g_selImport = false;
            g_pipeStage = 0; g_dragEnd = -1;
            SetTimer(hwnd, 1, 15, nullptr);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (hit == 32) {
            if (g_selWorld >= 0) {
                WorldObj& o = g_world[g_selWorld];
                float ca = 0.70710678f, sa = 0.70710678f;
                M2 d = o.dir;
                o.dir = { d.x * ca - d.y * sa, d.x * sa + d.y * ca };
            } else if (g_selBody >= 0) {
                BodySpawn(g_tb[g_selBody].body, { g_tb[g_selBody].body.pos.x, 140.0f });
            } else if (g_selImport) SpawnModelBody();
            return 0;
        }
        if (hit >= 40 && hit <= 45) {
            g_tdrag = hit; SetCapture(hwnd);
            ToolSliderFromX(hit - 40, (float)GET_X_LPARAM(lp), w, s);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (g_tdrag >= 0) {
            ToolSliderFromX(g_tdrag - 40, (float)GET_X_LPARAM(lp), w, s);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            int nh = ToolHit(GET_X_LPARAM(lp), GET_Y_LPARAM(lp), w, h, s);
            if (nh != g_thover) { g_thover = nh; InvalidateRect(hwnd, nullptr, FALSE); }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_thover = -1; InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (g_tdrag >= 0) { g_tdrag = -1; ReleaseCapture(); InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_TIMER:
        if (wp == 1) {
            int tw = (int)((g_toolOpen ? kToolW0 : kToolWc) * s);
            int th = (int)((g_toolOpen ? ToolOpenH() : kToolHc) * s);
            int step = (int)(26 * s);
            if (g_toolW < tw) g_toolW = min(g_toolW + step, tw);
            else if (g_toolW > tw) g_toolW = max(g_toolW - step, tw);
            if (g_toolH < th) g_toolH = min(g_toolH + step, th);
            else if (g_toolH > th) g_toolH = max(g_toolH - step, th);
            int x = g_toolOpen ? g_screenW - g_toolW - (int)(8 * s) : g_screenW - g_toolW;
            MoveWindow(hwnd, x, (int)(8 * s), g_toolW, g_toolH, TRUE);
            InvalidateRect(hwnd, nullptr, FALSE);
            if (g_toolW == tw && g_toolH == th) KillTimer(hwnd, 1);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        ToolPaint(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void CreateTool(HINSTANCE hInst) {
    g_toolW = (int)(kToolW0 * g_ps); g_toolH = (int)(kToolH0 * g_ps);
    WNDCLASSW wc{};
    wc.lpfnWndProc = ToolProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"DesktopWaterTool";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassW(&wc);
    g_tool = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        L"DesktopWaterTool", L"工具箱", WS_POPUP,
        g_screenW - g_toolW - (int)(8 * g_ps), (int)(8 * g_ps), g_toolW, g_toolH,
        nullptr, nullptr, hInst, nullptr);
    DWORD pref = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(g_tool, 33, &pref, sizeof(pref));
    ShowWindow(g_tool, SW_SHOW);
    SetWindowPos(g_tool, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void ToggleTool() {
    if (!g_tool) return;
    if (IsWindowVisible(g_tool)) ShowWindow(g_tool, SW_HIDE);
    else { ShowWindow(g_tool, SW_SHOW); SetWindowPos(g_tool, HWND_TOPMOST, 0, 0, 0, 0,
             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); }
}

static void CreateOverlayWindow(HINSTANCE hInst) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kClassName, L"DesktopWater", WS_POPUP,
        0, 0, g_screenW, g_screenH,
        nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) Fatal("CreateWindowEx failed");
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, g_screenW, g_screenH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// ---------------------------------------------------------------------------
// main loop
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"DesktopWater_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    if (const char* e = getenv("WATER_HEAT")) g_heatOverride = (float)atof(e);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_screenW = GetSystemMetrics(SM_CXSCREEN);
    g_screenH = GetSystemMetrics(SM_CYSCREEN);
    // settled volume follows the particle-cap slider (1w..100w)
    ApplyParticleCap();
    g_gridW = (int)ceilf(g_screenW / kH);
    g_gridH = (int)ceilf(g_screenH / kH);
    g_fieldW = g_screenW / 2;
    g_fieldH = g_screenH / 2;

    CreateOverlayWindow(hInst);
    AddTrayIcon();
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);
    Gdiplus::GdiplusStartupInput gdipIn;
    Gdiplus::GdiplusStartup(&g_gdip, &gdipIn, nullptr);
    EnvInit();
    CreatePanel(hInst);
    CreateTool(hInst);
    RegisterHotKey(g_hwnd, 1, MOD_CONTROL | MOD_SHIFT, 'Q');
    RegisterHotKey(g_hwnd, 2, MOD_CONTROL | MOD_SHIFT, 'P');
    RegisterHotKey(g_hwnd, 3, MOD_CONTROL | MOD_SHIFT, 'T');
    InitGdi();
    InitVulkan();
    RestoreState();
    // open-with / command line: DesktopWater.exe model.obj loads and drops it
    {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            if (argc > 1) LoadModelFile(argv[1]);
            LocalFree(argv);
        }
    }
    timeBeginPeriod(1);
    HANDLE capThread = CreateThread(nullptr, 0, CaptureThread, nullptr, 0, nullptr);
    HANDLE tempThread = CreateThread(nullptr, 0, TempThread, nullptr, 0, nullptr);

    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
    double prev = 0.0;

    POINT prevPos{};
    GetCursorPos(&prevPos);
    float mvx = 0, mvy = 0;
    bool prevClick = false;
    float clickTimer = 0, clickX = 0, clickY = 0;
    int frameIndex = 0;
    int emitted = g_waterRestored ? g_activeN : 0;
    LONG lastStageSeq = -1;

    while (g_running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running) break;

        QueryPerformanceCounter(&now);
        double t = (double)(now.QuadPart - start.QuadPart) / freq.QuadPart;
        float dtRaw = (float)(t - prev);
        prev = t;
        if (dtRaw < 0.001f) dtRaw = 0.001f;
        if (dtRaw > 0.25f) dtRaw = 0.25f;

        // gentle fill from the left inlet over ~20 s (skipped when water restored)
        float k = (float)t / 20.0f;
        if (k > 1.0f) k = 1.0f;
        k = k * k * (3.0f - 2.0f * k);
        int emitEnd = g_waterRestored ? g_activeN : (int)(g_activeN * k);
        FrameInput in{};
        in.time = (float)t;
        in.dtRaw = dtRaw;
        in.emitStart = emitted;
        in.emitEnd = emitEnd;
        in.emitLevel = g_targetH * 0.85f * k;
        in.heat = g_heatOverride >= 0.0f ? g_heatOverride
                : (g_user.followCPU ? g_heat : g_user.heatSet);
        emitted = emitEnd;

        // mouse (global polling, no interference)
        POINT cp;
        GetCursorPos(&cp);
        float ivx = (cp.x - prevPos.x) / dtRaw;
        float ivy = (cp.y - prevPos.y) / dtRaw;
        if (ivx > 1500) ivx = 1500; if (ivx < -1500) ivx = -1500;
        if (ivy > 1500) ivy = 1500; if (ivy < -1500) ivy = -1500;
        mvx = mvx * 0.6f + ivx * 0.4f;
        mvy = mvy * 0.6f + ivy * 0.4f;
        prevPos = cp;
        bool click = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        // toolbox: place armed type / select / drag on the desktop (UI clicks excluded)
        HWND under = WindowFromPoint(cp);
        bool overUI = (under == g_panel || under == g_tool);
        M2 ha;
        bool hoseVis = HoseAnchor(ha);
        if (hoseVis && g_hoseParked) g_hosePos = { ha.x - 30, ha.y + 70 };
        if (!hoseVis) g_hoseDrag = false;
        // click containment: while the cursor is on (or dragging) our own stuff, drop
        // WS_EX_TRANSPARENT so the click lands on the overlay instead of the app below
        M2 cpt{ (float)cp.x, (float)cp.y };
        bool hoseHover = false;
        if (hoseVis) {
            float hx = cpt.x - g_hosePos.x, hy = cpt.y - g_hosePos.y;
            hoseHover = hx * hx + hy * hy < 26 * 26;
        }
        bool handleHover = false;
        if (g_selWorld >= 0 && g_world[g_selWorld].type == OT_PIPE) {
            M2 a = PipeA(g_world[g_selWorld]), b = PipeB(g_world[g_selWorld]);
            float da = (cpt.x - a.x) * (cpt.x - a.x) + (cpt.y - a.y) * (cpt.y - a.y);
            float db = (cpt.x - b.x) * (cpt.x - b.x) + (cpt.y - b.y) * (cpt.y - b.y);
            handleHover = da < 14 * 14 || db < 14 * 14;
        }
        bool wantBlock = !overUI && (hoseHover || handleHover || g_hoseDrag ||
            g_dragEnd >= 0 || g_dragWorld >= 0 || g_dragBody >= 0 || g_dragImport ||
            g_armedType >= 0 || WorldHit(cpt) >= 0 || TBodyHit(cpt) >= 0 || ImportHit(cpt));
        static bool clickBlocked = false;
        if (wantBlock != clickBlocked) {
            clickBlocked = wantBlock;
            LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
            if (wantBlock) ex &= ~WS_EX_TRANSPARENT; else ex |= WS_EX_TRANSPARENT;
            SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, ex);
            SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        if (click && !prevClick && !overUI) {
            M2 at{ (float)cp.x, (float)cp.y };
            float hx = at.x - g_hosePos.x, hy = at.y - g_hosePos.y;
            // hit-test existing objects first: clicking / dragging them must
            // select & move, never spawn an overlapping duplicate
            int bi = TBodyHit(at);
            bool imp = (bi < 0) && ImportHit(at);
            int wi = (bi >= 0 || imp) ? -1 : WorldHit(at);
            int endSel = -1;
            if (g_selWorld >= 0 && g_world[g_selWorld].type == OT_PIPE) {
                M2 a = PipeA(g_world[g_selWorld]), b = PipeB(g_world[g_selWorld]);
                float da = (at.x - a.x) * (at.x - a.x) + (at.y - a.y) * (at.y - a.y);
                float db = (at.x - b.x) * (at.x - b.x) + (at.y - b.y) * (at.y - b.y);
                if (da < 14 * 14 || db < 14 * 14) endSel = (da <= db) ? 0 : 1;
            }
            bool hitExisting = bi >= 0 || imp || wi >= 0 || endSel >= 0;
            if (hoseVis && hx * hx + hy * hy < 26 * 26) {
                g_hoseDrag = true; g_hoseParked = false;
            } else if (g_armedType == OT_PIPE && !hitExisting) {
                // two-click placement: first click anchors the start, second sets the end
                if (g_pipeStage == 0) { g_pipeStart = at; g_pipeStage = 1; }
                else {
                    int nwi = WorldAlloc(OT_PIPE, at);
                    if (nwi >= 0) { WorldSetPipe(g_world[nwi], g_pipeStart, at); g_selWorld = nwi; g_selBody = -1; }
                    g_pipeStage = 0;
                    g_armedType = -1;   // placed pipe stays selected so its endpoints can be dragged right away
                }
            } else if (g_armedType >= 0 && !hitExisting) {
                if (g_armedType <= OT_PIPE) {
                    int nwi = WorldAlloc(g_armedType, at);
                    if (nwi >= 0) { g_selWorld = nwi; g_selBody = -1; }
                } else {
                    int nbi = TBodyAlloc(g_armedType, at);
                    if (nbi >= 0) { g_selBody = nbi; g_selWorld = -1; }
                }
            } else {
                // existing object (or empty space): select / drag; cancels placement mode
                g_armedType = -1;
                g_pipeStage = 0;
                g_dragEnd = endSel;
                if (g_dragEnd < 0) {
                    g_dragBody = bi; g_dragImport = imp;
                    g_dragWorld = (bi >= 0 || imp) ? -1 : wi;
                    g_selBody = bi; g_selImport = imp;
                    g_selWorld = (bi >= 0 || imp) ? -1 : wi;
                } else { g_dragWorld = g_dragBody = -1; g_dragImport = false; }
            }
            if (g_selWorld >= 0 || g_selBody >= 0) g_selImport = false;
            if (g_selWorld >= 0 || g_selBody >= 0 || g_selImport) ToolSyncSliders();
            if (g_tool) { SetTimer(g_tool, 1, 15, nullptr); InvalidateRect(g_tool, nullptr, FALSE); }
        }
        if (!click) { g_dragWorld = -1; g_dragBody = -1; g_dragEnd = -1; g_dragImport = false; g_hoseDrag = false; }
        if (g_hoseDrag) {
            g_hosePos = { (float)cp.x, (float)cp.y };
            // spray follows the drag direction; holding still keeps the last aim
            float sp = sqrtf(mvx * mvx + mvy * mvy);
            if (sp > 60.0f) {
                float k = dtRaw * 14.0f; if (k > 1.0f) k = 1.0f;
                M2 t{ mvx / sp, mvy / sp };
                g_hoseAim.x += (t.x - g_hoseAim.x) * k;
                g_hoseAim.y += (t.y - g_hoseAim.y) * k;
                float L = sqrtf(g_hoseAim.x * g_hoseAim.x + g_hoseAim.y * g_hoseAim.y);
                if (L > 1e-4f) { g_hoseAim.x /= L; g_hoseAim.y /= L; }
            }
        }
        else if (hoseVis && !g_hoseParked) {
            // released: hose reels the nozzle back to its parked spot beside the toolbox
            M2 target{ ha.x - 30, ha.y + 70 };
            float k = dtRaw * 12.0f; if (k > 1.0f) k = 1.0f;
            g_hosePos.x += (target.x - g_hosePos.x) * k;
            g_hosePos.y += (target.y - g_hosePos.y) * k;
            float dx = target.x - g_hosePos.x, dy = target.y - g_hosePos.y;
            if (dx * dx + dy * dy < 4.0f) g_hoseParked = true;
        }
        if (g_dragEnd >= 0 && g_selWorld >= 0) {
            WorldObj& o = g_world[g_selWorld];
            M2 a = PipeA(o), b = PipeB(o);
            if (g_dragEnd == 0) a = { (float)cp.x, (float)cp.y }; else b = { (float)cp.x, (float)cp.y };
            WorldSetPipe(o, a, b);
            ToolSyncSliders();
        }
        if (g_dragWorld >= 0) g_world[g_dragWorld].pos = { (float)cp.x, (float)cp.y };
        if (g_dragBody >= 0) {
            Body& db = g_tb[g_dragBody].body;
            db.pos = { (float)cp.x, (float)cp.y };
            db.vel = { 0, 0 };
            if (g_tb[g_dragBody].mode != 2) db.va = 0;
        }
        if (g_dragImport) {
            g_body.pos = { (float)cp.x, (float)cp.y };
            g_body.vel = { 0, 0 };
            g_body.va = 0;
        }
        if (click && !prevClick) {
            clickTimer = 0.15f;
            clickX = (float)cp.x;
            clickY = (float)cp.y;
        }
        prevClick = click;
        if (clickTimer > 0) clickTimer -= dtRaw;
        in.mouseX = (float)cp.x;
        in.mouseY = (float)cp.y;
        in.mouseVX = mvx;
        in.mouseVY = mvy;
        in.clickX = clickX;
        in.clickY = clickY;
        in.clickImp = clickTimer > 0 ? 3500.0f * (clickTimer / 0.15f) : 0.0f;
        in.capture = (stageSeq != lastStageSeq);
        if (in.capture) lastStageSeq = stageSeq;
        frameIndex++;

        if (frameIndex % 60 == 0) {
            SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            // keep the panel above the water so dropped models emerge from behind it
            if (g_panel && IsWindowVisible(g_panel))
                SetWindowPos(g_panel, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (g_tool && IsWindowVisible(g_tool))
                SetWindowPos(g_tool, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }

        RenderFrame(in);
        CompositeToScreen();

        // periodic snapshot so a crash / force-kill still keeps the last scene
        static double lastSave = 0.0;
        if (t - lastSave > 8.0) { lastSave = t; SaveState(); }

        QueryPerformanceCounter(&now);
        double elapsed = (double)(now.QuadPart - start.QuadPart) / freq.QuadPart - t;
        double remain = 1.0 / 60.0 - elapsed;
        if (remain > 0.002) Sleep((DWORD)(remain * 1000.0 - 1.0));
    }

    SaveState();
    timeEndPeriod(1);
    WaitForSingleObject(capThread, 2000);
    CloseHandle(capThread);
    WaitForSingleObject(tempThread, 2500);
    CloseHandle(tempThread);
    g_camRun = false;
    if (g_camThread) { WaitForSingleObject(g_camThread, 2000); CloseHandle(g_camThread); }
    DeleteCriticalSection(&g_camCs);
    vkDeviceWaitIdle(vk.dev);
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    UnregisterHotKey(g_hwnd, 1);
    UnregisterHotKey(g_hwnd, 2);
    UnregisterHotKey(g_hwnd, 3);
    DestroyWindow(g_hwnd);
    if (g_gdip) Gdiplus::GdiplusShutdown(g_gdip);
    CloseHandle(mutex);
    return 0;
}