#pragma once

#include <windows.h>
#include <shobjidl.h>
#include <thumbcache.h>
#include <wrl.h>
#include <string>

// A module's thumbnail, which the views with large icons show: a map of the module in memory. Its headers and
// sections are bands, from its base address down, colored by what they hold: code blue, writable data amber,
// read-only data green, headers gray. Each band is a few pixels high, so that small sections show too, plus a share
// of the rest in proportion to its size. Places where a loaded module's code differs from its file (CodeCheck.h)
// are marked red.
//
// Explorer asks a folder's items for IThumbnailProvider, or, in older code, IExtractImage; both draw the same.
class ModuleThumbnail final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IThumbnailProvider, IExtractImage> {
public:
    // The module that is or was loaded from path at baseAddress; loaded says whether it still is.
    HRESULT RuntimeClassInitialize(const std::wstring& path, void* baseAddress, bool loaded);

    // IThumbnailProvider
    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* bitmap, WTS_ALPHATYPE* alphaType) override;

    // IExtractImage
    IFACEMETHODIMP GetLocation(LPWSTR location, DWORD cchMax, DWORD* priority, const SIZE* size, DWORD colorDepth,
        DWORD* flags) override;
    IFACEMETHODIMP Extract(HBITMAP* bitmap) override;

private:
    // A square bitmap, size pixels wide, with an alpha channel.
    HRESULT Render(UINT size, HBITMAP* bitmap) const;

    std::wstring path_;
    void* baseAddress_ = nullptr;
    bool loaded_ = false;
    // What GetLocation asked for, for Extract.
    UINT size_ = 96;
};
