#pragma once

#include "CodeCheck.h"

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
    // Export: its first bytes differ from the file. Inline hooks overwrite them with a jump to their own code, so
    // calls that get there end up somewhere else (CodeCheck.h).
    Patched = 5,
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
    // Import, read from memory: where calls to it go, the address in its import address table entry. Export: where
    // calls go instead, if it is redirected, or patched with a jump that CodeCheck::JumpTarget recognizes.
    UINT64 address = 0;
    // Import, Export: the full path of the loaded module that address is in; empty if it is in none.
    std::wstring target;
    // Export, Import: whether it goes where it should.
    Status status = Status::Unchecked;
    // Section, read from memory: how many places in it differ from the file, and how many bytes in all.
    DWORD changes = 0;
    DWORD changedBytes = 0;
};

// The title of a list.
const wchar_t* ListName(List list);

// The item that stands for a list.
Entry ListEntry(List list);

// The entries of a list, of the module that is or was loaded from path at baseAddress. A loaded module is read from
// its memory, else from its file. nullopt if neither can be read, or the file isn't a PE file.
std::optional<std::vector<Entry>> ReadList(const std::wstring& path, void* baseAddress, bool loaded, List list);

// The exploit mitigations a module's file says it supports. Whether they are on also depends on the process.
struct Protections {
    bool is64Bit = false;
    // ASLR: it can be loaded at a random address. High entropy: anywhere in the 64-bit address space, rather than in
    // its lowest 4 GB.
    bool aslr = false;
    bool highEntropyAslr = false;
    // Control Flow Guard: its indirect calls check that they go to the start of a function.
    bool cfg = false;
    // Compatible with CET shadow stacks, with which the processor checks that functions return where they were
    // called from.
    bool cet = false;
};

// Reads the module file's protections. nullopt if it can't be read, or isn't a PE file.
std::optional<Protections> ReadProtections(const std::wstring& path);

// A module's layout in memory, for its thumbnail.
struct MemoryMap {
    // The size of the whole module in memory.
    DWORD imageSize = 0;
    std::vector<Entry> sections;
    // Read from memory: where its code differs from its file (CodeCheck.h).
    std::vector<CodeCheck::Change> changes;
};

// Reads the layout of a module like ReadList does. nullopt if it can't be read.
std::optional<MemoryMap> ReadMemoryMap(const std::wstring& path, void* baseAddress, bool loaded);

// What was changed in a loaded module to send calls elsewhere.
struct Hooks {
    size_t redirectedImports = 0;
    size_t redirectedExports = 0;
    size_t patchedExports = 0;
    // Places in its code that differ from the file other than at the start of exports.
    size_t otherCodeChanges = 0;
};

// Checks the module loaded from path at baseAddress. nullopt if it isn't loaded there anymore, or can't be read.
std::optional<Hooks> FindHooks(const std::wstring& path, void* baseAddress);
} // namespace ModuleContents
