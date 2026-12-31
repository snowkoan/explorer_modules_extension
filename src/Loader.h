#pragma once

#include <windows.h>
#include <climits>
#include <optional>
#include <string>

// What the loader records about the modules it loaded, read from its undocumented data structures (NtDll.h). Safe
// on any thread, including in DLL notification callbacks, and while the module unloads.
namespace Loader {
// Why the loader loaded a module (LDR_DLL_LOAD_REASON).
enum class LoadReason : LONG {
    // Another module imports it.
    StaticImport = 0,
    // A static import resolved through an export forwarded to this module.
    StaticForwarder = 1,
    // GetProcAddress resolved an export forwarded to this module.
    DynamicForwarder = 2,
    // A delay-load import, loaded on its first call.
    DelayLoad = 3,
    // LoadLibrary, and the loader's own load of kernel32 when the process starts.
    Dynamic = 4,
    // LoadLibraryEx with LOAD_LIBRARY_AS_IMAGE_RESOURCE or LOAD_LIBRARY_AS_DATAFILE.
    AsImage = 5,
    AsData = 6,
    Enclave = 7,
    EnclaveDependency = 8,
    HotPatch = 9,
    Unknown = -1,
};

inline constexpr ULONG kPinnedLoadCount = ULONG_MAX;

struct Record {
    // System time (UTC) of the load, as a FILETIME. Its resolution is the system clock's, about 1 ms; for a time
    // that tells loads apart, use ModuleHistory::LoadTimeOf.
    UINT64 loadTime;
    LoadReason reason;
    // The module whose imports caused the load; null for LoadLibrary.
    void* parentBase;
    // References that FreeLibrary releases, or kPinnedLoadCount.
    ULONG loadCount;
    // Imported by the process at startup, directly or through its imports.
    bool processStaticImport;

    // FreeLibrary never unloads pinned modules, and ignores modules the process imported at startup.
    bool IsPinned() const {
        return loadCount == kPinnedLoadCount || processStaticImport;
    }
};

// The record of the module loaded at baseAddress, or nullopt if none is.
std::optional<Record> Read(void* baseAddress);

// The file name of the module loaded at baseAddress, or empty if none is.
std::wstring BaseNameOf(void* baseAddress);
} // namespace Loader
