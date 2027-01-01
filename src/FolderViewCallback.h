#pragma once

#include "ModuleHistory.h"
#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wil/resource.h>
#include <wrl.h>
#include <vector>

// Callback object of a folder's view. The view holds it until the view is destroyed.
//
// It opens the view in Details, since the columns are what these folders show; the user's own choice for a folder,
// which Explorer saves, comes first. For the module list, it also keeps the view current while it exists: it tells
// the view about each module that loads or unloads.
class FolderViewCallback final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IShellFolderViewCB, IFolderViewSettings> {
public:
    // modulesFolder is the absolute ID list of the module list to keep current, or nullptr for other folders.
    HRESULT RuntimeClassInitialize(PCIDLIST_ABSOLUTE modulesFolder);

    // IShellFolderViewCB
    IFACEMETHODIMP MessageSFVCB(UINT msg, WPARAM wParam, LPARAM lParam) override;

    // IFolderViewSettings: the defaults of a view that has no saved settings. E_NOTIMPL keeps Explorer's default.
    IFACEMETHODIMP GetColumnPropertyList(REFIID riid, void** ppv) override;
    IFACEMETHODIMP GetGroupByProperty(PROPERTYKEY* key, BOOL* ascending) override;
    IFACEMETHODIMP GetViewMode(FOLDERLOGICALVIEWMODE* mode) override;
    IFACEMETHODIMP GetIconSize(UINT* size) override;
    IFACEMETHODIMP GetFolderFlags(FOLDERFLAGS* mask, FOLDERFLAGS* flags) override;
    IFACEMETHODIMP GetSortColumns(SORTCOLUMN* columns, UINT count, UINT* used) override;
    IFACEMETHODIMP GetGroupSubsetCount(UINT* rows) override;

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
