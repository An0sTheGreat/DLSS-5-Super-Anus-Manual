// TEST ONLY: isolated D3D12 contract probe for the direct nvngx_dlssnr.dll snippet.
// Loads the DLL from the probe's own directory, mirrors the add-on's caller
// compatibility shim (GetModuleFileNameW import of the snippet only) and measures
// what the runtime actually does with a given create/evaluate parameter set.
// No driver, installed game file or system runtime is touched.
//
// Usage: nr_contract_probe [--create WxH] [--in WxH] [--out WxH] [--ratio R]
//          [--frames N] [--churn N] [--inplace] [--keys minimal|aliases]
//          [--intensity F] [--tone F]
#define NOMINMAX
#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <map>
#include <type_traits>
#include <nvsdk_ngx.h>

static void check(HRESULT hr, const char *what) { if (FAILED(hr)) { std::printf("FAIL %s: HRESULT %08lx\n", what, hr); ExitProcess(2); } }

static void NVSDK_CONV ngx_log(const char *text, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature component)
{
    if (text && (std::strstr(text, "DLSSNR") || component == NVSDK_NGX_Feature_Reserved18)) std::printf("  ngx: %s%s", text, text[0] && text[std::strlen(text) - 1] == '\n' ? "" : "\n");
}

using Init = NVSDK_NGX_Result (NVSDK_CONV *)(unsigned long long, const wchar_t *, ID3D12Device *, NVSDK_NGX_Version, const NVSDK_NGX_Parameter *);
using Create = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12GraphicsCommandList *, NVSDK_NGX_Feature, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
using Evaluate = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, PFN_NVSDK_NGX_ProgressCallback);
using Release = NVSDK_NGX_Result (NVSDK_CONV *)(NVSDK_NGX_Handle *);

static HMODULE g_caller = nullptr;
static DWORD WINAPI caller_filename(HMODULE module, LPWSTR output, DWORD capacity)
{
    const DWORD length = GetModuleFileNameW(module, output, capacity);
    if (module != g_caller || !length || length >= capacity) return length;
    wchar_t *leaf = output;
    for (wchar_t *c = output; *c; ++c) if (*c == L'\\' || *c == L'/') leaf = c + 1;
    constexpr wchar_t name[] = L"_nvngx.dll";
    if (static_cast<size_t>(capacity - (leaf - output)) < std::size(name)) return length;
    std::memcpy(leaf, name, sizeof(name));
    return static_cast<DWORD>((leaf - output) + std::size(name) - 1);
}
static bool patch_import(HMODULE module)
{
    auto *base = reinterpret_cast<unsigned char *>(module);
    auto *nt = reinterpret_cast<IMAGE_NT_HEADERS64 *>(base + reinterpret_cast<IMAGE_DOS_HEADER *>(base)->e_lfanew);
    const auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto *d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); d->Name; ++d)
        for (size_t i = 0; d->OriginalFirstThunk; ++i)
        {
            const auto name = reinterpret_cast<ULONG_PTR *>(base + d->OriginalFirstThunk)[i];
            if (!name) break;
            if (IMAGE_SNAP_BY_ORDINAL64(name) || std::strcmp(reinterpret_cast<char *>(base + name + 2), "GetModuleFileNameW")) continue;
            auto *slot = reinterpret_cast<ULONG_PTR *>(base + d->FirstThunk) + i;
            DWORD protection = 0;
            VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection);
            *slot = reinterpret_cast<ULONG_PTR>(&caller_filename);
            VirtualProtect(slot, sizeof(*slot), protection, &protection);
            return true;
        }
    return false;
}

static float g_ratio = 1.0f;
static NVSDK_NGX_Result NVSDK_CONV scaling_ratio(NVSDK_NGX_Parameter *p)
{
    static unsigned calls = 0;
    if (++calls <= 3) std::printf("  callback: DLSSNRComputeScalingRatioCallback -> %.3f\n", g_ratio);
    if (!p) return NVSDK_NGX_Result_FAIL_InvalidParameter;
    p->Set("DLSSNR.ScalingRatio", g_ratio);
    return NVSDK_NGX_Result_Success;
}

