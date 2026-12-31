#pragma once

#include <windows.h>
#include <optional>
#include <string>
#include <vector>

// What the folders inside a module show: lists read from the module. A module's file is a Portable Executable (PE)
// file, which LIEF reads. A loaded module is read from its memory instead, which shows what the loader and anything
// after it changed, such as where its imports go.
namespace ModuleContents {
// The lists in a module's folder.
enum class List : WORD {
    Exports = 1,
    Sections = 2,
    Imports = 3,
};

// In the order the module's folder lists them.
inline constexpr List kLists[] = { List::Exports, List::Imports, List::Sections };

// The kinds of items inside a module: its lists, and the entries in them.
enum class Kind : WORD {
    List = 1,
    Export = 2,
    Section = 3,
    Import = 4,
};

// Whether an import or export goes where it should. Only checked for modules read from memory (ImportCheck.h).
enum class Status : WORD {
    // Read from the module's file, which says nothing about where calls go.
    Unchecked = 0,
    // Goes to the function it names.
    Ok = 1,
    // A delay-loaded import that hasn't been called yet. It goes to code in the importing module that looks the
    // function up on the first call.
    NotResolvedYet = 2,
    // An import from a module that isn't loaded, so there is nothing to compare it with. Usually a delay-loaded
    // import whose module couldn't be loaded: it goes to a stub that fails.
    ModuleNotLoaded = 3,
    // Goes somewhere else than the function it names: something rewrote the module's import or export table in
    // memory. Hooks do that, and so do compatibility shims.
    Redirected = 4,
};

// An item inside a module. Fields that don't apply to its kind are 0 or empty.
struct Entry {
    Kind kind = Kind::List;
    // List: which list.
    List list = List::Exports;
    // List: its title. Export, Import: the function's name, or empty if it only has an ordinal. Section: its name.
    std::wstring name;
    // Export, Import: the number that also identifies the function, and that callers can import it by. 0 for imports
    // by name.
    WORD ordinal = 0;
    // Export, Section: where it starts, relative to the module's base address. 0 for forwarded exports, which have no
    // code of their own. Import: where the module keeps the address of the function: its import address table entry.
    DWORD rva = 0;
    // Section: its size in memory.
    DWORD size = 0;
    // Section: its IMAGE_SCN_* flags, such as whether it holds code and whether it is writable.
    DWORD characteristics = 0;
    // Export: the export of another module that it forwards to, as "MODULE.Function" or "MODULE.#ordinal". The
    // loader resolves imports of it to that export.
    std::wstring forwardedTo;
    // Import: the module it imports from, as the importing module names it: "KERNEL32.dll", or an API set, such as
    // "api-ms-win-core-synch-l1-2-0.dll", which the loader maps to the module that implements it.
    std::wstring module;
    // Import: whether it is delay-loaded, looked up on its first call rather than when the module loads.
    bool delayLoaded = false;
    // Import, read from memory: where calls to it go, the address in its import address table entry.
    UINT64 address = 0;
    // Import, read from memory: the full path of the loaded module that address is in; empty if it is in none.
    std::wstring target;
    // Export, Import: whether it goes where it should.
    Status status = Status::Unchecked;
};

// The title of a list.
const wchar_t* ListName(List list);

// The item that stands for a list.
Entry ListEntry(List list);

// The entries of a list, of the module that is or was loaded from path at baseAddress. A loaded module is read from
// its memory, else from its file. nullopt if neither can be read, or the file isn't a PE file.
std::optional<std::vector<Entry>> ReadList(const std::wstring& path, void* baseAddress, bool loaded, List list);
} // namespace ModuleContents
