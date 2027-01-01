#pragma once

#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <string>
#include <vector>

// What the Explorer Modules folder (ModuleFolder) and the folders inside modules (ModuleContentsFolder) share.
namespace FolderHelpers {
// Column states, for GetDefaultColumnState.
inline constexpr SHCOLSTATEF kTextColumn = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT;
// These read the image file, so the view should fetch them off the UI thread.
inline constexpr SHCOLSTATEF kSlowTextColumn = kTextColumn | SHCOLSTATE_SLOW;
// Not shown until the user adds them to the view.
inline constexpr SHCOLSTATEF kOptionalTextColumn = SHCOLSTATE_TYPE_STR;
inline constexpr SHCOLSTATEF kOptionalSlowTextColumn = kOptionalTextColumn | SHCOLSTATE_SLOW;

HRESULT MakeStrRet(const wchar_t* value, STRRET* result);

// An IQueryInfo, for GetUIObjectOf: the infotip that shows when the pointer rests on an item.
HRESULT MakeInfoTip(std::wstring text, REFIID riid, void** ppv);

template <typename T>
int CompareValues(T a, T b) {
    return (a > b) - (a < b);
}

// CompareIDs returns the sign of the comparison in the HRESULT code.
HRESULT CompareResult(int result);

// For CompareIDs, when pidl1 or pidl2 isn't an item of the folder; known1 and known2 say which are. The order must
// still be consistent: the folder's items first, the others by their bytes.
HRESULT CompareUnknown(bool known1, bool known2, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2);

// For CompareIDs, when the first IDs of pidl1 and pidl2 are the same item of folder: compares the IDs after them,
// in that item's own folder. An ID list that ends there sorts before one that goes on.
HRESULT CompareRest(IShellFolder* folder, LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2);

// For ParseDisplayName, when the name goes on past item, an item of folder: parses the rest of the name in item's
// own folder. Returns the ID list from item to what the whole name names, and that item's attributes.
HRESULT ParseInside(IShellFolder* folder, PCUITEMID_CHILD item, std::wstring rest, HWND hwnd, IBindCtx* bindCtx,
    PIDLIST_RELATIVE* pidl, ULONG* attributes);

// The Open command of the folders' items, which are folders: what double-clicking them does. site is the context
// menu's site, through which a view offers its window's shell browser. The browser shows one folder the way the
// user chose for folders (in the same window or a new one), and several in new windows. Without a browser, each
// folder shows selected in a window of the folder that contains it.
HRESULT OpenFolders(IUnknown* site, const std::vector<Pidl::UniqueAbsolute>& folders);

// Like OpenFolders with one folder, then selects item, one of its items, there. The browser shows the folder's view
// later, so it selects the item once the browser shows another view than now, with items in it, or gives up after
// a few seconds, such as when the folder opened in another window. This thread must run messages meanwhile, as
// the view's thread does.
HRESULT OpenFolderAndSelect(IUnknown* site, PCIDLIST_ABSOLUTE folder, PCUITEMID_CHILD item);

// An address as shown in the columns: "0x" and 16 hex digits on 64-bit Windows.
std::wstring AddressText(UINT64 address);
} // namespace FolderHelpers
