#include "ModuleHelpers.h"
#include "Log.h"
#include <windows.h>
#include <psapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>
#include <map>
#include <utility>

namespace ModuleHelpers {
namespace {

// Reads only the PE signature and file header rather than mapping the whole image.
std::wstring ReadMachineType(const std::wstring& path) {
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!file) {
        return L"Unknown";
    }

    IMAGE_DOS_HEADER dosHeader = {};
    DWORD bytesRead = 0;
    if (!ReadFile(file.get(), &dosHeader, sizeof(dosHeader), &bytesRead, nullptr) || bytesRead != sizeof(dosHeader) ||
        dosHeader.e_magic != IMAGE_DOS_SIGNATURE || dosHeader.e_lfanew <= 0) {
        return L"Unknown";
    }

    struct {
        DWORD signature;
        IMAGE_FILE_HEADER fileHeader;
    } ntHeader = {};
    LARGE_INTEGER offset = {};
    offset.QuadPart = dosHeader.e_lfanew;
    if (!SetFilePointerEx(file.get(), offset, nullptr, FILE_BEGIN) ||
        !ReadFile(file.get(), &ntHeader, sizeof(ntHeader), &bytesRead, nullptr) || bytesRead != sizeof(ntHeader) ||
        ntHeader.signature != IMAGE_NT_SIGNATURE) {
        return L"Unknown";
    }

    switch (ntHeader.fileHeader.Machine) {
    case IMAGE_FILE_MACHINE_I386: return L"x86";
    case IMAGE_FILE_MACHINE_AMD64: return L"x64";
    case IMAGE_FILE_MACHINE_ARM: return L"ARM";
    case IMAGE_FILE_MACHINE_ARM64: return L"ARM64";
    default: {
        wchar_t buf[32];
        StringCchPrintfW(buf, ARRAYSIZE(buf), L"0x%04X", ntHeader.fileHeader.Machine);
        return buf;
    }
    }
}

// Version resources keep their strings in one table per language and code page, named like "040904b0". Some
// files don't list their tables in the translation table, so also try the common ones: US English and neutral
// in Unicode, and US English in Windows-1252.
std::vector<std::wstring> StringTableNames(const void* versionInfo) {
    struct Translation {
        WORD language;
        WORD codePage;
    };
    constexpr const wchar_t* kCommonTables[] = { L"040904b0", L"000004b0", L"040904e4" };

    std::vector<std::wstring> names;
    Translation* translations = nullptr;
    UINT bytes = 0;
    if (VerQueryValueW(versionInfo, L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &bytes)) {
        for (UINT i = 0; i < bytes / sizeof(Translation); ++i) {
            wchar_t name[16] = {};
            StringCchPrintfW(name, ARRAYSIZE(name), L"%04x%04x", translations[i].language, translations[i].codePage);
            names.push_back(name);
        }
    }
    names.insert(names.end(), std::begin(kCommonTables), std::end(kCommonTables));
    return names;
}

std::wstring QueryVersionString(const void* versionInfo, const std::wstring& table, const wchar_t* name) {
    const std::wstring subBlock = L"\\StringFileInfo\\" + table + L"\\" + name;
    wchar_t* value = nullptr;
    UINT length = 0;
    if (!VerQueryValueW(versionInfo, subBlock.c_str(), reinterpret_cast<void**>(&value), &length) || length == 0) {
        return {};
    }
    return value;
}

ImageInfo ReadImageInfo(const std::wstring& path) {
    ImageInfo info;
    info.machineType = ReadMachineType(path);

    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &unused);
    if (size == 0) {
        return info;
    }
    std::vector<BYTE> versionInfo(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, versionInfo.data())) {
        return info;
    }
    // Use the first table that has any of the strings.
    for (const auto& table : StringTableNames(versionInfo.data())) {
        info.companyName = QueryVersionString(versionInfo.data(), table, L"CompanyName");
        info.fileVersion = QueryVersionString(versionInfo.data(), table, L"FileVersion");
        info.description = QueryVersionString(versionInfo.data(), table, L"FileDescription");
        if (!info.companyName.empty() || !info.fileVersion.empty() || !info.description.empty()) {
            break;
        }
    }
    return info;
}

std::optional<ModuleInfo> GetModuleInfo(HMODULE module) {
    ModuleInfo result = {};
    MODULEINFO info = {};
    if (FAILED(wil::GetModuleFileNameW(module, result.path)) ||
        !GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
        return std::nullopt;
    }
    result.baseAddress = info.lpBaseOfDll;
    result.size = info.SizeOfImage;
    return result;
}

