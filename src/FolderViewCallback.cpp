#include "FolderViewCallback.h"

#include <wil/result_macros.h>
#include <wil/win32_helpers.h>

namespace {
// Loading a module usually loads its dependencies too; wait for the burst to end and report it at once.
constexpr long long kNotifyDelay = 200 * wil::filetime_duration::one_millisecond;

// Change notifications name items by absolute ID lists. They go through the shell to every window that watches the
// folder, including this callback's view.
void NotifyItem(LONG event, PCIDLIST_ABSOLUTE folder, PCUITEMID_CHILD item, PCUITEMID_CHILD newItem = nullptr) {
    Pidl::UniqueAbsolute fullItem(item ? ILCombine(folder, item) : nullptr);
    Pidl::UniqueAbsolute fullNewItem(newItem ? ILCombine(folder, newItem) : nullptr);
    if (fullItem && (fullNewItem || !newItem)) {
        SHChangeNotify(event, SHCNF_IDLIST, fullItem.get(), fullNewItem.get());
    }
}
} // namespace

HRESULT FolderViewCallback::RuntimeClassInitialize(PCIDLIST_ABSOLUTE folderPidl) try {
    folderPidl_.reset(ILCloneFull(folderPidl));
    RETURN_IF_NULL_ALLOC(folderPidl_);
    notifyTimer_.reset(CreateThreadpoolTimer(OnNotifyTimer, this, nullptr));
    RETURN_LAST_ERROR_IF(!notifyTimer_);
    subscription_ = ModuleHistory::Subscribe(OnModuleEvent, this);
    return S_OK;
} CATCH_RETURN();

// The view asks its callback about many optional behaviors; E_NOTIMPL keeps the default for all of them.
IFACEMETHODIMP FolderViewCallback::MessageSFVCB(UINT, WPARAM, LPARAM) {
    return E_NOTIMPL;
}

void FolderViewCallback::OnModuleEvent(const ModuleHistory::Event& event, void* context) {
    auto self = static_cast<FolderViewCallback*>(context);
    try {
        auto lock = self->lock_.lock_exclusive();
        self->pending_.push_back(event);
    } catch (...) {
        // Out of memory: the view misses this module until it is refreshed.
        return;
    }
    // Setting a pending timer again postpones it.
    FILETIME dueTime = wil::filetime::from_int64(-kNotifyDelay);
    SetThreadpoolTimer(self->notifyTimer_.get(), &dueTime, 0, 0);
}

VOID CALLBACK FolderViewCallback::OnNotifyTimer(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) try {
    auto self = static_cast<FolderViewCallback*>(context);
    std::vector<ModuleHistory::Event> events;
    {
        auto lock = self->lock_.lock_exclusive();
        events.swap(self->pending_);
    }
    // Items are folders, so these are the folder events; the navigation pane, which lists only folders, follows
    // them too.
    for (const auto& event : events) {
        auto item = Pidl::Create(event.path, event.baseAddress, event.size, event.loadTime);
        if (event.loaded) {
            NotifyItem(SHCNE_MKDIR, self->folderPidl_.get(), item.get());
            continue;
        }
        // The module stays listed, dimmed. Renaming its item to the unloaded version makes the view update the row
        // in place; a delete and a create would move it and remove it from the selection.
        auto unloaded = Pidl::Create(event.path, event.baseAddress, event.size, event.loadTime, event.unloadTime);
        NotifyItem(SHCNE_RENAMEFOLDER, self->folderPidl_.get(), item.get(), unloaded.get());
    }
} CATCH_LOG();
