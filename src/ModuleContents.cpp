#include "ModuleContents.h"
#include "ImportCheck.h"
#include "Log.h"
#include "ModuleHelpers.h"

#include <LIEF/PE.hpp>
#include <wil/resource.h>
#include <algorithm>

namespace ModuleContents {
namespace {
// Larger files aren't modules anyone loads; don't read them into memory.
constexpr LONGLONG kMaxFileSize = 1LL << 30;

std::optional<std::vector<uint8_t>> ReadWholeFile(const std::wstring& path) {
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size = {};
    if (!file || !GetFileSizeEx(file.get(), &size) || size.QuadPart > kMaxFileSize) {
        Log::Write(Log::Level::Warn, L"Cannot read %s: %lu", path.c_str(), GetLastError());
        return std::nullopt;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) ||
        read != bytes.size()) {
        Log::Write(Log::Level::Warn, L"Cannot read %s: %lu", path.c_str(), GetLastError());
        return std::nullopt;
    }
    return bytes;
}

bool IsReadable(DWORD protection) {
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
        PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (protection & kReadable) && !(protection & PAGE_GUARD);
}

// A copy of the module loaded from path at baseAddress, as it is in memory, or nullopt if it isn't loaded there
// anymore. It is copied with ReadProcessMemory, which fails rather than crashes if the module unloads meanwhile.
// Pages that can't be read are left zero.
std::optional<std::vector<uint8_t>> ReadImage(const std::wstring& path, void* baseAddress) {
    const auto module = ModuleHelpers::FindLoadedModule(path);
    if (!module || module->baseAddress != baseAddress || module->size > kMaxFileSize) {
        return std::nullopt;
    }
    auto base = static_cast<const BYTE*>(baseAddress);
    std::vector<uint8_t> image(module->size);
    for (size_t offset = 0; offset < image.size();) {
        MEMORY_BASIC_INFORMATION region = {};
        if (!VirtualQuery(base + offset, &region, sizeof(region)) || region.AllocationBase != baseAddress) {
            return std::nullopt;
        }
        const size_t regionEnd = std::min(image.size(),
            static_cast<size_t>(static_cast<const BYTE*>(region.BaseAddress) + region.RegionSize - base));
        if (region.State == MEM_COMMIT && IsReadable(region.Protect)) {
            SIZE_T read = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), base + offset, image.data() + offset, regionEnd - offset,
                &read) || read != regionEnd - offset) {
                return std::nullopt;
            }
        }
        offset = regionEnd;
    }
    return image;
}

// The module, when it is read from memory.
struct Image {
    UINT64 base;
    UINT64 size;
};

// PE files store names as bytes; they are ASCII in practice.
std::wstring ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    std::wstring wide(MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(),
        static_cast<int>(wide.size()));
    return wide;
}

