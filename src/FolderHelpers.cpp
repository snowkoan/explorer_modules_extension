#include "FolderHelpers.h"
#include "Log.h"
#include "Pidl.h"

#include <shlwapi.h>
#include <strsafe.h>
#include <wil/result_macros.h>
#include <wrl.h>
#include <algorithm>
#include <cstring>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace FolderHelpers {
namespace {
class InfoTip final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IQueryInfo> {
public:
    explicit InfoTip(std::wstring text) : text_(std::move(text)) {}

    IFACEMETHODIMP GetInfoTip(DWORD, PWSTR* tip) override {
        if (!tip) {
            return E_POINTER;
        }
        return SHStrDupW(text_.c_str(), tip);
    }

    IFACEMETHODIMP GetInfoFlags(DWORD* flags) override {
        if (!flags) {
            return E_POINTER;
        }
        *flags = 0;
        return S_OK;
    }

private:
    std::wstring text_;
};

constexpr UINT kSelectInterval = 100;
constexpr ULONGLONG kSelectTimeout = 5000;

// An item that OpenFolderAndSelect selects once the browser shows the folder's view.
struct PendingSelection {
    UINT_PTR timer;
    ULONGLONG deadline;
    ComPtr<IShellBrowser> browser;
    // The view the browser showed before; null if it showed none.
    ComPtr<IShellView> previousView;
    Pidl::UniqueChild item;
};

// Timers run on the thread that set them, so each thread has its own.
thread_local std::vector<PendingSelection> t_pendingSelections;

// Whether the selection is done: made, or given up on.
bool TrySelect(const PendingSelection& pending) {
    if (GetTickCount64() > pending.deadline) {
        Log::Write(Log::Level::Warn, L"Gave up selecting an item in the folder opened");
        return true;
    }
    ComPtr<IShellView> view;
    if (FAILED(pending.browser->QueryActiveShellView(&view)) || !view || view == pending.previousView) {
        return false;
    }
    // The view lists the folder's items in the background, in batches; until it has the item, selecting it fails.
    ComPtr<IFolderView> folderView;
    int count = 0;
    if (SUCCEEDED(view.As(&folderView)) && (FAILED(folderView->ItemCount(SVGIO_ALLVIEW, &count)) || count == 0)) {
        return false;
    }
    return SUCCEEDED(view->SelectItem(pending.item.get(),
        SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_ENSUREVISIBLE | SVSI_FOCUSED));
}

void CALLBACK OnSelectionTimer(HWND, UINT, UINT_PTR timer, DWORD) try {
    // Taken out of the list while it runs: calling the view could run this thread's messages, and this again.
    auto& pending = t_pendingSelections;
    const auto found = std::ranges::find(pending, timer, &PendingSelection::timer);
    if (found == pending.end()) {
        KillTimer(nullptr, timer);
        return;
    }
    PendingSelection selection = std::move(*found);
    pending.erase(found);
    if (TrySelect(selection)) {
        KillTimer(nullptr, timer);
    } else {
        pending.push_back(std::move(selection));
    }
} CATCH_LOG();
} // namespace

HRESULT MakeStrRet(const wchar_t* value, STRRET* result) {
    if (!result) {
        return E_POINTER;
    }
    wchar_t* dup = nullptr;
    RETURN_IF_FAILED(SHStrDupW(value, &dup));
    result->uType = STRRET_WSTR;
    result->pOleStr = dup;
    return S_OK;
}

HRESULT MakeInfoTip(std::wstring text, REFIID riid, void** ppv) {
    auto tip = Microsoft::WRL::Make<InfoTip>(std::move(text));
    RETURN_IF_NULL_ALLOC(tip);
    return tip.CopyTo(riid, ppv);
}

HRESULT CompareResult(int result) {
    return MAKE_HRESULT(SEVERITY_SUCCESS, 0, static_cast<USHORT>(static_cast<short>(CompareValues(result, 0))));
}

HRESULT CompareUnknown(bool known1, bool known2, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    if (known1 != known2) {
        return CompareResult(known1 ? -1 : 1);
    }
    const USHORT cb1 = pidl1->mkid.cb;
    const USHORT cb2 = pidl2->mkid.cb;
    return CompareResult(cb1 != cb2 ? CompareValues(cb1, cb2) : memcmp(pidl1, pidl2, cb1));
}

