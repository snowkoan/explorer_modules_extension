#pragma once
#include <optional>
#include <vector>
#include <string>
#include <windows.h>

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

/// @brief Loads modules from the specified paths if they are not already loaded.
/// @param paths A vector of fully qualified module file paths to load.
/// @param owner Window to own error message boxes; may be null or already destroyed.
/// @return The number of modules successfully loaded.
int LoadModulesIf(const std::vector<std::wstring>& paths, HWND owner);

/// @brief Attempts to unload a module given its base address.
/// @param baseAddress The base address of the module to unload.
/// @param expectedPath The module path that must currently be loaded at baseAddress; if another module
/// is there, nothing is unloaded. This extension's own module is never unloaded.
/// @return True if the module was successfully unloaded, false otherwise.
bool UnloadLibrary(void* baseAddress, const std::wstring& expectedPath);

/// @brief Gets detailed information about an image file. Safe to call from any thread.
/// @param path The full path to the image file.
/// @param baseAddress Where the image is (or was) loaded; part of the cache key, so a file that is
/// replaced and reloaded at another address is read again.
/// @return Cached for the lifetime of this DLL; the reference stays valid until it unloads.
const ImageInfo& GetImageInfo(const std::wstring& path, void* baseAddress);

/// @brief Gets a list of currently loaded modules in the process.
/// @return A vector of ModuleInfo structures representing the loaded modules.
std::vector<ModuleInfo> GetLoadedModules();

/// @brief Finds a currently loaded module by its fully qualified path.
/// @return The module, or nullopt if path is relative or no module with that path is loaded.
std::optional<ModuleInfo> FindLoadedModule(const std::wstring& path);

}
