#include "ModuleHistory.h"
#include "DllNotification.h"
#include "Log.h"

#include <wil/result_macros.h>
#include <wil/win32_helpers.h>
#include <algorithm>
#include <deque>
#include <initializer_list>
#include <list>
#include <map>

namespace ModuleHistory {
namespace {
// Unloaded modules are kept for the folder to show for this long, and at most this many.
constexpr UINT64 kUnloadedLifetime = 30 * wil::filetime_duration::one_minute;
constexpr size_t kMaxUnloaded = 100;
// Enough callers to tell where a load came from, and few enough for a column.
constexpr size_t kMaxCallers = 4;
constexpr wchar_t kCallerSeparator[] = L" \u2190 ";

struct Subscriber {
    Listener listener;
    void* context;
};

struct Load {
    // The loader's load time, which has the resolution of the system clock: a module unloaded and loaded again
    // within one tick has the same one.
    UINT64 loaderTime;
    // When this recorded the load, precisely.
    UINT64 time;
    std::wstring callers;
};

struct State {
    // Notification callbacks take this with the loader lock held, so nothing may wait for the loader while
    // holding it.
    wil::srwlock lock;
    // Modules loaded since recording started, by base address.
    std::map<void*, Load> loads;
    std::deque<Unloaded> unloaded;
    std::list<Subscriber> subscribers;

    // Set before notifications start, and read-only after.
    void* thisModule = nullptr;
    // Stack frames in these modules don't tell who loaded a module: they are the loader and LoadLibrary itself.
    std::vector<void*> loaderModules;
    DllNotification::UniqueRegistration registration;
};

// Never destroyed: modules can still unload while the process exits, after static destructors have run.
State& GetState() {
    static State* const state = new State();
    return *state;
}

UINT64 Now() {
    FILETIME now = {};
    GetSystemTimePreciseAsFileTime(&now);
    return wil::filetime::to_int64(now);
}

void* ModuleOf(void* address) {
    void* base = nullptr;
    return RtlPcToFileHeader(address, &base);
}

// The modules on the stack of the load being reported, nearest first: whatever called LoadLibrary, and its callers.
std::wstring CallersOfLoad(const State& state) {
    void* frames[64];
    const USHORT count = RtlCaptureStackBackTrace(0, ARRAYSIZE(frames), frames, nullptr);
    // The innermost frames are this callback's.
    USHORT frame = 0;
    while (frame < count && ModuleOf(frames[frame]) == state.thisModule) {
        ++frame;
    }
    std::vector<void*> callers;
    for (; frame < count && callers.size() < kMaxCallers; ++frame) {
        void* module = ModuleOf(frames[frame]);
        if (module && std::ranges::find(state.loaderModules, module) == state.loaderModules.end() &&
            std::ranges::find(callers, module) == callers.end()) {
            callers.push_back(module);
        }
    }
    std::wstring text;
    for (void* module : callers) {
        const std::wstring name = Loader::BaseNameOf(module);
        if (!name.empty()) {
            text += (text.empty() ? L"" : kCallerSeparator) + name;
        }
    }
    return text;
}

bool IsStaticImport(Loader::LoadReason reason) {
    return reason == Loader::LoadReason::StaticImport || reason == Loader::LoadReason::StaticForwarder;
}

void Notify(const State& state, const Event& event) {
    for (const auto& subscriber : state.subscribers) {
        subscriber.listener(event, subscriber.context);
    }
}

// Runs on the thread that loads or unloads the module, with the loader lock held (DllNotification.h).
VOID CALLBACK OnDllNotification(ULONG reason, PCLDR_DLL_NOTIFICATION_DATA data, PVOID) {
    try {
        auto& state = GetState();
        // Load and unload notifications have the same layout.
        const auto& module = data->Loaded;
        Event event = {};
        event.loaded = reason == LDR_DLL_NOTIFICATION_REASON_LOADED;
        event.path.assign(module.FullDllName->Buffer, module.FullDllName->Length / sizeof(wchar_t));
        event.baseAddress = module.DllBase;
        event.size = module.SizeOfImage;
        const auto record = Loader::Read(module.DllBase);

        if (event.loaded) {
            event.loadTime = Now();
            std::wstring callers = CallersOfLoad(state);
            auto lock = state.lock.lock_exclusive();
            state.loads.insert_or_assign(event.baseAddress,
                Load{ record ? record->loadTime : 0, event.loadTime, std::move(callers) });
            Notify(state, event);
            return;
        }

        // LoadTimeOf and LoadedBy take the lock themselves, so call them before taking it below. Nothing can change
        // the recorded load in between: other loads and unloads wait for the loader lock, which this thread holds.
        event.loadTime = record ? LoadTimeOf(event.baseAddress, *record) : 0;
        event.unloadTime = Now();
        Unloaded unloaded = { event.path, event.baseAddress, event.size, event.loadTime, event.unloadTime,
            record ? record->reason : Loader::LoadReason::Unknown, record ? LoadedBy(event.baseAddress, *record) : L"" };
        auto lock = state.lock.lock_exclusive();
        state.loads.erase(event.baseAddress);
        state.unloaded.push_back(std::move(unloaded));
        if (state.unloaded.size() > kMaxUnloaded) {
            state.unloaded.pop_front();
        }
        Notify(state, event);
    } catch (...) {
        // Out of memory: the history misses this module.
    }
}

bool StartRecording() try {
    auto& state = GetState();
    // Once registered, the loader calls OnDllNotification for every load and unload, so this DLL must never unload.
    HMODULE thisModule = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&StartRecording), &thisModule)) {
        Log::Write(Log::Level::Error, L"Cannot pin this module, so the module history is off: %lu", GetLastError());
        return false;
    }
    state.thisModule = thisModule;
    for (const wchar_t* name : { L"ntdll.dll", L"kernelbase.dll", L"kernel32.dll", L"win32u.dll" }) {
        if (HMODULE module = GetModuleHandleW(name)) {
            state.loaderModules.push_back(module);
        }
    }
    state.registration = DllNotification::Register(OnDllNotification, nullptr);
    return true;
} catch (...) {
    LOG_CAUGHT_EXCEPTION();
    return false;
}
} // namespace

