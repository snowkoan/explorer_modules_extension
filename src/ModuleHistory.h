#pragma once

#include "Loader.h"

#include <windows.h>
#include <wil/resource.h>
#include <optional>
#include <string>
#include <vector>

// Records the modules that load into and unload from this process, from the first time the folder is created until
// the process exits: who loaded each module, and which modules unloaded.
namespace ModuleHistory {

// A module that loaded or unloaded.
struct Event {
    bool loaded;
    std::wstring path;
    void* baseAddress;
    DWORD size;
    UINT64 loadTime;
    // 0 for loads.
    UINT64 unloadTime;
};

struct Unloaded {
    std::wstring path;
    void* baseAddress;
    DWORD size;
    UINT64 loadTime;
    UINT64 unloadTime;
    Loader::LoadReason reason;
    std::wstring loadedBy;
};

// Starts recording if it hasn't started. The loader calls into this DLL from then on, so this pins it: it stays
// loaded until the process exits.
void Start() noexcept;

// When the module at baseAddress loaded, as a UTC FILETIME, telling this load apart from other loads at the same
// address. The loader's own load time has the resolution of the system clock, so for loads it recorded, this is the
// precise time it recorded.
UINT64 LoadTimeOf(void* baseAddress, const Loader::Record& record);

// Who caused the module at baseAddress to load: the importing module for static imports, otherwise the modules on
// the stack when it loaded, nearest first. Empty if unknown, e.g. for a LoadLibrary before recording started.
std::wstring LoadedBy(void* baseAddress, const Loader::Record& record);

// The modules that unloaded in the last half hour, oldest first.
std::vector<Unloaded> RecentlyUnloaded();

// The recorded unload of the module loaded at baseAddress at loadTime.
std::optional<Unloaded> FindUnloaded(void* baseAddress, UINT64 loadTime);

// Called for each module that loads or unloads, with the loader lock held on the thread that loads or unloads it.
// The DllNotification restrictions apply, and listeners must not call ModuleHistory.
using Listener = void (*)(const Event& event, void* context);

namespace details {
void Unsubscribe(void* subscription);
}

// Closing it waits for a listener call that is running on another thread.
using UniqueSubscription = wil::unique_any<void*, decltype(&details::Unsubscribe), details::Unsubscribe>;

// Starts recording if it hasn't started.
UniqueSubscription Subscribe(Listener listener, void* context);
} // namespace ModuleHistory
