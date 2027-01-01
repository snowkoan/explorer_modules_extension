#pragma once

#include <string>
#include <vector>

// Why Explorer loads a module, as far as the registry says: the COM classes that the module implements (their
// InprocServer32 key names its file), and the places where Explorer looks for extensions, such as the context menu
// handlers of all files, that name those classes. Most modules that Explorer loads on its own are found this way.
//
// Reads the registry only through the predefined keys (HKEY_CLASSES_ROOT, HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER),
// which the tests redirect with RegOverridePredefKey.
namespace Registrations {
struct Result {
    // The kinds of places, such as "Context menu" or "Icon overlay", in a fixed order, each once.
    std::vector<const wchar_t*> extensionPoints;
    // The names of the module's COM classes, or their CLSIDs if they have none, sorted.
    std::vector<std::wstring> classes;
};

// The registrations that name the module file at path. The first call reads what it needs from the registry, which
// takes a moment: there are thousands of classes and file types. Later calls use that, until Refresh. Thread-safe.
Result Find(const std::wstring& path);

// Makes the next Find read the registry again.
void Refresh();
} // namespace Registrations
