#include "Pidl.h"
#include "Log.h"

#include <cstring>

namespace Pidl {
namespace {
constexpr size_t kHeaderSize = sizeof(USHORT) + sizeof(PidlData);
constexpr size_t kEntryHeaderSize = sizeof(USHORT) + sizeof(EntryData);

const PidlData* DataOf(PCUIDLIST_RELATIVE pidl) {
    return reinterpret_cast<const PidlData*>(reinterpret_cast<const BYTE*>(pidl) + sizeof(USHORT));
}

const wchar_t* PathOf(PCUIDLIST_RELATIVE pidl) {
    return reinterpret_cast<const wchar_t*>(reinterpret_cast<const BYTE*>(pidl) + kHeaderSize);
}

// Allocates an item ID of idSize bytes, including its cb, followed by the ID list's terminator.
UniqueChild Allocate(size_t idSize) {
    auto bytes = static_cast<BYTE*>(CoTaskMemAlloc(idSize + sizeof(USHORT)));
    if (!bytes) {
        return {};
    }
    const USHORT cb = static_cast<USHORT>(idSize);
    const USHORT terminator = 0;
    memcpy(bytes, &cb, sizeof(cb));
    memcpy(bytes + idSize, &terminator, sizeof(terminator));
    return UniqueChild(reinterpret_cast<PITEMID_CHILD>(bytes));
}

BYTE* BytesOf(PITEMID_CHILD pidl) {
    return reinterpret_cast<BYTE*>(pidl);
}

bool IsValidEntryKind(const EntryData& data) {
    using ModuleContents::Kind;
    using ModuleContents::List;
    switch (static_cast<Kind>(data.kind)) {
    case Kind::List:
        return data.list == static_cast<WORD>(List::Exports) || data.list == static_cast<WORD>(List::Sections);
    case Kind::Export:
    case Kind::Section:
        return true;
    default:
        return false;
    }
}
} // namespace

UniqueRelative Combine(PCUITEMID_CHILD item, PCUIDLIST_RELATIVE rest) {
    const size_t itemSize = item->mkid.cb;
    const size_t restSize = ILGetSize(rest); // Including the terminator.
    auto bytes = static_cast<BYTE*>(CoTaskMemAlloc(itemSize + restSize));
    if (!bytes) {
        return {};
    }
    memcpy(bytes, item, itemSize);
    memcpy(bytes + itemSize, rest, restSize);
    return UniqueRelative(reinterpret_cast<PIDLIST_RELATIVE>(bytes));
}

UniqueChild Create(const std::wstring& path, void* baseAddress, DWORD size, UINT64 loadTime, UINT64 unloadTime) {
    const size_t pathBytes = (path.size() + 1) * sizeof(wchar_t);
    const size_t idSize = kHeaderSize + pathBytes;
    if (idSize > USHRT_MAX) {
        Log::Write(Log::Level::Error, L"Path too long for an item ID: %s", path.c_str());
        return {};
    }
    auto pidl = Allocate(idSize);
    if (!pidl) {
        return {};
    }
    const PidlData data = { kSignature, kVersion, reinterpret_cast<UINT64>(baseAddress), size, loadTime, unloadTime };
    memcpy(BytesOf(pidl.get()) + sizeof(USHORT), &data, sizeof(data));
    memcpy(BytesOf(pidl.get()) + kHeaderSize, path.c_str(), pathBytes);
    return pidl;
}

bool IsModule(PCUIDLIST_RELATIVE pidl) {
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
    return IsModule(pidl) ? PathOf(pidl) : std::wstring();
}

void* GetBaseAddress(PCUIDLIST_RELATIVE pidl) {
    return IsModule(pidl) ? reinterpret_cast<void*>(DataOf(pidl)->baseAddress) : nullptr;
}

DWORD GetSize(PCUIDLIST_RELATIVE pidl) {
    return IsModule(pidl) ? DataOf(pidl)->size : 0;
}

UINT64 GetLoadTime(PCUIDLIST_RELATIVE pidl) {
    return IsModule(pidl) ? DataOf(pidl)->loadTime : 0;
}

UINT64 GetUnloadTime(PCUIDLIST_RELATIVE pidl) {
    return IsModule(pidl) ? DataOf(pidl)->unloadTime : 0;
}

UniqueChild CreateEntry(const ModuleContents::Entry& entry) {
    const size_t nameBytes = (entry.name.size() + 1) * sizeof(wchar_t);
    const size_t forwardedToBytes = (entry.forwardedTo.size() + 1) * sizeof(wchar_t);
    const size_t idSize = kEntryHeaderSize + nameBytes + forwardedToBytes;
    if (idSize > USHRT_MAX) {
        Log::Write(Log::Level::Error, L"Name too long for an item ID: %s", entry.name.c_str());
        return {};
    }
    auto pidl = Allocate(idSize);
    if (!pidl) {
        return {};
    }
    const EntryData data = { kEntrySignature, kEntryVersion, static_cast<WORD>(entry.kind),
        static_cast<WORD>(entry.list), entry.ordinal, entry.rva, entry.size, entry.characteristics };
    BYTE* bytes = BytesOf(pidl.get());
    memcpy(bytes + sizeof(USHORT), &data, sizeof(data));
    memcpy(bytes + kEntryHeaderSize, entry.name.c_str(), nameBytes);
    memcpy(bytes + kEntryHeaderSize + nameBytes, entry.forwardedTo.c_str(), forwardedToBytes);
    return pidl;
}

std::optional<ModuleContents::Entry> GetEntry(PCUIDLIST_RELATIVE pidl) {
    if (!pidl || pidl->mkid.cb < kEntryHeaderSize + 2 * sizeof(wchar_t)) {
        return std::nullopt;
    }
    EntryData data;
    memcpy(&data, reinterpret_cast<const BYTE*>(pidl) + sizeof(USHORT), sizeof(data));
    if (data.signature != kEntrySignature || data.version != kEntryVersion || !IsValidEntryKind(data)) {
        return std::nullopt;
    }
    // Both strings must end within the ID, so that reading them stays inside.
    const size_t stringBytes = pidl->mkid.cb - kEntryHeaderSize;
    if (stringBytes % sizeof(wchar_t) != 0) {
        return std::nullopt;
    }
    std::wstring strings(stringBytes / sizeof(wchar_t), L'\0');
    memcpy(strings.data(), reinterpret_cast<const BYTE*>(pidl) + kEntryHeaderSize, stringBytes);
    const size_t nameEnd = strings.find(L'\0');
    if (nameEnd == std::wstring::npos || nameEnd + 1 >= strings.size() ||
        strings.find(L'\0', nameEnd + 1) != strings.size() - 1) {
        return std::nullopt;
    }

    ModuleContents::Entry entry;
    entry.kind = static_cast<ModuleContents::Kind>(data.kind);
    entry.list = static_cast<ModuleContents::List>(data.list);
    entry.ordinal = data.ordinal;
    entry.rva = data.rva;
    entry.size = data.size;
    entry.characteristics = data.characteristics;
    entry.name = strings.substr(0, nameEnd);
    entry.forwardedTo = strings.substr(nameEnd + 1, strings.size() - nameEnd - 2);
    return entry;
}
} // namespace Pidl
