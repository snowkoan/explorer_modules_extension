#include "Loader.h"
#include "NtDll.h"

namespace Loader {
namespace {
LdrFindEntryForAddress_t FindEntryFunction() {
    static const auto function = reinterpret_cast<LdrFindEntryForAddress_t>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrFindEntryForAddress"));
    return function;
}

// Copies loader data that the loader may free at any time: ReadProcessMemory fails, rather than faults, if the
// memory is gone.
bool Copy(const void* address, void* buffer, size_t size) {
    SIZE_T copied = 0;
    return address && ReadProcessMemory(GetCurrentProcess(), address, buffer, size, &copied) && copied == size;
}

template <typename T>
bool Copy(const void* address, T& value) {
    return Copy(address, &value, sizeof(value));
}

// A copy of the entry of the module at baseAddress. If the module unloads meanwhile, its entry may be freed and
// reused; the base address check rejects it then.
std::optional<LDR_MODULE_ENTRY> CopyEntry(void* baseAddress) {
    const auto findEntry = FindEntryFunction();
    LDR_MODULE_ENTRY* entry = nullptr;
    LDR_MODULE_ENTRY copy = {};
    if (!findEntry || !baseAddress || findEntry(baseAddress, &entry) < 0 || !Copy(entry, copy) ||
        copy.DllBase != baseAddress) {
        return std::nullopt;
    }
    return copy;
}
} // namespace

std::optional<Record> Read(void* baseAddress) {
    const auto entry = CopyEntry(baseAddress);
    if (!entry) {
        return std::nullopt;
    }
    LDR_DDAG_NODE_START node = {};
    Record record = {};
    record.loadTime = static_cast<UINT64>(entry->LoadTime.QuadPart);
    record.reason = static_cast<LoadReason>(entry->LoadReason);
    record.parentBase = entry->ParentDllBase;
    record.loadCount = Copy(entry->DdagNode, node) ? node.LoadCount : 0;
    record.processStaticImport = (entry->Flags & LDR_ENTRY_PROCESS_STATIC_IMPORT) != 0;
    return record;
}

std::wstring BaseNameOf(void* baseAddress) {
    const auto entry = CopyEntry(baseAddress);
    if (!entry) {
        return {};
    }
    std::wstring name(entry->BaseDllName.Length / sizeof(wchar_t), L'\0');
    if (!Copy(entry->BaseDllName.Buffer, name.data(), name.size() * sizeof(wchar_t))) {
        return {};
    }
    return name;
}
} // namespace Loader
