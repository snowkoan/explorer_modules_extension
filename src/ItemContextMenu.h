#pragma once

#include "ModuleHelpers.h"
#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <vector>
#include <string>
#include <wrl.h>

// The context menu of module items. The view sets its site (IObjectWithSite) before running a command, which lets
// Open browse in the view's window.
class ItemContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu,
        IObjectWithSite> {
public:
    // items are the loads of the modules that the selected items show, loaded or unloaded. itemPidls are the items'
    // absolute ID lists, in the same order, which Open browses to; Open is unavailable without them.
    ItemContextMenu(std::vector<ModuleHelpers::ModuleInfo> items, std::vector<Pidl::UniqueAbsolute> itemPidls);

    // IContextMenu
    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

    // IObjectWithSite
    IFACEMETHODIMP SetSite(IUnknown* site) override;
    IFACEMETHODIMP GetSite(REFIID riid, void** ppv) override;

private:
    std::vector<std::wstring> Paths() const;
    HRESULT OpenFileLocations() const;
    HRESULT CopyFiles() const;
    HRESULT CopyPaths(HWND owner) const;
    void Unload(HWND owner, bool showUi) const;
    HRESULT ShowProperties(HWND owner) const;

    std::vector<ModuleHelpers::ModuleInfo> items_;
    std::vector<Pidl::UniqueAbsolute> itemPidls_;
    Microsoft::WRL::ComPtr<IUnknown> site_;
};
