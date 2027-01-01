#include "ModuleContentsFolder.h"

#include "EnumIDList.h"
#include "FolderHelpers.h"
#include "FolderViewCallback.h"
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
#include <utility>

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
    case Status::Patched:
        return L"Patched";
    default:
        return {};
    }
}

// Sorting by Status puts problems first, the worst first.
int CompareStatuses(const Entry& entry1, const Entry& entry2) {
    auto rank = [](Status status) {
        switch (status) {
        case Status::Patched:
            return 0;
        case Status::Redirected:
            return 1;
        case Status::ModuleNotLoaded:
            return 2;
        case Status::NotResolvedYet:
            return 3;
        default:
            return 4;
        }
    };
    return CompareValues(rank(entry1.status), rank(entry2.status));
}

std::wstring CountText(DWORD count, const wchar_t* singular, const wchar_t* plural) {
    return std::to_wstring(count) + L" " + (count == 1 ? singular : plural);
}

// Where calls to an import or hooked export go: "0x00007FF8A1B20000 in hook.dll".
std::wstring WhereText(const Entry& entry) {
    if (entry.target.empty()) {
        return AddressText(entry.address) + L", which is in no module";
    }
    return AddressText(entry.address) + L" in " + PathFindFileNameW(entry.target.c_str());
}

// What the usual sections hold, by the names that Microsoft's linker gives them.
constexpr std::pair<const wchar_t*, const wchar_t*> kSectionPurposes[] = {
    { L".text", L"Code." },
    { L".rdata", L"Read-only data: constants, and the import and export tables." },
    { L".data", L"Global variables." },
    { L".pdata", L"How to unwind each function's stack, for exceptions." },
    { L".rsrc", L"Resources: icons, strings, dialogs, and version information." },
    { L".reloc", L"Relocations: the addresses to adjust when the module isn't loaded where its file prefers." },
    { L".tls", L"Thread-local variables." },
    { L".idata", L"Import tables." },
    { L".edata", L"Export tables." },
    { L".didat", L"Where the functions that this module delay-loads go, once resolved." },
    { L".CRT", L"Initializers that the C runtime runs when the module loads." },
};

std::wstring ListInfoTip(List list) {
    switch (list) {
    case List::Exports:
        return L"What this module offers other modules: functions, and sometimes data, by name or ordinal.";
    case List::Imports:
        return L"What this module uses from other modules, and where calls to each go.";
    default:
        return L"The parts this module is made of in memory: its code, data, and resources.";
    }
}

std::wstring ExportInfoTip(const Entry& entry) {
    if (!entry.forwardedTo.empty()) {
        return L"Forwarded to " + entry.forwardedTo + L": this module has no code for it. The loader hands out "
            L"that export, of another module, instead.";
    }
    switch (entry.status) {
    case Status::Redirected:
        return L"Redirected: its export table entry points to " + WhereText(entry) + L", outside this module. "
            L"GetProcAddress, and modules that load from now on, get that address.";
    case Status::Patched:
        if (entry.address == 0) {
            return L"Patched: its first bytes differ from the module's file. Inline hooks, breakpoints set by a "
                L"debugger, and hotpatches do this.";
        }
        return L"Patched: its code starts with a jump to " + WhereText(entry) + L", so calls to it go there "
            L"first. Inline hooks do this.";
    case Status::Ok:
        return L"Not hooked: its export table entry and its first bytes are as in the module's file.";
    default:
        return L"Not checked for hooks: read from the module's file, which says nothing about where calls go.";
    }
}

std::wstring ImportInfoTip(const Entry& entry) {
    const std::wstring function = entry.module + L"!" + NameOf(entry);
    switch (entry.status) {
    case Status::Ok:
        return L"Not hooked: calls go to " + function + L", at " + WhereText(entry) + L".";
    case Status::Redirected:
        return L"Redirected: its import address table entry was changed, so calls go to " + WhereText(entry) +
            L" instead of to " + function + L".";
    case Status::NotResolvedYet:
        return L"Not resolved yet: delay-loaded, and not called yet. The first call goes to code in this module "
            L"that looks up " + function + L".";
    case Status::ModuleNotLoaded:
        return L"Module not loaded: " + entry.module + L" isn't loaded, so there is nothing to check where calls "
            L"go against.";
    default:
        return L"Imported from " + entry.module + L". Not checked for hooks: read from the module's file, which "
            L"says nothing about where calls go.";
    }
}

