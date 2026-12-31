#pragma once

#include "ModuleHistory.h"
#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <wrl.h>
#include <vector>

// Callback object of the folder's view. The view holds it until the view is destroyed, so while it exists there
// is a view to keep current: it tells the view about each module that loads or unloads.
class FolderViewCallback final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IShellFolderViewCB> {
public:
    HRESULT RuntimeClassInitialize(PCIDLIST_ABSOLUTE folderPidl);

    // IShellFolderViewCB
    IFACEMETHODIMP MessageSFVCB(UINT msg, WPARAM wParam, LPARAM lParam) override;

private:
    static void OnModuleEvent(const ModuleHistory::Event& event, void* context);
    static VOID CALLBACK OnNotifyTimer(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer);

    // Members are destroyed in reverse order: first stop the events that set the timer, then cancel and wait for
    // the timer callback, which reads the members above it.
    Pidl::UniqueAbsolute folderPidl_;
    wil::srwlock lock_;
    std::vector<ModuleHistory::Event> pending_;
    wil::unique_threadpool_timer notifyTimer_;
    ModuleHistory::UniqueSubscription subscription_;
};
