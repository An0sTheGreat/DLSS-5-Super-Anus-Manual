// Experimental Vulkan path: append the verified NR snippet directly after a
// successful native DLSS SR evaluation in the same recording command buffer.
#include "vulkan_nr_range.hpp"
namespace vulkan_native
{
using Result = NVSDK_NGX_Result;
using Params = NVSDK_NGX_Parameter;
using Handle = NVSDK_NGX_Handle;
// NGX exports the same init under several names. Argument lists below match the game's own
// call sites (Enshrouded prefers Init_ProjectID_Ext and falls back to Init_ProjectID).
using InitProject = Result (*)(const char *, NVSDK_NGX_EngineType, const char *, const wchar_t *,
    VkInstance, VkPhysicalDevice, VkDevice, PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr,
    NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo *);                    // Init_ProjectID_Ext
using InitProjectBasic = Result (*)(const char *, NVSDK_NGX_EngineType, const char *, const wchar_t *,
    VkInstance, VkPhysicalDevice, VkDevice, NVSDK_NGX_Version,
    const NVSDK_NGX_FeatureCommonInfo *);                                        // Init_ProjectID
using InitExt2 = Result (*)(unsigned long long, const wchar_t *, VkInstance, VkPhysicalDevice, VkDevice,
    PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version, const Params *);  // Init_Ext2
using Create0 = Result (*)(VkCommandBuffer, NVSDK_NGX_Feature, Params *, Handle **);        // CreateFeature
using Create = Result (*)(VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, Params *, Handle **);
using Evaluate = Result (*)(VkCommandBuffer, const Handle *, const Params *, void *);
using Release = Result (*)(Handle *);

constexpr unsigned max_passes = 10;
struct Feature { const Handle *native = nullptr; Handle *nr[max_passes] = {}; int create_flags = 0; };
Feature features[32];
SRWLOCK mutex = SRWLOCK_INIT;
InitProject original_init = nullptr;
Create original_create = nullptr;
Evaluate original_evaluate = nullptr, original_evaluate_c = nullptr;
Release original_release = nullptr;
VkDevice device = VK_NULL_HANDLE;
HMODULE snippet = nullptr;
HMODULE caller_module = nullptr;
using SnippetInit = Result (*)(unsigned long long, const wchar_t *, VkInstance, VkPhysicalDevice, VkDevice,
    PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, NVSDK_NGX_Version, const Params *);
SnippetInit snippet_init = nullptr;
Create snippet_create = nullptr;
Evaluate snippet_evaluate = nullptr;
Release snippet_release = nullptr;
using Shutdown0 = Result (*)();
using Shutdown1 = Result (*)(VkDevice);
Shutdown1 snippet_shutdown1 = nullptr, original_shutdown1 = nullptr;
Shutdown0 original_shutdown0 = nullptr;
ULONG_PTR *caller_slot = nullptr, caller_original = 0;
std::atomic_bool startup_started = false, hook_finished = false;
DWORD evaluation_tls = TLS_OUT_OF_INDEXES;
bool initialized = false, failed = false;
using GetProcAddressFn = FARPROC (WINAPI *)(HMODULE, LPCSTR);
GetProcAddressFn original_get_proc_address = nullptr;

// NGX's core library (_nvngx.dll) is what the game talks to. The core in turn resolves the same
// export names from the per-feature plugin DLLs (nvngx_dlss.dll, nvngx_dlssg.dll, ...). Those
// lookups must pass through untouched: the wrappers keep one "original" per name, so wrapping a
// plugin's export would forward the core's own calls to the wrong module.
bool ngx_core_module(HMODULE module)
{
    wchar_t path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(module, path, static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) return false;
    const wchar_t *leaf = path;
    for (const wchar_t *c = path; *c; ++c) if (*c == L'\\' || *c == L'/') leaf = c + 1;
    return _wcsicmp(leaf, L"_nvngx.dll") == 0 || _wcsicmp(leaf, L"nvngx.dll") == 0;
}
using ModuleFilter = bool (*)(HMODULE);
ModuleFilter module_filter = &ngx_core_module;

void message(const char *stage, unsigned result)
{
    char text[256] = {};
    diagnostic_format(text, "NR Vulkan experimental: %s (0x%08X).", stage, result);
    log_text(reshade::log::level::info, text);
}

// Vulkan orders nothing implicitly: the private passes read and write the image DLSS just wrote
// (and each other's output) inside the same command buffer, so every hand-off needs a barrier.
using CmdPipelineBarrier = void (VKAPI_PTR *)(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
    uint32_t, const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t, const VkImageMemoryBarrier *);
CmdPipelineBarrier cmd_pipeline_barrier = nullptr;
int debug_mask();
void full_barrier(VkCommandBuffer commands)
{
    if (debug_mask() & 1024) return;
    if (!cmd_pipeline_barrier)
    {
        const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
        if (loader) cmd_pipeline_barrier = reinterpret_cast<CmdPipelineBarrier>(original_get_proc_address(loader, "vkCmdPipelineBarrier"));
        if (!cmd_pipeline_barrier) return;
    }
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    cmd_pipeline_barrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// The NR plugin must never read and write the same image: its tiled compute passes race against their own
// output (rectangular garbage around bright pixels). The D3D12 path snapshots the input for the same reason,
// so each pass here first copies the game's DLSS output into a private scratch image and reads that instead.
// Device-level calls go through the loader's exported core entry points (the same route full_barrier uses).
struct VkFunctions
{
    PFN_vkCreateImage create_image; PFN_vkDestroyImage destroy_image; PFN_vkGetImageMemoryRequirements memory_requirements;
    PFN_vkAllocateMemory allocate_memory; PFN_vkFreeMemory free_memory; PFN_vkBindImageMemory bind_memory;
    PFN_vkCreateImageView create_view; PFN_vkDestroyImageView destroy_view; PFN_vkCmdCopyImage copy_image; PFN_vkCmdBlitImage blit_image;
    PFN_vkGetPhysicalDeviceMemoryProperties memory_properties; PFN_vkDeviceWaitIdle wait_idle;
    CmdPipelineBarrier pipeline_barrier;
};
VkFunctions vk = {};
VkPhysicalDevice physical_device = VK_NULL_HANDLE;
struct Scratch
{
    VkImage image = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED; unsigned width = 0, height = 0;
    NVSDK_NGX_Resource_VK resource = {};
};
Scratch scratch;
vulkan_range::Api range_api = {};
vulkan_range::Pipeline range_pipeline;
bool range_failed = false;

template <class F> bool resolve_vk(HMODULE loader, const char *name, F &out)
{
    out = reinterpret_cast<F>(original_get_proc_address(loader, name));
    return out != nullptr;
}

bool load_vk()
{
    if (vk.copy_image) return true;
    const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    if (!loader || !original_get_proc_address) return false;
    VkFunctions f = {};
    const bool ok = resolve_vk(loader, "vkCreateImage", f.create_image) && resolve_vk(loader, "vkDestroyImage", f.destroy_image) &&
        resolve_vk(loader, "vkGetImageMemoryRequirements", f.memory_requirements) && resolve_vk(loader, "vkAllocateMemory", f.allocate_memory) &&
        resolve_vk(loader, "vkFreeMemory", f.free_memory) && resolve_vk(loader, "vkBindImageMemory", f.bind_memory) &&
        resolve_vk(loader, "vkCreateImageView", f.create_view) && resolve_vk(loader, "vkDestroyImageView", f.destroy_view) &&
        resolve_vk(loader, "vkCmdCopyImage", f.copy_image) && resolve_vk(loader, "vkCmdBlitImage", f.blit_image) && resolve_vk(loader, "vkGetPhysicalDeviceMemoryProperties", f.memory_properties) &&
        resolve_vk(loader, "vkDeviceWaitIdle", f.wait_idle) && resolve_vk(loader, "vkCmdPipelineBarrier", f.pipeline_barrier);
    if (ok) vk = f;
    return ok;
}

void release_range()
{
    if (range_pipeline.ready() && device) { vk.wait_idle(device); vulkan_range::destroy(range_api, device, range_pipeline); }
    range_failed = false;
}

void release_scratch()
{
    if (!scratch.image && !scratch.view && !scratch.memory) return;
    if (device) vk.wait_idle(device);   // previously submitted frames may still read it; the open command buffer has not used it yet
    if (scratch.view) vk.destroy_view(device, scratch.view, nullptr);
    if (scratch.image) vk.destroy_image(device, scratch.image, nullptr);
    if (scratch.memory) vk.free_memory(device, scratch.memory, nullptr);
    scratch = {};
}

bool ensure_scratch(const NVSDK_NGX_Resource_VK &output)
{
    const auto &info = output.Resource.ImageViewInfo;
    // Debug 4096: UNORM scratch, so the blit clamps the HDR input to 0..1 (diagnostic for overflow in the plugin).
    const VkFormat format = (debug_mask() & 4096) ? VK_FORMAT_R16G16B16A16_UNORM : info.Format;
    if (scratch.image && scratch.format == format && scratch.width == info.Width && scratch.height == info.Height) return true;
    if (!load_vk() || !device || !physical_device || !info.Width || !info.Height) return false;
    release_scratch();
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D; image_info.format = format; image_info.extent = {info.Width, info.Height, 1};
    image_info.mipLevels = 1; image_info.arrayLayers = 1; image_info.samples = VK_SAMPLE_COUNT_1_BIT; image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE; image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    Scratch next;
    bool ok = vk.create_image(device, &image_info, nullptr, &next.image) == VK_SUCCESS;
    if (ok)
    {
        VkMemoryRequirements requirements = {}; vk.memory_requirements(device, next.image, &requirements);
        VkPhysicalDeviceMemoryProperties properties = {}; vk.memory_properties(physical_device, &properties);
        uint32_t type = properties.memoryTypeCount;
        for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
            if ((requirements.memoryTypeBits >> i & 1) && (properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size; allocate.memoryTypeIndex = type;
        ok = type != properties.memoryTypeCount && vk.allocate_memory(device, &allocate, nullptr, &next.memory) == VK_SUCCESS &&
            vk.bind_memory(device, next.image, next.memory, 0) == VK_SUCCESS;
    }
    if (ok)
    {
        VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view_info.image = next.image; view_info.viewType = VK_IMAGE_VIEW_TYPE_2D; view_info.format = format;
        view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ok = vk.create_view(device, &view_info, nullptr, &next.view) == VK_SUCCESS;
    }
    next.format = format; next.width = info.Width; next.height = info.Height;
    if (ok)
    {
        auto &view = next.resource.Resource.ImageViewInfo;
        next.resource.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW; next.resource.ReadWrite = true;
        view.ImageView = next.view; view.Image = next.image; view.SubresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        view.Format = format; view.Width = info.Width; view.Height = info.Height;
        scratch = next;
        message("NR input scratch image created", format);
        return true;
    }
    scratch = next; release_scratch();
    message("NR input scratch image creation failed", format);
    return false;
}

// Live range-shader settings, re-read ~4x/second: ReShade.ini [RenoDXNeuralResolution] VulkanNrKnee (percent, where the
// highlight roll-off starts) and the overlay's own [RENODX-DLSS] Encoding / Diffuse White (nits) settings.
struct RangeSettings { float knee; unsigned encoding; float diffuse_white; };
RangeSettings range_settings()
{
    static std::atomic<unsigned long long> last_tick{0};
    static std::atomic<int> knee{80}, encoding{0}, white{100};
    const auto now = GetTickCount64();
    if (now - last_tick.load(std::memory_order_relaxed) > 250)
    {
        last_tick.store(now, std::memory_order_relaxed);
        int value = 80;
        if (get_config_int("RenoDXNeuralResolution", "VulkanNrKnee", value)) knee.store(std::clamp(value, 10, 95), std::memory_order_relaxed);
        // Encoding is a per-preset setting: [RENODX-DLSS-presetN] with N the active preset (LastEnabledPreset).
        int preset = 1; get_config_int("RenoDXNeuralResolution", "LastEnabledPreset", preset);
        char section[] = "RENODX-DLSS-preset1"; section[sizeof(section) - 2] = static_cast<char>('0' + std::clamp(preset, 1, 3));
        int mode = 0; get_config_int(section, "DirectNeuralRenderingEncoding", mode);
        mode = std::clamp(mode, 0, 5); encoding.store(mode, std::memory_order_relaxed);
        // Automatic diffuse white per encoding (matches the overlay's help text), unless overridden.
        int override_white = 0, nits = 0; get_config_int("RENODX-DLSS", "DirectNeuralRenderingDiffuseWhiteOverride", override_white);
        get_config_int("RENODX-DLSS", "DirectNeuralRenderingDiffuseWhiteNits", nits);
        const int automatic = mode == 3 || mode == 4 ? 250 : mode == 5 ? 203 : 100;
        white.store(override_white == 1 && nits >= 1 ? std::clamp(nits, 1, 10000) : automatic, std::memory_order_relaxed);
    }
    return {static_cast<float>(knee.load(std::memory_order_relaxed)) / 100.0f, static_cast<unsigned>(encoding.load(std::memory_order_relaxed)),
        static_cast<float>(white.load(std::memory_order_relaxed))};
}

vulkan_range::Push range_push(const NVSDK_NGX_Resource_VK &output, unsigned mode, float transfer = 1.0f, float sharpness = 0.0f)
{
    const auto settings = range_settings();
    const auto &info = output.Resource.ImageViewInfo;
    return {info.Width, info.Height, settings.knee, mode, transfer, sharpness, settings.encoding, settings.diffuse_white};
}

bool ensure_range()
{
    if (range_pipeline.ready()) return true;
    if (range_failed || !device) return false;
    const HMODULE loader = GetModuleHandleW(L"vulkan-1.dll");
    const bool ok = loader && original_get_proc_address &&
        vulkan_range::load(range_api, [loader](const char *name) { return reinterpret_cast<void *>(original_get_proc_address(loader, name)); }) &&
        vulkan_range::create(range_api, device, range_pipeline);
    if (ok) { message("NR range compression pipeline created", static_cast<unsigned>(range_settings().knee * 100.0f)); return true; }
    range_failed = true;
    message("NR range compression pipeline creation failed", 0);
    return false;
}

// The range pass needs a plain 2D rgba16f output (the plugin's other formats keep the copy path).
bool range_applies(const NVSDK_NGX_Resource_VK *output)
{
    return output && output->Type == NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW && !(debug_mask() & (2048 | 4096 | 8192)) &&
        output->Resource.ImageViewInfo.Format == VK_FORMAT_R16G16B16A16_SFLOAT;
}

void memory_barrier(VkCommandBuffer commands)
{
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vk.pipeline_barrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// Neural result back into the game's output: undo the compression in place (each pixel only touches itself).
bool expand_output(VkCommandBuffer commands, const NVSDK_NGX_Resource_VK *output)
{
    if (!output || !ensure_range()) return false;
    const auto &info = output->Resource.ImageViewInfo;
    memory_barrier(commands);   // the plugin's writes must be visible to the expand pass
    vulkan_range::record(range_api, device, range_pipeline, commands, scratch.view, info.ImageView, range_push(*output, 1));
    memory_barrier(commands);
    return true;
}

// Transfer above 100% and sharpening, on the neural result in the compressed domain (before the expand pass).
bool resolve_output(VkCommandBuffer commands, const NVSDK_NGX_Resource_VK *output, float transfer, float sharpness)
{
    if (!output || !ensure_range()) return false;
    memory_barrier(commands);
    vulkan_range::record(range_api, device, range_pipeline, commands, scratch.view, output->Resource.ImageViewInfo.ImageView,
        range_push(*output, 2, transfer, sharpness));
    memory_barrier(commands);
    return true;
}

// Fill the scratch image (the NR plugin's colour input) from the game's DLSS output, all in the open command
// buffer: compressed into 0..1 by the range pass (use_range), else a plain copy or blit.
bool snapshot_output(VkCommandBuffer commands, const NVSDK_NGX_Resource_VK *output, bool use_range)
{
    if (!output || output->Type != NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW || !ensure_scratch(*output)) return false;
    if (use_range && !ensure_range()) return false;
    const auto &info = output->Resource.ImageViewInfo;
    VkImageMemoryBarrier to_copy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_copy.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; to_copy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_copy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; to_copy.newLayout = VK_IMAGE_LAYOUT_GENERAL;   // contents are fully overwritten below
    to_copy.srcQueueFamilyIndex = to_copy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_copy.image = scratch.image; to_copy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.pipeline_barrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_copy);
    if (use_range)
    {
        vulkan_range::record(range_api, device, range_pipeline, commands, info.ImageView, scratch.view, range_push(*output, 0));
        memory_barrier(commands);
        return true;
    }
    VkImageCopy region = {};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, info.SubresourceRange.baseMipLevel, info.SubresourceRange.baseArrayLayer, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; region.extent = {info.Width, info.Height, 1};
    if (scratch.format == info.Format)
        vk.copy_image(commands, info.Image, VK_IMAGE_LAYOUT_GENERAL, scratch.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    else
    {   // differing format (debug 4096): blit converts, and float->UNORM clamps
        VkImageBlit blit = {};
        blit.srcSubresource = region.srcSubresource; blit.dstSubresource = region.dstSubresource;
        blit.srcOffsets[1] = {static_cast<int32_t>(info.Width), static_cast<int32_t>(info.Height), 1};
        blit.dstOffsets[1] = blit.srcOffsets[1];
        vk.blit_image(commands, info.Image, VK_IMAGE_LAYOUT_GENERAL, scratch.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    }
    VkMemoryBarrier visible{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    visible.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; visible.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vk.pipeline_barrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &visible, 0, nullptr, 0, nullptr);
    return true;
}

Result scaling_ratio(Params *parameters)
{
    if (!parameters) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    parameters->Set("DLSSNR.ScalingRatio", 1.0f);
    return NVSDK_NGX_Result_Success;
}

// The plugin verifies its caller by asking GetModuleFileNameW for the calling module and only
// accepts NVIDIA's NGX core. The private calls come from this add-on (and, historically, were
// expected from the game executable), so both report a sibling path ending in _nvngx.dll.
DWORD WINAPI caller_filename(HMODULE module, LPWSTR output, DWORD capacity)
{
    const DWORD length = GetModuleFileNameW(module, output, capacity);
    if ((module != caller_module && module != g_target_module) || length == 0 || length >= capacity) return length;
    wchar_t *leaf = output;
    for (wchar_t *c = output; *c; ++c) if (*c == L'/' || *c == 0x5C) leaf = c + 1;
    constexpr wchar_t name[] = L"_nvngx.dll";
    const std::size_t room = capacity - static_cast<std::size_t>(leaf - output);
    if (room < std::size(name)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return capacity; }
    memcpy(leaf, name, sizeof(name));
    return static_cast<DWORD>((leaf - output) + std::size(name) - 1);
}

bool exact_snippet(const wchar_t *path)
{
    // NVIDIA 310.8.0.0 (the build the Vulkan path was developed against), its SF repack
    // (manager build for pre-Blackwell GPUs) and NVIDIA-signed 310.9.16.0 (manager build
    // for RTX 50; same exports and Vulkan contract, verified by tests/nr_contract_probe.cpp).
    constexpr unsigned char accepted[3][32] = {
        {0xe1,0x6b,0xcf,0x15,0xe1,0x6e,0x13,0xf5,0x27,0x49,0x1c,0xdf,0x78,0x45,0xb2,0xfe,
         0x65,0x21,0xa7,0x38,0xd8,0xf7,0xc9,0xc7,0x21,0x86,0x6a,0x84,0x96,0xe1,0xfc,0x8e},
        {0xe6,0x7d,0xee,0x20,0x93,0x20,0xcd,0xaf,0xe0,0xe9,0x3e,0x45,0x67,0x5d,0x7a,0xa3,
         0x43,0x23,0xa5,0x3a,0xcc,0x57,0xa7,0x2b,0x2e,0x40,0xa1,0x81,0x58,0x1c,0x98,0x9a},
        {0x2b,0xc1,0x9b,0xc0,0x9a,0x7b,0x89,0xdd,0x44,0xf7,0x3e,0x2a,0xc0,0x10,0x8f,0xcc,
         0x58,0x6e,0x21,0x54,0xbd,0xd0,0x83,0x0f,0x24,0x2f,0x4f,0x04,0x0e,0x28,0x78,0x9f}};
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE algorithm = nullptr; BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    static unsigned char bytes[1 << 16];   // 160 MB file: large reads keep this off the game thread's critical path
    while (ok) { DWORD count = 0; if (!ReadFile(file, bytes, sizeof(bytes), &count, nullptr)) { ok = false; break; }
        if (!count) break; ok = BCryptHashData(hash, bytes, count, 0) >= 0; }
    unsigned char digest[32] = {};
    ok = ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0 &&
        std::any_of(std::begin(accepted), std::end(accepted), [&](const auto &hash) { return memcmp(digest, hash, sizeof(digest)) == 0; });
    if (hash) BCryptDestroyHash(hash); if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); CloseHandle(file);
    return ok;
}

bool patch_caller_import()
{
    auto *base = reinterpret_cast<unsigned char *>(snippet);
    auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return false;
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const size_t size = nt->OptionalHeader.SizeOfImage;
    const auto imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imports.VirtualAddress || imports.VirtualAddress >= size) return false;
    for (size_t offset = 0; offset + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= imports.Size; offset += sizeof(IMAGE_IMPORT_DESCRIPTOR))
    {
        const auto *desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + imports.VirtualAddress + offset);
        if (!desc->Name) break;
        for (size_t i = 0; desc->OriginalFirstThunk && desc->FirstThunk; ++i)
        {
            const size_t lookup = desc->OriginalFirstThunk + i * sizeof(ULONG_PTR), address = desc->FirstThunk + i * sizeof(ULONG_PTR);
            if (lookup + sizeof(ULONG_PTR) > size || address + sizeof(ULONG_PTR) > size) return false;
            const auto name = *reinterpret_cast<const ULONG_PTR *>(base + lookup); if (!name) break;
            if (IMAGE_SNAP_BY_ORDINAL64(name) || name >= size) continue;
            if (memcmp(base + name + sizeof(WORD), "GetModuleFileNameW", 19) != 0) continue;
            if (caller_slot) return false; caller_slot = reinterpret_cast<ULONG_PTR *>(base + address);
        }
    }
    if (!caller_slot) return false;
    caller_original = *caller_slot;
    DWORD protection = 0, ignored = 0;
    if (!VirtualProtect(caller_slot, sizeof(*caller_slot), PAGE_READWRITE, &protection)) return false;
    *caller_slot = reinterpret_cast<ULONG_PTR>(&caller_filename);
    return VirtualProtect(caller_slot, sizeof(*caller_slot), protection, &ignored) != FALSE;
}

bool open_snippet(const wchar_t *directory)
{
    (void)directory;
    wchar_t path[MAX_PATH] = {}; size_t length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    while (length && path[length - 1] != L'\\' && path[length - 1] != L'/') --length;
    constexpr wchar_t filename[] = L"nvngx_dlssnr.dll";
    for (size_t i = 0; filename[i] && length + 1 < std::size(path); ++i) path[length++] = filename[i];
    path[length] = 0;
    if (!exact_snippet(path)) { message("exact nvngx_dlssnr.dll not found", 0); return false; }
    snippet = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    caller_module = GetModuleHandleW(nullptr);
    if (!snippet) { message("nvngx_dlssnr.dll failed to load", GetLastError()); return false; }
    if (!caller_slot && !patch_caller_import()) { message("nvngx_dlssnr.dll GetModuleFileNameW import not patched", 0); return false; }
    snippet_init = reinterpret_cast<SnippetInit>(original_get_proc_address(snippet, "NVSDK_NGX_VULKAN_Init_Ext2"));
    snippet_create = reinterpret_cast<Create>(original_get_proc_address(snippet, "NVSDK_NGX_VULKAN_CreateFeature1"));
    snippet_evaluate = reinterpret_cast<Evaluate>(original_get_proc_address(snippet, "NVSDK_NGX_VULKAN_EvaluateFeature"));
    snippet_release = reinterpret_cast<Release>(original_get_proc_address(snippet, "NVSDK_NGX_VULKAN_ReleaseFeature"));
    snippet_shutdown1 = reinterpret_cast<Shutdown1>(original_get_proc_address(snippet, "NVSDK_NGX_VULKAN_Shutdown1"));
    if (!(snippet_init && snippet_create && snippet_evaluate && snippet_release)) { message("nvngx_dlssnr.dll is missing a Vulkan export", 0); return false; }
    return true;
}

void set_creation(Params *p, unsigned width, unsigned height)
{
    p->Set("CreationNodeMask", 1u); p->Set("VisibilityNodeMask", 1u);
    for (const char *key : {"Width","OutWidth","DLSSNR.Width","DLSSNR.InputWidth","DLSSNR.OutputWidth","DLSSNR.Output.Width"}) p->Set(key, width);
    for (const char *key : {"Height","OutHeight","DLSSNR.Height","DLSSNR.InputHeight","DLSSNR.OutputHeight","DLSSNR.Output.Height"}) p->Set(key, height);
    p->Set("PerfQualityValue", 2); p->Set("DLSSNR.Hint.Render.Preset", 1u);
    p->Set("DLSSNRComputeScalingRatioCallback", reinterpret_cast<void *>(&scaling_ratio));
    p->Set("DLSSNR.ScalingRatio", 1.0f); p->Set("DLSSNR.Scale", 1.0f); p->Set("DLSSNR.Upscaling", 0);
}

// Live values of the overlay's controls, held in the upstream image (the same slots its D3D12 path
// copies into DLSSNR.* each frame). RVAs verified against updated-official-renodx-dlss.addon64.
struct UpstreamNr { float intensity, local_tone, local_structure, global_tone; int style; bool auto_mask; float skin; };
UpstreamNr read_upstream_nr()
{
    const auto base = reinterpret_cast<std::uintptr_t>(g_target_module);
    const auto f = [base](std::uintptr_t rva) { return *reinterpret_cast<volatile float *>(base + rva); };
    UpstreamNr v{};
    v.intensity = f(0x26D854); v.local_tone = f(0x26D858); v.local_structure = f(0x26D85C); v.global_tone = f(0x26D860);
    v.style = *reinterpret_cast<volatile int *>(base + 0x26D864);
    v.auto_mask = *reinterpret_cast<volatile unsigned char *>(base + 0x26D86C) == 1;
    v.skin = f(0x26D870);
    return v;
}

// The overlay's "Hook Method" status line ("Upscaled: Waiting" / "Upscaled: Active, <source>") is recomputed every frame
// by the upstream image from two globals that only its own D3D12 hook writes (verified: one writer, one reader, UI only):
// the GetTickCount64 time of its last evaluation (RVA 0x270988) and the source id of that evaluation (RVA 0x270962;
// 1 = "native DLSS SR/AA/RR output"). It reads "Active" while the last evaluation is under 2 s old. The Vulkan path never
// goes through that hook, so record each successful pass the same way. RVAs checked against updated-official-renodx-dlss.addon64.
void mark_upstream_active()
{
    const auto base = reinterpret_cast<std::uintptr_t>(g_target_module);
    *reinterpret_cast<volatile unsigned char *>(base + 0x270962) = 1;
    *reinterpret_cast<volatile unsigned long long *>(base + 0x270988) = GetTickCount64();
}

// Hook Method: Off(0) disables, Auto(1)/Upscaled(2) apply to the upscaler output (the only point this path has).
bool hook_method_allows_upscaled()
{
    static std::atomic<unsigned long long> last_tick{0};
    static std::atomic<int> cached{2};
    const auto now = GetTickCount64();
    if (now - last_tick.load(std::memory_order_relaxed) > 250)
    {
        last_tick.store(now, std::memory_order_relaxed);
        int value = 2;
        if (get_config_int("RENODX-DLSS", "DirectNeuralRenderingHookPoint", value)) cached.store(value, std::memory_order_relaxed);
    }
    const int hook = cached.load(std::memory_order_relaxed);
    return hook == 1 || hook == 2;
}

// ReShade.ini [RenoDXNeuralResolution] VulkanNrDebug (re-read live, ~4x/second). Bit 1 flips reverse-Z,
// 2 depth and 4 motion use output-sized sub-rects, 8 forces motion scale 1, 16 zeroes jitter, 32 turns
// the character mask off, 64 removes depth, 128 removes motion vectors, 256 enables UI correction,
// 512 pretends no HDR (no change today), 1024 skips the barriers, 2048 reads the game's output in place
// instead of through the scratch snapshot (the old behaviour), 4096 clamps the snapshot to 0..1 (diagnostic),
// 8192 skips the range compression and uses the plain copy (rgba16f outputs are compressed by default).
int debug_mask()
{
    static std::atomic<unsigned long long> last_tick{0};
    static std::atomic<int> cached{0};
    const auto now = GetTickCount64();
    if (now - last_tick.load(std::memory_order_relaxed) > 250)
    {
        last_tick.store(now, std::memory_order_relaxed);
        int value = 0;
        get_config_int("RenoDXNeuralResolution", "VulkanNrDebug", value);
        if (value != cached.exchange(value)) { char text[80] = {}; diagnostic_format(text, "VulkanNrDebug mask is now %d", value); message(text, 1); }
    }
    return cached.load(std::memory_order_relaxed);
}

void log_color_inputs_once(Params *p)
{
    static std::atomic_bool done = false;
    if (done.exchange(true)) return;
    float pre = -1, scale = -1; int flags = -1; void *exposure = nullptr, *output = nullptr, *color = nullptr;
    p->Get("DLSS.Pre.Exposure", &pre); p->Get("DLSS.Exposure.Scale", &scale); p->Get("DLSS.Feature.Create.Flags", &flags);
    p->Get("ExposureTexture", &exposure); p->Get("Output", &output); p->Get("Color", &color);
    unsigned format = 0, ow = 0, oh = 0, cformat = 0;
    if (output) { const auto *r = static_cast<const NVSDK_NGX_Resource_VK *>(output); format = r->Resource.ImageViewInfo.Format; ow = r->Resource.ImageViewInfo.Width; oh = r->Resource.ImageViewInfo.Height; }
    if (color) cformat = static_cast<const NVSDK_NGX_Resource_VK *>(color)->Resource.ImageViewInfo.Format;
    const auto up = read_upstream_nr();
    char text[256] = {};
    diagnostic_format(text, "color inputs: output fmt=%u %ux%u color fmt=%u preExposure=%.4f exposureScale=%.4f exposureTex=%u createFlags=0x%X | settings intensity=%.2f tone=%.2f/%.2f struct=%.2f skin=%.2f style=%d mask=%d",
        format, ow, oh, cformat, pre, scale, exposure ? 1u : 0u, static_cast<unsigned>(flags), up.intensity, up.global_tone, up.local_tone, up.local_structure, up.skin, up.style, up.auto_mask ? 1 : 0);
    message(text, 1);
}

// Returns the pass controls it applied. With the range pass active (`resolve_above_one`), the plugin's intensity covers
// transfer up to 100% and the resolve pass applies the part above 100%.
nr::PassResolve set_evaluation(Params *p, unsigned width, unsigned height, unsigned pass, int create_flags, const NVSDK_NGX_Resource_VK *snapshot, bool resolve_above_one)
{
    log_color_inputs_once(p);
    const int dbg = debug_mask();
    // Colour/output are output-sized; depth and motion vectors are still at the game's render size.
    unsigned render_w = 0, render_h = 0;
    p->Get("DLSS.Render.Subrect.Dimensions.Width", &render_w); p->Get("DLSS.Render.Subrect.Dimensions.Height", &render_h);
    if (!render_w || !render_h) { render_w = width; render_h = height; }
    const unsigned depth_w = (dbg & 2) ? width : render_w, depth_h = (dbg & 2) ? height : render_h;
    const unsigned mv_w = (dbg & 4) ? width : render_w, mv_h = (dbg & 4) ? height : render_h;
    void *output = nullptr, *depth = nullptr, *motion = nullptr;
    p->Get("Output", &output); p->Get("Depth", &depth); p->Get("MotionVectors", &motion);
    p->Set("DLSSNR.Color", snapshot ? const_cast<NVSDK_NGX_Resource_VK *>(snapshot) : output); p->Set("DLSSNR.Output", output); p->Set("DLSSNR.Depth", depth); p->Set("DLSSNR.MVec", motion);
    const struct { const char *key; unsigned w, h; } surfaces[] = {{"DLSSNR.Color", width, height}, {"DLSSNR.Output", width, height},
        {"DLSSNR.Depth", depth_w, depth_h}, {"DLSSNR.MVec", mv_w, mv_h}};
    // The plugin's parameter names carry no dot before "Subrect" (DLSSNR.ColorSubrectWidth).
    for (const auto &surface : surfaces)
    { char x[64] = {}, y[64] = {}, w[64] = {}, h[64] = {}; diagnostic_format(x, "%sSubrectBaseX", surface.key); diagnostic_format(y, "%sSubrectBaseY", surface.key);
      diagnostic_format(w, "%sSubrectWidth", surface.key); diagnostic_format(h, "%sSubrectHeight", surface.key); p->Set(x, 0u); p->Set(y, 0u); p->Set(w, surface.w); p->Set(h, surface.h); }
    // Optional inputs this path does not provide: explicitly empty so stale game values cannot leak in.
    for (const char *key : {"DLSSNR.Backbuffer","DLSSNR.ControlMask","DLSSNR.BidirectionalDistortionField"}) p->Set(key, static_cast<void *>(nullptr));
    // Reverse-Z is declared once, as a DLSS creation flag; there is no per-frame depth parameter.
    int reset = 0, inverted = (create_flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0; p->Get("Reset", &reset);
    if (dbg & 1) inverted ^= 1;
    if (dbg & 64) p->Set("DLSSNR.Depth", static_cast<void *>(nullptr));
    if (dbg & 128) p->Set("DLSSNR.MVec", static_cast<void *>(nullptr));
    p->Set("DLSSNR.UI", static_cast<void *>(nullptr)); p->Set("DLSSNR.UIAlpha", static_cast<void *>(nullptr));
    p->Set("DLSSNR.Enabled", 1); p->Set("DLSSNR.Reset", reset); p->Set("DLSSNR.DepthInverted", inverted); p->Set("DLSSNR.UICorrection", (dbg & 256) ? 1 : 0);
    nr::PassResolve base; base.transfer = g_transfer_percent.load(); base.color = g_color_percent.load(); base.sharpness = g_sharpness_percent.load();
    const nr::PassResolve controls = nr::resolve_pass(g_pass_controls, pass, base);
    const UpstreamNr up = read_upstream_nr();
    const float transfer = controls.transfer / 100.0f, color = controls.color / 100.0f;
    p->Set("DLSSNR.Intensity", up.intensity * (resolve_above_one ? std::min(transfer, 1.0f) : transfer)); p->Set("DLSSNR.Style", static_cast<unsigned>(std::clamp(up.style, 0, 2)));
    p->Set("DLSSNR.LocalToneStrength", up.local_tone * color); p->Set("DLSSNR.LocalStructureStrength", up.local_structure * color);
    p->Set("DLSSNR.GlobalToneStrength", up.global_tone * color); p->Set("DLSSNR.SkinStructureStrength", up.skin * color);
    p->Set("DLSSNR.UseAutoMask", (up.auto_mask && !(dbg & 32)) ? 1 : 0);
    float value = 0; if (p->Get("Jitter.Offset.X", &value) == 1) p->Set("DLSSNR.JitterOffsetX", (dbg & 16) ? 0.0f : value);
    if (p->Get("Jitter.Offset.Y", &value) == 1) p->Set("DLSSNR.JitterOffsetY", (dbg & 16) ? 0.0f : value);
    if (p->Get("MV.Scale.X", &value) == 1) p->Set("DLSSNR.MVecScaleX", (dbg & 8) ? 1.0f : value);
    if (p->Get("MV.Scale.Y", &value) == 1) p->Set("DLSSNR.MVecScaleY", (dbg & 8) ? 1.0f : value);
    return controls;
}

// ReShade.ini [RenoDXNeuralResolution] VulkanNgxIntercept=0 leaves every NGX export untouched;
// VulkanPrivateNR=0 keeps the interception but never starts the private NR snippet.
bool intercept_enabled = true, private_nr_enabled = true;
// ReShade.ini VulkanInterceptMask: 1 init, 2 create, 4 evaluate, 8 release, 16 shutdown (default 31).
int intercept_mask = 31;

// Module file name containing an address, for diagnostics.
void module_leaf(const void *address, char (&out)[64])
{
    out[0] = '?'; out[1] = 0;
    HMODULE module = nullptr; char path[MAX_PATH] = {};
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(address), &module) || !module) return;
    if (!GetModuleFileNameA(module, path, MAX_PATH)) return;
    const char *leaf = path; for (const char *c = path; *c; ++c) if (*c == 0x5C || *c == '/') leaf = c + 1;
    std::size_t i = 0; for (; leaf[i] && i + 1 < sizeof(out); ++i) out[i] = leaf[i]; out[i] = 0;
}
void load_switches()
{
    int value = 1;
    if (get_config_int("RenoDXNeuralResolution", "VulkanNgxIntercept", value)) intercept_enabled = value != 0;
    value = 1;
    if (get_config_int("RenoDXNeuralResolution", "VulkanPrivateNR", value)) private_nr_enabled = value != 0;
    value = 31;
    if (get_config_int("RenoDXNeuralResolution", "VulkanInterceptMask", value)) intercept_mask = value;
}

// Common tail of every init variant: bring up the private NR snippet beside the game's NGX.
void after_init(const wchar_t *directory, VkInstance instance, VkPhysicalDevice physical, VkDevice next_device,
    PFN_vkGetInstanceProcAddr gipa, PFN_vkGetDeviceProcAddr gdpa, NVSDK_NGX_Version sdk)
{
    if (!private_nr_enabled) { message("private NR disabled by VulkanPrivateNR=0", 0); return; }
    AcquireSRWLockExclusive(&mutex);
    if (!initialized && !failed)
    {
        device = next_device; physical_device = physical;
        Result init_result = NVSDK_NGX_Result_Fail;
        if (!open_snippet(directory)) failed = true;
        else
        {
            // The plugin expects the parameter block the NGX core hands its plugins. Try, in order:
            // none, a fresh core block, the core's capability block.
            using GetParams = Result (*)(Params **);
            const HMODULE core = GetModuleHandleW(L"_nvngx.dll");
            const auto allocate = core ? reinterpret_cast<GetParams>(original_get_proc_address(core, "NVSDK_NGX_VULKAN_AllocateParameters")) : nullptr;
            const auto capability = core ? reinterpret_cast<GetParams>(original_get_proc_address(core, "NVSDK_NGX_VULKAN_GetCapabilityParameters")) : nullptr;
            const char *labels[3] = {"no parameters", "core AllocateParameters", "core GetCapabilityParameters"};
            for (int attempt = 0; attempt < 3 && init_result != 1; ++attempt)
            {
                Params *block = nullptr;
                if (attempt == 1 && (!allocate || allocate(&block) != 1)) continue;
                if (attempt == 2 && (!capability || capability(&block) != 1)) continue;
                init_result = snippet_init(0x876232c, directory, instance, physical, next_device, gipa, gdpa, sdk, block);
                char text[120] = {};
                diagnostic_format(text, "nvngx_dlssnr.dll Vulkan init with %s returned", labels[attempt]);
                message(text, static_cast<unsigned>(init_result));
            }
            if (init_result == 1) initialized = true; else failed = true;
        }
        message(initialized ? "private NR initialized" : "private NR initialization failed; native output preserved", initialized ? 1 : 0);
    }
    ReleaseSRWLockExclusive(&mutex);
}

Create0 original_create0 = nullptr;
std::atomic_uint diagnostics_logged = 0;
std::atomic_bool init_consumed = false;

// The init thunks (vulkan_init_thunks.asm) only record the game's arguments; the private snippet is
// started here, on the first successful DLSS feature creation, from that record.
void ensure_private_init()
{
    const auto variant = g_vk_init_capture[0];
    if (variant == 0 || init_consumed.exchange(true)) return;
    const auto *a = g_vk_init_capture + 1;
    const auto as = [](unsigned long long v) { return reinterpret_cast<void *>(v); };
    const wchar_t *directory = nullptr; VkInstance instance = nullptr; VkPhysicalDevice physical = nullptr; VkDevice next_device = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr; PFN_vkGetDeviceProcAddr gdpa = nullptr; NVSDK_NGX_Version sdk = NVSDK_NGX_Version_API;
    const char *name = "?";
    if (variant == 2) { name = "Init_Ext2"; directory = static_cast<const wchar_t *>(as(a[1])); instance = static_cast<VkInstance>(as(a[2]));
        physical = static_cast<VkPhysicalDevice>(as(a[3])); next_device = static_cast<VkDevice>(as(a[4]));
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(as(a[5])); gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(as(a[6])); sdk = static_cast<NVSDK_NGX_Version>(a[7] & 0xffffffffu); }
    else if (variant == 3) { name = "Init_ProjectID_Ext"; directory = static_cast<const wchar_t *>(as(a[3])); instance = static_cast<VkInstance>(as(a[4]));
        physical = static_cast<VkPhysicalDevice>(as(a[5])); next_device = static_cast<VkDevice>(as(a[6]));
        gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(as(a[7])); gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(as(a[8])); sdk = static_cast<NVSDK_NGX_Version>(a[9] & 0xffffffffu); }
    else if (variant == 4) { name = "Init_ProjectID"; directory = static_cast<const wchar_t *>(as(a[3])); instance = static_cast<VkInstance>(as(a[4]));
        physical = static_cast<VkPhysicalDevice>(as(a[5])); next_device = static_cast<VkDevice>(as(a[6])); sdk = static_cast<NVSDK_NGX_Version>(a[7] & 0xffffffffu); }
    char text[120] = {};
    diagnostic_format(text, "game NGX init recorded (%s); starting private NR", name);
    message(text, 1);
    after_init(directory, instance, physical, next_device, gipa, gdpa, sdk);
}

Result create_with_nr(VkDevice d, VkCommandBuffer commands, NVSDK_NGX_Feature kind, Params *p, Handle **out, Result result)
{
    if (result != 1 && diagnostics_logged.fetch_add(1) < 8)
    {
        char text[120] = {};
        diagnostic_format(text, "game CreateFeature failed: feature=%d result=0x%08X", static_cast<int>(kind), static_cast<unsigned>(result));
        message(text, 0);
    }
    if (result != 1 || kind != NVSDK_NGX_Feature_SuperSampling || !out || !*out || !p) return result;
    ensure_private_init();
    if (!TryAcquireSRWLockExclusive(&mutex)) return result;
    Feature *slot = nullptr; for (auto &item : features) if (!item.native) { slot = &item; break; }
    unsigned width = 0, height = 0; p->Get("OutWidth", &width); p->Get("OutHeight", &height);
    int create_flags = 0; p->Get("DLSS.Feature.Create.Flags", &create_flags);
    if (diagnostics_logged.fetch_add(1) < 4)
    {
        char text[160] = {};
        diagnostic_format(text, "DLSS feature created by game: out=%ux%u initialized=%u failed=%u flags=0x%X (depthInverted=%d)", width, height, initialized ? 1u : 0u, failed ? 1u : 0u,
            static_cast<unsigned>(create_flags), (create_flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0);
        message(text, 1);
    }
    if (slot && initialized && width && height) { set_creation(p, width, height); Handle *nr = nullptr;
        if (snippet_create(d, commands, NVSDK_NGX_Feature_Reserved18, p, &nr) == 1 && nr) { *slot = {}; slot->native = *out; slot->nr[0] = nr; slot->create_flags = create_flags; }
        else message("private feature creation failed; native output preserved", 0); }
    ReleaseSRWLockExclusive(&mutex); return result;
}

extern "C" Result vulkan_create_dispatch(VkDevice d, VkCommandBuffer commands, NVSDK_NGX_Feature kind, Params *p, Handle **out)
{
    if (diagnostics_logged.load() < 6)
    {
        char leaf[64]; module_leaf(_ReturnAddress(), leaf);
        char text[120] = {}; diagnostic_format(text, "CreateFeature1(feature=%d) called from %s", static_cast<int>(kind), leaf); message(text, 1);
    }
    return create_with_nr(d, commands, kind, p, out, original_create(d, commands, kind, p, out));
}

// CreateFeature (no device argument): use the device captured at init.
extern "C" Result vulkan_create0_dispatch(VkCommandBuffer commands, NVSDK_NGX_Feature kind, Params *p, Handle **out)
{
    if (diagnostics_logged.load() < 6)
    {
        char leaf[64]; module_leaf(_ReturnAddress(), leaf);
        char text[120] = {}; diagnostic_format(text, "CreateFeature(feature=%d) called from %s", static_cast<int>(kind), leaf); message(text, 1);
    }
    return create_with_nr(device, commands, kind, p, out, original_create0(commands, kind, p, out));
}

Result evaluate_dispatch(Evaluate original, VkCommandBuffer commands, const Handle *handle, const Params *parameters, void *callback)
{
    const bool outer = evaluation_tls != TLS_OUT_OF_INDEXES && TlsGetValue(evaluation_tls) == nullptr &&
        TlsSetValue(evaluation_tls, reinterpret_cast<void *>(1)) != FALSE;
    const auto result = original(commands, handle, parameters, callback);
    if (!outer) return result;
    struct ClearTls { ~ClearTls() { TlsSetValue(evaluation_tls, nullptr); } } clear_tls;
    // The private chain works at output resolution only; a different internal NR scale keeps the native image.
    const bool eligible = result == 1 && commands && handle && parameters && g_scale_percent.load() == 100 && nr_enabled() && hook_method_allows_upscaled();
    const unsigned passes = std::clamp(g_observed_pass_count.load(), 1u, max_passes);
    if (diagnostics_logged.load() < 12 && diagnostics_logged.fetch_add(1) < 12)
    {
        char text[200] = {};
        diagnostic_format(text, "DLSS evaluate seen: result=%u scale=%d passes=%u enabled=%u initialized=%u", static_cast<unsigned>(result),
            g_scale_percent.load(), passes, nr_enabled() ? 1u : 0u, initialized ? 1u : 0u);
        message(text, eligible ? 1 : 0);
    }
    if (!eligible || !TryAcquireSRWLockExclusive(&mutex)) return result;
    Feature *feature = nullptr; for (auto &item : features) if (item.native == handle) { feature = &item; break; }
    unsigned width = 0, height = 0; auto *p = const_cast<Params *>(parameters); p->Get("OutWidth", &width); p->Get("OutHeight", &height);
    if (feature && feature->nr[0] && width && height)
    {
        unsigned done = 0;
        void *output_resource = nullptr; p->Get("Output", &output_resource);
        for (unsigned pass = 0; pass < passes; ++pass)
        {
            if (!feature->nr[pass])
            {   // Extra passes get their own feature (own temporal history), created on first use.
                set_creation(p, width, height);
                Handle *created = nullptr;
                if (snippet_create(device, commands, NVSDK_NGX_Feature_Reserved18, p, &created) != 1 || !created) { message("private extra-pass creation failed", pass); break; }
                feature->nr[pass] = created;
            }
            full_barrier(commands);   // DLSS (or the previous private pass) output must be complete and visible
            const bool in_place = (debug_mask() & 2048) != 0;
            const auto *output_vk = static_cast<const NVSDK_NGX_Resource_VK *>(output_resource);
            const bool use_range = !in_place && range_applies(output_vk);
            if (!in_place && !snapshot_output(commands, output_vk, use_range))
            { message("NR input snapshot unavailable; native result retained", pass); break; }
            const nr::PassResolve controls = set_evaluation(p, width, height, pass, feature->create_flags, in_place ? nullptr : &scratch.resource, use_range);
            const auto nr_result = snippet_evaluate(commands, feature->nr[pass], p, nullptr);
            if (nr_result == 1 && use_range)
            {
                const float transfer_above_one = std::max(static_cast<float>(controls.transfer) / 100.0f, 1.0f), sharpness = static_cast<float>(controls.sharpness) / 100.0f;
                if ((transfer_above_one > 1.0f || sharpness > 0.0f) && !resolve_output(commands, output_vk, transfer_above_one, sharpness))
                { message("NR resolve unavailable", pass); break; }
                if (!expand_output(commands, output_vk)) { message("NR range expand unavailable", pass); break; }
            }
            full_barrier(commands);   // and the next consumer must see this pass's result
            if (nr_result != 1) { message("private evaluation failed; native result retained", nr_result); break; }
            ++done;
        }
        if (done) { g_successful_evaluations.fetch_add(1); mark_upstream_active(); }
    }
    ReleaseSRWLockExclusive(&mutex); return result;
}
extern "C" Result vulkan_evaluate_dispatch(VkCommandBuffer c, const Handle *h, const Params *p, void *cb) { return evaluate_dispatch(original_evaluate, c, h, p, cb); }
extern "C" Result vulkan_evaluate_c_dispatch(VkCommandBuffer c, const Handle *h, const Params *p, void *cb) { return evaluate_dispatch(original_evaluate_c, c, h, p, cb); }
extern "C" Result vulkan_release_dispatch(Handle *handle)
{
    if (TryAcquireSRWLockExclusive(&mutex)) { for (auto &item : features) if (item.native == handle) { for (auto *nr : item.nr) if (nr) snippet_release(nr); item = {}; break; }
        ReleaseSRWLockExclusive(&mutex); }
    return original_release(handle);
}

// Tear the private plugin down before the game's NGX (and later its device) goes away; the
// plugin holds CUDA interop objects on the game's device and faults if they outlive it.
void shutdown_private(VkDevice d)
{
    AcquireSRWLockExclusive(&mutex);
    if (initialized && (d == VK_NULL_HANDLE || d == device))
    {
        for (auto &item : features) { for (auto *nr : item.nr) if (nr) snippet_release(nr); item = {}; }
        release_range();
        release_scratch();
        const auto result = snippet_shutdown1 ? snippet_shutdown1(device) : NVSDK_NGX_Result_Fail;
        message("private NR shut down with the game's NGX", static_cast<unsigned>(result));
        initialized = false; failed = false; device = VK_NULL_HANDLE;
        init_consumed.store(false); g_vk_init_capture[0] = 0;   // a later NGX init may start it again
    }
    ReleaseSRWLockExclusive(&mutex);
}
extern "C" Result vulkan_shutdown1_dispatch(VkDevice d) { shutdown_private(d); return original_shutdown1(d); }
extern "C" Result vulkan_shutdown0_dispatch() { shutdown_private(VK_NULL_HANDLE); return original_shutdown0(); }

// One line per distinct NGX export the game asks for, so an unhandled variant is visible in the log.
void note_ngx_lookup(const char *name, bool intercepted, bool plugin_export)
{
    static std::atomic<unsigned> seen[64];
    unsigned hash = 2166136261u ^ (intercepted ? 0x9E3779B9u : plugin_export ? 0x85EBCA6Bu : 0u);
    for (const char *c = name; *c; ++c) hash = (hash ^ static_cast<unsigned char>(*c)) * 16777619u;
    hash |= 1u;
    for (unsigned i = 0; i < 64; ++i)
    {
        unsigned expected = 0;
        auto &slot = seen[(hash + i) % 64];
        if (slot.compare_exchange_strong(expected, hash))
        {
            // Only NVSDK_NGX_VULKAN_* names reach here, so logging cannot recurse into this hook.
            char text[160] = {};
            diagnostic_format(text, "NGX export %s (%s)", name, intercepted ? "intercepted on core library" : plugin_export ? "plugin export, left alone" : "not intercepted");
            message(text, 1);
            return;
        }
        if (expected == hash) return;
    }
}

FARPROC WINAPI get_proc_address_dispatch(HMODULE module, LPCSTR name)
{
    FARPROC target = original_get_proc_address(module, name);
    // GetProcAddress also accepts a 16-bit export ordinal, not a string pointer.
    if (IS_INTRESOURCE(name) || !target) return target;
    const auto is = [name](const char *wanted) { size_t i = 0; while (name[i] && wanted[i] && name[i] == wanted[i]) ++i; return name[i] == wanted[i]; };
    FARPROC replacement = nullptr;
    if (!intercept_enabled) return target;
    if (name[0] == 'N' && module_filter(module))
    {
        // Tail-jump thunks (vulkan_init_thunks.asm) record the device for the DX12 snippet bridge.
        if (is("NVSDK_NGX_D3D12_Init")) { g_d3d12_original_init = reinterpret_cast<void *>(target); return reinterpret_cast<FARPROC>(&d3d12_init_thunk); }
        if (is("NVSDK_NGX_D3D12_Init_Ext")) { g_d3d12_original_init_ext = reinterpret_cast<void *>(target); return reinterpret_cast<FARPROC>(&d3d12_init_ext_thunk); }
        if (is("NVSDK_NGX_D3D12_Init_ProjectID")) { g_d3d12_original_init_project = reinterpret_cast<void *>(target); return reinterpret_cast<FARPROC>(&d3d12_init_project_thunk); }
    }
    const bool ngx_vulkan_name = name[0] == 'N' && name[1] == 'V' && name[2] == 'S' && name[3] == 'D' && name[4] == 'K' && name[5] == '_' && name[6] == 'N' &&
        name[7] == 'G' && name[8] == 'X' && name[9] == '_' && name[10] == 'V' && name[11] == 'U' && name[12] == 'L';
    if (!ngx_vulkan_name) return target;
    // Which wrapper (if any) this export would get, and its mask bit.
    int bit = 0; FARPROC wrapper = nullptr; void **slot = nullptr;
    if (is("NVSDK_NGX_VULKAN_Init_ProjectID_Ext")) { bit = 1; wrapper = reinterpret_cast<FARPROC>(&vk_init_project_ext_thunk); slot = &g_vk_original_init_project_ext; }
    else if (is("NVSDK_NGX_VULKAN_Init_ProjectID")) { bit = 1; wrapper = reinterpret_cast<FARPROC>(&vk_init_project_thunk); slot = &g_vk_original_init_project; }
    else if (is("NVSDK_NGX_VULKAN_Init_Ext2")) { bit = 1; wrapper = reinterpret_cast<FARPROC>(&vk_init_ext2_thunk); slot = &g_vk_original_init_ext2; }
    else if (is("NVSDK_NGX_VULKAN_CreateFeature1")) { bit = 2; wrapper = reinterpret_cast<FARPROC>(&vulkan_create_dispatch); slot = reinterpret_cast<void **>(&original_create); }
    else if (is("NVSDK_NGX_VULKAN_CreateFeature")) { bit = 2; wrapper = reinterpret_cast<FARPROC>(&vulkan_create0_dispatch); slot = reinterpret_cast<void **>(&original_create0); }
    else if (is("NVSDK_NGX_VULKAN_EvaluateFeature")) { bit = 4; wrapper = reinterpret_cast<FARPROC>(&vulkan_evaluate_dispatch); slot = reinterpret_cast<void **>(&original_evaluate); }
    else if (is("NVSDK_NGX_VULKAN_EvaluateFeature_C")) { bit = 4; wrapper = reinterpret_cast<FARPROC>(&vulkan_evaluate_c_dispatch); slot = reinterpret_cast<void **>(&original_evaluate_c); }
    else if (is("NVSDK_NGX_VULKAN_Shutdown1")) { bit = 16; wrapper = reinterpret_cast<FARPROC>(&vulkan_shutdown1_dispatch); slot = reinterpret_cast<void **>(&original_shutdown1); }
    else if (is("NVSDK_NGX_VULKAN_Shutdown")) { bit = 16; wrapper = reinterpret_cast<FARPROC>(&vulkan_shutdown0_dispatch); slot = reinterpret_cast<void **>(&original_shutdown0); }
    else if (is("NVSDK_NGX_VULKAN_ReleaseFeature")) { bit = 8; wrapper = reinterpret_cast<FARPROC>(&vulkan_release_dispatch); slot = reinterpret_cast<void **>(&original_release); }
    bool plugin_export = false;
    if (wrapper)
    {
        if (!module_filter(module)) plugin_export = true;       // a plugin DLL's export: never record or replace it
        else if (intercept_mask & bit)
        {
            *slot = reinterpret_cast<void *>(target);            // only the NGX core's own export becomes an "original"
            replacement = wrapper;
            char leaf[64]; module_leaf(reinterpret_cast<const void *>(target), leaf);
            char text[160] = {}; diagnostic_format(text, "wrapping %s; original lives in %s", name, leaf); message(text, 1);
        }
    }
    note_ngx_lookup(name, replacement != nullptr, plugin_export);
    return replacement ? replacement : target;
}

void install_get_proc_address_hook()
{
    if (hook_finished.load()) return;
    load_switches();
    if (!intercept_enabled) { message("NGX interception disabled by VulkanNgxIntercept=0; DLSS runs untouched", 0); hook_finished.store(true); return; }
    if (!private_nr_enabled) message("private NR disabled by VulkanPrivateNR=0; NGX calls are only observed", 0);
    if (evaluation_tls == TLS_OUT_OF_INDEXES) evaluation_tls = TlsAlloc();
    if (evaluation_tls == TLS_OUT_OF_INDEXES) { message("evaluation nesting guard unavailable", 0); hook_finished.store(true); return; }
    const auto initialized_mh = MH_Initialize();
    if (initialized_mh != MH_OK && initialized_mh != MH_ERROR_ALREADY_INITIALIZED) { hook_finished.store(true); return; }
    auto target = reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcAddress"));
    const auto created = MH_CreateHook(target, &get_proc_address_dispatch, reinterpret_cast<void **>(&original_get_proc_address));
    if ((created == MH_OK || created == MH_ERROR_ALREADY_CREATED) && MH_EnableHook(target) == MH_OK) message("GetProcAddress interception enabled", 1);
    else message("GetProcAddress interception unavailable", created);
    hook_finished.store(true);
}
DWORD WINAPI startup_worker(void *) { install_get_proc_address_hook(); return 0; }
void start_discovery()
{
    if (startup_started.exchange(true)) return;
    HMODULE retained = nullptr; if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&startup_worker), &retained)) return;
    HANDLE worker = CreateThread(nullptr, 0, &startup_worker, nullptr, 0, nullptr); if (worker) CloseHandle(worker);
}
}
