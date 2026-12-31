#include "ModuleFolder.h"

#include "EnumIDList.h"
#include "IidNames.h"
#include "ItemContextMenu.h"
#include "Log.h"
#include "Pidl.h"
#include "ModuleHelpers.h"

#include <propkey.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <exception>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
HRESULT MakeStrRet(const wchar_t* value, STRRET* result) {
    if (!result) {
        return E_POINTER;
    }
    wchar_t* dup = nullptr;
    HRESULT hr = SHStrDupW(value, &dup);
    if (FAILED(hr)) {
        return hr;
    }
    result->uType = STRRET_WSTR;
    result->pOleStr = dup;
    return S_OK;
}

template <typename T>
int CompareValues(T a, T b) {
    return (a > b) - (a < b);
}

// Identity of an item: module paths are unique among loaded modules, file names are not.
int ComparePaths(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    auto path1 = Pidl::GetPath(pidl1);
    auto path2 = Pidl::GetPath(pidl2);
    return CompareStringOrdinal(path1.c_str(), -1, path2.c_str(), -1, TRUE) - CSTR_EQUAL;
}

// CompareIDs returns the sign of the comparison in the HRESULT code.
HRESULT CompareResult(int result) {
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(static_cast<short>(CompareValues(result, 0))));
}

const ModuleHelpers::ImageInfo& ImageInfoOf(PCUIDLIST_RELATIVE pidl) {
    return ModuleHelpers::GetImageInfo(Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl));
}

struct ColumnDef {
    const wchar_t* title;
    SHCOLSTATEF state;
    std::wstring (*getText)(PCUIDLIST_RELATIVE pidl);
    // Sort order; nullptr sorts by getText.
    int (*compare)(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2);
};

constexpr SHCOLSTATEF kTextColumn = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT;
// These read the image file, so the view should fetch them off the UI thread.
constexpr SHCOLSTATEF kSlowTextColumn = kTextColumn | SHCOLSTATE_SLOW;

// Column definitions table
constexpr ColumnDef kColumns[] = {
    { L"Name", kTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return std::wstring(PathFindFileNameW(Pidl::GetPath(pidl).c_str()));
    }},
    { L"Base Address", kTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%p", Pidl::GetBaseAddress(pidl));
        return std::wstring(text);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl1)),
            reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl2)));
    }},
    { L"Size", kTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        DWORD size = Pidl::GetSize(pidl);
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%X (%u)", size, size);
        return std::wstring(text);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(Pidl::GetSize(pidl1), Pidl::GetSize(pidl2));
    }},
    { L"Path", kTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return Pidl::GetPath(pidl);
    }},
    { L"Company", kSlowTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).companyName;
    }},
    { L"Version", kSlowTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).fileVersion;
    }},
    { L"Architecture", kSlowTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).machineType;
    }},
    { L"Description", kSlowTextColumn, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).description;
    }},
};
constexpr UINT kColumnCount = ARRAYSIZE(kColumns);
constexpr UINT kColumnName = 0;

UINT CF_SHELLIDLIST() {
    static UINT format = RegisterClipboardFormatW(CFSTR_SHELLIDLIST);
    return format;
}

