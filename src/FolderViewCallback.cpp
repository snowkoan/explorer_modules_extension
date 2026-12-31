#include "FolderViewCallback.h"

#include <wil/win32_helpers.h>

namespace {
// Loading a module usually loads its dependencies too; wait for the burst to end and refresh once.
constexpr long long kRefreshDelay = 200 * wil::filetime_duration::one_millisecond;
} // namespace

HRESULT FolderViewCallback::RuntimeClassInitialize(PCIDLIST_ABSOLUTE folderPidl) {
    folderPidl_.reset(ILCloneFull(folderPidl));
    if (!folderPidl_) {
        return E_OUTOFMEMORY;
    }
    refreshTimer_.reset(CreateThreadpoolTimer(OnRefreshTimer, this, nullptr));
    if (!refreshTimer_) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    // Without notifications the view still works; it just doesn't refresh by itself.
    notification_ = DllNotification::Register(OnDllNotification, this);
    return S_OK;
}

IFACEMETHODIMP FolderViewCallback::MessageSFVCB(UINT, WPARAM, LPARAM) {
    return E_NOTIMPL;
}

VOID CALLBACK FolderViewCallback::OnDllNotification(ULONG, PCLDR_DLL_NOTIFICATION_DATA, PVOID context) {
    // Setting a pending timer again postpones it.
    FILETIME dueTime = wil::filetime::from_int64(-kRefreshDelay);
    SetThreadpoolTimer(static_cast<FolderViewCallback*>(context)->refreshTimer_.get(), &dueTime, 0, 0);
}

VOID CALLBACK FolderViewCallback::OnRefreshTimer(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) {
    auto self = static_cast<FolderViewCallback*>(context);
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_IDLIST, self->folderPidl_.get(), nullptr);
}
