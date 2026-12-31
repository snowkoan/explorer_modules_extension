#pragma once
#include <optional>
#include <vector>
#include <string>
#include <windows.h>

// The modules of the current process: the one that hosts the folder, usually explorer.exe.
namespace ModuleHelpers {

struct ModuleInfo {
    std::wstring path;
    void* baseAddress;
    DWORD size;
};

struct ImageInfo {
    std::wstring companyName;
    std::wstring description;
    std::wstring fileVersion;
    std::wstring machineType;
};

/// @brief Loads modules into this process, skipping those that are already loaded. They stay loaded.
/// @param paths Fully qualified module file paths.
/// @param owner Window to own the message about modules that could not load; may be null or already destroyed.
void LoadModules(const std::vector<std::wstring>& paths, HWND owner);

/// @brief Tries to unload a module by calling FreeLibrary until it is gone. Pinned modules stay loaded.
/// @param baseAddress The base address of the module to unload.
/// @param expectedPath The module path that must currently be loaded at baseAddress; if another module
/// is there, nothing is unloaded. This extension's own module is never unloaded.
/// @return True if the module was unloaded.
bool UnloadLibrary(void* baseAddress, const std::wstring& expectedPath);

/// @brief Gets detailed information about an image file. Safe to call from any thread.
/// @param path The full path to the image file.
/// @param baseAddress Where the image is (or was) loaded; part of the cache key, so a file that is
/// replaced and reloaded at another address is read again.
/// @return Cached for the lifetime of this DLL; the reference stays valid until it unloads.
const ImageInfo& GetImageInfo(const std::wstring& path, void* baseAddress);

/// @brief Gets the modules currently loaded in this process.
std::vector<ModuleInfo> GetLoadedModules();

/// @brief Finds a currently loaded module by its fully qualified path.
/// @return The module, or nullopt if path is relative or no module with that path is loaded.
std::optional<ModuleInfo> FindLoadedModule(const std::wstring& path);

}
