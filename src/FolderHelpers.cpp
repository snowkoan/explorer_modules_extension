#include "FolderHelpers.h"
#include "Pidl.h"

#include <shlwapi.h>
#include <strsafe.h>
#include <wil/result_macros.h>
#include <wrl/client.h>
#include <cstring>

namespace FolderHelpers {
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

std::wstring AddressText(UINT64 address) {
    wchar_t text[32] = {};
    StringCchPrintfW(text, ARRAYSIZE(text), L"0x%p", reinterpret_cast<void*>(static_cast<uintptr_t>(address)));
    return text;
}
} // namespace FolderHelpers
