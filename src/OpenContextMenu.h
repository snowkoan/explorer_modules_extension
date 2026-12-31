#pragma once

#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <vector>

// A context menu whose one command, Open, browses to folders, like the Open command of modules (ItemContextMenu).
// The lists in a module's folder open themselves, and imports open the module they go to. The view sets its site
// before running it.
class OpenContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu,
        IObjectWithSite> {
public:
    // folders are the absolute ID lists of the folders to open; with none, Open is disabled. help describes what
    // Open does, and must outlive the menu.
    OpenContextMenu(std::vector<Pidl::UniqueAbsolute> folders, const wchar_t* help);

    // IContextMenu
    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

    // IObjectWithSite
    IFACEMETHODIMP SetSite(IUnknown* site) override;
    IFACEMETHODIMP GetSite(REFIID riid, void** ppv) override;

private:
    std::vector<Pidl::UniqueAbsolute> folders_;
    const wchar_t* help_;
    Microsoft::WRL::ComPtr<IUnknown> site_;
};
