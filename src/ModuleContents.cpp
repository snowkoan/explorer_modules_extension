#include "ModuleContents.h"
#include "CodeCheck.h"
#include "ImportCheck.h"
#include "Log.h"
#include "ModuleHelpers.h"

#include <LIEF/PE.hpp>
#include <wil/resource.h>
#include <algorithm>
#include <span>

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

// A loaded module, read from memory: where it is, and a copy of it.
struct Image {
    UINT64 base;
    std::vector<uint8_t> bytes;

    UINT64 size() const {
        return bytes.size();
    }
};

// Copies the module loaded from path at baseAddress, as it is in memory, or returns nullopt if it isn't loaded there
// anymore. It is copied with ReadProcessMemory, which fails rather than crashes if the module unloads meanwhile.
// Pages that can't be read are left zero.
std::optional<Image> ReadImage(const std::wstring& path, void* baseAddress) {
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
    return Image{ reinterpret_cast<UINT64>(baseAddress), std::move(image) };
}

// Parses only what is asked for. The section table is always read, and so are delay-loaded imports and the debug and
// load configuration directories.
LIEF::PE::ParserConfig Config(bool exports, bool imports, bool relocations) {
    LIEF::PE::ParserConfig config;
    config.parse_exports = exports;
    config.parse_imports = imports;
    config.parse_reloc = relocations;
    config.parse_rsrc = false;
    config.parse_signature = false;
    return config;
}

// LIEF reads the copy as a module laid out in memory, rather than as a file. It doesn't keep pointers into it.
std::unique_ptr<LIEF::PE::Binary> ParseImage(const Image& image, const LIEF::PE::ParserConfig& config) {
    return LIEF::PE::Parser::parse_from_memory(reinterpret_cast<uintptr_t>(image.bytes.data()), image.bytes.size(),
        config);
}

std::unique_ptr<LIEF::PE::Binary> ParseFile(const std::wstring& path, const LIEF::PE::ParserConfig& config) {
    auto bytes = ReadWholeFile(path);
    if (!bytes) {
        return nullptr;
    }
    auto binary = LIEF::PE::Parser::parse(std::move(*bytes), config);
    if (!binary) {
        Log::Write(Log::Level::Warn, L"Not a PE file: %s", path.c_str());
    }
    return binary;
}

// Where the code of a module read from memory differs from its file. Usually nothing writes to a module's code, not
// even the loader, so the file is only read if something did (CodeCheck::WrittenPages).
std::vector<CodeCheck::Change> CodeChangesOf(const LIEF::PE::Binary& binary, const Image& image,
    const std::wstring& path) {
    std::vector<CodeCheck::Range> code;
    for (const LIEF::PE::Section& section : binary.sections()) {
        const uint64_t rva = section.virtual_address();
        if ((section.characteristics() & IMAGE_SCN_MEM_EXECUTE) && rva < image.size()) {
            code.push_back({ static_cast<DWORD>(rva),
                static_cast<DWORD>(std::min<uint64_t>(section.virtual_size(), image.size() - rva)) });
        }
    }
    const auto written = CodeCheck::WrittenPages(image.base, code);
    if (written.empty()) {
        return {};
    }
    const auto file = ParseFile(path, Config(false, false, true));
    if (!file) {
        return {};
    }

    // The loader writes addresses into the module: at each place its relocations list, where it was loaded, and
    // into its import address tables, where the functions it imports are. Those bytes differ from the file anyway.
    std::vector<bool> ignored(image.size());
    auto ignore = [&](uint64_t rva, uint64_t size) {
        for (uint64_t at = rva; at < rva + size && at < ignored.size(); ++at) {
            ignored[at] = true;
        }
    };
    for (const LIEF::PE::Relocation& block : file->relocations()) {
        for (const LIEF::PE::RelocationEntry& entry : block.entries()) {
            // size() is in bits. ABS entries only pad blocks; give types LIEF doesn't know a pointer's worth.
            if (entry.type() != LIEF::PE::RelocationEntry::BASE_TYPES::ABS) {
                ignore(entry.address(), entry.size() != 0 ? entry.size() / 8 : 8);
            }
        }
    }
    if (const LIEF::PE::DataDirectory* iat = file->iat_dir()) {
        ignore(iat->RVA(), iat->size());
    }
    const uint64_t pointerSize = file->type() == LIEF::PE::PE_TYPE::PE32_PLUS ? 8 : 4;
    for (const LIEF::PE::DelayImport& import : file->delay_imports()) {
        for (const LIEF::PE::DelayImportEntry& entry : import.entries()) {
            ignore(entry.value(), pointerSize);
        }
    }

    std::vector<CodeCheck::Change> changes;
    const std::span<const uint8_t> memory(image.bytes);
    for (const CodeCheck::Range& range : written) {
        const LIEF::PE::Section* section = file->section_from_rva(range.rva);
        if (!section) {
            continue;
        }
        const auto content = section->content();
        const uint64_t offset = range.rva - section->virtual_address();
        const auto expected = offset < content.size()
            ? std::span<const uint8_t>(content.data() + offset, std::min<uint64_t>(range.size, content.size() - offset))
            : std::span<const uint8_t>();
        const auto found = CodeCheck::Compare(memory.subspan(range.rva, range.size), expected, range.rva, ignored);
        changes.insert(changes.end(), found.begin(), found.end());
    }
    return changes;
}

