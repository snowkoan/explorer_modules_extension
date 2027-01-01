#include "CodeCheck.h"
#include "Log.h"

#include <psapi.h>
#include <algorithm>
#include <cstring>

namespace CodeCheck {
namespace {
// Runs of changed bytes closer than this are one place.
constexpr DWORD kMaxGap = 16;
// A hook overwrites the first instructions of a function with a jump: 5 bytes for a near jump, up to 14 for a far
// one.
constexpr DWORD kStartBytes = 16;
// Jumps to jumps followed at most, so that a loop of jumps ends.
constexpr int kMaxHops = 4;

// Reads size bytes at address with ReadProcessMemory, which fails rather than crashes if they aren't readable.
bool ReadAt(UINT64 address, void* buffer, size_t size) {
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), buffer, size, &read) &&
        read == size;
}

// Where the single jump instruction at address goes, or 0.
UINT64 DecodeJump([[maybe_unused]] UINT64 address) {
#if defined(_M_X64)
    // The code may end before the page does; read what is readable of the longest form.
    uint8_t code[16] = {};
    if (!ReadAt(address, code, sizeof(code)) && !ReadAt(address, code, 6)) {
        return 0;
    }
    auto read32 = [&](size_t at) {
        int32_t value;
        memcpy(&value, code + at, sizeof(value));
        return static_cast<INT64>(value);
    };
    auto read64 = [&](size_t at) {
        UINT64 value;
        memcpy(&value, code + at, sizeof(value));
        return value;
    };
    // jmp [rip + disp32], with or without a REX prefix: goes to the address stored there.
    auto indirect = [&](size_t length) {
        UINT64 target = 0;
        return ReadAt(address + length + read32(length - 4), &target, sizeof(target)) ? target : 0;
    };
    if (code[0] == 0xE9) { // jmp rel32
        return address + 5 + read32(1);
    }
    if (code[0] == 0xEB) { // jmp rel8
        return address + 2 + static_cast<int8_t>(code[1]);
    }
    if (code[0] == 0xFF && code[1] == 0x25) {
        return indirect(6);
    }
    if (code[0] == 0x48 && code[1] == 0xFF && code[2] == 0x25) {
        return indirect(7);
    }
    if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0) { // mov rax, imm64; jmp rax
        return read64(2);
    }
    if (code[0] == 0x49 && code[1] == 0xBB && code[10] == 0x41 && code[11] == 0xFF && code[12] == 0xE3) {
        return read64(2); // mov r11, imm64; jmp r11
    }
#endif
    return 0;
}
} // namespace

std::vector<Range> WrittenPages(UINT64 base, std::span<const Range> ranges) {
    SYSTEM_INFO system = {};
    GetSystemInfo(&system);
    const DWORD pageSize = system.dwPageSize;
    auto firstPage = [&](const Range& range) { return range.rva & ~(pageSize - 1); };

    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> pages;
    for (const Range& range : ranges) {
        for (DWORD page = firstPage(range); page < range.rva + range.size; page += pageSize) {
            PSAPI_WORKING_SET_EX_INFORMATION info = {};
            info.VirtualAddress = reinterpret_cast<void*>(base + page);
            pages.push_back(info);
        }
    }
    if (pages.empty()) {
        return {};
    }
    if (!QueryWorkingSetEx(GetCurrentProcess(), pages.data(), static_cast<DWORD>(pages.size() * sizeof(pages[0])))) {
        Log::Write(Log::Level::Warn, L"QueryWorkingSetEx failed: %lu", GetLastError());
        return {};
    }

    std::vector<Range> written;
    size_t index = 0;
    for (const Range& range : ranges) {
        bool previousWritten = false;
        for (DWORD page = firstPage(range); page < range.rva + range.size; page += pageSize, ++index) {
            // Pages that aren't in the working set report whether they are shared in another format.
            const auto& attributes = pages[index].VirtualAttributes;
            const bool shared = attributes.Valid ? attributes.Shared : attributes.Invalid.Shared;
            if (shared) {
                previousWritten = false;
                continue;
            }
            const DWORD start = std::max(page, range.rva);
            const DWORD end = std::min(page + pageSize, range.rva + range.size);
            if (previousWritten) {
                written.back().size = end - written.back().rva;
            } else {
                written.push_back({ start, end - start });
            }
            previousWritten = true;
        }
    }
    return written;
}

std::vector<Change> Compare(std::span<const uint8_t> memory, std::span<const uint8_t> file, DWORD rva,
    const std::vector<bool>& ignored) {
    std::vector<Change> changes;
    for (size_t i = 0; i < memory.size(); ++i) {
        const DWORD at = rva + static_cast<DWORD>(i);
        const uint8_t expected = i < file.size() ? file[i] : 0;
        if (memory[i] == expected || (at < ignored.size() && ignored[at])) {
            continue;
        }
        if (!changes.empty() && at - (changes.back().rva + changes.back().size) < kMaxGap) {
            changes.back().size = at + 1 - changes.back().rva;
            ++changes.back().changedBytes;
        } else {
            changes.push_back({ at, 1, 1 });
        }
    }
    return changes;
}

bool TouchesStart(const Change& change, DWORD rva) {
    return change.rva < rva + kStartBytes && rva < change.rva + change.size;
}

UINT64 JumpTarget(UINT64 address) {
    UINT64 target = DecodeJump(address);
    for (int hop = 1; target != 0 && hop < kMaxHops; ++hop) {
        const UINT64 next = DecodeJump(target);
        if (next == 0) {
            break;
        }
        target = next;
    }
    return target;
}
} // namespace CodeCheck