// Entries are never removed, so references into the map stay valid while the DLL is loaded.
wil::srwlock g_imageInfoLock;
std::map<std::pair<std::wstring, uintptr_t>, ImageInfo> g_imageInfoCache;

} // namespace

const ImageInfo& GetImageInfo(const std::wstring& path, void* baseAddress) {
    auto key = std::make_pair(path, reinterpret_cast<uintptr_t>(baseAddress));
    {
        auto lock = g_imageInfoLock.lock_shared();
        auto it = g_imageInfoCache.find(key);
        if (it != g_imageInfoCache.end()) {
            return it->second;
        }
    }

    // Read without holding the lock: this is file I/O, and slow columns are fetched on several threads.
    ImageInfo info = ReadImageInfo(path);
    auto lock = g_imageInfoLock.lock_exclusive();
    return g_imageInfoCache.try_emplace(std::move(key), std::move(info)).first->second;
}

void LoadModules(const std::vector<std::wstring>& paths, HWND owner) {
    std::wstring failures;
    for (const auto& path : paths) {
        if (GetModuleHandleW(path.c_str())) {
            Log::Write(Log::Level::Info, L"Already loaded: %s", path.c_str());
            continue;
        }
        // Dependencies are searched for next to the module and in the system directories, not in the current
        // directory or PATH.
        if (LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
            Log::Write(Log::Level::Info, L"Loaded %s", path.c_str());
            continue;
        }
        const DWORD error = GetLastError();
        Log::Write(Log::Level::Error, L"LoadLibraryExW failed for %s: %lu", path.c_str(), error);
        failures += std::wstring(PathFindFileNameW(path.c_str())) + L" (error " + std::to_wstring(error) + L")\n";
    }
    if (!failures.empty()) {
        const std::wstring message = L"Could not load:\n\n" + failures;
        MessageBoxW(IsWindow(owner) ? owner : nullptr, message.c_str(), L"Explorer Modules", MB_OK | MB_ICONERROR);
    }
}

bool UnloadLibrary(void* baseAddress, const std::wstring& expectedPath) {
    if (!baseAddress) {
        return false;
    }
    // Unloading ourselves would unmap the code that is running.
    if (baseAddress == wil::GetModuleInstanceHandle()) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: refusing to unload this extension");
        return false;
    }

    // The base address comes from a PIDL that may be stale: the module it described may have been unloaded and
    // a different one loaded at the same address.
    auto module = static_cast<HMODULE>(baseAddress);
    std::wstring path;
    if (FAILED(wil::GetModuleFileNameW(module, path)) ||
        CompareStringOrdinal(path.c_str(), -1, expectedPath.c_str(), -1, TRUE) != CSTR_EQUAL) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: %s is no longer loaded at %p", expectedPath.c_str(), baseAddress);
        return false;
    }

    // Each call drops one reference. Stop as soon as the module is gone: the handle is invalid after that.
    constexpr int kMaxCalls = 100;
    for (int calls = 1; calls <= kMaxCalls; ++calls) {
        FreeLibrary(module);
        if (!GetModuleHandleW(path.c_str())) {
            Log::Write(Log::Level::Info, L"Unloaded %s after %d FreeLibrary calls", path.c_str(), calls);
            return true;
        }
    }
    Log::Write(Log::Level::Warn, L"%s is still loaded after %d FreeLibrary calls", path.c_str(), kMaxCalls);
    return false;
}

std::vector<ModuleInfo> GetLoadedModules() {
    // Modules can load and unload between calls, so ask until the buffer is big enough, then use only what the
    // last call filled in.
    std::vector<HMODULE> modules(256);
    DWORD needed = 0;
    for (;;) {
        const DWORD bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
        if (!EnumProcessModules(GetCurrentProcess(), modules.data(), bytes, &needed)) {
            Log::Write(Log::Level::Error, L"EnumProcessModules failed: %lu", GetLastError());
            return {};
        }
        if (needed <= bytes) {
            break;
        }
        modules.resize(needed / sizeof(HMODULE));
    }
    modules.resize(needed / sizeof(HMODULE));

    std::vector<ModuleInfo> items;
    items.reserve(modules.size());
    for (HMODULE module : modules) {
        // Modules that unloaded since the enumeration are left out.
        if (auto info = GetModuleInfo(module)) {
            items.push_back(std::move(*info));
        }
    }
    return items;
}

std::optional<ModuleInfo> FindLoadedModule(const std::wstring& path) {
    // A bare file name would make GetModuleHandleW pick one of possibly several modules with that name.
    if (PathIsRelativeW(path.c_str())) {
        return std::nullopt;
    }
    HMODULE module = GetModuleHandleW(path.c_str());
    return module ? GetModuleInfo(module) : std::nullopt;
}

}
