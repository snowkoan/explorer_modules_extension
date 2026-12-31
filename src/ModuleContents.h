#pragma once

#include <windows.h>
#include <optional>
#include <string>
#include <vector>

// What the folders inside a module show: lists read from the module's file. A module's file is a Portable
// Executable (PE) file, which LIEF reads.
namespace ModuleContents {
// The lists in a module's folder.
enum class List : WORD {
    Exports = 1,
    Sections = 2,
};

// The kinds of items inside a module: its lists, and the entries in them.
enum class Kind : WORD {
    List = 1,
    Export = 2,
    Section = 3,
};

// An item inside a module. Fields that don't apply to its kind are 0 or empty.
struct Entry {
    Kind kind = Kind::List;
    // List: which list.
    List list = List::Exports;
    // List: its title. Export: its name, or empty if it only has an ordinal. Section: its name.
    std::wstring name;
    // Export: the number that also identifies it, and that callers can import it by.
    WORD ordinal = 0;
    // Export, Section: where it starts, relative to the module's base address. 0 for forwarded exports, which
    // have no code of their own.
    DWORD rva = 0;
    // Section: its size in memory.
    DWORD size = 0;
    // Section: its IMAGE_SCN_* flags, such as whether it holds code and whether it is writable.
    DWORD characteristics = 0;
    // Export: the export of another module that it forwards to, as "MODULE.Function" or "MODULE.#ordinal". The
    // loader resolves imports of it to that export.
    std::wstring forwardedTo;
};

// The title of a list.
const wchar_t* ListName(List list);

// The item that stands for a list.
Entry ListEntry(List list);

// The entries of a list, read from the module file at path. nullopt if the file can't be read or isn't a PE file.
std::optional<std::vector<Entry>> ReadList(const std::wstring& path, List list);
} // namespace ModuleContents