static unsigned short to_half(float f)
{
    unsigned x; std::memcpy(&x, &f, 4);
    const unsigned sign = (x >> 16) & 0x8000; int exp = int((x >> 23) & 255) - 127 + 15; unsigned mant = x & 0x7FFFFF;
    if (exp <= 0) return static_cast<unsigned short>(sign);
    if (exp >= 31) return static_cast<unsigned short>(sign | 0x7C00);
    return static_cast<unsigned short>(sign | (exp << 10) | (mant >> 13));
}
static float from_half(unsigned short h)
{
    const unsigned exp = (h >> 10) & 31, mant = h & 1023; const float s = (h & 0x8000) ? -1.f : 1.f;
    if (exp == 31) return mant ? NAN : s * INFINITY;
    return exp ? s * std::ldexp(1.f + mant / 1024.f, int(exp) - 15) : s * std::ldexp(mant / 1024.f, -14);
}
static bool parse_size(const char *text, unsigned &w, unsigned &h) { return sscanf_s(text, "%ux%u", &w, &h) == 2 && w && h; }

struct Gpu
{
    ID3D12Device *device = nullptr; ID3D12CommandQueue *queue = nullptr; ID3D12CommandAllocator *allocator = nullptr;
    ID3D12GraphicsCommandList *list = nullptr; ID3D12Fence *fence = nullptr; UINT64 value = 0; HANDLE event = nullptr;
    ID3D12Resource *texture(unsigned w, unsigned h, DXGI_FORMAT format, bool uav, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES heap = {}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d = {}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width = w; d.Height = h;
        d.DepthOrArraySize = d.MipLevels = 1; d.Format = format; d.SampleDesc.Count = 1;
        d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ID3D12Resource *r = nullptr; check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "texture");
        return r;
    }
    ID3D12Resource *buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
    {
        D3D12_HEAP_PROPERTIES heap = {}; heap.Type = type;
        D3D12_RESOURCE_DESC d = {}; d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; d.Width = bytes; d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource *r = nullptr; check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)), "buffer");
        return r;
    }
    void begin() { check(allocator->Reset(), "allocator reset"); check(list->Reset(allocator, nullptr), "list reset"); }
    bool submit_and_wait(DWORD timeout_ms)
    {
        check(list->Close(), "close");
        ID3D12CommandList *lists[] = { list }; queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(fence, ++value), "signal");
        check(fence->SetEventOnCompletion(value, event), "event");
        if (WaitForSingleObject(event, timeout_ms) != WAIT_OBJECT_0) return false;
        return device->GetDeviceRemovedReason() == S_OK;
    }
    void barrier(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        if (before == after) return;
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after }; list->ResourceBarrier(1, &b);
    }
    // Fill an RGBA16F texture (in COPY_DEST) from a per-pixel function through an upload buffer.
    template<class F> ID3D12Resource *upload(ID3D12Resource *dst, unsigned w, unsigned h, F pixel)
    {
        const auto desc = dst->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {}; UINT64 bytes = 0;
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
        auto *staging = buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        unsigned char *mapped = nullptr; check(staging->Map(0, nullptr, reinterpret_cast<void **>(&mapped)), "map");
        for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x)
        {
            float rgba[4]; pixel(x, y, rgba);
            auto *dstp = reinterpret_cast<unsigned short *>(mapped + fp.Offset + y * fp.Footprint.RowPitch) + x * 4;
            for (int c = 0; c < 4; ++c) dstp[c] = to_half(rgba[c]);
        }
        staging->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION to = { dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION from = { staging, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} }; from.PlacedFootprint = fp;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        return staging;
    }
};

static float scene(unsigned x, unsigned y, unsigned w, unsigned h, int c)
{
    // Deterministic structured scene: smooth gradient, 16px checker and a bright highlight.
    const float u = (x + 0.5f) / w, v = (y + 0.5f) / h;
    const float checker = ((x / 16 + y / 16) & 1) ? 0.12f : 0.f;
    const float base[3] = { 0.15f + 0.6f * u, 0.2f + 0.5f * v, 0.35f + 0.3f * (1 - u) };
    const float hx = u - 0.7f, hy = v - 0.3f; const float spot = std::exp(-(hx * hx + hy * hy) * 200.f) * 2.0f;
    return c == 3 ? 1.f : base[c] + checker + spot;
}

