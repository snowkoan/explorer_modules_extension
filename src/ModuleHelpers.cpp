#include "ModuleHelpers.h"
#include "Loader.h"
#include "Log.h"
#include "ModuleHistory.h"
#include "Pidl.h"
#include <windows.h>
#include <psapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/com.h>
#include <wil/resource.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace ModuleHelpers {
namespace {

// A value that the first thread to ask for computes, while the others that ask meanwhile wait for it. Slow columns
// are fetched on several threads at once, often for the same module.
template <typename Value>
struct Slot {
    std::once_flag once;
    std::atomic<bool> ready = false;
    Value value{};

    template <typename Compute>
    const Value& Get(Compute compute) {
        std::call_once(once, [&] {
            value = compute();
            ready = true;
        });
        return value;
    }
};

// What was read from module files, kept for the lifetime of this DLL. Entries are never removed, so references to
// them stay valid. The base address is part of the key, so a file that is replaced and loaded again is read again.
template <typename Value>
class FileCache {
public:
    const Value* Find(const std::wstring& path, void* baseAddress) {
        auto lock = lock_.lock_shared();
        const auto it = slots_.find(Key(path, reinterpret_cast<uintptr_t>(baseAddress)));
        return it != slots_.end() && it->second.ready ? &it->second.value : nullptr;
    }

    template <typename Read>
    const Value& Get(const std::wstring& path, void* baseAddress, Read read) {
        Slot<Value>* slot = nullptr;
        {
            auto lock = lock_.lock_exclusive();
            slot = &slots_[Key(path, reinterpret_cast<uintptr_t>(baseAddress))];
        }
        // Read without holding the lock, which other modules' reads need: this is file I/O.
        return slot->Get([&] { return read(path); });
    }

private:
    using Key = std::pair<std::wstring, uintptr_t>;
    wil::srwlock lock_;
    // std::map doesn't move its values, so slots stay where they are while they are read.
    std::map<Key, Slot<Value>> slots_;
};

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

bool HasIcon(const std::wstring& path) {
    // Mapped for its resources only: none of its code runs, and DLL notifications don't report it.
    wil::unique_hmodule image(
        LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE));
    bool found = false;
    if (image) {
        EnumResourceNamesW(image.get(), RT_GROUP_ICON, [](HMODULE, LPCWSTR, LPWSTR, LONG_PTR found) -> BOOL {
            *reinterpret_cast<bool*>(found) = true;
            return FALSE;
        }, reinterpret_cast<LONG_PTR>(&found));
    }
    return found;
}

ImageInfo ReadImageInfo(const std::wstring& path) {
    ImageInfo info = {};
    info.machineType = ReadMachineType(path);
    info.hasIcon = HasIcon(path);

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
    // Read the loader's record first. If the module unloaded meanwhile, that fails quietly, whereas the WIL helper
    // below would log an error.
    const auto record = Loader::Read(module);
    ModuleInfo result = {};
    MODULEINFO info = {};
    if (!record || FAILED(wil::GetModuleFileNameW(module, result.path)) ||
        !GetModuleInformation(GetCurrentProcess(), module, &info, sizeof(info))) {
        return std::nullopt;
    }
    result.baseAddress = info.lpBaseOfDll;
    result.size = info.SizeOfImage;
    result.loadTime = ModuleHistory::LoadTimeOf(module, *record);
    return result;
}

FileCache<ImageInfo> g_imageInfo;
FileCache<Signature::Result> g_signatures;
FileCache<std::optional<ModuleContents::Protections>> g_protections;

// The hooks found in loads of modules, by base address and load time, since the last ForgetHooks.
class HookCache {
public:
    std::optional<ModuleContents::Hooks> Get(const ModuleInfo& module) {
        std::shared_ptr<HooksSlot> slot;
        {
            auto lock = lock_.lock_exclusive();
            auto& found = slots_[Key(reinterpret_cast<uintptr_t>(module.baseAddress), module.loadTime)];
            if (!found) {
                found = std::make_shared<HooksSlot>();
            }
            slot = found;
        }
        return slot->Get([&] { return ModuleContents::FindHooks(module.path, module.baseAddress); });
    }

    // Slots being computed stay alive for the threads that wait for them; later calls start new ones.
    void Forget() {
        auto lock = lock_.lock_exclusive();
        slots_.clear();
    }

private:
    using Key = std::pair<uintptr_t, UINT64>;
    using HooksSlot = Slot<std::optional<ModuleContents::Hooks>>;
    wil::srwlock lock_;
    std::map<Key, std::shared_ptr<HooksSlot>> slots_;
};