bool StartChanged(std::span<const CodeCheck::Change> changes, DWORD rva) {
    return std::ranges::any_of(changes, [&](const CodeCheck::Change& change) {
        return CodeCheck::TouchesStart(change, rva);
    });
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

std::vector<Entry> ExportsOf(const LIEF::PE::Binary& binary, const std::optional<Image>& image,
    std::span<const CodeCheck::Change> changes) {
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
        // GetProcAddress, and the imports the loader resolves after that, go somewhere else. One whose first bytes
        // were overwritten still goes where it should, but the code there now jumps elsewhere.
        if (image) {
            const bool hasCode = entry.forwardedTo.empty();
            entry.status = Status::Ok;
            if (hasCode && entry.rva >= image->size()) {
                entry.status = Status::Redirected;
                entry.address = image->base + entry.rva;
            } else if (hasCode && StartChanged(changes, entry.rva)) {
                entry.status = Status::Patched;
                entry.address = CodeCheck::JumpTarget(image->base + entry.rva);
            }
            if (entry.address != 0) {
                if (auto module = ModuleHelpers::FindLoadedModuleAt(entry.address)) {
                    entry.target = std::move(module->path);
                }
            }
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::vector<Entry> ImportsOf(const LIEF::PE::Binary& binary, const std::optional<Image>& image) {
    std::vector<Entry> entries;
    std::optional<ImportCheck::Checker> checker;
    if (image) {
        checker.emplace(image->base, image->size());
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

std::vector<Entry> SectionsOf(const LIEF::PE::Binary& binary, std::span<const CodeCheck::Change> changes) {
    std::vector<Entry> entries;
    for (const LIEF::PE::Section& source : binary.sections()) {
        Entry entry;
        entry.kind = Kind::Section;
        entry.name = ToWide(source.name());
        entry.rva = static_cast<DWORD>(source.virtual_address());
        entry.size = source.virtual_size();
        entry.characteristics = source.characteristics();
        for (const CodeCheck::Change& change : changes) {
            if (change.rva >= entry.rva && change.rva - entry.rva < entry.size) {
                ++entry.changes;
                entry.changedBytes += change.changedBytes;
            }
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

// A module, parsed from its memory if it is loaded, else, or if that fails, from its file.
struct Parsed {
    std::unique_ptr<LIEF::PE::Binary> binary;
    // Only if it was read from memory.
    std::optional<Image> image;
};

std::optional<Parsed> Parse(const std::wstring& path, void* baseAddress, bool loaded,
    const LIEF::PE::ParserConfig& config) {
    Parsed parsed;
    if (loaded) {
        parsed.image = ReadImage(path, baseAddress);
        if (parsed.image) {
            parsed.binary = ParseImage(*parsed.image, config);
        }
        if (!parsed.binary) {
            Log::Write(Log::Level::Info, L"Cannot read %s from memory; reading its file", path.c_str());
            parsed.image.reset();
        }
    }
    if (!parsed.binary) {
        parsed.binary = ParseFile(path, config);
    }
    if (!parsed.binary) {
        return std::nullopt;
    }
    return parsed;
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
    const auto parsed = Parse(path, baseAddress, loaded, Config(list == List::Exports, list == List::Imports, false));
    if (!parsed) {
        return std::nullopt;
    }
    const auto& [binary, image] = *parsed;
    std::vector<CodeCheck::Change> changes;
    if (image && list != List::Imports) {
        changes = CodeChangesOf(*binary, *image, path);
    }
    switch (list) {
    case List::Exports:
        return ExportsOf(*binary, image, changes);
    case List::Imports:
        return ImportsOf(*binary, image);
    default:
        return SectionsOf(*binary, changes);
    }
}

std::optional<MemoryMap> ReadMemoryMap(const std::wstring& path, void* baseAddress, bool loaded) {
    const auto parsed = Parse(path, baseAddress, loaded, Config(false, false, false));
    if (!parsed) {
        return std::nullopt;
    }
    const auto& [binary, image] = *parsed;
    MemoryMap map;
    map.imageSize = binary->optional_header().sizeof_image();
    if (image) {
        map.changes = CodeChangesOf(*binary, *image, path);
    }
    map.sections = SectionsOf(*binary, map.changes);
    return map;
}

std::optional<Protections> ReadProtections(const std::wstring& path) {
    using LIEF::PE::OptionalHeader;
    const auto binary = ParseFile(path, Config(false, false, false));
    if (!binary) {
        return std::nullopt;
    }
    const OptionalHeader& header = binary->optional_header();
    Protections protections;
    protections.is64Bit = binary->type() == LIEF::PE::PE_TYPE::PE32_PLUS;
    protections.aslr = header.has(OptionalHeader::DLL_CHARACTERISTICS::DYNAMIC_BASE);
    protections.highEntropyAslr = header.has(OptionalHeader::DLL_CHARACTERISTICS::HIGH_ENTROPY_VA);
    protections.cfg = header.has(OptionalHeader::DLL_CHARACTERISTICS::GUARD_CF);
    // The linker records CET compatibility in a debug directory entry, since the header had no flags left.
    for (const LIEF::PE::Debug& debug : binary->debug()) {
        if (const auto* extended = debug.as<LIEF::PE::ExDllCharacteristics>()) {
            protections.cet = extended->has(LIEF::PE::ExDllCharacteristics::CHARACTERISTICS::CET_COMPAT);
        }
    }
    return protections;
}

std::optional<Hooks> FindHooks(const std::wstring& path, void* baseAddress) {
    const auto image = ReadImage(path, baseAddress);
    const auto binary = image ? ParseImage(*image, Config(true, true, false)) : nullptr;
    if (!binary) {
        return std::nullopt;
    }
    const auto changes = CodeChangesOf(*binary, *image, path);
    Hooks hooks;
    for (const Entry& import : ImportsOf(*binary, image)) {
        hooks.redirectedImports += import.status == Status::Redirected;
    }
    const auto exports = ExportsOf(*binary, image, changes);
    for (const Entry& exported : exports) {
        hooks.redirectedExports += exported.status == Status::Redirected;
        hooks.patchedExports += exported.status == Status::Patched;
    }
    for (const CodeCheck::Change& change : changes) {
        const bool atExport = std::ranges::any_of(exports, [&](const Entry& exported) {
            return exported.status == Status::Patched && CodeCheck::TouchesStart(change, exported.rva);
        });
        hooks.otherCodeChanges += !atExport;
    }
    return hooks;
}
} // namespace ModuleContents