std::vector<Entry> ExportsOf(const LIEF::PE::Binary& binary, const std::optional<Image>& image) {
    std::vector<Entry> entries;
    const LIEF::PE::Export* exports = binary.get_export();
    if (!exports) {
        return entries;
    }
    for (const LIEF::PE::ExportEntry& source : exports->entries()) {
        Entry entry;
        entry.kind = Kind::Export;
        entry.ordinal = source.ordinal();
        entry.rva = source.address();
        entry.name = ToWide(source.name());
        // A forwarded export's address points to the text of what it forwards to. LIEF splits that text for named
        // exports; for exports with only an ordinal, it leaves the text as the name.
        if (source.is_forwarded()) {
            entry.forwardedTo = ToWide(source.forward_information().key());
            entry.rva = 0;
        } else if (source.is_extern()) {
            entry.forwardedTo = std::move(entry.name);
            entry.name.clear();
            entry.rva = 0;
        }
        // Every export is part of its module. One that points outside was rewritten in memory, to make
        // GetProcAddress, and the imports the loader resolves after that, go somewhere else.
        if (image) {
            entry.status = entry.forwardedTo.empty() && entry.rva >= image->size ? Status::Redirected : Status::Ok;
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<Entry> ImportsOf(const LIEF::PE::Binary& binary, const std::optional<Image>& image) {
    std::vector<Entry> entries;
    std::optional<ImportCheck::Checker> checker;
    if (image) {
        checker.emplace(image->base, image->size);
    }
    // In memory, an import address table entry holds where the calls go; in the file, it is only a placeholder.
    auto add = [&](const std::string& module, const auto& source, uint64_t rva, uint64_t address, bool delayLoaded) {
        Entry entry;
        entry.kind = Kind::Import;
        entry.module = ToWide(module);
        if (source.is_ordinal()) {
            entry.ordinal = source.ordinal();
        } else {
            entry.name = ToWide(source.name());
        }
        entry.rva = static_cast<DWORD>(rva);
        entry.delayLoaded = delayLoaded;
        if (checker) {
            entry.address = address;
            checker->Check(entry);
        }
        entries.push_back(std::move(entry));
    };
    for (const LIEF::PE::Import& import : binary.imports()) {
        for (const LIEF::PE::ImportEntry& source : import.entries()) {
            add(import.name(), source, source.iat_address(), source.iat_value(), false);
        }
    }
    // A delay-loaded import's value is where its import address table entry is.
    for (const LIEF::PE::DelayImport& import : binary.delay_imports()) {
        for (const LIEF::PE::DelayImportEntry& source : import.entries()) {
            add(import.name(), source, source.value(), source.iat_value(), true);
        }
    }
    return entries;
}

std::vector<Entry> SectionsOf(const LIEF::PE::Binary& binary) {
    std::vector<Entry> entries;
    for (const LIEF::PE::Section& source : binary.sections()) {
        Entry entry;
        entry.kind = Kind::Section;
        entry.name = ToWide(source.name());
        entry.rva = static_cast<DWORD>(source.virtual_address());
        entry.size = source.virtual_size();
        entry.characteristics = source.characteristics();
        entries.push_back(std::move(entry));
    }
    return entries;
}
} // namespace

const wchar_t* ListName(List list) {
    switch (list) {
    case List::Exports:
        return L"Exports";
    case List::Imports:
        return L"Imports";
    default:
        return L"Sections";
    }
}

Entry ListEntry(List list) {
    Entry entry;
    entry.kind = Kind::List;
    entry.list = list;
    entry.name = ListName(list);
    return entry;
}

std::optional<std::vector<Entry>> ReadList(const std::wstring& path, void* baseAddress, bool loaded, List list) {
    // Parse only what the list needs; the section table is always read, and so are delay-loaded imports.
    LIEF::PE::ParserConfig config;
    config.parse_exports = list == List::Exports;
    config.parse_imports = list == List::Imports;
    config.parse_rsrc = false;
    config.parse_reloc = false;
    config.parse_signature = false;

    std::unique_ptr<LIEF::PE::Binary> binary;
    std::optional<Image> image;
    if (loaded) {
        // LIEF reads the copy as a module laid out in memory, rather than as a file. It doesn't keep pointers into
        // it, so the copy only has to last while it parses.
        if (const auto bytes = ReadImage(path, baseAddress)) {
            binary = LIEF::PE::Parser::parse_from_memory(reinterpret_cast<uintptr_t>(bytes->data()), bytes->size(),
                config);
            image = Image{ reinterpret_cast<UINT64>(baseAddress), bytes->size() };
        }
        if (!binary) {
            Log::Write(Log::Level::Info, L"Cannot read %s from memory; reading its file", path.c_str());
            image.reset();
        }
    }
    if (!binary) {
        auto bytes = ReadWholeFile(path);
        if (!bytes) {
            return std::nullopt;
        }
        binary = LIEF::PE::Parser::parse(std::move(*bytes), config);
    }
    if (!binary) {
        Log::Write(Log::Level::Warn, L"Not a PE file: %s", path.c_str());
        return std::nullopt;
    }
    switch (list) {
    case List::Exports:
        return ExportsOf(*binary, image);
    case List::Imports:
        return ImportsOf(*binary, image);
    default:
        return SectionsOf(*binary);
    }
}
} // namespace ModuleContents
