#pragma once

#include "NtDll.h"

#include <wil/resource.h>

// Notifications of modules loading into and unloading from this process, through the undocumented
// LdrRegisterDllNotification. Callbacks run on the thread that loads or unloads the module, with the loader lock
// held: they must return quickly, must not load modules or wait on other threads, and should only call into
// ntdll and kernel32.
namespace DllNotification {
namespace details {
void Unregister(void* cookie);
}

// Unregistering waits for a callback that is running on another thread, so the callback's context can be
// destroyed once the registration is closed.
using UniqueRegistration = wil::unique_any<void*, decltype(&details::Unregister), details::Unregister>;

// Returns an empty registration if the loader doesn't support notifications.
UniqueRegistration Register(PLDR_DLL_NOTIFICATION_FUNCTION callback, void* context);
} // namespace DllNotification
