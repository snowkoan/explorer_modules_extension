#pragma once

#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <vector>

// The context menu of the Exports and Sections lists in a module's folder. Its one command, Open, browses to the
// selected lists, like the Open command of modules (ItemContextMenu). The view sets its site before running it.
class ListContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu,
        IObjectWithSite> {
public:
    // lists are the absolute ID lists of the selected lists.
    explicit ListContextMenu(std::vector<Pidl::UniqueAbsolute> lists);

    // IContextMenu
    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

    // IObjectWithSite
    IFACEMETHODIMP SetSite(IUnknown* site) override;
    IFACEMETHODIMP GetSite(REFIID riid, void** ppv) override;

private:
    std::vector<Pidl::UniqueAbsolute> lists_;
    Microsoft::WRL::ComPtr<IUnknown> site_;
};
