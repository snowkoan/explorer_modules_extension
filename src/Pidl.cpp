#include "Pidl.h"
#include "Log.h"

#include <cstring>

namespace Pidl {
namespace {
constexpr size_t kHeaderSize = sizeof(USHORT) + sizeof(PidlData);

const PidlData* DataOf(PCUIDLIST_RELATIVE pidl) {
    return reinterpret_cast<const PidlData*>(reinterpret_cast<const BYTE*>(pidl) + sizeof(USHORT));
}

const wchar_t* PathOf(PCUIDLIST_RELATIVE pidl) {
    return reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(pidl) + kHeaderSize);
}
} // namespace

UniqueChild Create(const std::wstring& path, void* baseAddress, DWORD size, UINT64 loadTime, UINT64 unloadTime) {
    const size_t pathBytes = (path.size() + 1) * sizeof(wchar_t);
    const size_t idSize = kHeaderSize + pathBytes;
    if (idSize > USHRT_MAX) {
        Log::Write(Log::Level::Error, L"Path too long for an item ID: %s", path.c_str());
        return {};
    }

    auto bytes = static_cast<BYTE*>(CoTaskMemAlloc(idSize + sizeof(USHORT)));
    if (!bytes) {
        return {};
    }
    const USHORT cb = static_cast<USHORT>(idSize);
    const PidlData data = { kSignature, kVersion, reinterpret_cast<UINT64>(baseAddress), size, loadTime, unloadTime };
    const USHORT terminator = 0;
    memcpy(bytes, &cb, sizeof(cb));
    memcpy(bytes + sizeof(USHORT), &data, sizeof(data));
    memcpy(bytes + kHeaderSize, path.c_str(), pathBytes);
    memcpy(bytes + idSize, &terminator, sizeof(terminator));
    return UniqueChild(reinterpret_cast<PITEMID_CHILD>(bytes));
}

bool IsOurPidl(PCUIDLIST_RELATIVE pidl) {
    if (!pidl || pidl->mkid.cb < kHeaderSize + sizeof(wchar_t)) {
        return false;
    }
    const PidlData* data = DataOf(pidl);
    if (data->signature != kSignature || data->version != kVersion) {
        return false;
    }
    // The path must end within the ID, so that reading it as a string stays inside.
    const size_t pathBytes = pidl->mkid.cb - kHeaderSize;
    return pathBytes % sizeof(wchar_t) == 0 && PathOf(pidl)[pathBytes / sizeof(wchar_t) - 1] == L'\0';
}

std::wstring GetPath(PCUIDLIST_RELATIVE pidl) {
    return IsOurPidl(pidl) ? PathOf(pidl) : std::wstring();
}

void* GetBaseAddress(PCUIDLIST_RELATIVE pidl) {
    return IsOurPidl(pidl) ? reinterpret_cast<void*>(DataOf(pidl)->baseAddress) : nullptr;
}

DWORD GetSize(PCUIDLIST_RELATIVE pidl) {
    return IsOurPidl(pidl) ? DataOf(pidl)->size : 0;
}

UINT64 GetLoadTime(PCUIDLIST_RELATIVE pidl) {
    return IsOurPidl(pidl) ? DataOf(pidl)->loadTime : 0;
}

UINT64 GetUnloadTime(PCUIDLIST_RELATIVE pidl) {
    return IsOurPidl(pidl) ? DataOf(pidl)->unloadTime : 0;
}
} // namespace Pidl
