#include "ModuleContentsFolder.h"

#include "EnumIDList.h"
#include "FolderHelpers.h"
#include "Log.h"
#include "ModuleHelpers.h"
#include "OpenContextMenu.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/result_macros.h>
#include <algorithm>
#include <memory>
#include <span>
#include <tuple>

using Microsoft::WRL::ComPtr;
using ModuleContents::Entry;
using ModuleContents::Kind;
using ModuleContents::List;
using ModuleContents::Status;
using namespace FolderHelpers;

namespace {
// A function that has only an ordinal is named by it, as in "#12", the way GetProcAddress and .def files write it.
std::wstring NameOf(const Entry& entry) {
    if ((entry.kind == Kind::Export || entry.kind == Kind::Import) && entry.name.empty()) {
        return L"#" + std::to_wstring(entry.ordinal);
    }
    return entry.name;
}

// An item's parsing name within its folder. A module can import functions of the same name from several modules,
// so an import's parsing name includes the module, the way debuggers write it: "KERNEL32.dll!CreateFileW".
std::wstring ParsingNameOf(const Entry& entry) {
    return entry.kind == Kind::Import ? entry.module + L"!" + NameOf(entry) : NameOf(entry);
}

std::wstring HexText(DWORD value) {
    wchar_t text[16] = {};
    StringCchPrintfW(text, ARRAYSIZE(text), L"0x%08X", value);
    return text;
}

// Where an export or section is in memory, or was, if the module unloaded.
std::wstring AddressOf(const Entry& entry, void* baseAddress) {
    return AddressText(reinterpret_cast<uintptr_t>(baseAddress) + entry.rva);
}

// What the module's code may do with a section's memory.
std::wstring AccessText(DWORD characteristics) {
    std::wstring text;
    auto add = [&](DWORD flag, const wchar_t* name) {
        if (characteristics & flag) {
            text += text.empty() ? name : std::wstring(L", ") + name;
        }
    };
    add(IMAGE_SCN_MEM_READ, L"Read");
    add(IMAGE_SCN_MEM_WRITE, L"Write");
    add(IMAGE_SCN_MEM_EXECUTE, L"Execute");
    return text;
}

// Empty when there is nothing to report: the item goes where it should, or wasn't checked.
std::wstring StatusText(const Entry& entry) {
    switch (entry.status) {
    case Status::NotResolvedYet:
        return L"Not resolved yet";
    case Status::ModuleNotLoaded:
        return L"Module not loaded";
    case Status::Redirected:
        return L"Redirected";
    default:
        return {};
    }
}

int CompareRvas(const Entry& entry1, const Entry& entry2) {
    return CompareValues(entry1.rva, entry2.rva);
}

int CompareNames(const Entry& entry1, const Entry& entry2) {
    return StrCmpLogicalW(NameOf(entry1).c_str(), NameOf(entry2).c_str());
}

// Imports by the module they import from, then by name.
int CompareImportedFrom(const Entry& entry1, const Entry& entry2) {
    const int result = CompareStringOrdinal(entry1.module.c_str(), -1, entry2.module.c_str(), -1, TRUE) - CSTR_EQUAL;
    return result != 0 ? result : CompareNames(entry1, entry2);
}

// Identity of an item within its folder.
int CompareIdentities(const Entry& entry1, const Entry& entry2) {
    switch (entry1.kind) {
    case Kind::List:
        return CompareValues(entry1.list, entry2.list);
    case Kind::Export:
        // Unique within a module; names aren't, since an export can have none.
        return CompareValues(entry1.ordinal, entry2.ordinal);
    case Kind::Import:
        // Each import has its own import address table entry.
        return CompareRvas(entry1, entry2);
    default:
        // Section names needn't be unique, and empty sections can share an address.
        if (const int result = CompareRvas(entry1, entry2); result != 0) {
            return result;
        }
        return CompareStringOrdinal(entry1.name.c_str(), -1, entry2.name.c_str(), -1, FALSE) - CSTR_EQUAL;
    }
}

int CompareAllFields(const Entry& entry1, const Entry& entry2) {
    auto fields = [](const Entry& entry) {
        return std::tie(entry.kind, entry.list, entry.ordinal, entry.rva, entry.size, entry.characteristics,
            entry.address, entry.status, entry.delayLoaded, entry.name, entry.forwardedTo, entry.module, entry.target);
    };
    const auto order = fields(entry1) <=> fields(entry2);
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

HRESULT MakeOpenMenu(std::vector<Pidl::UniqueAbsolute> folders, const wchar_t* help, REFIID riid, void** ppv) {
    auto menu = Microsoft::WRL::Make<OpenContextMenu>(std::move(folders), help);
    RETURN_IF_NULL_ALLOC(menu);
    return menu.CopyTo(riid, ppv);
}

// The loaded module that an import opens: the one calls to it go to, or, if it isn't resolved, the one it imports
// from. nullopt if there is none.
std::optional<ModuleHelpers::ModuleInfo> ModuleOpenedBy(const Entry& import) {
    if (import.status == Status::Ok || import.status == Status::Redirected) {
        return import.target.empty() ? std::nullopt : ModuleHelpers::FindLoadedModule(import.target);
    }
    return ModuleHelpers::FindLoadedModuleNamed(import.module);
}

struct ColumnDef {
    const wchar_t* title;
    SHCOLSTATEF state;
    // Default width, in average characters.
    int width;
    // Standard property the column shows, or nullptr if there is none.
    const PROPERTYKEY* key;
    // baseAddress is where the module is or was loaded.
    std::wstring (*getText)(const Entry& entry, void* baseAddress);
    // Sort order; nullptr sorts by getText.
    int (*compare)(const Entry& entry1, const Entry& entry2);
};

std::wstring NameText(const Entry& entry, void*) {
    return NameOf(entry);
}

constexpr ColumnDef kListColumns[] = {
    { L"Name", kTextColumn, 24, &PKEY_ItemNameDisplay, NameText },
};

constexpr ColumnDef kExportColumns[] = {
    { L"Name", kTextColumn, 40, &PKEY_ItemNameDisplay, NameText },
    { L"Ordinal", kTextColumn, 8, nullptr, [](const Entry& entry, void*) {
        return std::to_wstring(entry.ordinal);
    }, [](const Entry& entry1, const Entry& entry2) {
        return CompareValues(entry1.ordinal, entry2.ordinal);
    }},
    // Forwarded exports have no address of their own: the loader resolves them to the export they forward to.
    { L"Address", kTextColumn, 18, nullptr, [](const Entry& entry, void* baseAddress) {
        return entry.forwardedTo.empty() ? AddressOf(entry, baseAddress) : std::wstring();
    }, CompareRvas },
    { L"Forwarded to", kTextColumn, 32, nullptr, [](const Entry& entry, void*) {
        return entry.forwardedTo;
    }},
    { L"Status", kTextColumn, 16, nullptr, [](const Entry& entry, void*) {
        return StatusText(entry);
    }},
    { L"RVA", kOptionalTextColumn, 10, nullptr, [](const Entry& entry, void*) {
        return entry.forwardedTo.empty() ? HexText(entry.rva) : std::wstring();
    }, CompareRvas },
};

// Imports read from a module's file only have names; where they go is known only in memory.
constexpr ColumnDef kImportColumns[] = {
    { L"Name", kTextColumn, 32, &PKEY_ItemNameDisplay, NameText },
    // Sorting by module keeps each module's imports together.
    { L"From", kTextColumn, 24, nullptr, [](const Entry& entry, void*) {
        return entry.module;
    }, CompareImportedFrom },
    { L"Delay-loaded", kTextColumn, 12, nullptr, [](const Entry& entry, void*) {
        return std::wstring(entry.delayLoaded ? L"Yes" : L"");
    }},
    { L"Address", kTextColumn, 18, nullptr, [](const Entry& entry, void*) {
        return entry.address ? AddressText(entry.address) : std::wstring();
    }, [](const Entry& entry1, const Entry& entry2) {
        return CompareValues(entry1.address, entry2.address);
    }},
    { L"Goes to", kTextColumn, 24, nullptr, [](const Entry& entry, void*) {
        return std::wstring(PathFindFileNameW(entry.target.c_str()));
    }},
    { L"Status", kTextColumn, 16, nullptr, [](const Entry& entry, void*) {
        return StatusText(entry);
    }},
    // Where the module keeps the address of the function: its import address table entry.
    { L"Slot RVA", kOptionalTextColumn, 10, nullptr, [](const Entry& entry, void*) {
        return HexText(entry.rva);
    }, CompareRvas },
};

constexpr ColumnDef kSectionColumns[] = {
    { L"Name", kTextColumn, 12, &PKEY_ItemNameDisplay, NameText },
    { L"Address", kTextColumn, 18, nullptr, AddressOf, CompareRvas },
    { L"Size", kTextColumn, 16, nullptr, [](const Entry& entry, void*) {
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%X (%u)", entry.size, entry.size);
        return std::wstring(text);
    }, [](const Entry& entry1, const Entry& entry2) {
        return CompareValues(entry1.size, entry2.size);
    }},
    { L"Access", kTextColumn, 20, nullptr, [](const Entry& entry, void*) {
        return AccessText(entry.characteristics);
    }},
    { L"RVA", kOptionalTextColumn, 10, nullptr, [](const Entry& entry, void*) {
        return HexText(entry.rva);
    }, CompareRvas },
    { L"Characteristics", kOptionalTextColumn, 12, nullptr, [](const Entry& entry, void*) {
        return HexText(entry.characteristics);
    }},
};

constexpr UINT kColumnName = 0;
// Sections are listed in the order they are in memory.
constexpr UINT kColumnSectionAddress = 1;
constexpr UINT kColumnImportFrom = 1;

// The columns of the folder that shows list, or of the module's own folder for nullopt.
std::span<const ColumnDef> ColumnsOf(std::optional<List> list) {
    if (!list) {
        return kListColumns;
    }
    switch (*list) {
    case List::Exports:
        return kExportColumns;
    case List::Imports:
        return kImportColumns;
    default:
        return kSectionColumns;
    }
}

// The kind of the items in the folder that shows list, or in the module's own folder for nullopt.
Kind ItemKindOf(std::optional<List> list) {
    if (!list) {
        return Kind::List;
    }
    switch (*list) {
    case List::Exports:
        return Kind::Export;
    case List::Imports:
        return Kind::Import;
    default:
        return Kind::Section;
    }
}
} // namespace

HRESULT ModuleContentsFolder::RuntimeClassInitialize(PCIDLIST_ABSOLUTE pidl, std::wstring parsingName,
    std::wstring modulePath, void* baseAddress, bool loaded, std::optional<List> list) {
    pidl_.reset(ILCloneFull(pidl));
    RETURN_IF_NULL_ALLOC(pidl_);
    parsingName_ = std::move(parsingName);
    modulePath_ = std::move(modulePath);
    baseAddress_ = baseAddress;
    loaded_ = loaded;
    list_ = list;
    return S_OK;
}

std::optional<Entry> ModuleContentsFolder::EntryOf(PCUIDLIST_RELATIVE pidl) const {
    auto entry = Pidl::GetEntry(pidl);
    if (!entry || entry->kind != ItemKindOf(list_)) {
        return std::nullopt;
    }
    return entry;
}

bool ModuleContentsFolder::AreItems(UINT cidl, PCUITEMID_CHILD_ARRAY apidl) const {
    return apidl && std::all_of(apidl, apidl + cidl, [this](PCUITEMID_CHILD pidl) { return EntryOf(pidl).has_value(); });
}

std::optional<std::vector<Entry>> ModuleContentsFolder::ReadEntries() const {
    if (!list_) {
        std::vector<Entry> lists;
        for (List list : ModuleContents::kLists) {
            lists.push_back(ModuleContents::ListEntry(list));
        }
        return lists;
    }
    return ModuleContents::ReadList(modulePath_, baseAddress_, loaded_, *list_);
}

std::vector<Pidl::UniqueAbsolute> ModuleContentsFolder::ImportedModules(UINT cidl,
    PCUITEMID_CHILD_ARRAY apidl) const {
    // This folder is a list in a module in the Explorer Modules folder, which holds the modules.
    Pidl::UniqueAbsolute modulesFolder(ILCloneFull(pidl_.get()));
    THROW_IF_NULL_ALLOC(modulesFolder);
    ILRemoveLastID(modulesFolder.get());
    ILRemoveLastID(modulesFolder.get());

    std::vector<void*> opened;
    std::vector<Pidl::UniqueAbsolute> modules;
    for (UINT i = 0; i < cidl; ++i) {
        const auto module = ModuleOpenedBy(*EntryOf(apidl[i]));
        if (!module || std::ranges::find(opened, module->baseAddress) != opened.end()) {
            continue;
        }
        auto item = Pidl::Create(module->path, module->baseAddress, module->size, module->loadTime);
        THROW_IF_NULL_ALLOC(item);
        modules.emplace_back(ILCombine(modulesFolder.get(), item.get()));
        THROW_IF_NULL_ALLOC(modules.back());
        opened.push_back(module->baseAddress);
    }
    return modules;
}

IFACEMETHODIMP ModuleContentsFolder::GetClassID(CLSID* classId) {
    if (!classId) {
        return E_POINTER;
    }
    *classId = __uuidof(ModuleContentsFolder);
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::Initialize(PCIDLIST_ABSOLUTE pidl) {
    if (!pidl) {
        return E_INVALIDARG;
    }
    Pidl::UniqueAbsolute copy(ILCloneFull(pidl));
    RETURN_IF_NULL_ALLOC(copy);
    pidl_ = std::move(copy);
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::GetCurFolder(PIDLIST_ABSOLUTE* pidl) {
    if (!pidl) {
        return E_POINTER;
    }
    *pidl = ILCloneFull(pidl_.get());
    RETURN_IF_NULL_ALLOC(*pidl);
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::ParseDisplayName(HWND hwnd, IBindCtx* bindCtx, LPWSTR displayName,
    ULONG* eaten, PIDLIST_RELATIVE* pidl, ULONG* attributes) try {
    if (!displayName || !pidl) {
        return E_INVALIDARG;
    }
    *pidl = nullptr;

    // Accepts an item's parsing name, which may go on with a backslash and a name inside the item:
    // "Exports\CreateFileW".
    const std::wstring_view displayNameView(displayName);
    const size_t separator = displayNameView.find(L'\\');
    const std::wstring name(displayNameView.substr(0, separator));
    const auto entries = ReadEntries();
    if (!entries) {
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    // Like file names, names match ignoring case, but an exact match comes first: exports can differ only in case.
    // Section names needn't be unique; this finds the first.
    auto find = [&](BOOL ignoreCase) {
        return std::ranges::find_if(*entries, [&](const Entry& entry) {
            return CompareStringOrdinal(ParsingNameOf(entry).c_str(), -1, name.c_str(), -1, ignoreCase) == CSTR_EQUAL;
        });
    };
    auto found = find(FALSE);
    if (found == entries->end()) {
        found = find(TRUE);
    }
    if (found == entries->end()) {
        Log::Write(Log::Level::Info, L"ParseDisplayName: nothing named %s in %s", name.c_str(), parsingName_.c_str());
        return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    auto item = Pidl::CreateEntry(*found);
    RETURN_IF_NULL_ALLOC(item);

    if (separator != std::wstring_view::npos) {
        // Only the lists have something inside them.
        if (found->kind != Kind::List) {
            return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
        }
        RETURN_IF_FAILED_EXPECTED(ParseInside(this, item.get(), std::wstring(displayNameView.substr(separator + 1)),
            hwnd, bindCtx, pidl, attributes));
    } else {
        if (attributes) {
            PCUITEMID_CHILD child = item.get();
            RETURN_IF_FAILED(GetAttributesOf(1, &child, attributes));
        }
        *pidl = item.release();
    }
    if (eaten) {
        *eaten = static_cast<ULONG>(displayNameView.size());
    }
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::EnumObjects(HWND, SHCONTF flags, IEnumIDList** enumIdList) try {
    if (!enumIdList) {
        return E_POINTER;
    }
    *enumIdList = nullptr;
    // The module's own folder holds only folders, the lists, and the lists hold no folders. Folder-only
    // enumerations, like the navigation pane's, get nothing from a list, without it reading the module's file.
    if (!(flags & (list_ ? SHCONTF_NONFOLDERS : SHCONTF_FOLDERS))) {
        return S_FALSE;
    }
    const auto entries = ReadEntries();
    if (!entries) {
        return S_FALSE;
    }
    EnumIDList::Items items;
    items.reserve(entries->size());
    for (const auto& entry : *entries) {
        if (auto item = Pidl::CreateEntry(entry)) {
            items.push_back(std::move(item));
        }
    }
    if (items.empty()) {
        return S_FALSE;
    }
    auto enumerator = Microsoft::WRL::Make<EnumIDList>(std::make_shared<const EnumIDList::Items>(std::move(items)));
    RETURN_IF_NULL_ALLOC(enumerator);
    return enumerator.CopyTo(enumIdList);
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::BindToObject(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid,
    void** ppv) try {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    const auto entry = EntryOf(pidl);
    if (!entry) {
        return E_INVALIDARG;
    }
    // Only the lists have something inside them.
    if (entry->kind != Kind::List) {
        return E_NOINTERFACE;
    }
    Pidl::UniqueChild item(ILCloneFirst(pidl));
    RETURN_IF_NULL_ALLOC(item);
    Pidl::UniqueAbsolute listPidl(ILCombine(pidl_.get(), item.get()));
    RETURN_IF_NULL_ALLOC(listPidl);
    ComPtr<IShellFolder> list;
    RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<ModuleContentsFolder>(&list, listPidl.get(),
        parsingName_ + L"\\" + ParsingNameOf(*entry), modulePath_, baseAddress_, loaded_, entry->list));
    PCUIDLIST_RELATIVE rest = ILNext(pidl);
    return ILIsEmpty(rest) ? list.CopyTo(riid, ppv) : list->BindToObject(rest, bindCtx, riid, ppv);
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::BindToStorage(PCUIDLIST_RELATIVE, IBindCtx*, REFIID, void** ppv) {
    if (ppv) {
        *ppv = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleContentsFolder::CompareIDs(LPARAM lParam, PCUIDLIST_RELATIVE pidl1,
    PCUIDLIST_RELATIVE pidl2) try {
    if (!pidl1 || !pidl2) {
        return E_INVALIDARG;
    }
    const auto entry1 = EntryOf(pidl1);
    const auto entry2 = EntryOf(pidl2);
    if (!entry1 || !entry2) {
        return CompareUnknown(entry1.has_value(), entry2.has_value(), pidl1, pidl2);
    }

    int result = 0;
    if (lParam & SHCIDS_ALLFIELDS) {
        result = CompareAllFields(*entry1, *entry2);
    } else if (lParam & SHCIDS_CANONICALONLY) {
        result = CompareIdentities(*entry1, *entry2);
    } else {
        const auto columns = ColumnsOf(list_);
        const UINT column = static_cast<UINT>(lParam & SHCIDS_COLUMNMASK);
        if (column >= columns.size()) {
            return E_INVALIDARG;
        }
        const ColumnDef& def = columns[column];
        result = def.compare ? def.compare(*entry1, *entry2)
                             : StrCmpLogicalW(def.getText(*entry1, baseAddress_).c_str(),
                                   def.getText(*entry2, baseAddress_).c_str());
        if (result == 0) {
            result = CompareIdentities(*entry1, *entry2);
        }
    }
    return result != 0 ? CompareResult(result) : CompareRest(this, lParam, pidl1, pidl2);
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::CreateViewObject(HWND, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IShellView)) {
        SFV_CREATE sfv = {};
        sfv.cbSize = sizeof(sfv);
        sfv.pshf = this;
        return SHCreateShellFolderView(&sfv, reinterpret_cast<IShellView**>(ppv));
    }
    return E_NOINTERFACE;
}

IFACEMETHODIMP ModuleContentsFolder::GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) {
    if (!rgfInOut) {
        return E_POINTER;
    }
    SFGAOF attributes = 0;
    if (cidl == 0 || !apidl) {
        // The folder itself. Only the module's own folder has subfolders: the lists.
        attributes = SFGAO_FOLDER | (list_ ? 0 : SFGAO_HASSUBFOLDER);
    } else {
        if (!AreItems(cidl, apidl)) {
            return E_INVALIDARG;
        }
        // The lists are folders. What is in them has nothing inside it.
        attributes = list_ ? 0 : SFGAO_FOLDER;
    }
    *rgfInOut = *rgfInOut ? (*rgfInOut & attributes) : attributes;
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::GetUIObjectOf(HWND, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
    REFIID riid, UINT*, void** ppv) try {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (cidl == 0) {
        return E_NOINTERFACE;
    }
    if (!AreItems(cidl, apidl)) {
        return E_INVALIDARG;
    }
    // The lists have a folder's icon, and open. Imports open the module they go to, which is what double-clicking
    // them does. Exports and sections have no icon of their own, and no commands.
    if (!list_) {
        if (cidl == 1 && IsEqualIID(riid, IID_IExtractIconW)) {
            return SHCreateFileExtractIconW(NameOf(*EntryOf(apidl[0])).c_str(), FILE_ATTRIBUTE_DIRECTORY, riid, ppv);
        }
        if (IsEqualIID(riid, IID_IContextMenu)) {
            std::vector<Pidl::UniqueAbsolute> lists;
            for (UINT i = 0; i < cidl; ++i) {
                lists.emplace_back(ILCombine(pidl_.get(), apidl[i]));
                RETURN_IF_NULL_ALLOC(lists.back());
            }
            return MakeOpenMenu(std::move(lists), L"Opens the list.", riid, ppv);
        }
    } else if (list_ == List::Imports && IsEqualIID(riid, IID_IContextMenu)) {
        return MakeOpenMenu(ImportedModules(cidl, apidl), L"Opens the module that the import goes to.", riid, ppv);
    }
    return E_NOINTERFACE;
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF flags, STRRET* name) try {
    if (!pidl || !name) {
        return E_INVALIDARG;
    }
    const auto entry = EntryOf(pidl);
    if (!entry) {
        return E_INVALIDARG;
    }
    if (!(flags & SHGDN_FORPARSING)) {
        return MakeStrRet(NameOf(*entry).c_str(), name);
    }
    // The parsing name, which ParseDisplayName accepts.
    std::wstring text = ParsingNameOf(*entry);
    if (!(flags & SHGDN_INFOLDER)) {
        text = parsingName_ + L"\\" + text;
    }
    return MakeStrRet(text.c_str(), name);
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::SetNameOf(HWND, PCUITEMID_CHILD, LPCWSTR, SHGDNF, PITEMID_CHILD* newPidl) {
    if (newPidl) {
        *newPidl = nullptr;
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleContentsFolder::GetDefaultSearchGUID(GUID*) {
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleContentsFolder::EnumSearches(IEnumExtraSearch**) {
    return E_NOTIMPL;
}

IFACEMETHODIMP ModuleContentsFolder::GetDefaultColumn(DWORD, ULONG* sort, ULONG* display) {
    if (sort) {
        *sort = list_ == List::Sections ? kColumnSectionAddress
            : list_ == List::Imports ? kColumnImportFrom
            : kColumnName;
    }
    if (display) {
        *display = kColumnName;
    }
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::GetDefaultColumnState(UINT column, SHCOLSTATEF* state) {
    if (!state) {
        return E_POINTER;
    }
    const auto columns = ColumnsOf(list_);
    if (column >= columns.size()) {
        return E_INVALIDARG;
    }
    *state = columns[column].state;
    return S_OK;
}

IFACEMETHODIMP ModuleContentsFolder::GetDetailsEx(PCUITEMID_CHILD pidl, const SHCOLUMNID* key,
    VARIANT* variant) try {
    if (!pidl || !key || !variant) {
        return E_INVALIDARG;
    }
    VariantInit(variant);
    const auto entry = EntryOf(pidl);
    if (!entry) {
        return E_INVALIDARG;
    }
    for (const auto& column : ColumnsOf(list_)) {
        if (column.key && IsEqualPropertyKey(*key, *column.key)) {
            auto text = column.getText(*entry, baseAddress_);
            return text.empty() ? S_OK : InitVariantFromString(text.c_str(), variant);
        }
    }
    return E_INVALIDARG;
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::GetDetailsOf(PCUITEMID_CHILD pidl, UINT column, SHELLDETAILS* details) try {
    if (!details) {
        return E_POINTER;
    }
    const auto columns = ColumnsOf(list_);
    if (column >= columns.size()) {
        return E_INVALIDARG;
    }
    details->fmt = LVCFMT_LEFT;
    details->cxChar = columns[column].width;
    if (!pidl) {
        return MakeStrRet(columns[column].title, &details->str);
    }
    const auto entry = EntryOf(pidl);
    if (!entry) {
        return E_INVALIDARG;
    }
    return MakeStrRet(columns[column].getText(*entry, baseAddress_).c_str(), &details->str);
} CATCH_RETURN();

IFACEMETHODIMP ModuleContentsFolder::MapColumnToSCID(UINT column, SHCOLUMNID* key) {
    if (!key) {
        return E_POINTER;
    }
    const auto columns = ColumnsOf(list_);
    if (column >= columns.size()) {
        return E_INVALIDARG;
    }
    if (!columns[column].key) {
        return E_NOTIMPL;
    }
    *key = *columns[column].key;
    return S_OK;
}
