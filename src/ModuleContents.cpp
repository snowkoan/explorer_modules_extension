#include "ModuleContents.h"
#include "Log.h"

#include <LIEF/PE.hpp>
#include <wil/resource.h>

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

std::vector<Entry> ExportsOf(const LIEF::PE::Binary& binary) {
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
        entries.push_back(std::move(entry));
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
    return list == List::Sections ? L"Sections" : L"Exports";
}

Entry ListEntry(List list) {
    Entry entry;
    entry.kind = Kind::List;
    entry.list = list;
    entry.name = ListName(list);
    return entry;
}

std::optional<std::vector<Entry>> ReadList(const std::wstring& path, List list) {
    auto bytes = ReadWholeFile(path);
    if (!bytes) {
        return std::nullopt;
    }
    // Parse only what the list needs; the section table is always read.
    LIEF::PE::ParserConfig config;
    config.parse_exports = list == List::Exports;
    config.parse_imports = false;
    config.parse_rsrc = false;
    config.parse_reloc = false;
    config.parse_signature = false;
    std::unique_ptr<LIEF::PE::Binary> binary = LIEF::PE::Parser::parse(std::move(*bytes), config);
    if (!binary) {
        Log::Write(Log::Level::Warn, L"Not a PE file: %s", path.c_str());
        return std::nullopt;
    }
    return list == List::Exports ? ExportsOf(*binary) : SectionsOf(*binary);
}
} // namespace ModuleContents
