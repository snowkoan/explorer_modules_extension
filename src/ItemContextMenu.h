#pragma once

#include "ModuleHelpers.h"

#include <windows.h>
#include <shlobj.h>
#include <vector>
#include <string>
#include <wrl.h>

class ItemContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu> {
public:
    // The loads of the modules that the selected items show, loaded or unloaded.
    explicit ItemContextMenu(std::vector<ModuleHelpers::ModuleInfo> items);

    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

private:
    std::vector<std::wstring> Paths() const;
    HRESULT OpenFileLocations() const;
    HRESULT CopyFiles() const;
    HRESULT CopyPaths(HWND owner) const;
    void Unload(HWND owner, bool showUi) const;
    HRESULT ShowProperties(HWND owner) const;

    std::vector<ModuleHelpers::ModuleInfo> items_;
};
