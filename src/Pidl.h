#pragma once

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <string>

// PIDL = Pointer to an ID list - opaque data used by our extension and Explorer to identify items.
//
// An absolute PIDL is a fullly qualified path to the item.
// A relative PIDL is relative to the item's parent folder.
namespace Pidl {
constexpr DWORD kSignature = 0x4C444F4D; // 'MODL'
// Bump when the layout changes; PIDLs persisted by Explorer with another version are rejected.
constexpr WORD kVersion = 1;

// Define the binary structure of our PIDL explicitly.
// #pragma pack(1) ensures no padding bytes are inserted by the compiler.
#pragma pack(push, 1)
struct PidlData {
    DWORD signature;
    WORD version;
    UINT64 baseAddress;
    DWORD size;
    // Variable length, NUL-terminated path string follows this struct
};
#pragma pack(pop)

static_assert(sizeof(PidlData) == 18, "PidlData size mismatch");

// Owns an absolute PIDL. Keeps the __unaligned qualifier of PIDLIST_ABSOLUTE, which
// wil::unique_cotaskmem_ptr<ITEMIDLIST_ABSOLUTE> would drop.
using UniqueAbsolute = wil::unique_any<PIDLIST_ABSOLUTE, decltype(&::ILFree), ::ILFree>;

PIDLIST_ABSOLUTE CreateRoot();
PIDLIST_RELATIVE CreateFromPath(const std::wstring& path, void* baseAddress, DWORD size);
PIDLIST_RELATIVE Clone(PCUIDLIST_RELATIVE pidl);
void Free(PIDLIST_RELATIVE pidl);
bool IsOurPidl(PCUIDLIST_RELATIVE pidl);
std::wstring GetPath(PCUIDLIST_RELATIVE pidl);
void* GetBaseAddress(PCUIDLIST_RELATIVE pidl);
DWORD GetSize(PCUIDLIST_RELATIVE pidl);
} // namespace Pidl