// Private NVSDK_NGX_Parameter for --private-params: the snippet gets no core-owned
// state through it, and every key it queries is recorded (contract discovery).
struct ProbeParameters final : NVSDK_NGX_Parameter
{
    struct Value { int type = 0; unsigned long long bits = 0; };
    std::map<std::string, Value> values;
    mutable std::map<std::string, std::pair<unsigned, bool>> queried;
    template<class T> void put(const char *k, int type, T v) { Value x; x.type = type; std::memcpy(&x.bits, &v, sizeof(v)); values[k] = x; }
    template<class T> NVSDK_NGX_Result take(const char *k, T *out) const
    {
        auto it = values.find(k); auto &q = queried[k]; ++q.first; q.second = it != values.end();
        if (it == values.end() || !out) return NVSDK_NGX_Result_FAIL_InvalidParameter;
        const Value &v = it->second; double d = 0;
        switch (v.type) { case 1: { float f; std::memcpy(&f, &v.bits, 4); d = f; break; } case 2: std::memcpy(&d, &v.bits, 8); break;
            case 3: { unsigned u; std::memcpy(&u, &v.bits, 4); d = u; break; } case 4: { int i; std::memcpy(&i, &v.bits, 4); d = i; break; }
            case 5: { if constexpr (std::is_pointer_v<T>) { std::memcpy(out, &v.bits, sizeof(T)); return NVSDK_NGX_Result_Success; } else return NVSDK_NGX_Result_FAIL_InvalidParameter; }
            default: d = static_cast<double>(v.bits); }
        if constexpr (std::is_pointer_v<T>) return NVSDK_NGX_Result_FAIL_InvalidParameter; else *out = static_cast<T>(d);
        return NVSDK_NGX_Result_Success;
    }
    void Set(const char *k, unsigned long long v) override { put(k, 0, v); }
    void Set(const char *k, float v) override { put(k, 1, v); }
    void Set(const char *k, double v) override { put(k, 2, v); }
    void Set(const char *k, unsigned int v) override { put(k, 3, v); }
    void Set(const char *k, int v) override { put(k, 4, v); }
    void Set(const char *k, ID3D11Resource *v) override { put(k, 5, v); }
    void Set(const char *k, ID3D12Resource *v) override { put(k, 5, v); }
    void Set(const char *k, void *v) override { put(k, 5, v); }
    NVSDK_NGX_Result Get(const char *k, unsigned long long *o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, float *o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, double *o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, unsigned int *o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, int *o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, ID3D11Resource **o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, ID3D12Resource **o) const override { return take(k, o); }
    NVSDK_NGX_Result Get(const char *k, void **o) const override { return take(k, o); }
    void Reset() override { values.clear(); }
};

