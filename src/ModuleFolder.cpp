#include "ModuleFolder.h"

#include "EnumIDList.h"
#include "FolderViewCallback.h"
#include "IidNames.h"
#include "ItemContextMenu.h"
#include "Log.h"
#include "Pidl.h"
#include "ModuleHelpers.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wrl/module.h>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

CoCreatableClass(ModuleFolder);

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
    // Standard property the column shows, or nullptr if there is none. The view reads mapped columns through
    // GetDetailsEx and the others through GetDetailsOf.
    const PROPERTYKEY* key;
    std::wstring (*getText)(PCUIDLIST_RELATIVE pidl);
    // Sort order; nullptr sorts by getText.
    int (*compare)(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2);
};

constexpr SHCOLSTATEF kTextColumn = SHCOLSTATE_TYPE_STR | SHCOLSTATE_ONBYDEFAULT;
// These read the image file, so the view should fetch them off the UI thread.
constexpr SHCOLSTATEF kSlowTextColumn = kTextColumn | SHCOLSTATE_SLOW;

constexpr ColumnDef kColumns[] = {
    { L"Name", kTextColumn, &PKEY_ItemNameDisplay, [](PCUIDLIST_RELATIVE pidl) {
        return std::wstring(PathFindFileNameW(Pidl::GetPath(pidl).c_str()));
    }},
    { L"Base Address", kTextColumn, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%p", Pidl::GetBaseAddress(pidl));
        return std::wstring(text);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl1)),
            reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl2)));
    }},
    { L"Size", kTextColumn, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        DWORD size = Pidl::GetSize(pidl);
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%X (%u)", size, size);
        return std::wstring(text);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(Pidl::GetSize(pidl1), Pidl::GetSize(pidl2));
    }},
    { L"Path", kTextColumn, &PKEY_ItemPathDisplay, [](PCUIDLIST_RELATIVE pidl) {
        return Pidl::GetPath(pidl);
    }},
    { L"Company", kSlowTextColumn, &PKEY_Company, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).companyName;
    }},
    { L"Version", kSlowTextColumn, &PKEY_FileVersion, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).fileVersion;
    }},
    { L"Architecture", kSlowTextColumn, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).machineType;
    }},
    { L"Description", kSlowTextColumn, &PKEY_FileDescription, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).description;
    }},
};
constexpr UINT kColumnCount = ARRAYSIZE(kColumns);
constexpr UINT kColumnName = 0;

// Which properties the shell shows for an item outside the columns. It asks for these lists through GetDetailsEx.
struct PropertyList {
    const PROPERTYKEY* key;
    const wchar_t* value;
};

constexpr PropertyList kPropertyLists[] = {
    { &PKEY_PropList_PreviewDetails, L"prop:System.FileDescription;System.Company;System.FileVersion;System.ItemPathDisplay" },
    { &PKEY_PropList_InfoTip, L"prop:System.FileDescription;System.Company;System.FileVersion" },
    { &PKEY_PropList_TileInfo, L"prop:System.FileDescription;System.Company" },
    { &PKEY_PropList_ExtendedTileInfo, L"prop:System.FileDescription;System.Company;System.FileVersion" },
};

std::vector<std::wstring> FilePathsOf(IShellItemArray* items) {
    DWORD count = 0;
    if (FAILED(items->GetCount(&count))) {
        return {};
    }
    std::vector<std::wstring> paths;
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        wil::unique_cotaskmem_string path;
        if (FAILED(items->GetItemAt(i, &item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, path.put()))) {
            return {};
        }
        paths.emplace_back(path.get());
    }
    return paths;
}

std::vector<std::wstring> FilePathsOfFileList(IDataObject* dataObject) {
    FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    wil::unique_stg_medium medium;
    if (FAILED(dataObject->GetData(&format, &medium))) {
        return {};
    }
    auto drop = static_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::vector<std::wstring> paths;
    for (UINT i = 0; i < count; ++i) {
        std::wstring path(DragQueryFileW(drop, i, nullptr, 0), L'\0');
        if (path.empty() || !DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size() + 1))) {
            return {};
        }
        paths.push_back(std::move(path));
    }
    return paths;
}