// Empty if there is nothing to say about the section.
std::wstring SectionInfoTip(const Entry& entry, bool loaded) {
    std::wstring tip;
    const auto purpose = std::ranges::find_if(kSectionPurposes, [&](const auto& known) {
        return entry.name == known.first;
    });
    if (purpose != std::end(kSectionPurposes)) {
        tip = purpose->second;
    }
    if (loaded && (entry.characteristics & IMAGE_SCN_MEM_EXECUTE)) {
        tip += tip.empty() ? L"" : L"\n";
        tip += entry.changes == 0
            ? std::wstring(L"Its code is as in the module's file.")
            : CountText(entry.changes, L"place", L"places") + L" in its code, " +
                CountText(entry.changedBytes, L"byte", L"bytes") + L" in all, differ from the module's file. "
                L"Inline hooks, breakpoints set by a debugger, and hotpatches change code.";
    }
    return tip;
}

// What the pointer resting on an item shows: what its columns mean for it. loaded says whether the module is
// loaded. Empty if there is nothing to say.
std::wstring InfoTipOf(const Entry& entry, bool loaded) {
    switch (entry.kind) {
    case Kind::List:
        return ListInfoTip(entry.list);
    case Kind::Export:
        return ExportInfoTip(entry);
    case Kind::Import:
        return ImportInfoTip(entry);
    default:
        return SectionInfoTip(entry, loaded);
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
            entry.address, entry.status, entry.delayLoaded, entry.changes, entry.changedBytes, entry.name,
            entry.forwardedTo, entry.module, entry.target);
    };
    const auto order = fields(entry1) <=> fields(entry2);
    return order < 0 ? -1 : order > 0 ? 1 : 0;
}

HRESULT MakeOpenMenu(bool enabled, OpenContextMenu::Open open, const wchar_t* help, REFIID riid, void** ppv) {
    auto menu = Microsoft::WRL::Make<OpenContextMenu>(enabled, std::move(open), help);
    RETURN_IF_NULL_ALLOC(menu);
    return menu.CopyTo(riid, ppv);
}

// Where opening an import or export goes: the module that calls to it end up in, and the export there, if they go
// to one.
struct Destination {
    ModuleHelpers::ModuleInfo module;
    std::optional<Entry> exported;
};

// Whether an export is the one that name names: "Function", or "#12" for ordinal 12.
bool IsNamed(const Entry& exported, const std::wstring& name) {
    if (name.starts_with(L'#')) {
        return exported.ordinal == wcstoul(name.c_str() + 1, nullptr, 10);
    }
    return exported.name == name;
}

// The loaded module that a forwarder names, and the name of the export in it: "NTDLL.RtlAllocateHeap" names
// RtlAllocateHeap in ntdll.dll. GetModuleHandleW, which FindLoadedModuleNamed uses, adds the ".dll".
std::optional<std::pair<ModuleHelpers::ModuleInfo, std::wstring>> ForwardedTo(const std::wstring& forwarder) {
    const size_t dot = forwarder.rfind(L'.');
    auto module = dot != std::wstring::npos ? ModuleHelpers::FindLoadedModuleNamed(forwarder.substr(0, dot))
                                            : std::nullopt;
    if (!module) {
        return std::nullopt;
    }
    return std::pair(std::move(*module), forwarder.substr(dot + 1));
}

// The export that name names in module. Like the loader, it follows forwarders to the modules they name, but it
// stops at one whose module isn't loaded: GetProcAddress would load it.
Destination FindExport(ModuleHelpers::ModuleInfo module, std::wstring name) {
    constexpr int kMaxForwards = 8;
    for (int forwards = 0;; ++forwards) {
        std::optional<Entry> exported;
        if (const auto exports = ModuleContents::ReadList(module.path, module.baseAddress, true, List::Exports)) {
            const auto found = std::ranges::find_if(*exports, [&](const Entry& entry) { return IsNamed(entry, name); });
            if (found != exports->end()) {
                exported = *found;
            }
        }
        auto next = exported && forwards < kMaxForwards ? ForwardedTo(exported->forwardedTo) : std::nullopt;
        if (!next) {
            return { std::move(module), std::move(exported) };
        }
        module = std::move(next->first);
        name = std::move(next->second);
    }
}