std::vector<std::wstring> ExtractDropPaths(IDataObject* dataObject) {
    std::vector<std::wstring> paths;
    if (!dataObject) {
        return paths;
    }

    FORMATETC hdropFormat = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM medium = {};
    if (SUCCEEDED(dataObject->GetData(&hdropFormat, &medium))) {
        HDROP drop = static_cast<HDROP>(medium.hGlobal);
        UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        Log::Write(Log::Level::Info, L"CF_HDROP items: %u", count);
        for (UINT i = 0; i < count; ++i) {
            wchar_t path[MAX_PATH] = {};
            if (DragQueryFileW(drop, i, path, ARRAYSIZE(path))) {
                paths.emplace_back(path);
            }
        }
        ReleaseStgMedium(&medium);
        return paths;
    }

    FORMATETC shellFormat = { static_cast<CLIPFORMAT>(CF_SHELLIDLIST()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    if (SUCCEEDED(dataObject->GetData(&shellFormat, &medium))) {
        auto cida = static_cast<CIDA*>(GlobalLock(medium.hGlobal));
        if (cida) {
            Log::Write(Log::Level::Info, L"CFSTR_SHELLIDLIST items: %u", cida->cidl);
            auto base = reinterpret_cast<const BYTE*>(cida);
            auto parent = reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);
            for (UINT i = 0; i < cida->cidl; ++i) {
                auto child = reinterpret_cast<PCUIDLIST_RELATIVE>(base + cida->aoffset[i + 1]);
                PIDLIST_ABSOLUTE full = ILCombine(parent, child);
                if (full) {
                    wchar_t path[MAX_PATH] = {};
                    if (SHGetPathFromIDListW(full, path)) {
                        paths.emplace_back(path);
                    }
                    CoTaskMemFree(full);
                }
            }
            GlobalUnlock(medium.hGlobal);
        }
        ReleaseStgMedium(&medium);
    }

    return paths;
}

bool SupportsDropFormat(IDataObject* dataObject) {
    if (!dataObject) {
        return false;
    }
    FORMATETC hdropFormat = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    if (SUCCEEDED(dataObject->QueryGetData(&hdropFormat))) {
        return true;
    }
    FORMATETC shellFormat = { static_cast<CLIPFORMAT>(CF_SHELLIDLIST()), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    return SUCCEEDED(dataObject->QueryGetData(&shellFormat));
}
} // namespace

ModuleFolder::ModuleFolder() {
    rootPidl_ = nullptr;
    // Log::Write(Log::Level::Info, L"ModuleFolder constructed");
}

ModuleFolder::~ModuleFolder() {
    if (rootPidl_) {
        ILFree(rootPidl_);
    }
}

IFACEMETHODIMP ModuleFolder::GetClassID(CLSID* classId) {
    if (!classId) {
        return E_POINTER;
    }
    *classId = CLSID_ModuleFolder;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::Initialize(PCIDLIST_ABSOLUTE pidl) {

    Log::Write(Log::Level::Trace, L"ModuleFolder::Initialize called (pidl=%p)", pidl);

    if (rootPidl_) {
        ILFree(rootPidl_);
    }
    if (!pidl) {
        Log::Write(Log::Level::Warn, L"ModuleFolder::Initialize received null pidl");
        rootPidl_ = nullptr;
        return S_OK;
    }
    rootPidl_ = ILCloneFull(pidl);
    if (!rootPidl_) {
        Log::Write(Log::Level::Error, L"ModuleFolder::Initialize ILCloneFull failed");
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::GetCurFolder(PIDLIST_ABSOLUTE* pidl) {
    if (!pidl) {
        return E_POINTER;
    }
    *pidl = nullptr;
    if (!rootPidl_) {
        Log::Write(Log::Level::Warn, L"GetCurFolder called without root PIDL");
        return S_FALSE;
    }
    *pidl = ILCloneFull(rootPidl_);
    if (!*pidl) {
        Log::Write(Log::Level::Error, L"GetCurFolder: out of memory");
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::ParseDisplayName(HWND, IBindCtx*, LPWSTR displayName, ULONG* eaten,
    PIDLIST_RELATIVE* pidl, ULONG* attributes) {
    if (!displayName || !pidl) {
        return E_INVALIDARG;
    }
    *pidl = nullptr;

    // Accepts the parsing names produced by GetDisplayNameOf: full paths of currently loaded modules.
    auto module = ModuleHelpers::FindLoadedModule(displayName);
    if (!module) {
        Log::Write(Log::Level::Info, L"ParseDisplayName: no loaded module named %s", displayName);
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    *pidl = Pidl::CreateFromPath(module->path, module->baseAddress, module->size);
    if (!*pidl) {
        return E_OUTOFMEMORY;
    }
    if (eaten) {
        *eaten = static_cast<ULONG>(wcslen(displayName));
    }
    if (attributes) {
        PCUITEMID_CHILD child = *pidl;
        GetAttributesOf(1, &child, attributes);
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::EnumObjects(HWND, SHCONTF flags, IEnumIDList** enumIdList) {
    Log::Write(Log::Level::Info, L"EnumObjects called (flags=0x%X)", flags);
    if (!enumIdList) {
        return E_POINTER;
    }
    *enumIdList = nullptr;
    if (!(flags & SHCONTF_NONFOLDERS)) {
        Log::Write(Log::Level::Info, L"EnumObjects skipped (NONFOLDERS not requested)");
        return S_FALSE;
    }

    std::vector<PIDLIST_RELATIVE> items;
    auto moduleItems = ModuleHelpers::GetLoadedModules();
    items.reserve(moduleItems.size());
    for (const auto& item : moduleItems) {
        auto pidl = Pidl::CreateFromPath(item.path, item.baseAddress, item.size);
        if (pidl) {
            items.push_back(pidl);
        }
    }

    auto enumerator = Microsoft::WRL::Make<EnumIDList>(items);
    for (auto item : items) {
        Pidl::Free(item);
    }

    if (!enumerator) {
        Log::Write(Log::Level::Error, L"EnumIDList allocation failed");
        return E_OUTOFMEMORY;
    }
    if (items.empty()) {
        Log::Write(Log::Level::Info, L"EnumObjects returning 0 items");
        return S_FALSE;
    }
    Log::Write(Log::Level::Info, L"EnumObjects returning %zu items", items.size());
    return enumerator.CopyTo(enumIdList);
}

IFACEMETHODIMP ModuleFolder::BindToObject(PCUIDLIST_RELATIVE, IBindCtx*, REFIID, void** ppv) {
    if (ppv) {
        *ppv = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::BindToStorage(PCUIDLIST_RELATIVE, IBindCtx*, REFIID, void** ppv) {
    if (ppv) {
        *ppv = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::CompareIDs(LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    if (!pidl1 || !pidl2) {
        return E_INVALIDARG;
    }
    
    // Check if PIDLs are ours
    bool ours1 = Pidl::IsOurPidl(pidl1);
    bool ours2 = Pidl::IsOurPidl(pidl2);

    if (ours1 && ours2) {
        int result = 0;
        if (lParam & SHCIDS_ALLFIELDS) {
            // Same path but a different address or size means the module was reloaded; reporting a difference
            // lets a refresh replace the stale item.
            result = ComparePaths(pidl1, pidl2);
            if (result == 0) {
                result = CompareValues(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl1)),
                    reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl2)));
            }
            if (result == 0) {
                result = CompareValues(Pidl::GetSize(pidl1), Pidl::GetSize(pidl2));
            }
        } else if (lParam & SHCIDS_CANONICALONLY) {
            result = ComparePaths(pidl1, pidl2);
        } else {
            const UINT column = static_cast<UINT>(lParam & SHCIDS_COLUMNMASK);
            if (column >= kColumnCount) {
                return E_INVALIDARG;
            }
            const ColumnDef& def = kColumns[column];
            result = def.compare ? def.compare(pidl1, pidl2)
                                 : StrCmpLogicalW(def.getText(pidl1).c_str(), def.getText(pidl2).c_str());
            if (result == 0) {
                result = ComparePaths(pidl1, pidl2);
            }
        }
        return CompareResult(result);
    }

    // If one is ours and one is not, they are different
    if (ours1 != ours2) {
        // Deterministic ordering: ours first (or last, doesn't matter much)
        short compare = ours1 ? -1 : 1;
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(compare));
    }

    // Neither is ours - rely on binary comparison or defer
    // Since we don't know structure, we can only do binary compare of the item ID
    // Note: This relies on cb being first USHORT
    if (pidl1->mkid.cb != pidl2->mkid.cb) {
        short compare = (pidl1->mkid.cb < pidl2->mkid.cb) ? -1 : 1;
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(compare));
    }
    if (pidl1->mkid.cb < sizeof(USHORT)) {
        // Empty ID lists: there are no abID bytes to compare.
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
    }
    int result = memcmp(&pidl1->mkid.abID, &pidl2->mkid.abID, pidl1->mkid.cb - sizeof(USHORT));
    short compare = static_cast<short>(result);
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(compare));
}

IFACEMETHODIMP ModuleFolder::CreateViewObject(HWND, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IShellView)) {
        Log::Write(Log::Level::Info, L"CreateViewObject called");
        SFV_CREATE sfv = {};
        sfv.cbSize = sizeof(sfv);
        sfv.pshf = this;
        sfv.psfvcb = this;
        HRESULT hr = SHCreateShellFolderView(&sfv, reinterpret_cast<IShellView**>(ppv));
        if (!SUCCEEDED(hr)) {
            Log::Write(Log::Level::Info, L"SHCreateShellFolderView hr=0x%08X", hr);
        }
        return hr;
    }
    if (IsEqualIID(riid, IID_IDropTarget)) {
        Log::Write(Log::Level::Trace, L"CreateViewObject returning IDropTarget");
        return QueryInterface(IID_PPV_ARGS(reinterpret_cast<IDropTarget**>(ppv)));
    }
    return E_NOINTERFACE;
}

IFACEMETHODIMP ModuleFolder::GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) {
    if (!rgfInOut) {
        return E_POINTER;
    }
    // Items are not streams and have no drop target of their own; dropping on a row uses the folder's.
    SFGAOF itemAttrs = SFGAO_READONLY;
    SFGAOF attrs = (cidl == 0 || !apidl) ? kFolderAttributes : itemAttrs;
    if (*rgfInOut) {
        *rgfInOut &= attrs;
    } else {
        *rgfInOut = attrs;
    }
    Log::Write(Log::Level::Trace, L"GetAttributesOf %s attrs=0x%08X", (cidl == 0 || !apidl) ? L"folder" : L"item", *rgfInOut);
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::GetUIObjectOf(HWND, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
    REFIID riid, UINT*, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    Log::Write(Log::Level::Trace, L"GetUIObjectOf cidl=%u riid=%s", cidl, IidNames::ToString(riid).c_str());
    if (cidl == 0 && IsEqualIID(riid, IID_IDropTarget)) {
        return QueryInterface(IID_PPV_ARGS(reinterpret_cast<IDropTarget**>(ppv)));
    }
    if (cidl > 0 && (IsEqualIID(riid, IID_IContextMenu) || IsEqualIID(riid, IID_IContextMenu2) || IsEqualIID(riid, IID_IContextMenu3))) {
        std::vector<ContextMenuItemData> items;
        items.reserve(cidl);
        for (UINT i = 0; i < cidl; ++i) {
            if (!Pidl::IsOurPidl(apidl[i])) {
                Log::Write(Log::Level::Warn, L"GetUIObjectOf: PIDL %u is not ours", i);
                continue;
            }
            auto path = Pidl::GetPath(apidl[i]);
            auto baseAddress = Pidl::GetBaseAddress(apidl[i]);
            if (!path.empty()) {
                items.push_back({ std::move(path), baseAddress });
            } else {
                Log::Write(Log::Level::Warn, L"GetUIObjectOf: PIDL %u has empty path", i);
            }
        }
        if (items.empty()) {
            Log::Write(Log::Level::Error, L"GetUIObjectOf: No valid items found");
            return E_FAIL;
        }
        auto menu = Microsoft::WRL::Make<ItemContextMenu>(std::move(items), rootPidl_);
        if (!menu) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = menu.CopyTo(riid, ppv);
        Log::Write(Log::Level::Info, L"GetUIObjectOf: Context menu created, hr=0x%08X", hr);
        return hr;
    }
    return E_NOINTERFACE;
}

IFACEMETHODIMP ModuleFolder::GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF flags, STRRET* name) {
    if (!pidl || !name) {
        return E_INVALIDARG;
    }
    if (!Pidl::IsOurPidl(pidl)) {
        return E_INVALIDARG;
    }
    auto path = Pidl::GetPath(pidl);
    if (!(flags & SHGDN_FORPARSING)) {
        return MakeStrRet(PathFindFileNameW(path.c_str()), name);
    }

    // Parsing names must be unique, and file names are not (Explorer loads both the System32 and the
    // WinSxS comctl32.dll), so parse by full module path. ParseDisplayName accepts the same string.
    if ((flags & SHGDN_INFOLDER) || !rootPidl_) {
        return MakeStrRet(path.c_str(), name);
    }
    wil::unique_cotaskmem_string folderName;
    HRESULT hr = SHGetNameFromIDList(rootPidl_, SIGDN_DESKTOPABSOLUTEPARSING, folderName.put());
    if (FAILED(hr)) {
        Log::Write(Log::Level::Error, L"GetDisplayNameOf: folder parsing name failed: 0x%08X", hr);
        return hr;
    }
    std::wstring fullName = std::wstring(folderName.get()) + L"\\" + path;
    return MakeStrRet(fullName.c_str(), name);
}

IFACEMETHODIMP ModuleFolder::SetNameOf(HWND, PCUITEMID_CHILD, LPCWSTR, SHGDNF, PITEMID_CHILD* newPidl) {
    if (newPidl) {
        *newPidl = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::GetDefaultSearchGUID(GUID*) {
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::EnumSearches(IEnumExtraSearch**) {
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::GetDefaultColumn(DWORD, ULONG* sort, ULONG* display) {
    if (sort) {
        *sort = kColumnName;
    }
    if (display) {
        *display = kColumnName;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::GetDefaultColumnState(UINT column, SHCOLSTATEF* state) {
    if (!state) {
        return E_POINTER;
    }
    if (column >= kColumnCount) {
        return E_INVALIDARG;
    }
    *state = kColumns[column].state;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::GetDetailsEx(PCUITEMID_CHILD, const SHCOLUMNID*, VARIANT*) {
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::GetDetailsOf(PCUITEMID_CHILD pidl, UINT column, SHELLDETAILS* details) {
    if (!details) {
        return E_POINTER;
    }
    details->fmt = LVCFMT_LEFT;
    details->cxChar = 24;

    if (column >= kColumnCount) {
        return E_INVALIDARG;
    }

    // Header request
    if (!pidl) {
        return MakeStrRet(kColumns[column].title, &details->str);
    }

    // Item request
    if (!Pidl::IsOurPidl(pidl)) {
        Log::Write(Log::Level::Warn, L"GetDetailsOf: Invalid PIDL for column %u", column);
        return E_INVALIDARG;
    }

    return MakeStrRet(kColumns[column].getText(pidl).c_str(), &details->str);
}

IFACEMETHODIMP ModuleFolder::MapColumnToSCID(UINT column, SHCOLUMNID* pscid) {
    UNREFERENCED_PARAMETER(column);
    UNREFERENCED_PARAMETER(pscid);
    // Mapping columns to property keys makes Explorer read them through GetDetailsEx, which is not
    // implemented, so the columns come out empty. E_NOTIMPL makes it fall back to GetDetailsOf.
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleFolder::DragEnter(IDataObject* dataObject, DWORD keyState, POINTL, DWORD* effect) {
    if (!effect) {
        return E_POINTER;
    }
    DWORD inputEffect = *effect;
    canDrop_ = SupportsDropFormat(dataObject);
    if (canDrop_) {
        // Prefer Copy, then Link, then Move (if necessary, but treat as Copy or similar?)
        // Strictly speaking we should only accept what we do. We do "LoadLibrary". This is like "Opening" or "Copying".
        // It is NOT a move (we don't delete source).
        if (*effect & DROPEFFECT_COPY) {
            *effect = DROPEFFECT_COPY;
        } else if (*effect & DROPEFFECT_LINK) {
            *effect = DROPEFFECT_LINK;
        } else if (*effect & DROPEFFECT_MOVE) {
            // Some operations (like Cut) might only offer MOVE.
            // If we accept MOVE, the source might delete the file.
            // For safety, we should probably stick to COPY/LINK.
            // If the user *really* Cut, maybe we should just allow Copy semantics if possible?
            // But we can't force source to Copy if it only offers Move.
            // Let's stick to COPY/LINK. If User Cut, it won't be supported. This is safer.
             // *effect = DROPEFFECT_MOVE; 
             *effect = DROPEFFECT_NONE;
             canDrop_ = false;
        } else {
            *effect = DROPEFFECT_NONE;
            canDrop_ = false;
        }
    } else {
        *effect = DROPEFFECT_NONE;
    }
    Log::Write(Log::Level::Trace, L"DragEnter: %s (In: 0x%X, Out: 0x%X, Key: 0x%X)", canDrop_ ? L"accepted" : L"rejected", inputEffect, *effect, keyState);    
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::DragOver(DWORD keyState, POINTL, DWORD* effect) {
    if (!effect) {
        return E_POINTER;
    }
    UNREFERENCED_PARAMETER(keyState);
    DWORD input = *effect;
    if (canDrop_) {
        // Apply same logic as DragEnter to maintain consistency
        if (*effect & DROPEFFECT_COPY) {
            *effect = DROPEFFECT_COPY;
        } else if (*effect & DROPEFFECT_LINK) {
            *effect = DROPEFFECT_LINK;
        } else {
            *effect = DROPEFFECT_NONE;
        }
    } else {
        *effect = DROPEFFECT_NONE;
    }
    // Reduce logspam by checking if effect changed or if it's the first log?
    // We can't really trace every DragOver easily without spam.
    // But since user says "Paste does not work", we want to see if DragOver is called.
    static DWORD lastInput = 0xFFFFFFFF;
    static DWORD lastOutput = 0xFFFFFFFF;
    if (input != lastInput || *effect != lastOutput) {
         Log::Write(Log::Level::Trace, L"DragOver: In: 0x%X, Out: 0x%X", input, *effect);
         lastInput = input;
         lastOutput = *effect;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::DragLeave() {
    canDrop_ = false;
    Log::Write(Log::Level::Trace, L"DragLeave");
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::Drop(IDataObject* dataObject, DWORD, POINTL, DWORD* effect) {
    if (effect) {
        if (*effect & DROPEFFECT_COPY) {
            *effect = DROPEFFECT_COPY;
        } else if (*effect & DROPEFFECT_LINK) {
            *effect = DROPEFFECT_LINK;
        } else {
            *effect = DROPEFFECT_NONE;
        }
    }
    canDrop_ = false;

    auto paths = ExtractDropPaths(dataObject);
    Log::Write(Log::Level::Info, L"Drop received %zu paths", paths.size());
    if (paths.empty()) {
        return S_OK;
    }

    // The drag source is blocked in DoDragDrop until Drop returns, and LoadLibrary runs each module's
    // DllMain, so load on a worker thread. The worker gets copies of what it needs and never touches this
    // object. std::thread keeps this DLL loaded until the thread exits: the UCRT pins the module that owns
    // the thread procedure.
    Pidl::UniqueAbsolute folderPidl(rootPidl_ ? ILCloneFull(rootPidl_) : nullptr);
    try {
        std::thread([paths = std::move(paths), owner = viewWindow_, folderPidl = std::move(folderPidl)] {
            int loaded = ModuleHelpers::LoadModulesIf(paths, owner);
            if (loaded > 0 && folderPidl) {
                SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST, folderPidl.get(), nullptr);
            }
        }).detach();
    } catch (const std::exception&) {
        Log::Write(Log::Level::Error, L"Drop: could not start the loader thread");
        if (effect) {
            *effect = DROPEFFECT_NONE;
        }
        return E_FAIL;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::MessageSFVCB(UINT msg, WPARAM wParam, LPARAM lParam) {
    UNREFERENCED_PARAMETER(lParam);

    if (msg == SFVM_WINDOWCREATED) {
        viewWindow_ = reinterpret_cast<HWND>(wParam);
        return S_OK;
    }

    // Return E_NOTIMPL to let the default view handler process messages
    return E_NOTIMPL;
}
