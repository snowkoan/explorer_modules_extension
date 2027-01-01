#include "ModuleFolder.h"

#include "EnumIDList.h"
#include "FolderHelpers.h"
#include "FolderViewCallback.h"
#include "IidNames.h"
#include "ItemContextMenu.h"
#include "Loader.h"
#include "Log.h"
#include "ModuleContentsFolder.h"
#include "ModuleHelpers.h"
#include "ModuleHistory.h"
#include "ModuleIcon.h"
#include "ModuleThumbnail.h"
#include "Pidl.h"
#include "Registrations.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/win32_helpers.h>
#include <wrl/module.h>
#include <algorithm>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace FolderHelpers;

CoCreatableClass(ModuleFolder);

namespace {
int ComparePaths(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    auto path1 = Pidl::GetPath(pidl1);
    auto path2 = Pidl::GetPath(pidl2);
    return CompareStringOrdinal(path1.c_str(), -1, path2.c_str(), -1, TRUE) - CSTR_EQUAL;
}

// Identity of an item: one load of a module. Paths are unique among loaded modules, but an unloaded module can be
// listed next to a later load of it, usually at the same address.
int CompareLoads(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    int result = ComparePaths(pidl1, pidl2);
    if (result == 0) {
        result = CompareValues(Pidl::GetLoadTime(pidl1), Pidl::GetLoadTime(pidl2));
    }
    if (result == 0) {
        result = CompareValues(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl1)),
            reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl2)));
    }
    return result;
}

const ModuleHelpers::ImageInfo& ImageInfoOf(PCUIDLIST_RELATIVE pidl) {
    return ModuleHelpers::GetImageInfo(Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl));
}

// What is known about the load that an item shows. While the module is loaded, this comes from the loader's record
// of it; after it unloaded, from what ModuleHistory recorded when it did.
struct LoadState {
    Loader::LoadReason reason = Loader::LoadReason::Unknown;
    std::wstring loadedBy;
    // Only while the module is loaded.
    std::optional<Loader::Record> record;
};

LoadState LoadStateOf(PCUIDLIST_RELATIVE pidl) {
    void* baseAddress = Pidl::GetBaseAddress(pidl);
    const UINT64 loadTime = Pidl::GetLoadTime(pidl);
    if (!Pidl::GetUnloadTime(pidl)) {
        // The load time tells whether the module at the address is still this load, not a later one.
        if (auto record = Loader::Read(baseAddress);
            record && ModuleHistory::LoadTimeOf(baseAddress, *record) == loadTime) {
            return { record->reason, ModuleHistory::LoadedBy(baseAddress, *record), record };
        }
    }
    if (auto unloaded = ModuleHistory::FindUnloaded(baseAddress, loadTime)) {
        return { unloaded->reason, std::move(unloaded->loadedBy) };
    }
    return {};
}

std::wstring TimeText(UINT64 time) {
    const FILETIME fileTime = wil::filetime::from_int64(time);
    SYSTEMTIME utc = {};
    SYSTEMTIME local = {};
    wchar_t date[64] = {};
    wchar_t clock[64] = {};
    if (time == 0 || !FileTimeToSystemTime(&fileTime, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local) ||
        !GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &local, nullptr, date, ARRAYSIZE(date), nullptr) ||
        !GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &local, nullptr, clock, ARRAYSIZE(clock))) {
        return {};
    }
    return std::wstring(date) + L" " + clock;
}

std::wstring LoadReasonText(PCUIDLIST_RELATIVE pidl) {
    using enum Loader::LoadReason;
    // The loader records the executable as loaded dynamically.
    if (Pidl::GetBaseAddress(pidl) == GetModuleHandleW(nullptr)) {
        return L"Process executable";
    }
    switch (LoadStateOf(pidl).reason) {
    case StaticImport: return L"Static import";
    case StaticForwarder: return L"Forwarded export";
    case DynamicForwarder: return L"Forwarded export (GetProcAddress)";
    case DelayLoad: return L"Delay load";
    case Dynamic: return L"LoadLibrary";
    case AsImage: return L"Image resource";
    case AsData: return L"Data file";
    case Enclave: return L"Enclave";
    case EnclaveDependency: return L"Enclave import";
    case HotPatch: return L"Hot patch";
    default: return {};
    }
}

// The references FreeLibrary would release, for sorting: none for unloaded modules, the most for pinned ones.
long long ReferenceCountOf(PCUIDLIST_RELATIVE pidl) {
    const auto record = LoadStateOf(pidl).record;
    if (!record) {
        return -1;
    }
    return record->IsPinned() ? LLONG_MAX : record->loadCount;
}

