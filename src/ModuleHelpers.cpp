#include "ModuleHelpers.h"
#include "Log.h"
#include <windows.h>
#include <psapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <map>
#include <utility>

EXTERN_C IMAGE_DOS_HEADER __ImageBase;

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

ImageInfo ReadImageInfo(const std::wstring& path) {
    ImageInfo info;
    info.machineType = ReadMachineType(path);

    // Version Info
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (size > 0) {
        std::vector<BYTE> buffer(size);
        if (GetFileVersionInfoW(path.c_str(), handle, size, buffer.data())) {
            struct LANGANDCODEPAGE {
                WORD wLanguage;
                WORD wCodePage;
            } *lpTranslate;
            UINT cbTranslate = 0;

            if (VerQueryValueW(buffer.data(), L"\\VarFileInfo\\Translation", (LPVOID*)&lpTranslate, &cbTranslate)) {
                 for(unsigned int i=0; i < (cbTranslate/sizeof(struct LANGANDCODEPAGE)); i++ ) {
                     wchar_t subBlock[256];
                     // CompanyName
                     StringCchPrintfW(subBlock, ARRAYSIZE(subBlock),
                        L"\\StringFileInfo\\%04x%04x\\CompanyName",
                        lpTranslate[i].wLanguage,
                        lpTranslate[i].wCodePage);
                     void* bufferValue = nullptr;
                     UINT len = 0;
                     if (VerQueryValueW(buffer.data(), subBlock, &bufferValue, &len)) {
                         info.companyName = static_cast<wchar_t*>(bufferValue);
                     }
                     
                     // FileVersion
                     StringCchPrintfW(subBlock, ARRAYSIZE(subBlock),
                        L"\\StringFileInfo\\%04x%04x\\FileVersion",
                        lpTranslate[i].wLanguage,
                        lpTranslate[i].wCodePage);
                     if (VerQueryValueW(buffer.data(), subBlock, &bufferValue, &len)) {
                         info.fileVersion = static_cast<wchar_t*>(bufferValue);
                     }

                     // FileDescription
                     StringCchPrintfW(subBlock, ARRAYSIZE(subBlock),
                        L"\\StringFileInfo\\%04x%04x\\FileDescription",
                        lpTranslate[i].wLanguage,
                        lpTranslate[i].wCodePage);
                     if (VerQueryValueW(buffer.data(), subBlock, &bufferValue, &len)) {
                         info.description = static_cast<wchar_t*>(bufferValue);
                     }
                     
                     if (!info.companyName.empty() || !info.fileVersion.empty() || !info.description.empty()) break; 
                 }
            }
        }
    }

    return info;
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

int LoadModulesIf(const std::vector<std::wstring>& paths, HWND owner) {
    int loadedCount = 0;
    for (const auto& path : paths) {
        if (GetModuleHandleW(path.c_str())) {
            Log::Write(Log::Level::Info, L"Module already loaded: %s", path.c_str());
            continue;
        }

        // We're not calling FreeLibrary on purpose.
        // Search the module's own directory for its dependencies, but not the current directory or PATH.
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!module) {
            DWORD error = GetLastError();
            Log::Write(Log::Level::Error, L"LoadLibrary failed: %s (%lu)", path.c_str(), error);
            wchar_t message[1024] = {};
            StringCchPrintfW(message, ARRAYSIZE(message),
                L"LoadLibrary failed.\nPath: %s\nError: %lu", path.c_str(), error);
            MessageBoxW(IsWindow(owner) ? owner : nullptr, message, L"Explorer Modules", MB_ICONERROR | MB_OK);
            continue;
        }
        Log::Write(Log::Level::Info, L"LoadLibrary succeeded: %s", path.c_str());
        loadedCount++;
    }
    return loadedCount;
}

bool UnloadLibrary(void* baseAddress, const std::wstring& expectedPath) {
    if (!baseAddress) return false;

    // Unloading ourselves unmaps the code that is currently executing.
    if (baseAddress == &__ImageBase) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: refusing to unload this extension");
        return false;
    }
    
    HMODULE hModule = static_cast<HMODULE>(baseAddress);
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(hModule, path, ARRAYSIZE(path)) == 0) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: GetModuleFileNameW failed, cannot verify unload");
        return false;
    }

    // The base address comes from a PIDL that may be stale: the module it described may have been
    // unloaded and a different one loaded at the same address.
    if (CompareStringOrdinal(path, -1, expectedPath.c_str(), -1, TRUE) != CSTR_EQUAL) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: module at %p is %s, expected %s", baseAddress, path,
            expectedPath.c_str());
        return false;
    }

    bool unloaded = false;
    int i = 0;
    for (i = 0; i < 100; ++i) {
        // Don't rely on FreeLibrary return value, just call it
        FreeLibrary(hModule);
        
        // Explicitly check if the module is still loaded by name
        if (GetModuleHandleW(path) == nullptr) {
            unloaded = true;
            break;
        }
    }

    if (unloaded) {
        Log::Write(Log::Level::Info, L"Module unloaded after %d attempts", i + 1);
    }
    else
    {
        Log::Write(Log::Level::Warn, L"Module is still loaded after %d FreeLibrary attempts", i);
    }
    
    return unloaded;
}

std::vector<ModuleInfo> GetLoadedModules() {
    std::vector<ModuleInfo> items;

    // Initial guess
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) {
        Log::Write(Log::Level::Error, L"EnumProcessModules failed: %lu", GetLastError());
        return items;
    }

    DWORD count = needed / sizeof(HMODULE);
    if (count > modules.size()) {
        modules.resize(count);
        // Retry with larger buffer
        if (!EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) {
            Log::Write(Log::Level::Error, L"EnumProcessModules (retry) failed: %lu", GetLastError());
            return items;
        }
    }

    Log::Write(Log::Level::Info, L"Enumerating %lu modules", count);
    for (DWORD i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH] = {};
        if (GetModuleFileNameW(modules[i], path, ARRAYSIZE(path))) {
            MODULEINFO info = {};
            if (GetModuleInformation(GetCurrentProcess(), modules[i], &info, sizeof(info))) {
                 items.push_back({path, info.lpBaseOfDll, info.SizeOfImage});
                 Log::Write(Log::Level::Trace, L"Module: %s Base=%p Size=%u", path, info.lpBaseOfDll, info.SizeOfImage);
            } else {
                 items.push_back({path, modules[i], 0});
                 Log::Write(Log::Level::Warn, L"GetModuleInformation failed for: %s", path);
            }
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
    if (!module) {
        return std::nullopt;
    }

    wchar_t loadedPath[MAX_PATH] = {};
    MODULEINFO info = {};
    if (!GetModuleFileNameW(module, loadedPath, ARRAYSIZE(loadedPath)) ||
        !GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
        return std::nullopt;
    }
    return ModuleInfo{loadedPath, info.lpBaseOfDll, info.SizeOfImage};
}

}
