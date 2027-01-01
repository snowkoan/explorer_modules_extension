#pragma once

#include "ModuleContents.h"

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <optional>
#include <string>

// The IDs of the folders' items. Each item is a single ID, and, like every ID list, followed by a 2-byte zero
// terminator. There are two kinds:
//   - Module items, in the Explorer Modules folder (ModuleFolder): [cb][PidlData][path, NUL-terminated]
//     Each is one load of a module: a module that is unloaded and loaded again becomes a second item.
//   - Items inside a module (ModuleContentsFolder): its lists, and the exports, imports, and sections in them.
//     [cb][EntryData][name][forwarded to][module][target], each string NUL-terminated
namespace Pidl {
constexpr DWORD kSignature = 0x4C444F4D; // 'MODL'
// Bump when the layout changes; PIDLs persisted by Explorer with another version are rejected.
constexpr WORD kVersion = 2;

constexpr DWORD kEntrySignature = 0x45444F4D; // 'MODE'
constexpr WORD kEntryVersion = 3;

#pragma pack(push, 1)
struct PidlData {
    DWORD signature;
    WORD version;
    UINT64 baseAddress;
    DWORD size;
    // When the module loaded, as a UTC FILETIME (ModuleHistory::LoadTimeOf). It tells loads of a module apart: a
    // DLL that is loaded again usually gets the same base address.
    UINT64 loadTime;
    // When the module unloaded, or 0 while it is loaded.
    UINT64 unloadTime;
    // The NUL-terminated path follows.
};

// The fields of ModuleContents::Entry.
struct EntryData {
    DWORD signature;
    WORD version;
    WORD kind;
    WORD list;
    WORD ordinal;
    DWORD rva;
    DWORD size;
    DWORD characteristics;
    UINT64 address;
    WORD status;
    WORD delayLoaded;
    DWORD changes;
    DWORD changedBytes;
    // The NUL-terminated name, forwardedTo, module, and target follow.
};
#pragma pack(pop)

static_assert(sizeof(PidlData) == 34, "PidlData is part of persisted PIDLs; its layout must not change");
static_assert(sizeof(EntryData) == 44, "EntryData is part of persisted PIDLs; its layout must not change");

// Owned PIDLs. These keep the __unaligned qualifier of the PIDL types, which wil::unique_cotaskmem_ptr loses.
using UniqueAbsolute = wil::unique_any<PIDLIST_ABSOLUTE, decltype(&::ILFree), ::ILFree>;
using UniqueRelative = wil::unique_any<PIDLIST_RELATIVE, decltype(&::ILFree), ::ILFree>;
using UniqueChild = wil::unique_any<PITEMID_CHILD, decltype(&::ILFree), ::ILFree>;

// The ID list of item followed by rest, the path to something inside it. ILCombine does this for absolute ID lists
// only. Returns an empty PIDL if out of memory.
UniqueRelative Combine(PCUITEMID_CHILD item, PCUIDLIST_RELATIVE rest);

// Returns an empty PIDL if the path is too long to fit in an item ID.
UniqueChild Create(const std::wstring& path, void* baseAddress, DWORD size, UINT64 loadTime, UINT64 unloadTime = 0);

// Whether the first ID of pidl is a module item. PIDLs also come from persisted state and other processes, so check
// this before relying on what the getters below return; they return empty values for IDs that aren't module items.
bool IsModule(PCUIDLIST_RELATIVE pidl);
std::wstring GetPath(PCUIDLIST_RELATIVE pidl);
void* GetBaseAddress(PCUIDLIST_RELATIVE pidl);
DWORD GetSize(PCUIDLIST_RELATIVE pidl);
UINT64 GetLoadTime(PCUIDLIST_RELATIVE pidl);
UINT64 GetUnloadTime(PCUIDLIST_RELATIVE pidl);

// Returns an empty PIDL if the strings are too long to fit in an item ID.
UniqueChild CreateEntry(const ModuleContents::Entry& entry);

// The item inside a module that the first ID of pidl is, or nullopt if it isn't one, or is malformed. An item's
// fields are what was read when it was listed; the module may have changed since.
std::optional<ModuleContents::Entry> GetEntry(PCUIDLIST_RELATIVE pidl);
} // namespace Pidl