std::wstring SignedByText(PCUIDLIST_RELATIVE pidl) {
    const auto& signature = ModuleHelpers::GetSignature(Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl));
    switch (signature.status) {
    case Signature::Status::Signed: return signature.signer.empty() ? L"Signed" : signature.signer;
    case Signature::Status::NotSigned: return L"Not signed";
    default: return L"Invalid signature";
    }
}

std::wstring JoinText(const std::vector<std::wstring>& parts, const wchar_t* separator) {
    std::wstring text;
    for (const auto& part : parts) {
        text += text.empty() ? part : separator + part;
    }
    return text;
}

std::wstring CountText(size_t count, const wchar_t* singular, const wchar_t* plural) {
    return std::to_wstring(count) + L" " + (count == 1 ? singular : plural);
}

// Why Explorer may load the module: the extension points that name its COM classes, or "COM server" if none does.
std::wstring RegisteredAsText(PCUIDLIST_RELATIVE pidl) {
    const auto found = Registrations::Find(Pidl::GetPath(pidl));
    if (found.extensionPoints.empty()) {
        return found.classes.empty() ? L"" : L"COM server";
    }
    return JoinText(std::vector<std::wstring>(found.extensionPoints.begin(), found.extensionPoints.end()), L", ");
}

std::wstring ComClassesText(PCUIDLIST_RELATIVE pidl) {
    constexpr size_t kShown = 3;
    auto classes = Registrations::Find(Pidl::GetPath(pidl)).classes;
    const size_t more = classes.size() > kShown ? classes.size() - kShown : 0;
    classes.resize(classes.size() - more);
    if (more > 0) {
        classes.push_back(L"and " + std::to_wstring(more) + L" more");
    }
    return JoinText(classes, L"; ");
}

const std::optional<ModuleContents::Protections>& ProtectionsOf(PCUIDLIST_RELATIVE pidl) {
    return ModuleHelpers::GetProtections(Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl));
}

// DEP isn't listed: 64-bit processes always use it.
std::wstring ProtectionsText(PCUIDLIST_RELATIVE pidl) {
    const auto& protections = ProtectionsOf(pidl);
    if (!protections) {
        return {};
    }
    std::vector<std::wstring> parts;
    if (protections->aslr) {
        parts.push_back(protections->is64Bit && !protections->highEntropyAslr ? L"ASLR (low entropy)" : L"ASLR");
    }
    if (protections->cfg) {
        parts.push_back(L"CFG");
    }
    if (protections->cet) {
        parts.push_back(L"CET");
    }
    return parts.empty() ? L"None" : JoinText(parts, L", ");
}

// For sorting, the fewest protections first. Low-entropy ASLR counts for less than the others.
int ProtectionScore(PCUIDLIST_RELATIVE pidl) {
    const auto& protections = ProtectionsOf(pidl);
    if (!protections) {
        return -1;
    }
    const int aslr = !protections->aslr ? 0 : protections->is64Bit && !protections->highEntropyAslr ? 1 : 2;
    return aslr + (protections->cfg ? 2 : 0) + (protections->cet ? 2 : 0);
}

// Only loaded modules are checked.
std::optional<ModuleContents::Hooks> HooksOf(PCUIDLIST_RELATIVE pidl) {
    if (Pidl::GetUnloadTime(pidl) != 0) {
        return std::nullopt;
    }
    return ModuleHelpers::GetHooks({ Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl), Pidl::GetSize(pidl),
        Pidl::GetLoadTime(pidl) });
}

std::wstring HooksText(PCUIDLIST_RELATIVE pidl) {
    const auto hooks = HooksOf(pidl);
    if (!hooks) {
        return {};
    }
    std::vector<std::wstring> parts;
    auto add = [&](size_t count, const wchar_t* singular, const wchar_t* plural) {
        if (count > 0) {
            parts.push_back(CountText(count, singular, plural));
        }
    };
    add(hooks->redirectedImports, L"redirected import", L"redirected imports");
    add(hooks->redirectedExports, L"redirected export", L"redirected exports");
    add(hooks->patchedExports, L"patched export", L"patched exports");
    add(hooks->otherCodeChanges, L"other code change", L"other code changes");
    return JoinText(parts, L", ");
}

