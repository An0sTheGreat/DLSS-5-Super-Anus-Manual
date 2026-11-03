// Exercise the production interceptor without loading NGX or starting a game.
#define NR_LIFETIME_TEST
#define NR_EXPERIMENTAL_DX11
#define NR_DX11_GAME_TEST
#define NR_EXPERIMENTAL_VULKAN
#include "../src/neural_resolution_addon.cpp"
#include <cassert>
#include <cstdio>

static HMODULE expected_module;
static LPCSTR expected_name;
static FARPROC expected_result;
static unsigned forwarded;
static FARPROC WINAPI lookup(HMODULE module, LPCSTR name)
{
    assert(module == expected_module && name == expected_name);
    ++forwarded;
    SetLastError(ERROR_PROC_NOT_FOUND);
    return expected_result;
}

static DWORD check_ordinal(unsigned ordinal)
{
    expected_name = MAKEINTRESOURCEA(ordinal);
    __try
    {
        assert(vulkan_native::get_proc_address_dispatch(expected_module, expected_name) == expected_result);
        assert(GetLastError() == ERROR_PROC_NOT_FOUND);
        return 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return GetExceptionCode(); }
}

int main()
{
    using namespace vulkan_native;
    expected_module = GetModuleHandleW(L"kernel32.dll");
    expected_result = GetProcAddress(expected_module, "GetCurrentProcessId");
    assert(expected_module && expected_result);
    original_get_proc_address = &lookup;
    module_filter = [](HMODULE) { return true; };   // production filter is exercised below
    // Reproduces the low-address dereference in the crashing production hook.
    const DWORD exception = check_ordinal(2);
    if (exception) { printf("FAIL: ordinal 2 raised 0x%08lX in production interceptor\n", exception); return 1; }
    for (unsigned ordinal = 0; ordinal <= 0xffff; ++ordinal) assert(check_ordinal(ordinal) == 0);
    expected_result = nullptr;
    assert(check_ordinal(2) == 0);
    expected_name = "NVSDK_NGX_VULKAN_EvaluateFeature";
    assert(get_proc_address_dispatch(expected_module, expected_name) == nullptr);
    expected_result = GetProcAddress(expected_module, "GetCurrentProcessId");
    const char *unchanged[] = {"", "GetCurrentProcessId", "NVSDK_NGX_D3D12_EvaluateFeature", "NVSDK_NGX_VULKAN_EvaluateFeature_extra", "NVSDK_NGX_VULKAN_Init_ProjectID_Ext2", "NVSDK_NGX_VULKAN_CreateFeature2"};
    for (auto name : unchanged) {
        expected_name = name;
        assert(get_proc_address_dispatch(expected_module, name) == expected_result);
        assert(GetLastError() == ERROR_PROC_NOT_FOUND);
    }
    struct Export { const char *name; FARPROC wrapper; };
    const Export intercepted[] = {
        {"NVSDK_NGX_VULKAN_Init_ProjectID_Ext", reinterpret_cast<FARPROC>(&vk_init_project_ext_thunk)},
        {"NVSDK_NGX_VULKAN_Init_ProjectID", reinterpret_cast<FARPROC>(&vk_init_project_thunk)},
        {"NVSDK_NGX_VULKAN_Init_Ext2", reinterpret_cast<FARPROC>(&vk_init_ext2_thunk)},
        {"NVSDK_NGX_VULKAN_CreateFeature1", reinterpret_cast<FARPROC>(&vulkan_create_dispatch)},
        {"NVSDK_NGX_VULKAN_CreateFeature", reinterpret_cast<FARPROC>(&vulkan_create0_dispatch)},
        {"NVSDK_NGX_VULKAN_Shutdown1", reinterpret_cast<FARPROC>(&vulkan_shutdown1_dispatch)},
        {"NVSDK_NGX_VULKAN_Shutdown", reinterpret_cast<FARPROC>(&vulkan_shutdown0_dispatch)},
        {"NVSDK_NGX_VULKAN_EvaluateFeature", reinterpret_cast<FARPROC>(&vulkan_evaluate_dispatch)},
        {"NVSDK_NGX_VULKAN_EvaluateFeature_C", reinterpret_cast<FARPROC>(&vulkan_evaluate_c_dispatch)},
        {"NVSDK_NGX_VULKAN_ReleaseFeature", reinterpret_cast<FARPROC>(&vulkan_release_dispatch)}};
    for (auto entry : intercepted) {
        expected_name = entry.name;
        assert(get_proc_address_dispatch(expected_module, entry.name) == entry.wrapper);
    }
    // Plugin DLL exports (anything but _nvngx.dll / nvngx.dll) must pass through untouched.
    module_filter = &ngx_core_module;
    for (auto entry : intercepted) {
        expected_name = entry.name;
        assert(get_proc_address_dispatch(expected_module, entry.name) == expected_result);   // kernel32 is not the NGX core
    }
    // A plugin lookup must never overwrite the recorded core "original" (that sent the game's calls to the plugin).
    original_create = reinterpret_cast<Create>(0x1234); original_release = reinterpret_cast<Release>(0x5678);
    expected_name = "NVSDK_NGX_VULKAN_CreateFeature1"; get_proc_address_dispatch(expected_module, expected_name);
    expected_name = "NVSDK_NGX_VULKAN_ReleaseFeature"; get_proc_address_dispatch(expected_module, expected_name);
    assert(original_create == reinterpret_cast<Create>(0x1234) && original_release == reinterpret_cast<Release>(0x5678));
    // Masked-out exports are left alone entirely.
    module_filter = [](HMODULE) { return true; }; intercept_mask = 1;
    expected_name = "NVSDK_NGX_VULKAN_CreateFeature1"; assert(get_proc_address_dispatch(expected_module, expected_name) == expected_result);
    expected_name = "NVSDK_NGX_VULKAN_Init_ProjectID_Ext"; assert(get_proc_address_dispatch(expected_module, expected_name) != expected_result);
    intercept_mask = 31; module_filter = &ngx_core_module;
    assert(!ngx_core_module(GetModuleHandleW(L"kernel32.dll")) && !ngx_core_module(nullptr));
    {   // A module whose file is named _nvngx.dll is the NGX core.
        wchar_t temp[MAX_PATH], source[MAX_PATH], copy[MAX_PATH];
        GetTempPathW(MAX_PATH, temp); GetSystemDirectoryW(source, MAX_PATH);
        wcscat_s(source, L"\\version.dll"); wcscpy_s(copy, temp); wcscat_s(copy, L"_nvngx.dll");
        assert(CopyFileW(source, copy, FALSE));
        const HMODULE core = LoadLibraryW(copy);
        assert(core && ngx_core_module(core));
        FreeLibrary(core); DeleteFileW(copy);
    }
    assert(forwarded == 65555 + 10 + 4);
    original_get_proc_address = &GetProcAddress;
    assert(get_proc_address_dispatch(expected_module, "GetCurrentProcessId") == expected_result);
    puts("PASS: production export interceptor; all 65536 ordinal values, missing exports, named pass-through, ten Vulkan wrappers, core-library-only interception and real Windows lookup. No GPU/NGX.");
}
