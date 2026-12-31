#include "ItemContextMenu.h"
#include "FolderHelpers.h"
#include "Log.h"
#include "Pidl.h"

#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/win32_helpers.h>
#include <algorithm>
#include <map>

using Microsoft::WRL::ComPtr;
using ModuleHelpers::UnloadStatus;

namespace {
enum Command : UINT {
    kCmdOpen,
    kCmdOpenLocation,
    kCmdCopy,
    kCmdCopyPath,
    kCmdUnload,
    kCmdProperties,
    kCmdCount
};

struct CommandDef {
    const char* verbA;
    const wchar_t* verbW;
    const wchar_t* text;
    const wchar_t* help;
};

// Indexed by Command. The view runs "copy" for Ctrl+C.
constexpr CommandDef kCommands[kCmdCount] = {
    { "open", L"open", L"&Open", L"Opens the module, to show its exports, imports, and sections." },
    { "openlocation", L"openlocation", L"Open file &location", L"Opens the folder that contains the module and selects it." },
    { "copy", L"copy", L"&Copy", L"Copies the module file, to paste it somewhere else." },
    { "copypath", L"copypath", L"Copy &path", L"Copies the full path of the module to the clipboard." },
    { "unload", L"unload", L"&Unload", L"Tries to unload the module from this process, even if it is still in use. Pinned modules stay loaded." },
    { "properties", L"properties", L"P&roperties", L"Shows the file properties of the module." },
};

// Runs on double-click and Enter.
constexpr UINT kDefaultCommand = kCmdOpen;

constexpr wchar_t kMessageTitle[] = L"Explorer Modules";

UINT FindVerb(const wchar_t* verb) {
    for (UINT cmd = 0; cmd < kCmdCount; ++cmd) {
        if (lstrcmpiW(verb, kCommands[cmd].verbW) == 0) {
            return cmd;
        }
    }
    return kCmdCount;
}

UINT FindVerb(const char* verb) {
    for (UINT cmd = 0; cmd < kCmdCount; ++cmd) {
        if (lstrcmpiA(verb, kCommands[cmd].verbA) == 0) {
            return cmd;
        }
    }
    return kCmdCount;
}

// Menu offsets and verbs both identify a command. Callers that set CMIC_MASK_UNICODE pass verbs in lpVerbW.
UINT CommandFromInvokeInfo(const CMINVOKECOMMANDINFO* info) {
    auto infoEx = (info->cbSize >= sizeof(CMINVOKECOMMANDINFOEX) && (info->fMask & CMIC_MASK_UNICODE))
        ? reinterpret_cast<const CMINVOKECOMMANDINFOEX*>(info) : nullptr;
    if (infoEx && !IS_INTRESOURCE(infoEx->lpVerbW)) {
        return FindVerb(infoEx->lpVerbW);
    }
    if (!IS_INTRESOURCE(info->lpVerb)) {
        return FindVerb(info->lpVerb);
    }
    return LOWORD(info->lpVerb);
}

struct PathLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    }
};

std::wstring FileNameOf(const std::wstring& path) {
    return PathFindFileNameW(path.c_str());
}

// Up to kMaxLines lines.
std::wstring LineList(const std::vector<std::wstring>& lines) {
    constexpr size_t kMaxLines = 10;
    std::wstring list;
    for (size_t i = 0; i < lines.size() && i < kMaxLines; ++i) {
        list += lines[i] + L"\n";
    }
    if (lines.size() > kMaxLines) {
        list += L"and " + std::to_wstring(lines.size() - kMaxLines) + L" more\n";
    }
    return list;
}

std::wstring ReferenceCountText(ULONG references) {
    return std::to_wstring(references) + (references == 1 ? L" reference" : L" references");
}

// What Unload does to one module.
struct UnloadPlan {
    UnloadStatus status;
    ULONG references;
};

std::vector<UnloadPlan> PlanUnload(const std::vector<ModuleHelpers::ModuleInfo>& items) {
    std::vector<UnloadPlan> plans;
    for (const auto& item : items) {
        UnloadPlan plan = {};
        plan.status = ModuleHelpers::CheckUnload(item, &plan.references);
        plans.push_back(plan);
    }
    return plans;
}

bool CanUnloadAny(const std::vector<UnloadPlan>& plans) {
    return std::ranges::any_of(plans, [](const UnloadPlan& plan) { return plan.status == UnloadStatus::CanUnload; });
}

std::wstring PlanText(const std::wstring& name, const UnloadPlan& plan) {
    switch (plan.status) {
    case UnloadStatus::CanUnload:
        return name + L" (" + ReferenceCountText(plan.references) + L")";
    case UnloadStatus::Pinned:
        return name + L" (pinned, stays loaded)";
    case UnloadStatus::ThisExtension:
        return name + L" (this extension, stays loaded)";
    default:
        return name + L" (not loaded)";
    }
}