// For sorting, the most hooked modules first, like the other columns that report problems: by the number of hooked
// functions (redirected imports and exports, and patched exports), then by other code changes. Modules without
// either come next, and unloaded ones, which aren't checked, last.
int CompareHooks(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    auto counts = [](PCUIDLIST_RELATIVE pidl) {
        const auto hooks = HooksOf(pidl);
        if (!hooks) {
            return std::pair<long long, long long>(-1, -1);
        }
        return std::pair<long long, long long>(
            hooks->redirectedImports + hooks->redirectedExports + hooks->patchedExports, hooks->otherCodeChanges);
    };
    return CompareValues(counts(pidl2), counts(pidl1));
}

struct ColumnDef {
    const wchar_t* title;
    SHCOLSTATEF state;
    // Default width, in average characters.
    int width;
    // Standard property the column shows, or nullptr if there is none. The view reads mapped columns through
    // GetDetailsEx and the others through GetDetailsOf.
    const PROPERTYKEY* key;
    std::wstring (*getText)(PCUIDLIST_RELATIVE pidl);
    // Sort order; nullptr sorts by getText.
    int (*compare)(PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2);
};

constexpr ColumnDef kColumns[] = {
    { L"Name", kTextColumn, 24, &PKEY_ItemNameDisplay, [](PCUIDLIST_RELATIVE pidl) {
        return std::wstring(PathFindFileNameW(Pidl::GetPath(pidl).c_str()));
    }},
    { L"Loaded", kTextColumn, 20, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return TimeText(Pidl::GetLoadTime(pidl));
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(Pidl::GetLoadTime(pidl1), Pidl::GetLoadTime(pidl2));
    }},
    { L"Unloaded", kTextColumn, 20, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return TimeText(Pidl::GetUnloadTime(pidl));
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(Pidl::GetUnloadTime(pidl1), Pidl::GetUnloadTime(pidl2));
    }},
    { L"Load reason", kTextColumn, 16, nullptr, LoadReasonText },
    { L"Loaded by", kTextColumn, 40, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return LoadStateOf(pidl).loadedBy;
    }},
    { L"Registered as", kSlowTextColumn, 24, nullptr, RegisteredAsText },
    { L"Signed by", kSlowTextColumn, 24, nullptr, SignedByText },
    { L"Protections", kSlowTextColumn, 16, nullptr, ProtectionsText,
        [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(ProtectionScore(pidl1), ProtectionScore(pidl2));
    }},
    { L"Hooks", kSlowTextColumn, 24, nullptr, HooksText, CompareHooks },
    { L"References", kTextColumn, 10, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        const long long references = ReferenceCountOf(pidl);
        return references < 0 ? std::wstring() : references == LLONG_MAX ? L"Pinned" : std::to_wstring(references);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(ReferenceCountOf(pidl1), ReferenceCountOf(pidl2));
    }},
    { L"Description", kSlowTextColumn, 32, &PKEY_FileDescription, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).description;
    }},
    { L"Base Address", kTextColumn, 18, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return AddressText(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl)));
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl1)),
            reinterpret_cast<uintptr_t>(Pidl::GetBaseAddress(pidl2)));
    }},
    { L"Path", kTextColumn, 48, &PKEY_ItemPathDisplay, [](PCUIDLIST_RELATIVE pidl) {
        return Pidl::GetPath(pidl);
    }},
    { L"Size", kOptionalTextColumn, 16, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        DWORD size = Pidl::GetSize(pidl);
        wchar_t text[64] = {};
        StringCchPrintfW(text, ARRAYSIZE(text), L"0x%X (%u)", size, size);
        return std::wstring(text);
    }, [](PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
        return CompareValues(Pidl::GetSize(pidl1), Pidl::GetSize(pidl2));
    }},
    { L"Company", kOptionalSlowTextColumn, 24, &PKEY_Company, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).companyName;
    }},
    { L"Version", kOptionalSlowTextColumn, 16, &PKEY_FileVersion, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).fileVersion;
    }},
    { L"Architecture", kOptionalSlowTextColumn, 10, nullptr, [](PCUIDLIST_RELATIVE pidl) {
        return ImageInfoOf(pidl).machineType;
    }},
    { L"COM classes", kOptionalSlowTextColumn, 40, nullptr, ComClassesText },
};
constexpr UINT kColumnCount = ARRAYSIZE(kColumns);
constexpr UINT kColumnName = 0;

