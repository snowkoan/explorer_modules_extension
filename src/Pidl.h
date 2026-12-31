#pragma once

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <string>

// Item IDs of the folder's items. Each item is a single ID, laid out as
//   [cb][PidlData][path, NUL-terminated]
// and followed, like every ID list, by a 2-byte zero terminator. Each item is one load of a module: a module that
// is unloaded and loaded again becomes a second item.
namespace Pidl {
constexpr DWORD kSignature = 0x4C444F4D; // 'MODL'
// Bump when the layout changes; PIDLs persisted by Explorer with another version are rejected.
constexpr WORD kVersion = 2;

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
#pragma pack(pop)

static_assert(sizeof(PidlData) == 34, "PidlData is part of persisted PIDLs; its layout must not change");

// Owned PIDLs. These keep the __unaligned qualifier of the PIDL types, which wil::unique_cotaskmem_ptr loses.
using UniqueAbsolute = wil::unique_any<PIDLIST_ABSOLUTE, decltype(&::ILFree), ::ILFree>;
using UniqueChild = wil::unique_any<PITEMID_CHILD, decltype(&::ILFree), ::ILFree>;

// Returns an empty PIDL if the path is too long to fit in an item ID.
UniqueChild Create(const std::wstring& path, void* baseAddress, DWORD size, UINT64 loadTime, UINT64 unloadTime = 0);

// Whether the first ID of pidl is one of ours. PIDLs also come from persisted state and other processes, so check
// this before relying on what the getters below return; they return empty values for IDs that aren't ours.
bool IsOurPidl(PCUIDLIST_RELATIVE pidl);
std::wstring GetPath(PCUIDLIST_RELATIVE pidl);
void* GetBaseAddress(PCUIDLIST_RELATIVE pidl);
DWORD GetSize(PCUIDLIST_RELATIVE pidl);
UINT64 GetLoadTime(PCUIDLIST_RELATIVE pidl);
UINT64 GetUnloadTime(PCUIDLIST_RELATIVE pidl);
} // namespace Pidl