void Start() noexcept {
    [[maybe_unused]] static const bool started = StartRecording();
}

UINT64 LoadTimeOf(void* baseAddress, const Loader::Record& record) {
    // The recorded load at this address is this one if the loader's times match. Otherwise the module loaded before
    // recording started, and the loader's time is all there is.
    auto& state = GetState();
    auto lock = state.lock.lock_shared();
    const auto load = state.loads.find(baseAddress);
    return load != state.loads.end() && load->second.loaderTime == record.loadTime ? load->second.time
                                                                                    : record.loadTime;
}

std::wstring LoadedBy(void* baseAddress, const Loader::Record& record) {
    // The stack of a static import shows who loaded its importer, which the importer's own row tells.
    if (IsStaticImport(record.reason) && record.parentBase) {
        if (std::wstring importer = Loader::BaseNameOf(record.parentBase); !importer.empty()) {
            return importer;
        }
    }
    auto& state = GetState();
    {
        auto lock = state.lock.lock_shared();
        const auto load = state.loads.find(baseAddress);
        if (load != state.loads.end() && load->second.loaderTime == record.loadTime && !load->second.callers.empty()) {
            return load->second.callers;
        }
    }
    return record.parentBase ? Loader::BaseNameOf(record.parentBase) : std::wstring();
}

std::vector<Unloaded> RecentlyUnloaded() {
    const UINT64 oldest = Now() - kUnloadedLifetime;
    auto& state = GetState();
    auto lock = state.lock.lock_shared();
    std::vector<Unloaded> result;
    for (const auto& unloaded : state.unloaded) {
        if (unloaded.unloadTime >= oldest) {
            result.push_back(unloaded);
        }
    }
    return result;
}

std::optional<Unloaded> FindUnloaded(void* baseAddress, UINT64 loadTime) {
    auto& state = GetState();
    auto lock = state.lock.lock_shared();
    for (const auto& unloaded : state.unloaded) {
        if (unloaded.baseAddress == baseAddress && unloaded.loadTime == loadTime) {
            return unloaded;
        }
    }
    return std::nullopt;
}

namespace details {
void Unsubscribe(void* subscription) {
    auto& state = GetState();
    auto lock = state.lock.lock_exclusive();
    state.subscribers.remove_if([&](const Subscriber& subscriber) { return &subscriber == subscription; });
}
} // namespace details

UniqueSubscription Subscribe(Listener listener, void* context) {
    Start();
    auto& state = GetState();
    auto lock = state.lock.lock_exclusive();
    state.subscribers.push_back({ listener, context });
    return UniqueSubscription(&state.subscribers.back());
}
} // namespace ModuleHistory
