#pragma once

#include "DllNotification.h"
#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <wrl.h>

// Callback object of the folder's view. The view holds it until the view is destroyed, so while it exists there
// is a view to keep current: it refreshes the folder whenever a module loads or unloads.
class FolderViewCallback final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IShellFolderViewCB> {
public:
    HRESULT RuntimeClassInitialize(PCIDLIST_ABSOLUTE folderPidl);

    // IShellFolderViewCB
    IFACEMETHODIMP MessageSFVCB(UINT msg, WPARAM wParam, LPARAM lParam) override;

private:
    static VOID CALLBACK OnDllNotification(ULONG reason, PCLDR_DLL_NOTIFICATION_DATA data, PVOID context);
    static VOID CALLBACK OnRefreshTimer(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer);

    // Members are destroyed in reverse order: first stop the notifications that set the timer, then cancel and
    // wait for the timer callback, which reads folderPidl_.
    Pidl::UniqueAbsolute folderPidl_;
    wil::unique_threadpool_timer refreshTimer_;
    DllNotification::UniqueRegistration notification_;
};
