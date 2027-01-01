#pragma once

#include <windows.h>
#include <cstdint>
#include <span>
#include <vector>

// Finds where a loaded module's code differs from its file. Hooks that overwrite the start of a function with a jump
// to their own code ("inline" hooks, such as Detours') do that, and so do breakpoints that a debugger sets and
// hotpatches. It doesn't read the module's headers: ModuleContents passes in its sections, and what the loader
// changes.
namespace CodeCheck {
// Part of a module, relative to its base address.
struct Range {
    DWORD rva;
    DWORD size;
};

// The pages of the ranges of the module loaded at base that this process wrote to, with adjacent pages merged (but
// not across ranges). A module's pages are shared with its file until something writes to them, even the same bytes;
// that makes a private copy. So only these pages can differ from the file. Empty if the working set can't be queried.
std::vector<Range> WrittenPages(UINT64 base, std::span<const Range> ranges);

// A place where the code differs: a run of changed bytes, with runs fewer than 16 bytes apart merged, so that one
// overwritten instruction sequence is one place.
struct Change {
    DWORD rva;
    DWORD size;
    // How many of its bytes differ; the rest are between runs.
    DWORD changedBytes;
};

// Compares memory, the module's bytes from rva on, with file, what its file has there. The file may have fewer bytes:
// the rest of a section is zero in memory. Bytes whose RVA ignored is true for, which the loader changes, don't count.
std::vector<Change> Compare(std::span<const uint8_t> memory, std::span<const uint8_t> file, DWORD rva,
    const std::vector<bool>& ignored);

// Whether change overlaps the first bytes of code at rva, the ones a hook overwrites to jump elsewhere.
bool TouchesStart(const Change& change, DWORD rva);

// Where the jump at address goes, following jumps to jumps, such as the relays hook libraries put near the hooked
// function. 0 if there's no jump at address that this recognizes. Only x64 code is decoded.
UINT64 JumpTarget(UINT64 address);
} // namespace CodeCheck