HRESULT CompareRest(IShellFolder* folder, LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) {
    PCUIDLIST_RELATIVE rest1 = ILNext(pidl1);
    PCUIDLIST_RELATIVE rest2 = ILNext(pidl2);
    const bool end1 = ILIsEmpty(rest1);
    const bool end2 = ILIsEmpty(rest2);
    if (end1 || end2) {
        return CompareResult(CompareValues(!end1, !end2));
    }
    Pidl::UniqueChild first(ILCloneFirst(pidl1));
    RETURN_IF_NULL_ALLOC(first);
    Microsoft::WRL::ComPtr<IShellFolder> child;
    RETURN_IF_FAILED(folder->BindToObject(first.get(), nullptr, IID_PPV_ARGS(&child)));
    // The column is the outer folder's; the item's folder sorts by its own first column.
    return child->CompareIDs(lParam & ~static_cast<LPARAM>(SHCIDS_COLUMNMASK), rest1, rest2);
}

HRESULT ParseInside(IShellFolder* folder, PCUITEMID_CHILD item, std::wstring rest, HWND hwnd, IBindCtx* bindCtx,
    PIDLIST_RELATIVE* pidl, ULONG* attributes) {
    *pidl = nullptr;
    Microsoft::WRL::ComPtr<IShellFolder> child;
    RETURN_IF_FAILED(folder->BindToObject(item, bindCtx, IID_PPV_ARGS(&child)));
    Pidl::UniqueRelative restPidl;
    // Not finding the name is an expected answer, not an error to log.
    const HRESULT hr = child->ParseDisplayName(hwnd, bindCtx, rest.data(), nullptr, restPidl.put(), attributes);
    if (FAILED(hr)) {
        return hr;
    }
    auto combined = Pidl::Combine(item, restPidl.get());
    RETURN_IF_NULL_ALLOC(combined);
    *pidl = combined.release();
    return S_OK;
}

HRESULT OpenFolders(IUnknown* site, const std::vector<Pidl::UniqueAbsolute>& folders) {
    if (folders.empty()) {
        return E_FAIL;
    }
    Microsoft::WRL::ComPtr<IShellBrowser> browser;
    if (site && SUCCEEDED(IUnknown_QueryService(site, SID_SShellBrowser, IID_PPV_ARGS(&browser)))) {
        const UINT flags = SBSP_ABSOLUTE | (folders.size() == 1 ? SBSP_DEFBROWSER : SBSP_NEWBROWSER);
        for (const auto& folder : folders) {
            RETURN_IF_FAILED(browser->BrowseObject(folder.get(), flags));
        }
        return S_OK;
    }
    // ShellExecuteEx would run the item's default command, this one, again.
    for (const auto& folder : folders) {
        RETURN_IF_FAILED(SHOpenFolderAndSelectItems(folder.get(), 0, nullptr, 0));
    }
    return S_OK;
}

HRESULT OpenFolderAndSelect(IUnknown* site, PCIDLIST_ABSOLUTE folder, PCUITEMID_CHILD item) try {
    ComPtr<IShellBrowser> browser;
    if (!site || FAILED(IUnknown_QueryService(site, SID_SShellBrowser, IID_PPV_ARGS(&browser)))) {
        return SHOpenFolderAndSelectItems(folder, 1, &item, 0);
    }
    Pidl::UniqueChild copy(ILCloneChild(item));
    RETURN_IF_NULL_ALLOC(copy);
    ComPtr<IShellView> current;
    browser->QueryActiveShellView(&current);
    RETURN_IF_FAILED(browser->BrowseObject(folder, SBSP_ABSOLUTE | SBSP_DEFBROWSER));
    const UINT_PTR timer = SetTimer(nullptr, 0, kSelectInterval, OnSelectionTimer);
    RETURN_LAST_ERROR_IF(timer == 0);
    t_pendingSelections.push_back({ timer, GetTickCount64() + kSelectTimeout, std::move(browser), std::move(current),
        std::move(copy) });
    return S_OK;
} CATCH_RETURN();

std::wstring AddressText(UINT64 address) {
    wchar_t text[32] = {};
    StringCchPrintfW(text, ARRAYSIZE(text), L"0x%p", reinterpret_cast<void*>(static_cast<uintptr_t>(address)));
    return text;
}
} // namespace FolderHelpers
