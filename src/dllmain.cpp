#include "ModuleFolder.h"
#include "IidNames.h"
#include "Log.h"

#include <shlobj.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>
#include <wrl/module.h>
#include <string>

using Microsoft::WRL::InProc;
using Microsoft::WRL::Module;

namespace {
// Registration is per user, in HKEY_CURRENT_USER, so it needs no administrator rights.
constexpr wchar_t kClassesKey[] = L"Software\\Classes\\CLSID\\";
constexpr wchar_t kThisPcNamespaceKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace\\";
// CATID_BrowsableShellExt: the class is a namespace extension that can be browsed.
constexpr wchar_t kBrowsableCategory[] = L"\\Implemented Categories\\{00021490-0000-0000-C000-000000000046}";

std::wstring ClsidString() {
    wchar_t text[40] = {};
    StringFromGUID2(CLSID_ModuleFolder, text, ARRAYSIZE(text));
    return text;
}

HRESULT SetValue(const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    RETURN_IF_WIN32_ERROR(RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))));
    return S_OK;
}

HRESULT SetValue(const std::wstring& key, const wchar_t* name, DWORD value) {
    RETURN_IF_WIN32_ERROR(RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_DWORD, &value, sizeof(value)));
    return S_OK;
}

HRESULT CreateKey(const std::wstring& key) {
    wil::unique_hkey handle;
    RETURN_IF_WIN32_ERROR(RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_WRITE, nullptr, handle.put(), nullptr));
    return S_OK;
}

// Deletes a key and everything under it. Succeeds if the key doesn't exist.
HRESULT DeleteKey(const std::wstring& key) {
    const LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
    if (status != ERROR_FILE_NOT_FOUND) {
        RETURN_IF_WIN32_ERROR(status);
    }
    return S_OK;
}

HRESULT Register(const std::wstring& modulePath) {
    const std::wstring clsid = ClsidString();
    const std::wstring classKey = kClassesKey + clsid;
    // The folder's name, and that it can be opened and shows in the navigation pane.
    RETURN_IF_FAILED(SetValue(classKey, nullptr, kModuleFolderDisplayName));
    RETURN_IF_FAILED(SetValue(classKey, L"System.IsPinnedToNameSpaceTree", DWORD{ 1 }));
    RETURN_IF_FAILED(CreateKey(classKey + kBrowsableCategory));
    // The DLL that implements the class. Explorer creates it on its UI threads, which are single-threaded apartments.
    RETURN_IF_FAILED(SetValue(classKey + L"\\InProcServer32", nullptr, modulePath));
    RETURN_IF_FAILED(SetValue(classKey + L"\\InProcServer32", L"ThreadingModel", L"Apartment"));
    // What Explorer needs to know to show the folder without loading the DLL: that it is a folder, which has
    // subfolders (the modules), and its icon (the DLL's icon resource 1).
    RETURN_IF_FAILED(SetValue(classKey + L"\\ShellFolder", L"Attributes", DWORD{ kFolderAttributes }));
    RETURN_IF_FAILED(SetValue(classKey + L"\\DefaultIcon", nullptr, modulePath + L",-1"));
    // Last, so This PC never lists the folder before its class is complete.
    RETURN_IF_FAILED(SetValue(kThisPcNamespaceKey + clsid, nullptr, kModuleFolderDisplayName));
    return S_OK;
}

HRESULT Unregister() {
    const std::wstring clsid = ClsidString();
    // This PC's entry first, so it never points at a class that is gone.
    const HRESULT namespaceResult = DeleteKey(kThisPcNamespaceKey + clsid);
    const HRESULT classResult = DeleteKey(kClassesKey + clsid);
    return FAILED(namespaceResult) ? namespaceResult : classResult;
}

// Failures reported by WIL macros (RETURN_IF_FAILED, CATCH_RETURN, ...).
void __stdcall LogWilFailure(const wil::FailureInfo& failure) noexcept {
    wchar_t message[1024] = {};
    if (SUCCEEDED(wil::GetFailureLogString(message, ARRAYSIZE(message), failure))) {
        Log::Write(Log::Level::Error, L"%s", message);
    }
}
} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        wil::g_fResultOutputDebugString = false;
        wil::SetResultLoggingCallback(LogWilFailure);
    }
    return TRUE;
}

// Class objects come from WRL: CoCreatableClass(ModuleFolder) in ModuleFolder.cpp registers the folder's.
STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) try {
    if constexpr (Log::IsEnabled(Log::Level::Trace)) {
        Log::Write(Log::Level::Trace, L"DllGetClassObject(%s, %s)", IidNames::ToString(clsid).c_str(),
            IidNames::ToString(riid).c_str());
    }
    return Module<InProc>::GetModule().GetClassObject(clsid, riid, ppv);
} CATCH_RETURN();

STDAPI DllCanUnloadNow() {
    return Module<InProc>::GetModule().Terminate() ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() try {
    const auto modulePath = wil::GetModuleFileNameW<std::wstring>(wil::GetModuleInstanceHandle());
    // Start from nothing, so that values an earlier version wrote don't linger.
    RETURN_IF_FAILED(Unregister());
    if (const HRESULT hr = Register(modulePath); FAILED(hr)) {
        // Leave nothing half-registered.
        Unregister();
        return hr;
    }
    Log::Write(Log::Level::Info, L"Registered %s", modulePath.c_str());
    // Has open Explorer windows read the registration again, so This PC shows the folder.
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
} CATCH_RETURN();

STDAPI DllUnregisterServer() try {
    const HRESULT hr = Unregister();
    if (SUCCEEDED(hr)) {
        Log::Write(Log::Level::Info, L"Unregistered");
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return hr;
} CATCH_RETURN();
