#pragma once

#include <windows.h>
#include <shlobj.h>
#include <vector>
#include <string>
#include <wrl.h>

struct ContextMenuItemData {
    std::wstring path;
    void* baseAddress;
};

class ItemContextMenu final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu> {
public:
    explicit ItemContextMenu(std::vector<ContextMenuItemData> items);

    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT idCmdFirst, UINT idCmdLast, UINT flags) override;
    IFACEMETHODIMP InvokeCommand(LPCMINVOKECOMMANDINFO info) override;
    IFACEMETHODIMP GetCommandString(UINT_PTR idCmd, UINT type, UINT*, LPSTR name, UINT cchMax) override;

private:
    HRESULT OpenFileLocations() const;
    HRESULT ShowProperties(HWND owner) const;
    void Unload(HWND owner, bool showUi) const;
    HRESULT CopyPaths(HWND owner) const;

    std::vector<ContextMenuItemData> items_;
};
