#pragma once
#include "ModuleContents.h"
#include "Signature.h"

#include <optional>
#include <vector>
#include <string>
#include <windows.h>
#include <objidl.h>

// The modules of the current process: the one that hosts the folder, usually explorer.exe.
namespace ModuleHelpers {

// One load of a module.
struct ModuleInfo {
    std::wstring path;
    void* baseAddress;
    DWORD size;
    // When it loaded, as a UTC FILETIME (ModuleHistory::LoadTimeOf).
    UINT64 loadTime;
};

// The modules loaded in this process right now.
std::vector<ModuleInfo> GetLoadedModules();

// The loaded module with this full path, or nullopt if there is none or the path is relative.
std::optional<ModuleInfo> FindLoadedModule(const std::wstring& path);

// The loaded module that a DLL name in an import table names, such as "KERNEL32.dll", or an API set, which names the
// module that implements it. nullopt if there is none.
std::optional<ModuleInfo> FindLoadedModuleNamed(const std::wstring& name);

// The loaded module that address is in, or nullopt if it is in none.
std::optional<ModuleInfo> FindLoadedModuleAt(UINT64 address);

// What the module's file says about it.
struct ImageInfo {
    std::wstring companyName;
    std::wstring description;
    std::wstring fileVersion;
    std::wstring machineType;
    // Whether the file has icon resources. The first one is the file's own icon.
    bool hasIcon;
};

// Reads the file of the module loaded (now or before) at baseAddress. The result is cached for the lifetime of this
// DLL, so the reference stays valid. The address is part of the cache key: a file that is replaced and loaded again
// at another address is read again. Slow the first time, and safe to call from any thread.
const ImageInfo& GetImageInfo(const std::wstring& path, void* baseAddress);

// Like GetImageInfo, but only if the file was read already; never reads it.
const ImageInfo* FindImageInfo(const std::wstring& path, void* baseAddress);

// Checks the signature of the file, cached like GetImageInfo. Slower: it hashes the whole file.
const Signature::Result& GetSignature(const std::wstring& path, void* baseAddress);

// The exploit mitigations the file supports, cached like GetImageInfo. nullopt if it can't be read.
const std::optional<ModuleContents::Protections>& GetProtections(const std::wstring& path, void* baseAddress);

// What was changed in this load of a module to send calls elsewhere. Anything in the process can set hooks at any
// time, so this is only cached until ForgetHooks. nullopt if the module isn't loaded anymore, or can't be read.
std::optional<ModuleContents::Hooks> GetHooks(const ModuleInfo& module);

// Makes GetHooks check modules again.
void ForgetHooks();

// A data object with the files, the same one Explorer makes for them: for dragging, copying, and properties.
HRESULT CreateFileDataObject(const std::vector<std::wstring>& paths, REFIID riid, void** ppv);

// Loads the modules at these full paths, skipping those that are already loaded. They stay loaded. Errors are shown
// in a message box owned by owner, which may be null or already destroyed.
void LoadModules(const std::vector<std::wstring>& paths, HWND owner);

enum class UnloadStatus {
    CanUnload,
    // It unloaded, or the module at its address is another load.
    NotLoaded,
    // Pinned, or imported by the process at startup: FreeLibrary doesn't unload it.
    Pinned,
    // This extension, whose code is running.
    ThisExtension,
};

// Whether FreeLibrary can unload this load of a module. If it can, references receives the number of references
// that have to be released.
UnloadStatus CheckUnload(const ModuleInfo& module, ULONG* references = nullptr);

// Calls FreeLibrary until the module unloads, if CheckUnload allows it. Returns whether it unloaded.
bool UnloadLibrary(const ModuleInfo& module);

}
