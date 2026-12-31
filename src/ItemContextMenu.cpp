#include "ItemContextMenu.h"
#include "Log.h"
#include "ModuleHelpers.h"
#include "Pidl.h"

#include <shellapi.h>
#include <shlwapi.h>
#include <strsafe.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/win32_helpers.h>
#include <map>

using Microsoft::WRL::ComPtr;

namespace {
enum Command : UINT {
    kCmdOpenLocation,
    kCmdProperties,
    kCmdUnload,
    kCmdCopyPath,
    kCmdCount
};

struct CommandDef {
    const char* verbA;
    const wchar_t* verbW;
    const wchar_t* text;
    const wchar_t* help;
};

// Indexed by Command.
constexpr CommandDef kCommands[kCmdCount] = {
    { "openlocation", L"openlocation", L"Open file &location", L"Opens the folder that contains the module and selects it." },
    { "properties", L"properties", L"P&roperties", L"Shows the file properties of the module." },
    { "unload", L"unload", L"&Unload", L"Tries to unload the module from this process, even if it is still in use. Pinned modules stay loaded." },
    { "copypath", L"copypath", L"Copy &path", L"Copies the full path of the module to the clipboard." },
};

// Runs on double-click and Enter.
constexpr UINT kDefaultCommand = kCmdOpenLocation;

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

// Up to kMaxNames file names, one per line.
std::wstring FileNameList(const std::vector<std::wstring>& paths) {
    constexpr size_t kMaxNames = 10;
    std::wstring list;
    for (size_t i = 0; i < paths.size() && i < kMaxNames; ++i) {
        list += FileNameOf(paths[i]) + L"\n";
    }
    if (paths.size() > kMaxNames) {
        list += L"and " + std::to_wstring(paths.size() - kMaxNames) + L" more\n";
    }
    return list;
}

bool ConfirmUnload(HWND owner, const std::vector<ContextMenuItemData>& items) {
    auto processPath = wil::GetModuleFileNameW(nullptr);
    std::wstring process = PathFindFileNameW(processPath.get());
    std::wstring message;
    if (items.size() == 1) {
        message = L"Unload " + FileNameOf(items[0].path) + L" from " + process + L"?\n\n";
    } else {
        std::vector<std::wstring> paths;
        for (const auto& item : items) {
            paths.push_back(item.path);
        }
        message = L"Unload these " + std::to_wstring(items.size()) + L" modules from " + process + L"?\n\n" +
            FileNameList(paths) + L"\n";
    }
    message += std::wstring(L"This calls FreeLibrary repeatedly to try to unload ") +
        (items.size() == 1 ? L"the module" : L"each module") + L", even if other code in " + process +
        L" still uses it. That can crash " + process + L". Windows keeps pinned modules loaded, so they won't unload.";
    return MessageBoxW(owner, message.c_str(), kMessageTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}
} // namespace

ItemContextMenu::ItemContextMenu(std::vector<ContextMenuItemData> items)
    : items_(std::move(items)) {
}

IFACEMETHODIMP ItemContextMenu::QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) {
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
        if (!InsertMenuW(menu, index++, MF_BYPOSITION | MF_STRING, idCmdFirst + cmd, kCommands[cmd].text)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
    }
    if (!(flags & CMF_NODEFAULT)) {
        SetMenuDefaultItem(menu, idCmdFirst + kDefaultCommand, FALSE);
    }
    // The code is the largest offset used, plus one.
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, defaultOnly ? kDefaultCommand + 1 : kCmdCount);
}

IFACEMETHODIMP ItemContextMenu::InvokeCommand(LPCMINVOKECOMMANDINFO info) try {
    if (!info) {
        return E_POINTER;
    }
    const bool showUi = !(info->fMask & CMIC_MASK_FLAG_NO_UI);
    switch (CommandFromInvokeInfo(info)) {
    case kCmdOpenLocation:
        return OpenFileLocations();
    case kCmdProperties:
        return ShowProperties(info->hwnd);
    case kCmdUnload:
        Unload(info->hwnd, showUi);
        return S_OK;
    case kCmdCopyPath:
        return CopyPaths(info->hwnd);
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
    std::vector<Pidl::UniqueAbsolute> files;
    std::vector<PCIDLIST_ABSOLUTE> fileIds;
    for (const auto& item : items_) {
        Pidl::UniqueAbsolute file(ILCreateFromPathW(item.path.c_str()));
        if (file) {
            fileIds.push_back(file.get());
            files.push_back(std::move(file));
        }
    }
    if (fileIds.empty()) {
        return E_FAIL;
    }
    ComPtr<IShellItemArray> array;
    RETURN_IF_FAILED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(fileIds.size()), fileIds.data(), &array));
    ComPtr<IDataObject> dataObject;
    RETURN_IF_FAILED(array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&dataObject)));
    return SHMultiFileProperties(dataObject.Get(), 0);
}

void ItemContextMenu::Unload(HWND owner, bool showUi) const {
    if (showUi && !ConfirmUnload(owner, items_)) {
        return;
    }
    std::vector<std::wstring> failed;
    for (const auto& item : items_) {
        Log::Write(Log::Level::Info, L"Unloading module at %p: %s", item.baseAddress, item.path.c_str());
        if (!ModuleHelpers::UnloadLibrary(item.baseAddress, item.path)) {
            failed.push_back(item.path);
        }
    }
    if (showUi && !failed.empty()) {
        std::wstring message = L"Could not unload:\n\n" + FileNameList(failed) +
            L"\nWindows keeps pinned modules loaded, and this extension doesn't unload itself.";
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