// The export at address, in the module that address is in, if any. A function can have several names: the export
// named name if there is one, else the first.
std::optional<Destination> FindExportAt(UINT64 address, const std::wstring& name) {
    auto module = ModuleHelpers::FindLoadedModuleAt(address);
    if (!module) {
        return std::nullopt;
    }
    Destination destination = { std::move(*module), std::nullopt };
    const auto base = reinterpret_cast<UINT64>(destination.module.baseAddress);
    if (const auto exports = ModuleContents::ReadList(destination.module.path, destination.module.baseAddress, true,
            List::Exports)) {
        for (const Entry& exported : *exports) {
            if (exported.forwardedTo.empty() && base + exported.rva == address &&
                (!destination.exported || (exported.name == name && destination.exported->name != name))) {
                destination.exported = exported;
            }
        }
    }
    return destination;
}

// Calls to an import go where its import address table entry points, once the import is resolved; until then, to
// what it names.
bool GoesToAddress(const Entry& import) {
    return import.status == Status::Ok || import.status == Status::Redirected;
}

// Imports lead to what they import. Exports lead elsewhere only if they are forwarded, or redirected or patched to
// go somewhere else. Reads the modules on the way.
std::optional<Destination> DestinationOf(const Entry& entry) {
    if (entry.kind == Kind::Import) {
        if (GoesToAddress(entry)) {
            return FindExportAt(entry.address, entry.name);
        }
        auto module = ModuleHelpers::FindLoadedModuleNamed(entry.module);
        return module ? std::optional(FindExport(std::move(*module), NameOf(entry))) : std::nullopt;
    }
    if (!entry.forwardedTo.empty()) {
        auto next = ForwardedTo(entry.forwardedTo);
        return next ? std::optional(FindExport(std::move(next->first), std::move(next->second))) : std::nullopt;
    }
    return entry.address != 0 ? FindExportAt(entry.address, {}) : std::nullopt;
}

// Whether DestinationOf finds somewhere to go. Quick: it reads no modules.
bool CanOpen(const Entry& entry) {
    if (entry.kind == Kind::Import) {
        return GoesToAddress(entry) ? !entry.target.empty()
                                    : ModuleHelpers::FindLoadedModuleNamed(entry.module).has_value();
    }
    if (!entry.forwardedTo.empty()) {
        return ForwardedTo(entry.forwardedTo).has_value();
    }
    return !entry.target.empty();
}

bool SameIds(PCIDLIST_ABSOLUTE a, PCIDLIST_ABSOLUTE b) {
    return ILGetSize(a) == ILGetSize(b) && memcmp(a, b, ILGetSize(a)) == 0;
}

