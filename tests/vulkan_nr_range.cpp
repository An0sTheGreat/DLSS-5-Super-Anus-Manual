// GPU check of the Vulkan NR range pass (src/backends/vulkan_nr_range.hpp + src/vulkan_nr_range.hlsl compiled to
// SPIR-V). Runs compress, in-place expand and resolve on a real device and checks the maths, encodings, NaN/inf
// handling, alpha and the dispatch bounds. Needs a Vulkan device; no game, no NGX.
#define VK_NO_PROTOTYPES
#define NOMINMAX
#include <Windows.h>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../src/backends/vulkan_nr_range.hpp"

static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkGetDeviceProcAddr gdpa;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define VK(x) do { const VkResult r_ = (x); if (r_ != VK_SUCCESS) { std::printf("FAIL line %d: %s -> %d\n", __LINE__, #x, r_); return 1; } } while (0)

static uint16_t to_half(float f)
{
    uint32_t b; std::memcpy(&b, &f, 4);
    const uint32_t sign = (b >> 16) & 0x8000u; const int exponent = static_cast<int>((b >> 23) & 0xFF) - 127 + 15; uint32_t mantissa = b & 0x7FFFFFu;
    if (((b >> 23) & 0xFF) == 0xFF) return static_cast<uint16_t>(sign | 0x7C00u | (mantissa ? 0x200u : 0));   // inf / NaN
    if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    if (exponent <= 0)
    {
        if (exponent < -10) return static_cast<uint16_t>(sign);
        mantissa |= 0x800000u; const int shift = 14 - exponent;
        return static_cast<uint16_t>(sign | ((mantissa + (1u << (shift - 1))) >> shift));
    }
    uint32_t h = sign | (static_cast<uint32_t>(exponent) << 10) | (mantissa >> 13);
    if (mantissa & 0x1000u) ++h;   // round to nearest
    return static_cast<uint16_t>(h);
}

static float from_half(uint16_t h)
{
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16; const uint32_t e = (h >> 10) & 0x1F, m = h & 0x3FF; uint32_t b;
    if (e == 0)
    {
        if (!m) b = sign;
        else { int ex = 127 - 15 + 1; uint32_t mm = m; while (!(mm & 0x400)) { mm <<= 1; --ex; } b = sign | (static_cast<uint32_t>(ex) << 23) | ((mm & 0x3FF) << 13); }
    }
    else if (e == 31) b = sign | 0x7F800000u | (m << 13);
    else b = sign | ((e - 15 + 127) << 23) | (m << 13);
    float f; std::memcpy(&f, &b, 4); return f;
}

struct Pixel { float c[4]; };

int main()
{
    const HMODULE loader = LoadLibraryW(L"vulkan-1.dll"); CHECK(loader);
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr")); CHECK(gipa);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO}; app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo = &app;
    VkInstance instance; VK(reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"))(&ici, nullptr, &instance));
#define IFN(n) auto n = reinterpret_cast<PFN_##n>(gipa(instance, #n)); CHECK(n)
    IFN(vkEnumeratePhysicalDevices); IFN(vkGetPhysicalDeviceProperties); IFN(vkGetPhysicalDeviceQueueFamilyProperties);
    IFN(vkGetPhysicalDeviceMemoryProperties); IFN(vkCreateDevice); IFN(vkGetDeviceProcAddr);
    gdpa = vkGetDeviceProcAddr;
    uint32_t count = 0; vkEnumeratePhysicalDevices(instance, &count, nullptr); CHECK(count);
    std::vector<VkPhysicalDevice> physicals(count); vkEnumeratePhysicalDevices(instance, &count, physicals.data());
    VkPhysicalDevice physical = physicals[0];
    for (auto candidate : physicals)
    {
        VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(candidate, &pr);
        if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { physical = candidate; break; }
    }
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(physical, &props); std::printf("device: %s\n", props.deviceName);
    uint32_t qcount = 0; vkGetPhysicalDeviceQueueFamilyProperties(physical, &qcount, nullptr);
    std::vector<VkQueueFamilyProperties> families(qcount); vkGetPhysicalDeviceQueueFamilyProperties(physical, &qcount, families.data());
    uint32_t family = qcount;
    for (uint32_t k = 0; k < qcount; ++k) if (families[k].queueFlags & VK_QUEUE_COMPUTE_BIT) { family = k; break; }
    CHECK(family != qcount);
    const float priority = 1.0f; VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = family; qci.queueCount = 1; qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO}; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    VkDevice device; VK(vkCreateDevice(physical, &dci, nullptr, &device));
#define DFN(n) auto n = reinterpret_cast<PFN_##n>(gdpa(device, #n)); CHECK(n)
    DFN(vkGetDeviceQueue); DFN(vkCreateImage); DFN(vkGetImageMemoryRequirements); DFN(vkAllocateMemory); DFN(vkBindImageMemory);
    DFN(vkCreateImageView); DFN(vkCreateBuffer); DFN(vkGetBufferMemoryRequirements); DFN(vkBindBufferMemory); DFN(vkMapMemory);
    DFN(vkCreateCommandPool); DFN(vkAllocateCommandBuffers); DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer); DFN(vkCmdPipelineBarrier);
    DFN(vkCmdCopyBufferToImage); DFN(vkCmdCopyImageToBuffer); DFN(vkQueueSubmit); DFN(vkQueueWaitIdle); DFN(vkDeviceWaitIdle);

    vulkan_range::Api api; CHECK(vulkan_range::load(api, [&](const char *n) { return reinterpret_cast<void *>(gdpa(device, n)); }));
    vulkan_range::Pipeline pipeline; CHECK(vulkan_range::create(api, device, pipeline));
    std::printf("pipeline created (module %zu bytes)\n", static_cast<size_t>(g_vulkan_nr_range_shader_size));

    constexpr uint32_t W = 16, H = 16, DW = 13, DH = 11;   // scenario 1 dispatches smaller than the image: bounds must hold
    constexpr uint32_t pixels = W * H;
    constexpr VkDeviceSize image_bytes = W * H * 8;
    VkPhysicalDeviceMemoryProperties memory; vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    const auto find_type = [&](uint32_t bits, VkMemoryPropertyFlags flags)
    {
        for (uint32_t k = 0; k < memory.memoryTypeCount; ++k)
            if ((bits >> k & 1) && (memory.memoryTypes[k].propertyFlags & flags) == flags) return k;
        return 0xFFFFFFFFu;
    };
    VkImage images[2]; VkImageView views[2];
    for (int k = 0; k < 2; ++k)
    {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO}; info.imageType = VK_IMAGE_TYPE_2D; info.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        info.extent = {W, H, 1}; info.mipLevels = 1; info.arrayLayers = 1; info.samples = VK_SAMPLE_COUNT_1_BIT; info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK(vkCreateImage(device, &info, nullptr, &images[k]));
        VkMemoryRequirements req; vkGetImageMemoryRequirements(device, images[k], &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        CHECK(alloc.memoryTypeIndex != 0xFFFFFFFFu);
        VkDeviceMemory mem; VK(vkAllocateMemory(device, &alloc, nullptr, &mem)); VK(vkBindImageMemory(device, images[k], mem, 0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; vi.image = images[k]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = info.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}; VK(vkCreateImageView(device, &vi, nullptr, &views[k]));
    }
    // staging buffer: [0] image A upload, [1] image B upload, [2..] readbacks of B after each pass
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO}; bi.size = image_bytes * 6;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer; VK(vkCreateBuffer(device, &bi, nullptr, &buffer)); VkMemoryRequirements breq; vkGetBufferMemoryRequirements(device, buffer, &breq);
    VkMemoryAllocateInfo balloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO}; balloc.allocationSize = breq.size;
    balloc.memoryTypeIndex = find_type(breq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    CHECK(balloc.memoryTypeIndex != 0xFFFFFFFFu);
    VkDeviceMemory bmem; VK(vkAllocateMemory(device, &balloc, nullptr, &bmem)); VK(vkBindBufferMemory(device, buffer, bmem, 0));
    uint16_t *host = nullptr; VK(vkMapMemory(device, bmem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&host)));
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pci.queueFamilyIndex = family;
    VkCommandPool pool; VK(vkCreateCommandPool(device, &pci, nullptr, &pool));

    // Runs `passes` in order on images A (src) and B (dst), returning B after each pass.
    const auto execute = [&](const std::vector<Pixel> &a, const std::vector<Pixel> &b, const std::vector<vulkan_range::Push> &passes,
        std::vector<std::vector<Pixel>> &results) -> int
    {
        for (uint32_t p = 0; p < pixels; ++p)
            for (int c = 0; c < 4; ++c) { host[p * 4 + c] = to_half(a[p].c[c]); host[pixels * 4 + p * 4 + c] = to_half(b[p].c[c]); }
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO}; cai.commandPool = pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
        VkCommandBuffer cb; VK(vkAllocateCommandBuffers(device, &cai, &cb));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}; VK(vkBeginCommandBuffer(cb, &begin));
        VkImageMemoryBarrier to_general[2] = {};
        for (int k = 0; k < 2; ++k)
        {
            to_general[k].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER; to_general[k].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            to_general[k].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; to_general[k].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            to_general[k].srcQueueFamilyIndex = to_general[k].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            to_general[k].image = images[k]; to_general[k].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, to_general);
        VkMemoryBarrier all{VK_STRUCTURE_TYPE_MEMORY_BARRIER}; all.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; all.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        const auto barrier = [&] { vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all, 0, nullptr, 0, nullptr); };
        const auto copy = [&](bool in, int image, VkDeviceSize offset)
        {
            VkBufferImageCopy r = {}; r.bufferOffset = offset; r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; r.imageExtent = {W, H, 1};
            if (in) vkCmdCopyBufferToImage(cb, buffer, images[image], VK_IMAGE_LAYOUT_GENERAL, 1, &r);
            else vkCmdCopyImageToBuffer(cb, images[image], VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &r);
        };
        copy(true, 0, 0); copy(true, 1, image_bytes); barrier();
        for (size_t k = 0; k < passes.size(); ++k)
        {
            vulkan_range::record(api, device, pipeline, cb, views[0], views[1], passes[k]); barrier();
            copy(false, 1, image_bytes * (2 + k)); barrier();
        }
        VK(vkEndCommandBuffer(cb));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO}; submit.commandBufferCount = 1; submit.pCommandBuffers = &cb;
        VkQueue queue; vkGetDeviceQueue(device, family, 0, &queue); VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE)); VK(vkQueueWaitIdle(queue));
        results.assign(passes.size(), std::vector<Pixel>(pixels));
        for (size_t k = 0; k < passes.size(); ++k)
            for (uint32_t p = 0; p < pixels; ++p)
                for (int c = 0; c < 4; ++c) results[k][p].c[c] = from_half(host[(2 + k) * pixels * 4 + p * 4 + c]);
        return 0;
    };

    int failures = 0;
    const auto fail = [&](const char *what, uint32_t x, uint32_t y, int c, float a, float b)
    { if (failures++ < 16) std::printf("FAIL %s at (%u,%u) ch%d: %g vs %g\n", what, x, y, c, a, b); };
    const auto q = [](float v) { return from_half(to_half(v)); };   // what an fp16 image stores

    // ---- 1. compress + in-place expand: range, identity below the knee, NaN/inf/negative, alpha, dispatch bounds
    {
        const float knee = 0.8f;
        const float values[] = {0.0f, 0.001f, 0.18f, 0.5f, 0.8f, 0.9f, 1.0f, 2.0f, 5.0f, 10.0f, 50.0f, 100.0f, 500.0f, 1000.0f, 60000.0f, NAN, INFINITY, -1.0f};
        constexpr int N = sizeof(values) / sizeof(values[0]);
        std::vector<Pixel> a(pixels), b(pixels);
        for (uint32_t p = 0; p < pixels; ++p)
        {
            a[p] = {{values[p % N], values[(p + 5) % N], values[(p + 11) % N], 0.25f + 0.001f * static_cast<float>(p)}};
            b[p] = {{7.0f, 7.0f, 7.0f, 7.0f}};
        }
        std::vector<std::vector<Pixel>> r;
        execute(a, b, {{DW, DH, knee, 0, 1, 0, 0, 100}, {DW, DH, knee, 1, 1, 0, 0, 100}}, r);
        float worst = 0.0f, max_compressed = 0.0f;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x)
        {
            const uint32_t p = y * W + x; const bool inside = x < DW && y < DH;
            for (int c = 0; c < 4; ++c)
            {
                const float cv = r[0][p].c[c], ev = r[1][p].c[c];
                if (!inside) { if (cv != 7.0f || ev != 7.0f) fail("outside dispatch was written", x, y, c, cv, ev); continue; }
                const float s = q(a[p].c[c]);
                if (c == 3) { if (cv != s || ev != s) fail("alpha changed", x, y, c, cv, s); continue; }
                const float want_in = std::isnan(s) ? 0.0f : (s < 0.0f ? 0.0f : (s > 65504.0f ? 65504.0f : s));
                if (!(cv >= 0.0f && cv <= 1.0f)) fail("compressed out of [0,1] or NaN", x, y, c, cv, s);
                if (cv > max_compressed) max_compressed = cv;
                if (want_in <= knee && std::fabs(cv - want_in) > 0.002f) fail("below the knee must be identity", x, y, c, cv, want_in);
                if (want_in <= 100.0f)
                {
                    const float err = want_in > 0.0f ? std::fabs(ev - want_in) / want_in : std::fabs(ev);
                    // fp16 storage near 1.0 limits the far highlights: tight up to 10, loose (still ~20%) up to 100
                    if (!(err <= (want_in <= 10.0f ? 0.06f : 0.20f))) fail("round trip", x, y, c, ev, want_in);
                    if (err > worst) worst = err;
                }
                if (!(ev >= 0.0f) || std::isinf(ev)) fail("expanded not finite and non-negative", x, y, c, ev, s);
            }
        }
        std::printf("compress/expand: worst round-trip error up to 100: %.3f%%; max compressed value: %.6f\n", worst * 100.0f, max_compressed);
    }

    // ---- 2. encodings: each must round-trip; diffuse white must scale the normalised range
    {
        const float auto_white[6] = {100, 100, 100, 250, 250, 203};
        for (unsigned encoding = 0; encoding < 6; ++encoding)
        {
            std::vector<Pixel> a(pixels), b(pixels);
            for (uint32_t p = 0; p < pixels; ++p)
            {
                // sRGB and PQ carry display-referred 0..1 codes; the linear encodings carry scene values above 1
                const float top = (encoding == 2 || encoding == 3) ? 1.0f : 4.0f;
                const float t = static_cast<float>(p) / static_cast<float>(pixels - 1);
                a[p] = {{t * top, (1.0f - t) * top, 0.5f * top * t, 0.5f}};
                b[p] = {{0, 0, 0, 0}};
            }
            const float white = auto_white[encoding];
            std::vector<std::vector<Pixel>> r;
            execute(a, b, {{W, H, 0.8f, 0, 1, 0, encoding, white}, {W, H, 0.8f, 1, 1, 0, encoding, white}}, r);
            float worst = 0.0f;
            for (uint32_t p = 0; p < pixels; ++p) for (int c = 0; c < 3; ++c)
            {
                const float s = q(a[p].c[c]); const float err = std::fabs(r[1][p].c[c] - s) / std::max(s, 0.05f);
                if (!(err <= 0.04f)) fail("encoding round trip", p % W, p / W, c, r[1][p].c[c], s);
                if (err > worst) worst = err;
                if (!(r[0][p].c[c] >= 0.0f && r[0][p].c[c] <= 1.0f)) fail("encoded compress out of [0,1]", p % W, p / W, c, r[0][p].c[c], s);
            }
            std::printf("encoding %u (white %g nits): worst round-trip error %.3f%%\n", encoding, white, worst * 100.0f);
        }
        std::vector<Pixel> a(pixels, Pixel{{0.4f, 0.4f, 0.4f, 1.0f}}), b(pixels, Pixel{{0, 0, 0, 0}});
        std::vector<std::vector<Pixel>> r; execute(a, b, {{W, H, 0.8f, 0, 1, 0, 1, 200}}, r);
        if (std::fabs(r[0][0].c[0] - 0.2f) > 0.002f) fail("diffuse white scaling", 0, 0, 0, r[0][0].c[0], 0.2f);
    }

    // ---- 3. resolve (mode 2): transfer above 100% and sharpening against the CPU reference
    {
        std::vector<Pixel> native(pixels), neural(pixels);
        for (uint32_t p = 0; p < pixels; ++p)
        {
            const float x = static_cast<float>(p % W), y = static_cast<float>(p / W);
            const float base = 0.3f + 0.25f * std::sin(x * 0.9f) * std::cos(y * 0.7f);
            native[p] = {{base, base * 0.8f + 0.05f, 0.2f + 0.3f * (x / W), 0.75f}};
            neural[p] = {{base + 0.05f * std::sin(y), base * 0.8f + 0.05f - 0.04f * std::cos(x), 0.25f + 0.3f * (x / W), 0.5f}};
        }
        struct Case { float transfer, sharpness; };
        for (const Case cs : {Case{1.5f, 0.0f}, Case{1.0f, 0.5f}, Case{2.0f, 1.0f}})
        {
            std::vector<std::vector<Pixel>> r;
            execute(native, neural, {{W, H, 0.8f, 2, cs.transfer, cs.sharpness, 0, 100}}, r);
            const auto at = [&](int x, int y) -> const Pixel & { return native[static_cast<size_t>(std::clamp(y, 0, int(H) - 1)) * W + static_cast<size_t>(std::clamp(x, 0, int(W) - 1))]; };
            const auto luma = [&q](const Pixel &v) { return 0.2126f * q(v.c[0]) + 0.7152f * q(v.c[1]) + 0.0722f * q(v.c[2]); };
            float worst = 0.0f;
            for (int y = 0; y < int(H); ++y) for (int x = 0; x < int(W); ++x)
            {
                const uint32_t p = static_cast<uint32_t>(y) * W + static_cast<uint32_t>(x);
                float want[3];
                for (int c = 0; c < 3; ++c) want[c] = q(native[p].c[c]) + (q(neural[p].c[c]) - q(native[p].c[c])) * cs.transfer;
                if (cs.sharpness > 0.0f)
                {
                    const Pixel &e = at(x + 1, y), &w = at(x - 1, y), &n = at(x, y - 1), &s = at(x, y + 1);
                    const float yc = luma(native[p]);
                    const float min_y = std::min(yc, std::min(std::min(luma(e), luma(w)), std::min(luma(n), luma(s))));
                    const float max_y = std::max(yc, std::max(std::max(luma(e), luma(w)), std::max(luma(n), luma(s))));
                    const float range = max_y - min_y;
                    const float t = std::min(std::max(1.0f - range / (std::fabs(max_y) + 1e-4f), 0.0f), 1.0f);
                    const float gain = cs.sharpness * (0.2f + 0.8f * t);
                    if (range > 1e-5f)
                        for (int c = 0; c < 3; ++c) want[c] += (q(native[p].c[c]) - (q(e.c[c]) + q(w.c[c]) + q(n.c[c]) + q(s.c[c])) * 0.25f) * gain;
                }
                for (int c = 0; c < 3; ++c)
                {
                    const float err = std::fabs(r[0][p].c[c] - want[c]);
                    if (err > 0.004f) fail("resolve", static_cast<uint32_t>(x), static_cast<uint32_t>(y), c, r[0][p].c[c], want[c]);
                    if (err > worst) worst = err;
                }
                if (r[0][p].c[3] != q(neural[p].c[3])) fail("resolve alpha", static_cast<uint32_t>(x), static_cast<uint32_t>(y), 3, r[0][p].c[3], q(neural[p].c[3]));
            }
            std::printf("resolve transfer %.1f sharpness %.1f: worst abs error %.5f\n", cs.transfer, cs.sharpness, worst);
        }
    }

    vkDeviceWaitIdle(device);
    vulkan_range::destroy(api, device, pipeline);
    if (failures) { std::printf("FAILED: %d mismatches\n", failures); return 1; }
    std::printf("PASS: Vulkan NR range pass on %s (compress, in-place expand, NaN/inf/negative, alpha, dispatch bounds, 6 encodings, diffuse white, resolve transfer/sharpness)\n", props.deviceName);
    return 0;
}