// An item's parsing name, the name the shell uses to find it again, is its module's path: paths are unique among
// loaded modules. An unloaded module can be listed next to a later load of the same file, so its parsing name also
// has its load time: "C:\Windows\System32\x.dll|01DC7A2B3C4D5E6F". What is inside a module adds to its parsing
// name (ModuleContentsFolder): "C:\Windows\System32\x.dll\Exports\CreateFileW".
constexpr wchar_t kLoadTimeSeparator = L'|';

std::wstring ParsingNameOf(PCUIDLIST_RELATIVE pidl) {
    std::wstring name = Pidl::GetPath(pidl);
    if (Pidl::GetUnloadTime(pidl)) {
        wchar_t loadTime[24] = {};
        StringCchPrintfW(loadTime, ARRAYSIZE(loadTime), L"%c%016llX", kLoadTimeSeparator, Pidl::GetLoadTime(pidl));
        name += loadTime;
    }
    return name;
}

// The item that a parsing name names, if it is listed.
Pidl::UniqueChild ParseItem(const std::wstring& name) {
    const size_t separator = name.rfind(kLoadTimeSeparator);
    if (separator == std::wstring::npos) {
        auto module = ModuleHelpers::FindLoadedModule(name);
        return module ? Pidl::Create(module->path, module->baseAddress, module->size, module->loadTime) : nullptr;
    }
    const std::wstring path = name.substr(0, separator);
    wchar_t* end = nullptr;
    const UINT64 loadTime = wcstoull(name.c_str() + separator + 1, &end, 16);
    if (*end != L'\0') {
        return nullptr;
    }
    for (const auto& unloaded : ModuleHistory::RecentlyUnloaded()) {
        if (unloaded.loadTime == loadTime &&
            CompareStringOrdinal(unloaded.path.c_str(), -1, path.c_str(), -1, TRUE) == CSTR_EQUAL) {
            return Pidl::Create(unloaded.path, unloaded.baseAddress, unloaded.size, unloaded.loadTime,
                unloaded.unloadTime);
        }
    }
    return nullptr;
}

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

ModuleFolder::ModuleFolder() {
    ModuleHistory::Start();
}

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

