#include "Pidl.h"
#include "Log.h"

#include <algorithm>
#include <array>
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

bool IsValidEntry(const EntryData& data) {
    using ModuleContents::Kind;
    using ModuleContents::Status;
    if (data.status > static_cast<WORD>(Status::Patched) || data.delayLoaded > 1) {
        return false;
    }
    switch (static_cast<Kind>(data.kind)) {
    case Kind::List:
        return std::ranges::any_of(ModuleContents::kLists,
            [&](ModuleContents::List list) { return data.list == static_cast<WORD>(list); });
    case Kind::Export:
    case Kind::Section:
    case Kind::Import:
        return true;
    default:
        return false;
    }
}

// An entry's strings, in the order they are stored.
constexpr size_t kEntryStringCount = 4;

// Splits the strings stored after an entry's header. nullopt unless there are exactly kEntryStringCount, each
// NUL-terminated within the ID, so that reading them stays inside.
std::optional<std::array<std::wstring, kEntryStringCount>> SplitEntryStrings(PCUIDLIST_RELATIVE pidl) {
    const size_t stringBytes = pidl->mkid.cb - kEntryHeaderSize;
    if (stringBytes % sizeof(wchar_t) != 0) {
        return std::nullopt;
    }
    std::wstring strings(stringBytes / sizeof(wchar_t), L'\0');
    memcpy(strings.data(), reinterpret_cast<const BYTE*>(pidl) + kEntryHeaderSize, stringBytes);
    std::array<std::wstring, kEntryStringCount> split;
    size_t start = 0;
    for (auto& string : split) {
        const size_t end = strings.find(L'\0', start);
        if (end == std::wstring::npos) {
            return std::nullopt;
        }
        string = strings.substr(start, end - start);
        start = end + 1;
    }
    if (start != strings.size()) {
        return std::nullopt;
    }
    return split;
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
    const std::wstring* const strings[kEntryStringCount] = { &entry.name, &entry.forwardedTo, &entry.module,
        &entry.target };
    size_t idSize = kEntryHeaderSize;
    for (const std::wstring* string : strings) {
        idSize += (string->size() + 1) * sizeof(wchar_t);
    }
    if (idSize > USHRT_MAX) {
        Log::Write(Log::Level::Error, L"Name too long for an item ID: %s", entry.name.c_str());
        return {};
    }
    auto pidl = Allocate(idSize);
    if (!pidl) {
        return {};
    }
    const EntryData data = { kEntrySignature, kEntryVersion, static_cast<WORD>(entry.kind),
        static_cast<WORD>(entry.list), entry.ordinal, entry.rva, entry.size, entry.characteristics, entry.address,
        static_cast<WORD>(entry.status), static_cast<WORD>(entry.delayLoaded), entry.changes, entry.changedBytes };
    BYTE* bytes = BytesOf(pidl.get());
    memcpy(bytes + sizeof(USHORT), &data, sizeof(data));
    size_t offset = kEntryHeaderSize;
    for (const std::wstring* string : strings) {
        const size_t stringBytes = (string->size() + 1) * sizeof(wchar_t);
        memcpy(bytes + offset, string->c_str(), stringBytes);
        offset += stringBytes;
    }
    return pidl;
}

std::optional<ModuleContents::Entry> GetEntry(PCUIDLIST_RELATIVE pidl) {
    if (!pidl || pidl->mkid.cb < kEntryHeaderSize) {
        return std::nullopt;
    }
    EntryData data;
    memcpy(&data, reinterpret_cast<const BYTE*>(pidl) + sizeof(USHORT), sizeof(data));
    if (data.signature != kEntrySignature || data.version != kEntryVersion || !IsValidEntry(data)) {
        return std::nullopt;
    }
    auto strings = SplitEntryStrings(pidl);
    if (!strings) {
        return std::nullopt;
    }

    ModuleContents::Entry entry;
    entry.kind = static_cast<ModuleContents::Kind>(data.kind);
    entry.list = static_cast<ModuleContents::List>(data.list);
    entry.ordinal = data.ordinal;
    entry.rva = data.rva;
    entry.size = data.size;
    entry.characteristics = data.characteristics;
    entry.address = data.address;
    entry.status = static_cast<ModuleContents::Status>(data.status);
    entry.delayLoaded = data.delayLoaded != 0;
    entry.changes = data.changes;
    entry.changedBytes = data.changedBytes;
    entry.name = std::move((*strings)[0]);
    entry.forwardedTo = std::move((*strings)[1]);
    entry.module = std::move((*strings)[2]);
    entry.target = std::move((*strings)[3]);
    return entry;
}
} // namespace Pidl