// Opens where entries lead, each place once: the Exports list of a module, or, if they don't lead to an export, the
// module. A single entry's export is selected in the list. modulesFolder holds the modules.
HRESULT OpenDestinations(IUnknown* site, PCIDLIST_ABSOLUTE modulesFolder, const std::vector<Entry>& entries) {
    std::vector<Pidl::UniqueAbsolute> folders;
    Pidl::UniqueChild selected;
    for (const Entry& entry : entries) {
        const auto destination = DestinationOf(entry);
        if (!destination) {
            continue;
        }
        const auto& module = destination->module;
        auto moduleItem = Pidl::Create(module.path, module.baseAddress, module.size, module.loadTime);
        THROW_IF_NULL_ALLOC(moduleItem);
        Pidl::UniqueAbsolute folder(ILCombine(modulesFolder, moduleItem.get()));
        THROW_IF_NULL_ALLOC(folder);
        if (destination->exported) {
            auto list = Pidl::CreateEntry(ModuleContents::ListEntry(List::Exports));
            THROW_IF_NULL_ALLOC(list);
            folder.reset(ILCombine(folder.get(), list.get()));
            THROW_IF_NULL_ALLOC(folder);
            selected = Pidl::CreateEntry(*destination->exported);
            THROW_IF_NULL_ALLOC(selected);
        }
        if (std::ranges::none_of(folders, [&](const auto& opened) { return SameIds(opened.get(), folder.get()); })) {
            folders.push_back(std::move(folder));
        }
    }
    if (entries.size() == 1 && folders.size() == 1 && selected) {
        return OpenFolderAndSelect(site, folders.front().get(), selected.get());
    }
    return OpenFolders(site, folders);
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
    // Another module's export that the loader hands out instead: this module has no code for it.
    { L"Forwarded to", kTextColumn, 32, nullptr, [](const Entry& entry, void*) {
        return entry.forwardedTo;
    }},
    { L"Status", kTextColumn, 16, nullptr, [](const Entry& entry, void*) {
        return StatusText(entry);
    }, CompareStatuses },
    // Only for redirected and patched exports: the module that calls go to instead, or the address, if they go to
    // code that isn't in a module, such as a hook's trampoline.
    { L"Hooked to", kTextColumn, 24, nullptr, [](const Entry& entry, void*) {
        if (!entry.target.empty()) {
            return std::wstring(PathFindFileNameW(entry.target.c_str()));
        }
        return entry.address ? AddressText(entry.address) : std::wstring();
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
    // The module that the address is in. Like exports, redirected imports whose address is in no module show the
    // address.
    { L"Goes to", kTextColumn, 24, nullptr, [](const Entry& entry, void*) {
        if (entry.target.empty() && entry.status == Status::Redirected) {
            return AddressText(entry.address);
        }
        return std::wstring(PathFindFileNameW(entry.target.c_str()));
    }},
    { L"Status", kTextColumn, 16, nullptr, [](const Entry& entry, void*) {
        return StatusText(entry);
    }, CompareStatuses },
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
    // Code that differs from the file, in a loaded module: the places, and how many bytes in all.
    { L"Changed", kTextColumn, 20, nullptr, [](const Entry& entry, void*) {
        if (entry.changes == 0) {
            return std::wstring();
        }
        return CountText(entry.changes, L"place", L"places") + L", " +
            CountText(entry.changedBytes, L"byte", L"bytes");
    }, [](const Entry& entry1, const Entry& entry2) {
        return CompareValues(entry1.changedBytes, entry2.changedBytes);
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

Pidl::UniqueAbsolute ModuleContentsFolder::ModulesFolder() const {
    Pidl::UniqueAbsolute modulesFolder(ILCloneFull(pidl_.get()));
    THROW_IF_NULL_ALLOC(modulesFolder);
    // A list is in a module, which is in the Explorer Modules folder.
    ILRemoveLastID(modulesFolder.get());
    if (list_) {
        ILRemoveLastID(modulesFolder.get());
    }
    return modulesFolder;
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
        // The callback only picks the view mode: Details.
        ComPtr<IShellFolderViewCB> callback;
        RETURN_IF_FAILED(Microsoft::WRL::MakeAndInitialize<FolderViewCallback>(callback.GetAddressOf(), nullptr));
        SFV_CREATE sfv = {};
        sfv.cbSize = sizeof(sfv);
        sfv.pshf = this;
        sfv.psfvcb = callback.Get();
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
    if (cidl == 1 && IsEqualIID(riid, IID_IQueryInfo)) {
        std::wstring tip = InfoTipOf(*EntryOf(apidl[0]), loaded_);
        return tip.empty() ? E_NOINTERFACE : MakeInfoTip(std::move(tip), riid, ppv);
    }
    // The lists have a folder's icon, and open. Imports open the export they go to, which is what double-clicking
    // them does, and so do exports that lead to another one. Other exports and sections have no icon of their own,
    // and no commands.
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
            auto open = [lists = std::move(lists)](IUnknown* site) { return OpenFolders(site, lists); };
            return MakeOpenMenu(true, std::move(open), L"Opens the list.", riid, ppv);
        }
    } else if (list_ != List::Sections && IsEqualIID(riid, IID_IContextMenu)) {
        std::vector<Entry> entries;
        for (UINT i = 0; i < cidl; ++i) {
            entries.push_back(*EntryOf(apidl[i]));
        }
        const bool enabled = std::ranges::any_of(entries, CanOpen);
        if (list_ == List::Exports && !enabled) {
            return E_NOINTERFACE;
        }
        auto open = [modulesFolder = ModulesFolder(), entries = std::move(entries)](IUnknown* site) {
            return OpenDestinations(site, modulesFolder.get(), entries);
        };
        return MakeOpenMenu(enabled, std::move(open), list_ == List::Imports
            ? L"Opens the function that the import goes to, in its module's exports."
            : L"Opens the function that the export forwards to, or that calls to it go to instead.", riid, ppv);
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
