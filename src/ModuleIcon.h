#pragma once

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <string>

// The icon of an item: the module file's own icon, the first one in its resources, if it has any. Otherwise the
// icon of its file type, as a file system folder shows it.
class ModuleIcon final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IExtractIconW> {
public:
    HRESULT RuntimeClassInitialize(const std::wstring& path, void* baseAddress);

    // IExtractIconW
    IFACEMETHODIMP GetIconLocation(UINT flags, PWSTR location, UINT size, int* index, UINT* resultFlags) override;
    IFACEMETHODIMP Extract(PCWSTR location, UINT index, HICON* largeIcon, HICON* smallIcon, UINT sizes) override;

private:
    std::wstring path_;
    void* baseAddress_ = nullptr;
    Microsoft::WRL::ComPtr<IExtractIconW> fileTypeIcon_;
};