bool ConfirmUnload(HWND owner, const std::vector<ModuleHelpers::ModuleInfo>& items,
    const std::vector<UnloadPlan>& plans) {
    auto processPath = wil::GetModuleFileNameW(nullptr);
    const std::wstring process = PathFindFileNameW(processPath.get());
    std::vector<std::wstring> lines;
    for (size_t i = 0; i < items.size(); ++i) {
        lines.push_back(PlanText(FileNameOf(items[i].path), plans[i]));
    }
    if (!CanUnloadAny(plans)) {
        const std::wstring message = L"Nothing to unload:\n\n" + LineList(lines) +
            L"\nWindows doesn't unload pinned modules, or the modules " + process + L" imported when it started.";
        MessageBoxW(owner, message.c_str(), kMessageTitle, MB_OK | MB_ICONINFORMATION);
        return false;
    }

    const size_t unloadable = std::ranges::count_if(plans,
        [](const UnloadPlan& plan) { return plan.status == UnloadStatus::CanUnload; });
    std::wstring message;
    if (items.size() == 1) {
        message = L"Unload " + FileNameOf(items[0].path) + L" from " + process + L"?\n\nIt has " +
            ReferenceCountText(plans[0].references) + L". ";
    } else {
        message = L"Unload " + (unloadable == items.size() ? L"these " + std::to_wstring(unloadable)
            : std::to_wstring(unloadable) + L" of these " + std::to_wstring(items.size())) +
            L" modules from " + process + L"?\n\n" + LineList(lines) + L"\n";
    }
    message += L"This calls FreeLibrary until all references are released, including those that other code in " +
        process + L" still relies on. That can crash " + process + L".";
    return MessageBoxW(owner, message.c_str(), kMessageTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}
} // namespace

ItemContextMenu::ItemContextMenu(std::vector<ModuleHelpers::ModuleInfo> items,
    std::vector<Pidl::UniqueAbsolute> itemPidls)
    : items_(std::move(items)), itemPidls_(std::move(itemPidls)) {
}

IFACEMETHODIMP ItemContextMenu::SetSite(IUnknown* site) {
    site_ = site;
    return S_OK;
}

IFACEMETHODIMP ItemContextMenu::GetSite(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    return site_ ? site_.CopyTo(riid, ppv) : E_FAIL;
}

std::vector<std::wstring> ItemContextMenu::Paths() const {
    std::vector<std::wstring> paths;
    for (const auto& item : items_) {
        paths.push_back(item.path);
    }
    return paths;
}

IFACEMETHODIMP ItemContextMenu::QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) try {
    if (!menu) {
        return E_INVALIDARG;
    }
    if (idCmdFirst + kCmdCount - 1 > idCmdLast) {
        return E_FAIL; // Not enough IDs
    }

    // CMF_DEFAULTONLY asks for just the command that double-click and Enter run.
    const bool defaultOnly = (flags & CMF_DEFAULTONLY) != 0;
    for (UINT cmd = 0; cmd < kCmdCount; ++cmd) {
        if (defaultOnly && cmd != kDefaultCommand) {
            continue;
        }
        const bool disabled = (cmd == kCmdOpen && itemPidls_.empty()) ||
            (cmd == kCmdUnload && !CanUnloadAny(PlanUnload(items_)));
        const UINT state = disabled ? MF_GRAYED : MF_ENABLED;
        if (!InsertMenuW(menu, index++, MF_BYPOSITION | MF_STRING | state, idCmdFirst + cmd, kCommands[cmd].text)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    if (!(flags & CMF_NODEFAULT)) {
        SetMenuDefaultItem(menu, idCmdFirst + kDefaultCommand, FALSE);
    }
    // The code is the largest offset used, plus one.
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, defaultOnly ? kDefaultCommand + 1 : kCmdCount);
} CATCH_RETURN();

IFACEMETHODIMP ItemContextMenu::InvokeCommand(LPCMINVOKECOMMANDINFO info) try {
    if (!info) {
        return E_POINTER;
    }
    const bool showUi = !(info->fMask & CMIC_MASK_FLAG_NO_UI);
    switch (CommandFromInvokeInfo(info)) {
    case kCmdOpen:
        return FolderHelpers::OpenFolders(site_.Get(), itemPidls_);
    case kCmdOpenLocation:
        return OpenFileLocations();
    case kCmdCopy:
        return CopyFiles();
    case kCmdCopyPath:
        return CopyPaths(info->hwnd);
    case kCmdUnload:
        Unload(info->hwnd, showUi);
        return S_OK;
    case kCmdProperties:
        return ShowProperties(info->hwnd);
    default:
        return E_FAIL;
    }
} CATCH_RETURN();

IFACEMETHODIMP ItemContextMenu::GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) {
    if (type == GCS_VALIDATEA || type == GCS_VALIDATEW) {
        return idCmd < kCmdCount ? S_OK : S_FALSE;
    }
    if (idCmd >= kCmdCount) {
        return E_INVALIDARG;
    }
    if (!name || cchMax == 0) {
        return E_POINTER;
    }

    const CommandDef& command = kCommands[idCmd];
    switch (type) {
    case GCS_VERBA:
        return StringCchCopyA(name, cchMax, command.verbA);
    case GCS_VERBW:
        return StringCchCopyW(reinterpret_cast<LPWSTR>(name), cchMax, command.verbW);
    case GCS_HELPTEXTA:
        return WideCharToMultiByte(CP_ACP, 0, command.help, -1, name, static_cast<int>(cchMax), nullptr, nullptr)
            ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    case GCS_HELPTEXTW:
        return StringCchCopyW(reinterpret_cast<LPWSTR>(name), cchMax, command.help);
    }
    return E_NOTIMPL;
}