// Paths of the dragged or pasted items, or nothing if any of them isn't a file system item. Explorer offers the
// items as shell items and as a CF_HDROP file list; some programs offer only the file list.
std::vector<std::wstring> FilePathsOf(IDataObject* dataObject) {
    if (!dataObject) {
        return {};
    }
    ComPtr<IShellItemArray> items;
    if (SUCCEEDED(SHCreateShellItemArrayFromDataObject(dataObject, IID_PPV_ARGS(&items)))) {
        return FilePathsOf(items.Get());
    }
    return FilePathsOfFileList(dataObject);
}

// Dropping loads the modules and leaves the files where they are, so it is a copy or a link. It is never a move:
// after a move, the source deletes the files.
DWORD DropEffectFor(DWORD allowedEffects) {
    if (allowedEffects & DROPEFFECT_COPY) {
        return DROPEFFECT_COPY;
    }
    if (allowedEffects & DROPEFFECT_LINK) {
        return DROPEFFECT_LINK;
    }
    return DROPEFFECT_NONE;
}
} // namespace

IFACEMETHODIMP ModuleFolder::GetClassID(CLSID* classId) {
    if (!classId) {
        return E_POINTER;
    }
    *classId = CLSID_ModuleFolder;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::Initialize(PCIDLIST_ABSOLUTE pidl) {
    rootPidl_.reset();
    if (!pidl) {
        Log::Write(Log::Level::Warn, L"Initialize: no folder PIDL");
        return S_OK;
    }
    rootPidl_.reset(ILCloneFull(pidl));
    RETURN_IF_NULL_ALLOC(rootPidl_);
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
    *pidl = ILCloneFull(rootPidl_.get());
    if (!*pidl) {
        Log::Write(Log::Level::Error, L"GetCurFolder: out of memory");
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::ParseDisplayName(HWND, IBindCtx*, LPWSTR displayName, ULONG* eaten,
    PIDLIST_RELATIVE* pidl, ULONG* attributes) try {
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
    auto item = Pidl::Create(module->path, module->baseAddress, module->size);
    RETURN_IF_NULL_ALLOC(item);
    if (eaten) {
        *eaten = static_cast<ULONG>(wcslen(displayName));
    }
    if (attributes) {
        PCUITEMID_CHILD child = item.get();
        RETURN_IF_FAILED(GetAttributesOf(1, &child, attributes));
    }
    *pidl = item.release();
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::EnumObjects(HWND, SHCONTF flags, IEnumIDList** enumIdList) try {
    if (!enumIdList) {
        return E_POINTER;
    }
    *enumIdList = nullptr;
    // All items are files; folder-only enumerations, like the navigation pane's, get nothing.
    if (!(flags & SHCONTF_NONFOLDERS)) {
        return S_FALSE;
    }

    EnumIDList::Items items;
    for (const auto& module : ModuleHelpers::GetLoadedModules()) {
        if (auto item = Pidl::Create(module.path, module.baseAddress, module.size)) {
            items.push_back(std::move(item));
        }
    }
    Log::Write(Log::Level::Info, L"EnumObjects returning %zu items", items.size());
    if (items.empty()) {
        return S_FALSE;
    }
    auto enumerator = Microsoft::WRL::Make<EnumIDList>(std::make_shared<const EnumIDList::Items>(std::move(items)));
    RETURN_IF_NULL_ALLOC(enumerator);
    return enumerator.CopyTo(enumIdList);
} CATCH_RETURN();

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

IFACEMETHODIMP ModuleFolder::CompareIDs(LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) try {
    if (!pidl1 || !pidl2) {
        return E_INVALIDARG;
    }

    const bool ours1 = Pidl::IsOurPidl(pidl1);
    const bool ours2 = Pidl::IsOurPidl(pidl2);
    if (!ours1 || !ours2) {
        // Not items of this folder, but the order must still be consistent: ours first, the others by their bytes.
        if (ours1 != ours2) {
            return CompareResult(ours1 ? -1 : 1);
        }
        const USHORT cb1 = pidl1->mkid.cb;
        const USHORT cb2 = pidl2->mkid.cb;
        return CompareResult(cb1 != cb2 ? CompareValues(cb1, cb2) : memcmp(pidl1, pidl2, cb1));
    }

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
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::CreateViewObject(HWND owner, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IShellView)) {
        Log::Write(Log::Level::Info, L"CreateViewObject called");
        // Without a folder PIDL there is nothing to send change notifications for.
        ComPtr<IShellFolderViewCB> callback;
        if (rootPidl_) {
            RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<FolderViewCallback>(callback.GetAddressOf(),
                rootPidl_.get()));
        }
        SFV_CREATE sfv = {};
        sfv.cbSize = sizeof(sfv);
        sfv.pshf = this;
        sfv.psfvcb = callback.Get();
        HRESULT hr = SHCreateShellFolderView(&sfv, reinterpret_cast<IShellView**>(ppv));
        if (!SUCCEEDED(hr)) {
            Log::Write(Log::Level::Info, L"SHCreateShellFolderView hr=0x%08X", hr);
        }
        return hr;
    }
    if (IsEqualIID(riid, IID_IDropTarget)) {
        Log::Write(Log::Level::Trace, L"CreateViewObject returning IDropTarget");
        dropOwner_ = owner;
        return QueryInterface(riid, ppv);
    }
    return E_NOINTERFACE;
}

IFACEMETHODIMP ModuleFolder::GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) {
    if (!rgfInOut) {
        return E_POINTER;
    }
    // Items are not streams and have no drop target of their own; dropping on a row uses the folder's.
    const bool folder = cidl == 0 || !apidl;
    const SFGAOF attributes = folder ? kFolderAttributes : SFGAO_READONLY;
    *rgfInOut = *rgfInOut ? (*rgfInOut & attributes) : attributes;
    Log::Write(Log::Level::Trace, L"GetAttributesOf %s attrs=0x%08X", folder ? L"folder" : L"item", *rgfInOut);
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::GetUIObjectOf(HWND owner, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
    REFIID riid, UINT*, void** ppv) try {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (cidl > 0 && !apidl) {
        return E_INVALIDARG;
    }
    if constexpr (Log::IsEnabled(Log::Level::Trace)) {
        Log::Write(Log::Level::Trace, L"GetUIObjectOf cidl=%u riid=%s", cidl, IidNames::ToString(riid).c_str());
    }
    if (cidl == 0 && IsEqualIID(riid, IID_IDropTarget)) {
        dropOwner_ = owner;
        return QueryInterface(riid, ppv);
    }
    if (cidl == 1 && IsEqualIID(riid, IID_IExtractIconW)) {
        if (!Pidl::IsOurPidl(apidl[0])) {
            return E_INVALIDARG;
        }
        // The icon of the file type, as a file system folder would show it.
        return SHCreateFileExtractIconW(Pidl::GetPath(apidl[0]).c_str(), FILE_ATTRIBUTE_NORMAL, riid, ppv);
    }
    if (cidl > 0 && IsEqualIID(riid, IID_IContextMenu)) {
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
        auto menu = Microsoft::WRL::Make<ItemContextMenu>(std::move(items));
        if (!menu) {
            return E_OUTOFMEMORY;
        }
        HRESULT hr = menu.CopyTo(riid, ppv);
        Log::Write(Log::Level::Info, L"GetUIObjectOf: Context menu created, hr=0x%08X", hr);
        return hr;
    }
    return E_NOINTERFACE;
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF flags, STRRET* name) try {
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
    HRESULT hr = SHGetNameFromIDList(rootPidl_.get(), SIGDN_DESKTOPABSOLUTEPARSING, folderName.put());
    if (FAILED(hr)) {
        Log::Write(Log::Level::Error, L"GetDisplayNameOf: folder parsing name failed: 0x%08X", hr);
        return hr;
    }
    std::wstring fullName = std::wstring(folderName.get()) + L"\\" + path;
    return MakeStrRet(fullName.c_str(), name);
} CATCH_RETURN();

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

IFACEMETHODIMP ModuleFolder::GetDetailsEx(PCUITEMID_CHILD pidl, const SHCOLUMNID* key, VARIANT* variant) try {
    if (!pidl || !key || !variant) {
        return E_INVALIDARG;
    }
    VariantInit(variant);
    if (!Pidl::IsOurPidl(pidl)) {
        return E_INVALIDARG;
    }
    for (const auto& list : kPropertyLists) {
        if (IsEqualPropertyKey(*key, *list.key)) {
            return InitVariantFromString(list.value, variant);
        }
    }
    for (const auto& column : kColumns) {
        if (column.key && IsEqualPropertyKey(*key, *column.key)) {
            auto text = column.getText(pidl);
            return text.empty() ? S_OK : InitVariantFromString(text.c_str(), variant);
        }
    }
    return E_INVALIDARG;
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::GetDetailsOf(PCUITEMID_CHILD pidl, UINT column, SHELLDETAILS* details) try {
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
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::MapColumnToSCID(UINT column, SHCOLUMNID* key) {
    if (!key) {
        return E_POINTER;
    }
    if (column >= kColumnCount) {
        return E_INVALIDARG;
    }
    if (!kColumns[column].key) {
        return E_NOTIMPL;
    }
    *key = *kColumns[column].key;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::DragEnter(IDataObject* dataObject, DWORD, POINTL, DWORD* effect) try {
    if (!effect) {
        return E_POINTER;
    }
    canDrop_ = !FilePathsOf(dataObject).empty();
    *effect = canDrop_ ? DropEffectFor(*effect) : DROPEFFECT_NONE;
    Log::Write(Log::Level::Trace, L"DragEnter: effect 0x%X", *effect);
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::DragOver(DWORD, POINTL, DWORD* effect) {
    if (!effect) {
        return E_POINTER;
    }
    *effect = canDrop_ ? DropEffectFor(*effect) : DROPEFFECT_NONE;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::DragLeave() {
    canDrop_ = false;
    return S_OK;
}

IFACEMETHODIMP ModuleFolder::Drop(IDataObject* dataObject, DWORD, POINTL, DWORD* effect) try {
    if (!effect) {
        return E_POINTER;
    }
    canDrop_ = false;
    *effect = DropEffectFor(*effect);
    auto paths = *effect != DROPEFFECT_NONE ? FilePathsOf(dataObject) : std::vector<std::wstring>();
    Log::Write(Log::Level::Info, L"Drop received %zu paths", paths.size());
    if (paths.empty()) {
        *effect = DROPEFFECT_NONE;
        return S_OK;
    }

    // The drag source is blocked in DoDragDrop until Drop returns, and LoadLibrary runs each module's
    // DllMain, so load on a worker thread. The worker gets copies of what it needs and never touches this
    // object; the view refreshes itself when the modules load. std::thread keeps this DLL loaded until the
    // thread exits: the UCRT pins the module that owns the thread procedure.
    std::thread([paths = std::move(paths), owner = dropOwner_] {
        try {
            ModuleHelpers::LoadModules(paths, owner);
        } CATCH_LOG();
    }).detach();
    return S_OK;
} catch (...) {
    *effect = DROPEFFECT_NONE;
    RETURN_CAUGHT_EXCEPTION();
}
