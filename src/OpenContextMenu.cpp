#include "OpenContextMenu.h"
#include "FolderHelpers.h"

#include <shellapi.h>
#include <strsafe.h>
#include <wil/result_macros.h>

namespace {
// The menu's only command, at offset 0.
constexpr UINT kCmdOpen = 0;
constexpr char kVerbA[] = "open";
constexpr wchar_t kVerbW[] = L"open";

// Menu offsets and verbs both identify a command. Callers that set CMIC_MASK_UNICODE pass verbs in lpVerbW.
bool IsOpenCommand(const CMINVOKECOMMANDINFO* info) {
    auto infoEx = (info->cbSize >= sizeof(CMINVOKECOMMANDINFOEX) && (info->fMask & CMIC_MASK_UNICODE))
        ? reinterpret_cast<const CMINVOKECOMMANDINFOEX*>(info) : nullptr;
    if (infoEx && !IS_INTRESOURCE(infoEx->lpVerbW)) {
        return lstrcmpiW(infoEx->lpVerbW, kVerbW) == 0;
    }
    if (!IS_INTRESOURCE(info->lpVerb)) {
        return lstrcmpiA(info->lpVerb, kVerbA) == 0;
    }
    return LOWORD(info->lpVerb) == kCmdOpen;
}
} // namespace

OpenContextMenu::OpenContextMenu(std::vector<Pidl::UniqueAbsolute> folders, const wchar_t* help)
    : folders_(std::move(folders)), help_(help) {
}

IFACEMETHODIMP OpenContextMenu::QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast,
    UINT flags) {
    if (!menu) {
        return E_INVALIDARG;
    }
    if (idCmdFirst + kCmdOpen > idCmdLast) {
        return E_FAIL; // Not enough IDs
    }
    const UINT state = folders_.empty() ? MF_GRAYED : MF_ENABLED;
    if (!InsertMenuW(menu, index, MF_BYPOSITION | MF_STRING | state, idCmdFirst + kCmdOpen, L"&Open")) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    if (!(flags & CMF_NODEFAULT)) {
        SetMenuDefaultItem(menu, idCmdFirst + kCmdOpen, FALSE);
    }
    // The code is the largest offset used, plus one.
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, kCmdOpen + 1);
}

IFACEMETHODIMP OpenContextMenu::InvokeCommand(LPCMINVOKECOMMANDINFO info) {
    if (!info) {
        return E_POINTER;
    }
    return IsOpenCommand(info) ? FolderHelpers::OpenFolders(site_.Get(), folders_) : E_FAIL;
}

IFACEMETHODIMP OpenContextMenu::GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) {
    if (type == GCS_VALIDATEA || type == GCS_VALIDATEW) {
        return idCmd == kCmdOpen ? S_OK : S_FALSE;
    }
    if (idCmd != kCmdOpen) {
        return E_INVALIDARG;
    }
    if (!name || cchMax == 0) {
        return E_POINTER;
    }
    switch (type) {
    case GCS_VERBA:
        return StringCchCopyA(name, cchMax, kVerbA);
    case GCS_VERBW:
        return StringCchCopyW(reinterpret_cast<LPWSTR>(name), cchMax, kVerbW);
    case GCS_HELPTEXTA:
        return WideCharToMultiByte(CP_ACP, 0, help_, -1, name, static_cast<int>(cchMax), nullptr, nullptr)
            ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    case GCS_HELPTEXTW:
        return StringCchCopyW(reinterpret_cast<LPWSTR>(name), cchMax, help_);
    }
    return E_NOTIMPL;
}

IFACEMETHODIMP OpenContextMenu::SetSite(IUnknown* site) {
    site_ = site;
    return S_OK;
}

IFACEMETHODIMP OpenContextMenu::GetSite(REFIID riid, void** ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    *ppv = nullptr;
    return site_ ? site_.CopyTo(riid, ppv) : E_FAIL;
}