HookCache g_hooks;

} // namespace

const ImageInfo& GetImageInfo(const std::wstring& path, void* baseAddress) {
    return g_imageInfo.Get(path, baseAddress, ReadImageInfo);
}

const ImageInfo* FindImageInfo(const std::wstring& path, void* baseAddress) {
    return g_imageInfo.Find(path, baseAddress);
}

const Signature::Result& GetSignature(const std::wstring& path, void* baseAddress) {
    return g_signatures.Get(path, baseAddress, Signature::Check);
}

const std::optional<ModuleContents::Protections>& GetProtections(const std::wstring& path, void* baseAddress) {
    return g_protections.Get(path, baseAddress, ModuleContents::ReadProtections);
}

std::optional<ModuleContents::Hooks> GetHooks(const ModuleInfo& module) {
    return g_hooks.Get(module);
}

void ForgetHooks() {
    g_hooks.Forget();
}

HRESULT CreateFileDataObject(const std::vector<std::wstring>& paths, REFIID riid, void** ppv) try {
    *ppv = nullptr;
    std::vector<Pidl::UniqueAbsolute> files;
    std::vector<PCIDLIST_ABSOLUTE> fileIds;
    for (const auto& path : paths) {
        Pidl::UniqueAbsolute file(ILCreateFromPathW(path.c_str()));
        if (!file) {
            Log::Write(Log::Level::Warn, L"No shell item for %s", path.c_str());
            continue;
        }
        fileIds.push_back(file.get());
        files.push_back(std::move(file));
    }
    if (fileIds.empty()) {
        return E_FAIL;
    }
    wil::com_ptr_nothrow<IShellItemArray> items;
    RETURN_IF_FAILED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(fileIds.size()), fileIds.data(), &items));
    return items->BindToHandler(nullptr, BHID_DataObject, riid, ppv);
} CATCH_RETURN();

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

UnloadStatus CheckUnload(const ModuleInfo& module, ULONG* references) {
    // Unloading ourselves would unmap the code that is running.
    if (module.baseAddress == wil::GetModuleInstanceHandle()) {
        return UnloadStatus::ThisExtension;
    }
    // The module may have unloaded since it was listed, and another one, or another load of it, taken its address.
    const auto record = Loader::Read(module.baseAddress);
    std::wstring path;
    if (!record || ModuleHistory::LoadTimeOf(module.baseAddress, *record) != module.loadTime ||
        FAILED(wil::GetModuleFileNameW(static_cast<HMODULE>(module.baseAddress), path)) ||
        CompareStringOrdinal(path.c_str(), -1, module.path.c_str(), -1, TRUE) != CSTR_EQUAL) {
        return UnloadStatus::NotLoaded;
    }
    if (record->IsPinned()) {
        return UnloadStatus::Pinned;
    }
    if (references) {
        *references = record->loadCount;
    }
    return UnloadStatus::CanUnload;
}

bool UnloadLibrary(const ModuleInfo& module) {
    if (CheckUnload(module) != UnloadStatus::CanUnload) {
        Log::Write(Log::Level::Warn, L"UnloadLibrary: %s can't be unloaded", module.path.c_str());
        return false;
    }
    // Each call releases one reference, whoever took it. Stop as soon as the module is gone: its handle is invalid
    // after that. The limit is for a module whose references keep growing.
    constexpr int kMaxCalls = 1000;
    for (int calls = 1; calls <= kMaxCalls; ++calls) {
        FreeLibrary(static_cast<HMODULE>(module.baseAddress));
        switch (CheckUnload(module)) {
        case UnloadStatus::CanUnload:
            continue;
        case UnloadStatus::NotLoaded:
            Log::Write(Log::Level::Info, L"Unloaded %s after %d FreeLibrary calls", module.path.c_str(), calls);
            return true;
        default:
            Log::Write(Log::Level::Warn, L"%s was pinned while unloading it", module.path.c_str());
            return false;
        }
    }
    Log::Write(Log::Level::Warn, L"%s is still loaded after %d FreeLibrary calls", module.path.c_str(), kMaxCalls);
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

std::optional<ModuleInfo> FindLoadedModuleNamed(const std::wstring& name) {
    HMODULE module = name.empty() ? nullptr : GetModuleHandleW(name.c_str());
    return module ? GetModuleInfo(module) : std::nullopt;
}

std::optional<ModuleInfo> FindLoadedModuleAt(UINT64 address) {
    // Holds a reference while reading about the module, so that it can't unload meanwhile.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(address), &module)) {
        return std::nullopt;
    }
    wil::unique_hmodule reference(module);
    return GetModuleInfo(module);
}

}
