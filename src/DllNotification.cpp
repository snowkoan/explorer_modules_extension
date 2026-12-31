#include "DllNotification.h"
#include "Log.h"

namespace DllNotification {
namespace {
struct LoaderFunctions {
    LdrRegisterDllNotification_t registerNotification = nullptr;
    LdrUnregisterDllNotification_t unregisterNotification = nullptr;
};

const LoaderFunctions& GetLoaderFunctions() {
    static const LoaderFunctions functions = [] {
        LoaderFunctions result;
        if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
            result.registerNotification = reinterpret_cast<LdrRegisterDllNotification_t>(
                GetProcAddress(ntdll, "LdrRegisterDllNotification"));
            result.unregisterNotification = reinterpret_cast<LdrUnregisterDllNotification_t>(
                GetProcAddress(ntdll, "LdrUnregisterDllNotification"));
        }
        return result;
    }();
    return functions;
}
} // namespace

namespace details {
void Unregister(void* cookie) {
    GetLoaderFunctions().unregisterNotification(cookie);
}
} // namespace details

UniqueRegistration Register(PLDR_DLL_NOTIFICATION_FUNCTION callback, void* context) {
    const auto& functions = GetLoaderFunctions();
    if (!functions.registerNotification || !functions.unregisterNotification) {
        Log::Write(Log::Level::Error, L"LdrRegisterDllNotification is not available");
        return {};
    }
    void* cookie = nullptr;
    NTSTATUS status = functions.registerNotification(0, callback, context, &cookie);
    if (status != 0) { // STATUS_SUCCESS
        Log::Write(Log::Level::Error, L"LdrRegisterDllNotification failed: 0x%08X", status);
        return {};
    }
    return UniqueRegistration(cookie);
}
} // namespace DllNotification