int main(int argc, char **argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    unsigned cw = 1920, ch = 1080, iw = 0, ih = 0, ow = 0, oh = 0, frames = 3, churn = 0;
    bool in_place = false, aliases = true, proxy_list = false, empty_core_path = false, private_params = false, dump_keys = false, core_native_too = false, heap_layout = false, debug_layer = false; float intensity = 1.f, tone = 1.f;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i]; const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (a == "--create") { parse_size(v, cw, ch); ++i; }
        else if (a == "--in") { parse_size(v, iw, ih); ++i; }
        else if (a == "--out") { parse_size(v, ow, oh); ++i; }
        else if (a == "--ratio") { g_ratio = static_cast<float>(std::atof(v)); ++i; }
        else if (a == "--frames") { frames = static_cast<unsigned>(std::atoi(v)); ++i; }
        else if (a == "--churn") { churn = static_cast<unsigned>(std::atoi(v)); ++i; }
        else if (a == "--intensity") { intensity = static_cast<float>(std::atof(v)); ++i; }
        else if (a == "--tone") { tone = static_cast<float>(std::atof(v)); ++i; }
        else if (a == "--inplace") in_place = true;
        else if (a == "--proxy-list") proxy_list = true;
        else if (a == "--private-params") private_params = true;
        else if (a == "--dump-keys") dump_keys = true;
        else if (a == "--core-native-too") core_native_too = true;
        else if (a == "--heap-layout") heap_layout = true;
        else if (a == "--empty-core-path") empty_core_path = true;
        else if (a == "--debug-layer") debug_layer = true;
        else if (a == "--keys") { aliases = std::strcmp(v, "minimal") != 0; ++i; }
        else { std::printf("unknown argument %s\n", a.c_str()); return 1; }
    }
    if (!iw) { iw = cw; ih = ch; }
    if (!ow) { ow = iw; oh = ih; }
    if (in_place && (ow != iw || oh != ih)) { std::puts("--inplace needs --in == --out"); return 1; }

    wchar_t dir[MAX_PATH] = {}; GetModuleFileNameW(nullptr, dir, MAX_PATH); *(wcsrchr(dir, L'\\') + 1) = 0;
    const std::wstring dll = std::wstring(dir) + L"nvngx_dlssnr.dll";
    DWORD ignored = 0; const DWORD vsize = GetFileVersionInfoSizeW(dll.c_str(), &ignored);
    std::vector<unsigned char> vdata(vsize ? vsize : 1); VS_FIXEDFILEINFO *ffi = nullptr; UINT flen = 0;
    if (vsize && GetFileVersionInfoW(dll.c_str(), 0, vsize, vdata.data()) && VerQueryValueW(vdata.data(), L"\\", reinterpret_cast<void **>(&ffi), &flen))
        std::printf("runtime: nvngx_dlssnr.dll %u.%u.%u.%u\n", HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS), HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
    std::printf("case: proxy-list=%d private-params=%d empty-core-path=%d create=%ux%u in=%ux%u out=%ux%u ratio=%.3f keys=%s inplace=%d frames=%u churn=%u intensity=%.2f tone=%.2f\n",
        proxy_list, private_params, empty_core_path, cw, ch, iw, ih, ow, oh, g_ratio, aliases ? "aliases" : "minimal", in_place, frames, churn, intensity, tone);

    if (debug_layer) { ID3D12Debug *dbg = nullptr; if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { dbg->EnableDebugLayer(); dbg->Release(); std::puts("D3D12 debug layer: on"); } }
    Gpu g;
    // With a ReShade dxgi.dll beside the probe, D3D12CreateDevice returns ReShade's
    // proxy, exactly as a game sees it. The game hands that proxy to the NGX core,
    // while the add-on gives the snippet the native device (unwrapped through a
    // child object that ReShade does not wrap).
    { IDXGIFactory4 *factory = nullptr; if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) factory->Release(); } // lets a ReShade dxgi.dll install its D3D12 hooks first
    ID3D12Device *created = nullptr, *native = nullptr;
    check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&created)), "device");
    { ID3D12Fence *f = nullptr; check(created->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f)), "unwrap fence");
      check(f->GetDevice(IID_PPV_ARGS(&native)), "unwrap device"); f->Release(); }
    std::printf("device: created=%p native=%p wrapped=%d\n", static_cast<void *>(created), static_cast<void *>(native), created != native);
    if (heap_layout)
    {
        // Where a ReShade descriptor-heap proxy keeps its native heap.
        D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 64; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ID3D12DescriptorHeap *proxy = nullptr; check(created->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&proxy)), "proxy heap");
        auto module_of = [](const void *a) { HMODULE m = nullptr; GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a), &m); wchar_t n[MAX_PATH] = {}; if (m) GetModuleFileNameW(m, n, MAX_PATH); return std::wstring(n); };
        std::printf("proxy heap %p vtable module %ls cpu=%llx\n", static_cast<void *>(proxy), module_of(*reinterpret_cast<void **>(proxy)).c_str(), proxy->GetCPUDescriptorHandleForHeapStart().ptr);
        for (int off = 8; off <= 0x40; off += 8)
        {
            auto *candidate = *reinterpret_cast<void **>(reinterpret_cast<unsigned char *>(proxy) + off);
            MEMORY_BASIC_INFORMATION mi = {};
            if (!candidate || !VirtualQuery(candidate, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) continue;
            const auto vt = *reinterpret_cast<void **>(candidate);
            const auto mod = module_of(vt);
            if (mod.find(L"D3D12Core") == std::wstring::npos) continue;
            auto *heap = static_cast<ID3D12DescriptorHeap *>(candidate);
            std::printf("  +0x%02x -> %p (%ls) cpu=%llx\n", off, candidate, mod.c_str(), heap->GetCPUDescriptorHandleForHeapStart().ptr);
        }
        GUID none = {}; (void)none;
        return 0;
    }
    ID3D12Device *core_device = created;
    g.device = native;
    ID3D12Device *list_device = proxy_list ? created : native;
    D3D12_COMMAND_QUEUE_DESC qd = {}; check(list_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)), "queue");
    check(list_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator)), "allocator");
    check(list_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator, nullptr, IID_PPV_ARGS(&g.list)), "list");
    check(g.list->Close(), "close"); check(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)), "fence");
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // The driver NGX core supplies the parameter objects (same as the add-on).
    std::wstring core_dir = std::wstring(dir) + L"empty-core-path\\"; if (empty_core_path) CreateDirectoryW(core_dir.c_str(), nullptr);
    const wchar_t *paths[] = { empty_core_path ? core_dir.c_str() : dir }; NVSDK_NGX_FeatureCommonInfo common = {};
    common.PathListInfo = { paths, 1 }; common.LoggingInfo = { &ngx_log, NVSDK_NGX_LOGGING_LEVEL_VERBOSE, true };
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID("a7d3f0c8-6b21-4e5a-9f14-3c07b1e9d240", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", dir, core_device, &common, NVSDK_NGX_Version_API);
    std::printf("driver NGX init: 0x%08X\n", r); if (NVSDK_NGX_FAILED(r)) return 3;
    if (core_native_too && core_device != native)
    {
        // The add-on side: a second core instance keyed by the native device.
        r = NVSDK_NGX_D3D12_Init_with_ProjectID("a7d3f0c8-6b21-4e5a-9f14-3c07b1e9d241", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", dir, native, &common, NVSDK_NGX_Version_API);
        std::printf("driver NGX init (native device): 0x%08X\n", r);
    }
    NVSDK_NGX_Parameter *p = nullptr; ProbeParameters private_store;
    if (private_params) p = &private_store;
    else { r = NVSDK_NGX_D3D12_AllocateParameters(&p); if (NVSDK_NGX_FAILED(r)) return 3; }

    g_caller = GetModuleHandleW(nullptr);
    HMODULE snippet = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!snippet || !patch_import(snippet)) { std::puts("FAIL: snippet load/import shim"); return 4; }
    auto init = reinterpret_cast<Init>(GetProcAddress(snippet, "NVSDK_NGX_D3D12_Init_Ext"));
    auto create = reinterpret_cast<Create>(GetProcAddress(snippet, "NVSDK_NGX_D3D12_CreateFeature"));
    auto evaluate = reinterpret_cast<Evaluate>(GetProcAddress(snippet, "NVSDK_NGX_D3D12_EvaluateFeature"));
    auto release = reinterpret_cast<Release>(GetProcAddress(snippet, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!init || !create || !evaluate || !release) { std::puts("FAIL: missing D3D12 export"); return 4; }
    r = init(0x876232c, dir, g.device, NVSDK_NGX_Version_API, nullptr);
    std::printf("snippet init: 0x%08X\n", r); if (NVSDK_NGX_FAILED(r)) return 5;

    constexpr auto UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS, SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, DST = D3D12_RESOURCE_STATE_COPY_DEST, SRC = D3D12_RESOURCE_STATE_COPY_SOURCE;
    auto *color = g.texture(iw, ih, DXGI_FORMAT_R16G16B16A16_FLOAT, in_place, DST);
    auto *output = in_place ? color : g.texture(ow, oh, DXGI_FORMAT_R16G16B16A16_FLOAT, true, DST);
    auto *motion = g.texture(iw, ih, DXGI_FORMAT_R16G16B16A16_FLOAT, false, DST);
    auto *depth = g.texture(iw, ih, DXGI_FORMAT_R16G16B16A16_FLOAT, false, DST);
    const auto odesc = output->GetDesc(); D3D12_PLACED_SUBRESOURCE_FOOTPRINT ofp = {}; UINT64 obytes = 0;
    g.device->GetCopyableFootprints(&odesc, 0, 1, 0, &ofp, nullptr, nullptr, &obytes);
    auto *readback = g.buffer(obytes, D3D12_HEAP_TYPE_READBACK, DST);

    NVSDK_NGX_Handle *handle = nullptr;
    auto create_feature = [&]() {
        p->Reset();
        p->Set("CreationNodeMask", 1u); p->Set("VisibilityNodeMask", 1u);
        p->Set("Width", cw); p->Set("Height", ch); p->Set("OutWidth", cw); p->Set("OutHeight", ch);
        if (aliases)
        {
            for (const char *k : { "DLSSNR.Width", "DLSSNR.InputWidth", "DLSSNR.OutputWidth", "DLSSNR.Output.Width" }) p->Set(k, cw);
            for (const char *k : { "DLSSNR.Height", "DLSSNR.InputHeight", "DLSSNR.OutputHeight", "DLSSNR.Output.Height" }) p->Set(k, ch);
            p->Set("DLSSNR.Scale", g_ratio); p->Set("DLSSNR.Upscaling", 0);
        }
        p->Set("PerfQualityValue", 2); p->Set("DLSSNR.Hint.Render.Preset", 1u);
        p->Set("DLSSNRComputeScalingRatioCallback", reinterpret_cast<void *>(&scaling_ratio));
        p->Set("DLSSNR.ScalingRatio", g_ratio);
        g.begin();
        const auto result = create(g.list, NVSDK_NGX_Feature_Reserved18, p, &handle);
        const bool ok = g.submit_and_wait(10000);
        std::printf("create: 0x%08X handle=%p gpu=%s\n", result, static_cast<void *>(handle), ok ? "ok" : "TIMEOUT/REMOVED");
        return NVSDK_NGX_SUCCEED(result) && ok;
    };

    // Inputs: scene colour, zero motion, flat depth; output prefilled with a magenta sentinel.
    std::vector<ID3D12Resource *> staging;
    g.begin();
    staging.push_back(g.upload(color, iw, ih, [&](unsigned x, unsigned y, float *o) { for (int c = 0; c < 4; ++c) o[c] = scene(x, y, iw, ih, c); }));
    staging.push_back(g.upload(motion, iw, ih, [](unsigned, unsigned, float *o) { o[0] = o[1] = o[2] = 0; o[3] = 1; }));
    staging.push_back(g.upload(depth, iw, ih, [](unsigned, unsigned, float *o) { o[0] = o[1] = o[2] = 0.5f; o[3] = 1; }));
    if (!in_place) staging.push_back(g.upload(output, ow, oh, [](unsigned, unsigned, float *o) { o[0] = 1; o[1] = 0; o[2] = 1; o[3] = 1; }));
    g.barrier(color, DST, in_place ? UAV : SRV); g.barrier(motion, DST, SRV); g.barrier(depth, DST, SRV); if (!in_place) g.barrier(output, DST, UAV);
    if (!g.submit_and_wait(10000)) { std::puts("FAIL: upload"); return 6; }

    auto evaluate_frame = [&](unsigned frame) {
        p->Set("DLSSNR.Color", color); p->Set("DLSSNR.Output", output); p->Set("DLSSNR.Depth", depth); p->Set("DLSSNR.MVec", motion);
        const struct { const char *k; unsigned w, h; } rects[] = { {"DLSSNR.Color", iw, ih}, {"DLSSNR.Output", ow, oh}, {"DLSSNR.Depth", iw, ih}, {"DLSSNR.MVec", iw, ih} };
        for (const auto &s : rects)
        {
            char key[96];
            std::snprintf(key, sizeof(key), "%sSubrectBaseX", s.k); p->Set(key, 0u); std::snprintf(key, sizeof(key), "%sSubrectBaseY", s.k); p->Set(key, 0u);
            std::snprintf(key, sizeof(key), "%sSubrectWidth", s.k); p->Set(key, s.w); std::snprintf(key, sizeof(key), "%sSubrectHeight", s.k); p->Set(key, s.h);
        }
        for (const char *k : { "DLSSNR.Backbuffer", "DLSSNR.ControlMask", "DLSSNR.BidirectionalDistortionField", "DLSSNR.UI", "DLSSNR.UIAlpha" }) p->Set(k, static_cast<ID3D12Resource *>(nullptr));
        p->Set("DLSSNR.Enabled", 1); p->Set("DLSSNR.Reset", frame == 0 ? 1 : 0); p->Set("DLSSNR.DepthInverted", 0); p->Set("DLSSNR.UICorrection", 0);
        p->Set("DLSSNR.Intensity", intensity); p->Set("DLSSNR.Style", 2u); p->Set("DLSSNR.UseAutoMask", 0);
        for (const char *k : { "DLSSNR.LocalToneStrength", "DLSSNR.LocalStructureStrength", "DLSSNR.GlobalToneStrength", "DLSSNR.SkinStructureStrength" }) p->Set(k, tone);
        p->Set("DLSSNR.JitterOffsetX", 0.f); p->Set("DLSSNR.JitterOffsetY", 0.f);
        p->Set("DLSSNR.MVecScaleX", 1.f); p->Set("DLSSNR.MVecScaleY", 1.f);
        g.begin();
        const auto result = evaluate(g.list, handle, p, nullptr);
        const bool ok = g.submit_and_wait(10000);
        return std::make_pair(result, ok);
    };

    auto measure = [&](const char *label) {
        g.begin(); g.barrier(output, UAV, SRC);
        D3D12_TEXTURE_COPY_LOCATION to = { readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} }; to.PlacedFootprint = ofp;
        D3D12_TEXTURE_COPY_LOCATION from = { output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        g.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr); g.barrier(output, SRC, UAV);
        if (!g.submit_and_wait(10000)) { std::puts("FAIL: readback"); ExitProcess(7); }
        unsigned char *m = nullptr; check(readback->Map(0, nullptr, reinterpret_cast<void **>(&m)), "map readback");
        double sum[3] = {}, diff = 0; unsigned sentinel = 0, nonfinite = 0;
        for (unsigned y = 0; y < oh; ++y) for (unsigned x = 0; x < ow; ++x)
        {
            const auto *px = reinterpret_cast<unsigned short *>(m + ofp.Offset + y * ofp.Footprint.RowPitch) + x * 4;
            float v[3]; for (int c = 0; c < 3; ++c) { v[c] = from_half(px[c]); if (!std::isfinite(v[c])) ++nonfinite; else sum[c] += v[c]; }
            if (v[0] == 1.f && v[1] == 0.f && v[2] == 1.f) ++sentinel;
            // Compare against the input scene sampled at the matching normalized position.
            const unsigned sx = std::min(iw - 1, x * iw / ow), sy = std::min(ih - 1, y * ih / oh);
            for (int c = 0; c < 3; ++c) if (std::isfinite(v[c])) diff += std::fabs(v[c] - scene(sx, sy, iw, ih, c));
        }
        readback->Unmap(0, nullptr);
        const double n = double(ow) * oh;
        std::printf("%s: mean=(%.4f %.4f %.4f) |out-in|=%.5f untouched=%.1f%% nonfinite=%u\n", label,
            sum[0] / n, sum[1] / n, sum[2] / n, diff / (n * 3), 100.0 * sentinel / n, nonfinite);
    };

    int exit_code = 0;
    for (unsigned cycle = 0; cycle <= churn; ++cycle)
    {
        if (!create_feature()) { exit_code = 8; break; }
        for (unsigned f = 0; f < frames; ++f)
        {
            LARGE_INTEGER t0, t1, hz; QueryPerformanceFrequency(&hz); QueryPerformanceCounter(&t0);
            const auto [result, ok] = evaluate_frame(f);
            QueryPerformanceCounter(&t1);
            if (cycle == 0) std::printf("frame %u ms=%.2f\n", f, 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(hz.QuadPart));
            if (cycle == 0 && (f == 0 || f + 1 == frames)) std::printf("evaluate frame %u: 0x%08X gpu=%s\n", f, result, ok ? "ok" : "TIMEOUT/REMOVED");
            if (!ok) { std::printf("HANG: cycle %u frame %u did not complete\n", cycle, f); return 9; }
            if (NVSDK_NGX_FAILED(result)) { std::printf("evaluate failed cycle %u frame %u: 0x%08X\n", cycle, f, result); exit_code = 10; break; }
        }
        if (cycle == 0) measure("output");
        // Release only after the GPU has completed all recorded work (fence above).
        const auto rr = release(handle); handle = nullptr;
        if (NVSDK_NGX_FAILED(rr)) { std::printf("release failed: 0x%08X\n", rr); exit_code = 11; break; }
        if (exit_code) break;
    }
    if (churn) std::printf("churn: %u create/evaluate/release cycles %s\n", churn, exit_code ? "FAILED" : "completed");
    if (dump_keys && private_params)
        for (const auto &[key, q] : private_store.queried) std::printf("  key %-48s queried=%u %s\n", key.c_str(), q.first, q.second ? "set" : "MISSING");
    std::printf("RESULT %s\n", exit_code ? "FAIL" : "PASS");
    for (auto *s : staging) s->Release();
    return exit_code;
}
