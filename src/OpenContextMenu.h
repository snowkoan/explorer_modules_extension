#pragma once

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <functional>

// A context menu whose one command, Open, browses somewhere, like the Open command of modules (ItemContextMenu).
// The lists in a module's folder open themselves; imports and some exports open the export they lead to. The view
// sets its site before running it.
class OpenContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu,
        IObjectWithSite> {
public:
    // Opens, given the menu's site, through which a view offers its window's shell browser.
    using Open = std::move_only_function<HRESULT(IUnknown* site)>;

    // If enabled is false, Open is disabled. open runs only when the command does, so finding out where to go can
    // wait until then. help describes what Open does, and must outlive the menu.
    OpenContextMenu(bool enabled, Open open, const wchar_t* help);

    // IContextMenu
    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

    // IObjectWithSite
    IFACEMETHODIMP SetSite(IUnknown* site) override;
    IFACEMETHODIMP GetSite(REFIID riid, void** ppv) override;

private:
    bool enabled_;
    Open open_;
    const wchar_t* help_;
    Microsoft::WRL::ComPtr<IUnknown> site_;
};