HRESULT ItemContextMenu::OpenFileLocations() const {
    // SHOpenFolderAndSelectItems selects items within one folder, so open one window per folder.
    std::map<std::wstring, std::vector<Pidl::UniqueAbsolute>, PathLess> filesByFolder;
    for (const auto& item : items_) {
        Pidl::UniqueAbsolute file(ILCreateFromPathW(item.path.c_str()));
        if (!file) {
            Log::Write(Log::Level::Warn, L"Cannot open the location of %s", item.path.c_str());
            continue;
        }
        std::wstring folder = item.path.substr(0, PathFindFileNameW(item.path.c_str()) - item.path.c_str());
        filesByFolder[folder].push_back(std::move(file));
    }

    HRESULT result = S_OK;
    for (const auto& [folder, files] : filesByFolder) {
        Pidl::UniqueAbsolute folderPidl(ILCloneFull(files.front().get()));
        if (!folderPidl) {
            return E_OUTOFMEMORY;
        }
        ILRemoveLastID(folderPidl.get());
        std::vector<PCUITEMID_CHILD> children;
        for (const auto& file : files) {
            children.push_back(ILFindLastID(file.get()));
        }
        HRESULT hr = SHOpenFolderAndSelectItems(folderPidl.get(), static_cast<UINT>(children.size()),
            children.data(), 0);
        if (FAILED(hr)) {
            Log::Write(Log::Level::Error, L"SHOpenFolderAndSelectItems failed for %s: 0x%08X", folder.c_str(), hr);
            result = hr;
        }
    }
    return result;
}

HRESULT ItemContextMenu::ShowProperties(HWND owner) const {
    if (items_.size() == 1) {
        return SHObjectProperties(owner, SHOP_FILEPATH, items_[0].path.c_str(), nullptr) ? S_OK : E_FAIL;
    }

    // One sheet for the whole selection, like Explorer shows for several files.
    ComPtr<IDataObject> dataObject;
    RETURN_IF_FAILED(ModuleHelpers::CreateFileDataObject(Paths(), IID_PPV_ARGS(&dataObject)));
    return SHMultiFileProperties(dataObject.Get(), 0);
}

HRESULT ItemContextMenu::CopyFiles() const {
    ComPtr<IDataObject> dataObject;
    RETURN_IF_FAILED(ModuleHelpers::CreateFileDataObject(Paths(), IID_PPV_ARGS(&dataObject)));
    return OleSetClipboard(dataObject.Get());
}

void ItemContextMenu::Unload(HWND owner, bool showUi) const {
    const auto plans = PlanUnload(items_);
    if (showUi && !ConfirmUnload(owner, items_, plans)) {
        return;
    }
    std::vector<std::wstring> failed;
    for (size_t i = 0; i < items_.size(); ++i) {
        if (plans[i].status != UnloadStatus::CanUnload) {
            continue;
        }
        Log::Write(Log::Level::Info, L"Unloading module at %p: %s", items_[i].baseAddress, items_[i].path.c_str());
        if (!ModuleHelpers::UnloadLibrary(items_[i])) {
            failed.push_back(FileNameOf(items_[i].path));
        }
    }
    if (showUi && !failed.empty()) {
        const std::wstring message = L"These modules are still loaded:\n\n" + LineList(failed) +
            L"\nOther code pinned them, or kept loading them, while they were being unloaded.";
        MessageBoxW(owner, message.c_str(), kMessageTitle, MB_OK | MB_ICONINFORMATION);
    }
}

HRESULT ItemContextMenu::CopyPaths(HWND owner) const {
    std::wstring text;
    for (const auto& item : items_) {
        if (!text.empty()) {
            text += L"\r\n";
        }
        text += item.path;
    }
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    wil::unique_hglobal memory(GlobalAlloc(GMEM_MOVEABLE, bytes));
    if (!memory) {
        return E_OUTOFMEMORY;
    }
    void* data = GlobalLock(memory.get());
    if (!data) {
        return E_OUTOFMEMORY;
    }
    memcpy(data, text.c_str(), bytes);
    GlobalUnlock(memory.get());

    if (!OpenClipboard(owner)) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    auto closeClipboard = wil::scope_exit([] { CloseClipboard(); });
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, memory.get())) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    // The clipboard owns the memory now.
    memory.release();
    return S_OK;
}
