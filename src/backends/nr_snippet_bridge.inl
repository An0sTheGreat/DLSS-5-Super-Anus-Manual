// Command-list domain bridge for the direct nvngx_dlssnr.dll snippet calls made by
// the upstream image. Included inside namespace dx12.
//
// Games initialise NGX with ReShade's device proxy, so the NGX core's descriptor
// heaps are ReShade proxy objects. Upstream unwraps the game's command list and hands
// the snippet the native one. DLSSNR 310.8 never bound core heaps while creating a
// feature; 310.9.16 binds them for its fast UAV clears, and D3D12Core faults on the
// proxy heap (verified in tests/nr_contract_probe.cpp --proxy-list). Recording the
// snippet's commands into the same proxy list the game handed NGX keeps both in one
// domain. Untracked or unverifiable lists keep the original pointer.
//
// The game's own list is the right domain: the core already records the game's DLSS
// with it, so core heaps and that list always agree. Exception: the SF repack of
// 310.8 (the manager's pre-Blackwell runtime) records with snippet-owned native
// heaps and faults inside ReShade's proxy, so it keeps the native list as in 1.1.3.
namespace snippet_bridge
{
constexpr std::uintptr_t kModuleSlotRva = 0x26D6F0;   // HMODULE of nvngx_dlssnr.dll
constexpr std::uintptr_t kInitSlotRva = 0x26D6F8;     // NVSDK_NGX_D3D12_Init_Ext
constexpr std::uintptr_t kCreateSlotRva = 0x26D700;   // NVSDK_NGX_D3D12_CreateFeature
constexpr std::uintptr_t kEvaluateSlotRva = 0x26D708; // NVSDK_NGX_D3D12_EvaluateFeature
constexpr std::uintptr_t kReleaseSlotRva = 0x26D710;  // NVSDK_NGX_D3D12_ReleaseFeature
constexpr std::uintptr_t kShutdownSlotRva = 0x26D718; // NVSDK_NGX_D3D12_Shutdown1
using Create = unsigned (__cdecl *)(void *, unsigned, void *, void **);
using Evaluate = unsigned (__cdecl *)(void *, const void *, const void *, void *);
using Release = unsigned (__cdecl *)(void *);
using InitExt = unsigned (__cdecl *)(unsigned long long, const wchar_t *, ID3D12Device *, int, const void *);
std::atomic<InitExt> g_init{nullptr};

struct Entry { std::atomic<std::uint64_t> native{0}; std::atomic<std::uintptr_t> proxy{0}; };
std::array<Entry, kMaximumTrackedCommandLists> g_entries;
std::atomic<Create> g_create{nullptr};
std::atomic<Evaluate> g_evaluate{nullptr};
std::atomic<Release> g_release{nullptr}, g_shutdown{nullptr};
std::atomic_uint g_rewrapped{0}, g_passthrough{0};
std::atomic_bool g_native_only{false};
std::atomic<HMODULE> g_classified{nullptr};
bool g_trace = false; // DiagnosticTelemetry: log every snippet create/release/shutdown

// The SF repack replaces NVIDIA's architecture gate (RVA 0x17ECC, "mov esi,160h; jmp")
// with "xor esi,esi; nop; nop; nop; jmp". NVIDIA builds keep the original bytes.
bool is_sf_repack(HMODULE snippet)
{
    const auto *base = reinterpret_cast<const unsigned char *>(snippet);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    constexpr std::uint32_t rva = 0x17ECC;
    if (nt->OptionalHeader.SizeOfImage < rva + 7) return false;
    constexpr unsigned char patched[] = {0x33, 0xF6, 0x90, 0x90, 0x90, 0xEB, 0x58};
    return std::memcmp(base + rva, patched, sizeof(patched)) == 0;
}

void classify(HMODULE snippet)
{
    if (!snippet || g_classified.exchange(snippet) == snippet) return;
    const bool sf = is_sf_repack(snippet);
    g_native_only.store(sf, std::memory_order_release);
    log_text(reshade::log::level::info, sf ?
        "NR snippet bridge: SF 310.8 repack detected; snippet commands keep the native command list." :
        "NR snippet bridge: NVIDIA DLSSNR build; snippet commands record into the game's NGX command-list domain.");
}

bool same_module(const void *a, const void *b)
{
    HMODULE ma = nullptr, mb = nullptr;
    constexpr DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    return GetModuleHandleExW(flags, static_cast<LPCWSTR>(a), &ma) &&
        GetModuleHandleExW(flags, static_cast<LPCWSTR>(b), &mb) && ma == mb;
}

// ReShade's D3D12 proxy derives from the D3D12 interface first and its
// command_list_impl second, so the API object follows the interface vtable pointer.
// Accept the candidate only if its vtable lives in ReShade's module and the D3D12
// interface identity resolves to itself; anything else is treated as unwrapped.
ID3D12GraphicsCommandList *proxy_interface(reshade::api::command_list *api, std::uint64_t native)
{
    auto *candidate = reinterpret_cast<ID3D12GraphicsCommandList *>(
        reinterpret_cast<std::uintptr_t>(api) - sizeof(void *));
    if (!same_module(*reinterpret_cast<void *const *>(api), *reinterpret_cast<void *const *>(candidate)))
        return nullptr;
    ID3D12GraphicsCommandList *self = nullptr;
    if (FAILED(candidate->QueryInterface(IID_PPV_ARGS(&self))) || self == nullptr) return nullptr;
    const bool identity = self == candidate;
    self->Release();
    return identity && reinterpret_cast<std::uint64_t>(candidate) != native ? candidate : nullptr;
}

void track(reshade::api::command_list *api, std::uint64_t native)
{
    auto *proxy = proxy_interface(api, native);
    if (proxy == nullptr) return;
    for (auto &entry : g_entries)
    {
        std::uint64_t expected = 0;
        if (entry.native.load(std::memory_order_acquire) == native ||
            entry.native.compare_exchange_strong(expected, native, std::memory_order_acq_rel))
        {
            entry.proxy.store(reinterpret_cast<std::uintptr_t>(proxy), std::memory_order_release);
            return;
        }
    }
}

void forget(std::uint64_t native)
{
    for (auto &entry : g_entries)
        if (entry.native.load(std::memory_order_acquire) == native)
        {
            entry.proxy.store(0, std::memory_order_release);
            entry.native.store(0, std::memory_order_release);
        }
}

// The core's descriptor heaps live on the device the game handed NGX's D3D12 Init:
// ReShade's proxy in some games (Crimson Desert), the native device in others (KCD2,
// where 310.9 clears a native-heap UAV and ReShade's proxy list faults). Init calls are
// recorded by the GetProcAddress interception (vulkan_native_backend.inl).
struct CoreDevice { std::atomic<std::uintptr_t> native{0}, core{0}; std::atomic_bool proxy{false}; };
std::array<CoreDevice, 8> g_core_devices;

ID3D12Device *native_device_of(ID3D12Device *device)
{
    // ReShade does not wrap fences, so a fence reports the unwrapped device.
    ID3D12Fence *fence = nullptr; ID3D12Device *native = nullptr;
    if (!device || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return nullptr;
    fence->GetDevice(IID_PPV_ARGS(&native));
    fence->Release();
    if (native) native->Release(); // identity only; the caller's device keeps it alive
    return native;
}

void note_core_device(ID3D12Device *device)
{
    auto *native = native_device_of(device);
    if (!native) return;
    const bool proxy = native != device;
    for (auto &entry : g_core_devices)
    {
        std::uintptr_t expected = 0;
        const auto key = reinterpret_cast<std::uintptr_t>(native);
        if (entry.native.load(std::memory_order_acquire) == key ||
            entry.native.compare_exchange_strong(expected, key, std::memory_order_acq_rel))
        {
            entry.core.store(reinterpret_cast<std::uintptr_t>(device), std::memory_order_release);
            entry.proxy.store(proxy, std::memory_order_release);
            log_message(reshade::log::level::info, "NR snippet bridge: NGX core initialised on the %s device %p.",
                proxy ? "ReShade proxy" : "native", static_cast<void *>(device));
            return;
        }
    }
}

// Classify devices the Init thunks recorded since the last call (asm cannot call C++).
void drain_recorded_devices()
{
    static std::atomic<unsigned long long> done{0};
    const unsigned long long recorded = InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64 *>(&g_d3d12_init_count), 0, 0);
    for (auto next = done.load(); next < recorded; next = done.load())
        if (done.compare_exchange_strong(next, next + 1))
            note_core_device(reinterpret_cast<ID3D12Device *>(g_d3d12_init_devices[next & 7]));
}

// 1 proxy, 0 native, -1 not observed.
int core_domain(void *list)
{
    drain_recorded_devices();
    ID3D12Device *device = nullptr;
    if (!list || FAILED(static_cast<ID3D12GraphicsCommandList *>(list)->GetDevice(IID_PPV_ARGS(&device))) || !device) return -1;
    const auto key = reinterpret_cast<std::uintptr_t>(device);
    device->Release();
    for (const auto &entry : g_core_devices)
        if (entry.native.load(std::memory_order_acquire) == key) return entry.proxy.load(std::memory_order_acquire) ? 1 : 0;
    return -1;
}

void *rewrap(void *list)
{
    const auto native = reinterpret_cast<std::uint64_t>(list);
    if (g_native_only.load(std::memory_order_acquire)) { g_passthrough.fetch_add(1, std::memory_order_relaxed); return list; }
    const int domain = core_domain(list);
    static std::atomic_int logged_domain{-2};
    if (logged_domain.exchange(domain) != domain)
        log_text(reshade::log::level::info, domain == 1 ? "NR snippet bridge: recording into the ReShade proxy list (NGX core on the proxy device)." :
            domain == 0 ? "NR snippet bridge: recording into the native list (NGX core on the native device)." :
            "NR snippet bridge: NGX core initialisation was not observed; following the game's command-list domain.");
    if (domain == 0) { g_passthrough.fetch_add(1, std::memory_order_relaxed); return list; }
    for (const auto &entry : g_entries)
        if (native != 0 && entry.native.load(std::memory_order_acquire) == native)
            if (const auto proxy = entry.proxy.load(std::memory_order_acquire))
            {
                g_rewrapped.fetch_add(1, std::memory_order_relaxed);
                return reinterpret_cast<void *>(proxy);
            }
    g_passthrough.fetch_add(1, std::memory_order_relaxed);
    return list;
}

unsigned __cdecl create(void *list, unsigned feature, void *parameters, void **handle)
{
    void *recorded = rewrap(list);
    const unsigned result = g_create.load(std::memory_order_acquire)(recorded, feature, parameters, handle);
    if (g_trace)
        log_message(reshade::log::level::info, "NR snippet trace: create list=%p recorded=%p result=0x%08X handle=%p thread=%u.",
            list, recorded, result, handle ? *handle : nullptr, GetCurrentThreadId());
    return result;
}

// 310.9 also creates descriptor heaps of its own on the device it was initialised with
// and clears UAVs through them. Upstream initialises it with the native device; in a game
// whose NGX core runs on ReShade's proxy (KCD2) the snippet then mixes native-heap handles
// into the proxy list and ReShade faults in ClearUnorderedAccessViewUint. Initialise the
// snippet on the core's device so its heaps, the core's heaps and the list share one domain.
unsigned __cdecl init_ext(unsigned long long id, const wchar_t *path, ID3D12Device *device, int version, const void *parameters)
{
    drain_recorded_devices();
    ID3D12Device *chosen = device;
    if (!g_native_only.load(std::memory_order_acquire) && device)
    {
        const auto key = reinterpret_cast<std::uintptr_t>(native_device_of(device));
        for (const auto &entry : g_core_devices)
            if (key && entry.native.load(std::memory_order_acquire) == key && entry.proxy.load(std::memory_order_acquire))
                chosen = reinterpret_cast<ID3D12Device *>(entry.core.load(std::memory_order_acquire));
    }
    if (chosen != device)
        log_message(reshade::log::level::info, "NR snippet bridge: initialising DLSSNR on the NGX core's proxy device %p (was %p).",
            static_cast<void *>(chosen), static_cast<void *>(device));
    return g_init.load(std::memory_order_acquire)(id, path, chosen, version, parameters);
}

unsigned __cdecl evaluate(void *list, const void *handle, const void *parameters, void *callback)
{
    return g_evaluate.load(std::memory_order_acquire)(rewrap(list), handle, parameters, callback);
}

// 310.9.16 can free a retained feature's handle storage before upstream releases it
// at device teardown (traced: handle created, reused and retained, never released,
// then unmapped). Releasing it would fault inside the runtime, so an unmapped handle is
// reported and skipped; the runtime has already destroyed that feature.
bool readable(const void *address)
{
    MEMORY_BASIC_INFORMATION info = {};
    if (!address || VirtualQuery(address, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT) return false;
    constexpr DWORD readable_mask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
        PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (info.Protect & readable_mask) != 0 && (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
}

unsigned __cdecl release(void *handle)
{
    if (g_trace)
        log_message(reshade::log::level::info, "NR snippet trace: release handle=%p thread=%u.", handle, GetCurrentThreadId());
    if (handle && !readable(handle))
    {
        log_message(reshade::log::level::warning,
            "NR snippet bridge: skipped ReleaseFeature for handle %p; the runtime already freed it.", handle);
        return 1; // NVSDK_NGX_Result_Success: the feature no longer exists.
    }
    return g_release.load(std::memory_order_acquire)(handle);
}

unsigned __cdecl shutdown(void *device)
{
    if (g_trace)
        log_message(reshade::log::level::info, "NR snippet trace: shutdown device=%p thread=%u.", device, GetCurrentThreadId());
    return g_shutdown.load(std::memory_order_acquire)(device);
}

template<class F> bool swap_slot(std::uintptr_t rva, std::atomic<F> &original, F wrapper)
{
    auto &slot = field<F>(g_target_module, rva);
    const F current = slot;
    if (current == nullptr || current == wrapper) return false;
    original.store(current, std::memory_order_release);
    InterlockedExchangePointer(reinterpret_cast<void *volatile *>(&slot), reinterpret_cast<void *>(wrapper));
    return true;
}

// Idempotent: upstream fills the slots when it attaches the snippet and may fill
// them again after a re-attach; each new export becomes the forwarded original.
void install()
{
    if (g_target_module == nullptr) return;
    const auto snippet = field<HMODULE>(g_target_module, kModuleSlotRva);
    if (snippet == nullptr || field<Create>(g_target_module, kCreateSlotRva) == nullptr ||
        field<Evaluate>(g_target_module, kEvaluateSlotRva) == nullptr) return;
    classify(snippet);
    swap_slot(kInitSlotRva, g_init, &init_ext);
    swap_slot(kCreateSlotRva, g_create, &create);
    swap_slot(kEvaluateSlotRva, g_evaluate, &evaluate);
    swap_slot(kReleaseSlotRva, g_release, &release);
    if (g_trace) swap_slot(kShutdownSlotRva, g_shutdown, &shutdown);
}
}