IFACEMETHODIMP ModuleFolder::ParseDisplayName(HWND hwnd, IBindCtx* bindCtx, LPWSTR displayName, ULONG* eaten,
    PIDLIST_RELATIVE* pidl, ULONG* attributes) try {
    if (!displayName || !pidl) {
        return E_INVALIDARG;
    }
    *pidl = nullptr;

    // Accepts the parsing names produced by GetDisplayNameOf, of loaded and recently unloaded modules, and of what is
    // inside them: "C:\Windows\System32\x.dll\Exports\CreateFileW". A module's path has backslashes of its own, so
    // the module's part of the name is the longest that names a module.
    const std::wstring name(displayName);
    size_t moduleEnd = name.size();
    Pidl::UniqueChild item = ParseItem(name);
    while (!item) {
        moduleEnd = moduleEnd > 0 ? name.rfind(L'\\', moduleEnd - 1) : std::wstring::npos;
        if (moduleEnd == std::wstring::npos) {
            Log::Write(Log::Level::Info, L"ParseDisplayName: no module named %s", displayName);
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        }
        item = ParseItem(name.substr(0, moduleEnd));
    }

    if (moduleEnd < name.size()) {
        RETURN_IF_FAILED_EXPECTED(ParseInside(this, item.get(), name.substr(moduleEnd + 1), hwnd, bindCtx, pidl,
            attributes));
    } else {
        if (attributes) {
            PCUITEMID_CHILD child = item.get();
            RETURN_IF_FAILED(GetAttributesOf(1, &child, attributes));
        }
        *pidl = item.release();
    }
    if (eaten) {
        *eaten = static_cast<ULONG>(name.size());
    }
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::EnumObjects(HWND, SHCONTF flags, IEnumIDList** enumIdList) try {
    if (!enumIdList) {
        return E_POINTER;
    }
    *enumIdList = nullptr;
    // All items are folders, which open to what their files contain.
    if (!(flags & SHCONTF_FOLDERS)) {
        return S_FALSE;
    }
    // Listing the folder again, as refreshing it does, checks again what can change while modules stay loaded.
    Registrations::Refresh();
    ModuleHelpers::ForgetHooks();

    // The loaded modules, then the ghosts of recently unloaded ones.
    EnumIDList::Items items;
    std::set<std::pair<void*, UINT64>> loads;
    for (const auto& module : ModuleHelpers::GetLoadedModules()) {
        if (auto item = Pidl::Create(module.path, module.baseAddress, module.size, module.loadTime)) {
            items.push_back(std::move(item));
            loads.emplace(module.baseAddress, module.loadTime);
        }
    }
    for (const auto& unloaded : ModuleHistory::RecentlyUnloaded()) {
        // A module that unloaded after the list above was taken is in both lists. List it once; the view hears
        // about the unload and updates it.
        if (loads.contains({ unloaded.baseAddress, unloaded.loadTime })) {
            continue;
        }
        if (auto item = Pidl::Create(unloaded.path, unloaded.baseAddress, unloaded.size, unloaded.loadTime,
            unloaded.unloadTime)) {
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

IFACEMETHODIMP ModuleFolder::BindToObject(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid, void** ppv) try {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (!Pidl::IsModule(pidl)) {
        return E_INVALIDARG;
    }
    if (!rootPidl_) {
        Log::Write(Log::Level::Warn, L"BindToObject called without root PIDL");
        return E_UNEXPECTED;
    }
    // A module opens to the lists of what it contains. pidl can go on into them.
    Pidl::UniqueChild item(ILCloneFirst(pidl));
    RETURN_IF_NULL_ALLOC(item);
    Pidl::UniqueAbsolute modulePidl(ILCombine(rootPidl_.get(), item.get()));
    RETURN_IF_NULL_ALLOC(modulePidl);
    ComPtr<IShellFolder> module;
    RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<ModuleContentsFolder>(&module, modulePidl.get(),
        FullParsingNameOf(item.get()), Pidl::GetPath(pidl), Pidl::GetBaseAddress(pidl),
        Pidl::GetUnloadTime(pidl) == 0, std::nullopt));
    PCUIDLIST_RELATIVE rest = ILNext(pidl);
    return ILIsEmpty(rest) ? module.CopyTo(riid, ppv) : module->BindToObject(rest, bindCtx, riid, ppv);
} CATCH_RETURN();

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

    const bool ours1 = Pidl::IsModule(pidl1);
    const bool ours2 = Pidl::IsModule(pidl2);
    if (!ours1 || !ours2) {
        return CompareUnknown(ours1, ours2, pidl1, pidl2);
    }

    // lParam says how to compare: SHCIDS_CANONICALONLY asks whether the IDs are the same item, SHCIDS_ALLFIELDS
    // whether they are identical, and otherwise its low word is the column to sort by.
    int result = 0;
    if (lParam & SHCIDS_ALLFIELDS) {
        // A load and the same load after it unloaded are the same item, but not identical: the view redraws it.
        result = CompareLoads(pidl1, pidl2);
        if (result == 0) {
            result = CompareValues(Pidl::GetUnloadTime(pidl1), Pidl::GetUnloadTime(pidl2));
        }
        if (result == 0) {
            result = CompareValues(Pidl::GetSize(pidl1), Pidl::GetSize(pidl2));
        }
    } else if (lParam & SHCIDS_CANONICALONLY) {
        result = CompareLoads(pidl1, pidl2);
    } else {
        const UINT column = static_cast<UINT>(lParam & SHCIDS_COLUMNMASK);
        if (column >= kColumnCount) {
            return E_INVALIDARG;
        }
        const ColumnDef& def = kColumns[column];
        result = def.compare ? def.compare(pidl1, pidl2)
                             : StrCmpLogicalW(def.getText(pidl1).c_str(), def.getText(pidl2).c_str());
        if (result == 0) {
            result = CompareLoads(pidl1, pidl2);
        }
    }
    // The same module: compare what the IDs go on to inside it, such as its lists.
    return result != 0 ? CompareResult(result) : CompareRest(this, lParam, pidl1, pidl2);
} CATCH_RETURN();

IFACEMETHODIMP ModuleFolder::CreateViewObject(HWND owner, REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IShellView)) {
        Log::Write(Log::Level::Info, L"CreateViewObject called");
        // Without a folder PIDL there is nothing to send change notifications for; the callback then only picks
        // the view mode.
        ComPtr<IShellFolderViewCB> callback;
        RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<FolderViewCallback>(callback.GetAddressOf(),
            rootPidl_.get()));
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
    SFGAOF attributes = folder ? kFolderAttributes : kItemAttributes;
    // Unloaded modules show dimmed, like hidden files.
    if (!folder && std::all_of(apidl, apidl + cidl,
        [](PCUITEMID_CHILD pidl) { return Pidl::IsModule(pidl) && Pidl::GetUnloadTime(pidl) != 0; })) {
        attributes |= SFGAO_GHOSTED;
    }
    // Callers pass in the attributes they want to know about; some pass 0 for all of them.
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
        if (!Pidl::IsModule(apidl[0])) {
            return E_INVALIDARG;
        }
        ComPtr<IExtractIconW> icon;
        RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<ModuleIcon>(&icon, Pidl::GetPath(apidl[0]),
            Pidl::GetBaseAddress(apidl[0])));
        return icon.CopyTo(riid, ppv);
    }
    if (cidl == 1 && (IsEqualIID(riid, IID_IThumbnailProvider) || IsEqualIID(riid, IID_IExtractImage))) {
        if (!Pidl::IsModule(apidl[0])) {
            return E_INVALIDARG;
        }
        ComPtr<IThumbnailProvider> thumbnail;
        RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<ModuleThumbnail>(&thumbnail, Pidl::GetPath(apidl[0]),
            Pidl::GetBaseAddress(apidl[0]), Pidl::GetUnloadTime(apidl[0]) == 0));
        return thumbnail.CopyTo(riid, ppv);
    }
    if (cidl == 0) {
        return E_NOINTERFACE;
    }

    std::vector<ModuleHelpers::ModuleInfo> items;
    items.reserve(cidl);
    for (UINT i = 0; i < cidl; ++i) {
        if (!Pidl::IsModule(apidl[i])) {
            Log::Write(Log::Level::Warn, L"GetUIObjectOf: PIDL %u is not ours", i);
            return E_INVALIDARG;
        }
        // Unloaded items need no flag here: ModuleHelpers::CheckUnload finds that their load is gone.
        items.push_back({ Pidl::GetPath(apidl[i]), Pidl::GetBaseAddress(apidl[i]), Pidl::GetSize(apidl[i]),
            Pidl::GetLoadTime(apidl[i]) });
    }
    // Dragging items out, or copying them, hands out the module files.
    if (IsEqualIID(riid, IID_IDataObject)) {
        std::vector<std::wstring> paths;
        for (const auto& item : items) {
            paths.push_back(item.path);
        }
        return ModuleHelpers::CreateFileDataObject(paths, riid, ppv);
    }
    if (IsEqualIID(riid, IID_IContextMenu)) {
        // Open browses to the items, so it needs to know where they are.
        std::vector<Pidl::UniqueAbsolute> itemPidls;
        if (rootPidl_) {
            for (UINT i = 0; i < cidl; ++i) {
                itemPidls.emplace_back(ILCombine(rootPidl_.get(), apidl[i]));
                RETURN_IF_NULL_ALLOC(itemPidls.back());
            }
        }
        auto menu = Microsoft::WRL::Make<ItemContextMenu>(std::move(items), std::move(itemPidls));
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
    if (!Pidl::IsModule(pidl)) {
        return E_INVALIDARG;
    }
    if (!(flags & SHGDN_FORPARSING)) {
        return MakeStrRet(PathFindFileNameW(Pidl::GetPath(pidl).c_str()), name);
    }
    // Parsing names must be unique, and file names are not (Explorer loads both the System32 and the
    // WinSxS comctl32.dll), so parse by full module path. ParseDisplayName accepts the same string.
    const auto parsingName = (flags & SHGDN_INFOLDER) ? ParsingNameOf(pidl) : FullParsingNameOf(pidl);
    return MakeStrRet(parsingName.c_str(), name);
} CATCH_RETURN();

std::wstring ModuleFolder::FullParsingNameOf(PCUITEMID_CHILD pidl) const {
    if (!rootPidl_) {
        return ParsingNameOf(pidl);
    }
    wil::unique_cotaskmem_string folderName;
    THROW_IF_FAILED(SHGetNameFromIDList(rootPidl_.get(), SIGDN_DESKTOPABSOLUTEPARSING, folderName.put()));
    return std::wstring(folderName.get()) + L"\\" + ParsingNameOf(pidl);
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

IFACEMETHODIMP ModuleFolder::GetDetailsEx(PCUITEMID_CHILD pidl, const SHCOLUMNID* key, VARIANT* variant) try {
    if (!pidl || !key || !variant) {
        return E_INVALIDARG;
    }
    VariantInit(variant);
    if (!Pidl::IsModule(pidl)) {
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
    if (column >= kColumnCount) {
        return E_INVALIDARG;
    }
    details->fmt = LVCFMT_LEFT;
    details->cxChar = kColumns[column].width;

    // Header request
    if (!pidl) {
        return MakeStrRet(kColumns[column].title, &details->str);
    }

    // Item request
    if (!Pidl::IsModule(pidl)) {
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
