#include "ModuleIcon.h"
#include "ModuleHelpers.h"

#include <strsafe.h>
#include <wil/result_macros.h>

HRESULT ModuleIcon::RuntimeClassInitialize(const std::wstring& path, void* baseAddress) try {
    path_ = path;
    baseAddress_ = baseAddress;
    return SHCreateFileExtractIconW(path.c_str(), FILE_ATTRIBUTE_NORMAL, IID_PPV_ARGS(&fileTypeIcon_));
} CATCH_RETURN();

// Explorer asks for the icon in two steps: where it is (a file and an index), then for the icon itself (Extract).
// Icons with the same location are extracted once and cached.
IFACEMETHODIMP ModuleIcon::GetIconLocation(UINT flags, PWSTR location, UINT size, int* index, UINT* resultFlags) try {
    if (!location || !index || !resultFlags) {
        return E_POINTER;
    }
    // Whether the file has an icon takes reading it. Callers that pass GIL_ASYNC ask again on a background thread
    // after E_PENDING, and show a default icon meanwhile.
    const ModuleHelpers::ImageInfo* info = ModuleHelpers::FindImageInfo(path_, baseAddress_);
    if (!info && (flags & GIL_ASYNC)) {
        return E_PENDING;
    }
    if (!(info ? *info : ModuleHelpers::GetImageInfo(path_, baseAddress_)).hasIcon) {
        return fileTypeIcon_->GetIconLocation(flags, location, size, index, resultFlags);
    }
    RETURN_IF_FAILED(StringCchCopyW(location, size, path_.c_str()));
    *index = 0;
    // The icon belongs to this file, not to all files of its type.
    *resultFlags = GIL_PERINSTANCE;
    return S_OK;
} CATCH_RETURN();

IFACEMETHODIMP ModuleIcon::Extract(PCWSTR location, UINT index, HICON* largeIcon, HICON* smallIcon, UINT sizes) {
    if (!location) {
        return E_INVALIDARG;
    }
    // S_FALSE has the caller extract the icon from the location itself.
    if (CompareStringOrdinal(location, -1, path_.c_str(), -1, TRUE) == CSTR_EQUAL) {
        return S_FALSE;
    }
    return fileTypeIcon_->Extract(location, index, largeIcon, smallIcon, sizes);
}
