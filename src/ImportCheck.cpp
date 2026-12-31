#include "ImportCheck.h"

#include <shlwapi.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>

using ModuleContents::Entry;
using ModuleContents::Status;

namespace ImportCheck {
namespace {
// Where GetProcAddress finds the function that import names in module, or 0. Import names are ASCII.
UINT64 ProcAddressOf(HMODULE module, const Entry& import) {
    if (import.name.empty()) {
        return reinterpret_cast<UINT64>(GetProcAddress(module, MAKEINTRESOURCEA(import.ordinal)));
    }
    std::string name;
    for (wchar_t c : import.name) {
        name.push_back(static_cast<char>(c));
    }
    return reinterpret_cast<UINT64>(GetProcAddress(module, name.c_str()));
}

bool EqualsIgnoreCase(const wchar_t* a, const wchar_t* b) {
    return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

// API set names, which the loader maps to the module that implements them, start like this.
bool IsApiSet(const std::wstring& name) {
    return name.size() > 4 && (CompareStringOrdinal(name.c_str(), 4, L"api-", 4, TRUE) == CSTR_EQUAL ||
        CompareStringOrdinal(name.c_str(), 4, L"ext-", 4, TRUE) == CSTR_EQUAL);
}
} // namespace

Checker::Checker(UINT64 imageBase, UINT64 imageSize) : imageBase_(imageBase), imageSize_(imageSize) {
}

void Checker::Check(Entry& import) {
    if (import.address == 0) {
        import.status = Status::NotResolvedYet;
        return;
    }
    const LoadedModule* at = ModuleAt(import.address);
    import.target = at ? at->path : std::wstring();
    if (import.delayLoaded && import.address - imageBase_ < imageSize_) {
        import.status = Status::NotResolvedYet;
        return;
    }

    HMODULE named = ModuleNamed(import.module);
    if (named && ProcAddressOf(named, import) == import.address) {
        import.status = Status::Ok;
        return;
    }
    // The loader looks names up in the importing module's context, which can pick another module than this thread
    // does: another version of a side-by-side DLL, such as comctl32.dll, or another module that implements an API set.
    const bool couldBeNamed = at &&
        (EqualsIgnoreCase(PathFindFileNameW(at->path.c_str()), import.module.c_str()) || IsApiSet(import.module));
    if (couldBeNamed && ProcAddressOf(at->handle.get(), import) == import.address) {
        import.status = Status::Ok;
        return;
    }
    import.status = named ? Status::Redirected : Status::ModuleNotLoaded;
}

HMODULE Checker::ModuleNamed(const std::wstring& name) {
    if (name.empty()) {
        return nullptr;
    }
    std::wstring key = name;
    CharLowerBuffW(key.data(), static_cast<DWORD>(key.size()));
    auto found = named_.find(key);
    if (found == named_.end()) {
        // Takes a reference, without loading anything.
        HMODULE module = nullptr;
        GetModuleHandleExW(0, name.c_str(), &module);
        found = named_.emplace(std::move(key), wil::unique_hmodule(module)).first;
    }
    return found->second.get();
}

const Checker::LoadedModule* Checker::ModuleAt(UINT64 address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(address), &module)) {
        return nullptr;
    }
    // A second reference to a module this already holds is released right away.
    wil::unique_hmodule reference(module);
    auto found = modules_.find(module);
    if (found == modules_.end()) {
        std::wstring path;
        if (FAILED(wil::GetModuleFileNameW(module, path))) {
            return nullptr;
        }
        found = modules_.emplace(module, LoadedModule{ std::move(reference), std::move(path) }).first;
    }
    return &found->second;
}
} // namespace ImportCheck
