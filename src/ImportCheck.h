#pragma once

#include "ModuleContents.h"

#include <windows.h>
#include <wil/resource.h>
#include <map>
#include <string>

// Checks where the imports of a loaded module go. The loader writes the address of each function a module imports
// into the module's import address table, which its calls go through. Hooks and compatibility shims rewrite entries
// there to make the calls go somewhere else. GetProcAddress finds functions the way the loader does, following API
// sets and forwarded exports, so it tells where each import should go.
//
// Hooks that patch the code of the function itself, rather than the table, aren't found this way.
namespace ImportCheck {
// Checks the imports of one module. It holds a reference to each module it looks at, so none of them unloads while
// it checks; they are released when it is destroyed. Not thread-safe; use one per thread.
class Checker {
public:
    // imageBase and imageSize are the importing module's: delay-loaded imports that haven't been called yet go to
    // code in it.
    Checker(UINT64 imageBase, UINT64 imageSize);

    // Sets import.status and import.target from import.address and the function it names.
    void Check(ModuleContents::Entry& import);

private:
    struct LoadedModule {
        wil::unique_hmodule handle;
        std::wstring path;
    };

    // The loaded module that a DLL name in an import table names, or null if there is none.
    HMODULE ModuleNamed(const std::wstring& name);
    // The loaded module that address is in, or null if it is in none.
    const LoadedModule* ModuleAt(UINT64 address);

    UINT64 imageBase_;
    UINT64 imageSize_;
    // By lowercase name. A null handle is a name that names no loaded module.
    std::map<std::wstring, wil::unique_hmodule> named_;
    std::map<HMODULE, LoadedModule> modules_;
};
} // namespace ImportCheck
