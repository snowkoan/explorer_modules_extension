// Tests for ExplorerModulesNamespace.dll. They load the DLL directly, without registering it, and use it through
// its COM interfaces the way Explorer does.
//
// Usage: ExplorerModulesTests <path to ExplorerModulesNamespace.dll>

#include "ModuleFolder.h"
#include "Pidl.h"

#include <windows.h>
#include <propkey.h>
#include <propvarutil.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wil/resource.h>
#include <wrl.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
int g_failures = 0;

void Check(bool ok, const char* expression, int line) {
    if (!ok) {
        ++g_failures;
        std::printf("    FAILED (line %d): %s\n", line, expression);
    }
}
#define CHECK(expression) Check(static_cast<bool>(expression), #expression, __LINE__)

// Owns a PIDL of any kind. Without STRICT_TYPED_ITEMIDS they are all LPITEMIDLIST.
using UniqueIdList = wil::unique_any<LPITEMIDLIST, decltype(&::ILFree), ::ILFree>;

struct Fixture {
    std::wstring dllPath;
    std::wstring folderPath;
    std::wstring folderParsingName;
    UniqueIdList folderPidl;
    ComPtr<IShellFolder2> folder;
};

std::wstring FileNameOf(const std::wstring& path) {
    return PathFindFileNameW(path.c_str());
}

bool EqualsIgnoreCase(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

ComPtr<IShellFolder2> CreateFolder(const std::wstring& dllPath, PCIDLIST_ABSOLUTE folderPidl) {
    HMODULE dll = GetModuleHandleW(dllPath.c_str());
    auto getClassObject = reinterpret_cast<LPFNGETCLASSOBJECT>(GetProcAddress(dll, "DllGetClassObject"));
    ComPtr<IClassFactory> factory;
    ComPtr<IShellFolder2> folder;
    ComPtr<IPersistFolder> persist;
    if (!getClassObject || FAILED(getClassObject(CLSID_ModuleFolder, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateInstance(nullptr, IID_PPV_ARGS(&folder))) || FAILED(folder.As(&persist)) ||
        FAILED(persist->Initialize(folderPidl))) {
        return nullptr;
    }
    return folder;
}

std::vector<UniqueIdList> Enumerate(IShellFolder* folder) {
    std::vector<UniqueIdList> items;
    ComPtr<IEnumIDList> enumerator;
    if (folder->EnumObjects(nullptr, SHCONTF_NONFOLDERS, &enumerator) != S_OK) {
        return items;
    }
    LPITEMIDLIST item = nullptr;
    while (enumerator->Next(1, &item, nullptr) == S_OK) {
        items.emplace_back(item);
    }
    return items;
}

std::wstring DisplayName(IShellFolder* folder, PCUITEMID_CHILD item, SHGDNF flags) {
    STRRET strret = {};
    wil::unique_cotaskmem_string name;
    if (FAILED(folder->GetDisplayNameOf(item, flags, &strret)) || FAILED(StrRetToStrW(&strret, item, &name))) {
        return L"<failed>";
    }
    return name.get();
}

std::wstring Details(IShellFolder2* folder, PCUITEMID_CHILD item, UINT column) {
    SHELLDETAILS details = {};
    wil::unique_cotaskmem_string text;
    if (FAILED(folder->GetDetailsOf(item, column, &details)) || FAILED(StrRetToStrW(&details.str, item, &text))) {
        return L"<failed>";
    }
    return text.get();
}

std::wstring PathOf(IShellFolder* folder, PCUITEMID_CHILD item) {
    return DisplayName(folder, item, SHGDN_INFOLDER | SHGDN_FORPARSING);
}

UniqueIdList Parse(IShellFolder* folder, std::wstring name) {
    LPITEMIDLIST pidl = nullptr;
    if (FAILED(folder->ParseDisplayName(nullptr, nullptr, name.data(), nullptr, &pidl, nullptr))) {
        return nullptr;
    }
    return UniqueIdList(pidl);
}

PCUITEMID_CHILD FindByFileName(const std::vector<UniqueIdList>& items, IShellFolder* folder, const wchar_t* name) {
    for (const auto& item : items) {
        if (EqualsIgnoreCase(FileNameOf(PathOf(folder, item.get())), name)) {
            return item.get();
        }
    }
    return nullptr;
}

int CompareCode(HRESULT hr) {
    return static_cast<short>(HRESULT_CODE(hr));
}

bool WaitFor(const std::function<bool()>& condition, DWORD milliseconds) {
    const ULONGLONG end = GetTickCount64() + milliseconds;
    while (!condition()) {
        if (GetTickCount64() > end) {
            return false;
        }
        Sleep(20);
    }
    return true;
}

// System DLLs this process doesn't load by itself, for loading and unloading in tests.
std::wstring NextUnloadedSystemDll() {
    static const wchar_t* const kCandidates[] = {
        L"msimg32.dll", L"wtsapi32.dll", L"dwmapi.dll", L"winmm.dll", L"netapi32.dll", L"mpr.dll", L"hid.dll",
        L"credui.dll", L"dxva2.dll", L"winusb.dll", L"wkscli.dll", L"pdh.dll", L"rasapi32.dll", L"mscms.dll",
        L"cabinet.dll", L"wevtapi.dll", L"dbghelp.dll", L"wintrust.dll", L"imagehlp.dll", L"fltlib.dll",
    };
    wchar_t systemDir[MAX_PATH] = {};
    GetSystemDirectoryW(systemDir, ARRAYSIZE(systemDir));
    for (auto name : kCandidates) {
        std::wstring path = std::wstring(systemDir) + L"\\" + name;
        if (!GetModuleHandleW(path.c_str()) && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return path;
        }
    }
    return {};
}

HRESULT InvokeVerb(IShellFolder* folder, PCUITEMID_CHILD item, const char* verbA, const wchar_t* verbW) {
    ComPtr<IContextMenu> menu;
    HRESULT hr = folder->GetUIObjectOf(nullptr, 1, &item, IID_IContextMenu, nullptr, &menu);
    if (FAILED(hr)) {
        return hr;
    }
    CMINVOKECOMMANDINFOEX info = { sizeof(info) };
    info.fMask = CMIC_MASK_FLAG_NO_UI | (verbW ? CMIC_MASK_UNICODE : 0);
    info.lpVerb = verbA;
    info.lpVerbW = verbW;
    return menu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
}

// Builds an item ID with our layout from raw parts, so tests can corrupt any field.
std::vector<BYTE> MakeRawItem(DWORD signature, WORD version, const wchar_t* path, size_t pathBytes) {
    Pidl::PidlData data = { signature, version, 0x10000, 0x2000 };
    const USHORT cb = static_cast<USHORT>(sizeof(USHORT) + sizeof(data) + pathBytes);
    std::vector<BYTE> bytes(cb + sizeof(USHORT));
    std::memcpy(bytes.data(), &cb, sizeof(cb));
    std::memcpy(bytes.data() + sizeof(cb), &data, sizeof(data));
    std::memcpy(bytes.data() + sizeof(cb) + sizeof(data), path, pathBytes);
    return bytes;
}

PCUITEMID_CHILD AsItem(const std::vector<BYTE>& bytes) {
    return reinterpret_cast<PCUITEMID_CHILD>(bytes.data());
}

// Data with only a CF_HDROP file list, which is all some programs offer when dragging files.
ComPtr<IDataObject> MakeFileListData(const std::wstring& path) {
    ComPtr<IDataObject> data;
    if (FAILED(SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&data)))) {
        return nullptr;
    }
    // The list is NUL-separated and ends with an empty string; GMEM_ZEROINIT writes the terminators.
    const size_t pathBytes = (path.size() + 2) * sizeof(wchar_t);
    wil::unique_hglobal memory(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + pathBytes));
    auto files = memory ? static_cast<DROPFILES*>(GlobalLock(memory.get())) : nullptr;
    if (!files) {
        return nullptr;
    }
    files->pFiles = sizeof(DROPFILES);
    files->fWide = TRUE;
    std::memcpy(reinterpret_cast<BYTE*>(files) + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
    GlobalUnlock(memory.get());

    FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM medium = { TYMED_HGLOBAL };
    medium.hGlobal = memory.get();
    if (FAILED(data->SetData(&format, &medium, TRUE))) {
        return nullptr;
    }
    memory.release();
    return data;
}

// Redirects the DLL's calls to an imported function by rewriting its import address table entry.
class ImportPatch {
public:
    ImportPatch(HMODULE module, void* original, void* replacement) : original_(original) {
        auto base = reinterpret_cast<BYTE*>(module);
        auto headers = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const auto& imports = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        for (auto dll = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); dll->Name; ++dll) {
            for (auto slot = reinterpret_cast<void**>(base + dll->FirstThunk); *slot; ++slot) {
                if (*slot == original) {
                    slot_ = slot;
                    Write(replacement);
                    return;
                }
            }
        }
    }

    ~ImportPatch() {
        if (slot_) {
            Write(original_);
        }
    }

    bool IsActive() const {
        return slot_ != nullptr;
    }

private:
    void Write(void* value) {
        DWORD protection = 0;
        VirtualProtect(slot_, sizeof(*slot_), PAGE_READWRITE, &protection);
        *slot_ = value;
        VirtualProtect(slot_, sizeof(*slot_), protection, &protection);
    }

    void* original_;
    void** slot_ = nullptr;
};

void STDAPICALLTYPE IgnoreChangeNotify(LONG, UINT, LPCVOID, LPCVOID) {
}

std::wstring ReadString(HKEY root, const std::wstring& key, const wchar_t* name) {
    wchar_t value[1024] = {};
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, value, &bytes) != ERROR_SUCCESS) {
        return L"<missing>";
    }
    return value;
}

DWORD ReadDword(HKEY root, const std::wstring& key, const wchar_t* name) {
    DWORD value = 0;
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) {
        return 0xFFFFFFFF;
    }
    return value;
}

bool KeyExists(HKEY root, const std::wstring& key) {
    wil::unique_hkey handle;
    return RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, handle.put()) == ERROR_SUCCESS;
}

// Replaces the access rules of a key, given as SDDL. The key's owner can always do this.
bool SetKeySecurity(HKEY root, const std::wstring& key, const wchar_t* sddl) {
    wil::unique_hlocal_security_descriptor descriptor;
    wil::unique_hkey handle;
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor, nullptr) &&
        RegOpenKeyExW(root, key.c_str(), 0, WRITE_DAC, handle.put()) == ERROR_SUCCESS &&
        RegSetKeySecurity(handle.get(), DACL_SECURITY_INFORMATION, descriptor.get()) == ERROR_SUCCESS;
}

// Counts SHCNE_UPDATEDIR notifications for a folder, the way a view of it would see them.
class ChangeWatcher {
public:
    explicit ChangeWatcher(PCIDLIST_ABSOLUTE folder) {
        WNDCLASSW windowClass = {};
        windowClass.lpfnWndProc = WindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = L"ExplorerModulesTests.ChangeWatcher";
        RegisterClassW(&windowClass);
        window_.reset(CreateWindowW(windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, nullptr, nullptr,
            windowClass.hInstance, nullptr));
        SetWindowLongPtrW(window_.get(), GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        SHChangeNotifyEntry entry = { folder, FALSE };
        registration_ = SHChangeNotifyRegister(window_.get(), SHCNRF_ShellLevel | SHCNRF_NewDelivery,
            SHCNE_UPDATEDIR, kMessage, 1, &entry);
    }

    ~ChangeWatcher() {
        if (registration_) {
            SHChangeNotifyDeregister(registration_);
        }
    }

    bool IsRegistered() const {
        return registration_ != 0;
    }

    // Pumps messages for the given time and returns the number of notifications that arrived.
    int Count(DWORD milliseconds) {
        count_ = 0;
        const ULONGLONG end = GetTickCount64() + milliseconds;
        for (ULONGLONG now = GetTickCount64(); now < end; now = GetTickCount64()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(end - now), QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                DispatchMessageW(&msg);
            }
        }
        return count_;
    }

private:
    static constexpr UINT kMessage = WM_APP + 1;

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == kMessage) {
            auto self = reinterpret_cast<ChangeWatcher*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            PIDLIST_ABSOLUTE* pidls = nullptr;
            LONG event = 0;
            if (HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wParam),
                    static_cast<DWORD>(lParam), &pidls, &event)) {
                SHChangeNotification_Unlock(lock);
            }
            ++self->count_;
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    wil::unique_hwnd window_;
    ULONG registration_ = 0;
    int count_ = 0;
};

void TestInterfaces(Fixture& f) {
    ComPtr<IShellFolder> shellFolder;
    ComPtr<IPersist> persist;
    ComPtr<IPersistFolder2> persistFolder2;
    ComPtr<IDropTarget> dropTarget;
    ComPtr<IShellFolderViewCB> viewCallback;
    CHECK(SUCCEEDED(f.folder.As(&shellFolder)));
    CHECK(SUCCEEDED(f.folder.As(&persist)));
    CHECK(SUCCEEDED(f.folder.As(&persistFolder2)));
    CHECK(SUCCEEDED(f.folder.As(&dropTarget)));
    // The view callback is a separate object whose lifetime is the view's.
    CHECK(FAILED(f.folder.As(&viewCallback)));

    // COM must not unload the DLL while the folder exists.
    auto canUnloadNow = reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(
        GetProcAddress(GetModuleHandleW(f.dllPath.c_str()), "DllCanUnloadNow"));
    CHECK(canUnloadNow && canUnloadNow() == S_FALSE);

    CLSID clsid = {};
    CHECK(SUCCEEDED(persist->GetClassID(&clsid)) && IsEqualCLSID(clsid, CLSID_ModuleFolder));
    UniqueIdList current;
    CHECK(SUCCEEDED(persistFolder2->GetCurFolder(current.put())) && ILIsEqual(current.get(), f.folderPidl.get()));
}

void TestEnumeration(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    CHECK(items.size() > 10);
    CHECK(FindByFileName(items, f.folder.Get(), L"kernel32.dll") != nullptr);
    CHECK(FindByFileName(items, f.folder.Get(), FileNameOf(f.dllPath).c_str()) != nullptr);

    ComPtr<IEnumIDList> enumerator;
    CHECK(f.folder->EnumObjects(nullptr, SHCONTF_FOLDERS, &enumerator) == S_FALSE && !enumerator);
}

void TestEnumeratorPositions(Fixture& f) {
    ComPtr<IEnumIDList> enumerator;
    CHECK(f.folder->EnumObjects(nullptr, SHCONTF_NONFOLDERS, &enumerator) == S_OK);
    if (!enumerator) {
        return;
    }
    ULONG count = 0;
    for (UniqueIdList item; enumerator->Next(1, item.put(), nullptr) == S_OK;) {
        ++count;
    }
    CHECK(count > 10);

    // A clone starts where the original is, then moves on its own.
    CHECK(enumerator->Reset() == S_OK && enumerator->Skip(2) == S_OK);
    ComPtr<IEnumIDList> clone;
    CHECK(SUCCEEDED(enumerator->Clone(&clone)));
    UniqueIdList third;
    UniqueIdList cloneThird;
    ULONG fetched = 0;
    CHECK(enumerator->Next(1, third.put(), &fetched) == S_OK && fetched == 1);
    CHECK(clone && clone->Next(1, cloneThird.put(), nullptr) == S_OK);
    CHECK(f.folder->CompareIDs(SHCIDS_ALLFIELDS, third.get(), cloneThird.get()) == S_OK);

    // Asking for more items than are left returns the rest, and skipping past the end says so.
    LPITEMIDLIST rest[4] = {};
    CHECK(enumerator->Skip(count - 5) == S_OK);
    CHECK(enumerator->Next(4, rest, &fetched) == S_FALSE && fetched == 2);
    for (ULONG i = 0; i < fetched; ++i) {
        ILFree(rest[i]);
    }
    CHECK(enumerator->Skip(1) == S_FALSE);
    CHECK(enumerator->Reset() == S_OK && enumerator->Skip(count) == S_OK && enumerator->Skip(1) == S_FALSE);
}

void TestAttributes(Fixture& f) {
    SFGAOF attributes = 0;
    CHECK(SUCCEEDED(f.folder->GetAttributesOf(0, nullptr, &attributes)) && attributes == kFolderAttributes);
    auto items = Enumerate(f.folder.Get());
    PCUITEMID_CHILD item = items.front().get();
    attributes = 0;
    CHECK(SUCCEEDED(f.folder->GetAttributesOf(1, &item, &attributes)) && attributes == SFGAO_READONLY);
}

void TestMalformedItemsAreRejected(Fixture& f) {
    // Zero-padded, so the cases below can copy a byte more than the string.
    const wchar_t path[16] = L"C:\\x.dll";
    const size_t pathBytes = (wcslen(path) + 1) * sizeof(wchar_t);

    auto valid = MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, pathBytes);
    CHECK(DisplayName(f.folder.Get(), AsItem(valid), SHGDN_NORMAL) == L"x.dll");

    const std::vector<BYTE> malformed[] = {
        MakeRawItem(0x12345678, Pidl::kVersion, path, pathBytes),
        MakeRawItem(Pidl::kSignature, Pidl::kVersion + 1, path, pathBytes),
        MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, pathBytes - sizeof(wchar_t)), // no terminator
        MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, pathBytes + 1),               // odd length
        MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, 0),                           // no path
    };
    for (const auto& bytes : malformed) {
        PCUITEMID_CHILD item = AsItem(bytes);
        STRRET name = {};
        SHELLDETAILS details = {};
        VARIANT value = {};
        CHECK(FAILED(f.folder->GetDisplayNameOf(item, SHGDN_NORMAL, &name)));
        CHECK(FAILED(f.folder->GetDetailsOf(item, 0, &details)));
        CHECK(FAILED(f.folder->GetDetailsEx(item, &PKEY_ItemNameDisplay, &value)));
    }

    // A truncated item ID, shorter than our header.
    const BYTE truncated[] = { 4, 0, 'M', 'O', 0, 0 };
    STRRET name = {};
    CHECK(FAILED(f.folder->GetDisplayNameOf(reinterpret_cast<PCUITEMID_CHILD>(truncated), SHGDN_NORMAL, &name)));
}

void TestDisplayNamesAndParsing(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    std::vector<std::wstring> parsingNames;
    for (const auto& item : items) {
        const std::wstring path = PathOf(f.folder.Get(), item.get());
        CHECK(!PathIsRelativeW(path.c_str()));
        CHECK(DisplayName(f.folder.Get(), item.get(), SHGDN_NORMAL) == FileNameOf(path));

        const std::wstring full = DisplayName(f.folder.Get(), item.get(), SHGDN_FORPARSING);
        CHECK(full == f.folderParsingName + L"\\" + path);

        auto parsed = Parse(f.folder.Get(), path);
        CHECK(parsed && f.folder->CompareIDs(SHCIDS_CANONICALONLY, parsed.get(), item.get()) == S_OK);
        parsingNames.push_back(path);
    }
    std::sort(parsingNames.begin(), parsingNames.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    CHECK(std::adjacent_find(parsingNames.begin(), parsingNames.end(), EqualsIgnoreCase) == parsingNames.end());

    CHECK(!Parse(f.folder.Get(), L"kernel32.dll"));
    CHECK(!Parse(f.folder.Get(), L"C:\\does\\not\\exist.dll"));
}

void TestColumns(Fixture& f) {
    constexpr UINT kColumnCount = 8;
    SHCOLSTATEF state = 0;
    CHECK(FAILED(f.folder->GetDefaultColumnState(kColumnCount, &state)));
    for (UINT column = 0; column < kColumnCount; ++column) {
        CHECK(SUCCEEDED(f.folder->GetDefaultColumnState(column, &state)));
        // The columns read from the image file are fetched off the UI thread.
        CHECK(((state & SHCOLSTATE_SLOW) != 0) == (column >= 4));
        CHECK(Details(f.folder.Get(), nullptr, column) != L"<failed>");
    }

    auto items = Enumerate(f.folder.Get());
    auto kernel32 = FindByFileName(items, f.folder.Get(), L"kernel32.dll");
    CHECK(kernel32);
    if (kernel32) {
        const std::wstring path = PathOf(f.folder.Get(), kernel32);
        CHECK(Details(f.folder.Get(), kernel32, 0) == FileNameOf(path));
        CHECK(Details(f.folder.Get(), kernel32, 3) == path);
        CHECK(Details(f.folder.Get(), kernel32, 4) == L"Microsoft Corporation");
#if defined(_M_X64)
        CHECK(Details(f.folder.Get(), kernel32, 6) == L"x64");
#endif
    }
}

void TestSorting(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    std::vector<PCUITEMID_CHILD> sorted;
    for (const auto& item : items) {
        sorted.push_back(item.get());
    }
    for (UINT column = 0; column < 8; ++column) {
        std::sort(sorted.begin(), sorted.end(), [&](PCUITEMID_CHILD a, PCUITEMID_CHILD b) {
            return CompareCode(f.folder->CompareIDs(column, a, b)) < 0;
        });
        for (size_t i = 1; i < sorted.size(); ++i) {
            CHECK(CompareCode(f.folder->CompareIDs(column, sorted[i - 1], sorted[i])) < 0);
            CHECK(CompareCode(f.folder->CompareIDs(column, sorted[i], sorted[i - 1])) > 0);
        }
        // Numeric columns sort by value, not by their text.
        for (size_t i = 1; column == 1 && i < sorted.size(); ++i) {
            CHECK(wcstoull(Details(f.folder.Get(), sorted[i - 1], 1).c_str(), nullptr, 16) <
                wcstoull(Details(f.folder.Get(), sorted[i], 1).c_str(), nullptr, 16));
        }
        for (size_t i = 1; column == 2 && i < sorted.size(); ++i) {
            CHECK(wcstoul(Details(f.folder.Get(), sorted[i - 1], 2).c_str(), nullptr, 16) <=
                wcstoul(Details(f.folder.Get(), sorted[i], 2).c_str(), nullptr, 16));
        }
    }

    // The same module at another address is a different item, except for canonical comparison.
    const wchar_t path[] = L"C:\\x.dll";
    auto first = MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, sizeof(path));
    auto reloaded = first;
    reloaded[sizeof(USHORT) + offsetof(Pidl::PidlData, baseAddress)] ^= 0x10;
    CHECK(f.folder->CompareIDs(SHCIDS_ALLFIELDS, AsItem(first), AsItem(reloaded)) != S_OK);
    CHECK(f.folder->CompareIDs(SHCIDS_CANONICALONLY, AsItem(first), AsItem(reloaded)) == S_OK);
}

void TestSlowColumnsAreThreadSafe(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    // Several threads read the image info cache while it fills, as background threads of the view do.
    std::vector<std::vector<std::wstring>> results(8);
    std::vector<std::thread> threads;
    for (auto& result : results) {
        threads.emplace_back([&] {
            for (const auto& item : items) {
                for (UINT column = 4; column < 8; ++column) {
                    result.push_back(Details(f.folder.Get(), item.get(), column));
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    for (const auto& result : results) {
        CHECK(result == results.front());
    }
}

void TestPropertyKeys(Fixture& f) {
    SHCOLUMNID key = {};
    CHECK(SUCCEEDED(f.folder->MapColumnToSCID(0, &key)) && IsEqualPropertyKey(key, PKEY_ItemNameDisplay));
    CHECK(SUCCEEDED(f.folder->MapColumnToSCID(4, &key)) && IsEqualPropertyKey(key, PKEY_Company));
    CHECK(f.folder->MapColumnToSCID(1, &key) == E_NOTIMPL);
    CHECK(f.folder->MapColumnToSCID(8, &key) == E_INVALIDARG);

    auto items = Enumerate(f.folder.Get());
    auto kernel32 = FindByFileName(items, f.folder.Get(), L"kernel32.dll");
    CHECK(kernel32);
    if (!kernel32) {
        return;
    }
    // Every mapped column has the same value through either interface.
    for (UINT column = 0; column < 8; ++column) {
        if (FAILED(f.folder->MapColumnToSCID(column, &key))) {
            continue;
        }
        VARIANT value = {};
        CHECK(SUCCEEDED(f.folder->GetDetailsEx(kernel32, &key, &value)) && value.vt == VT_BSTR &&
            Details(f.folder.Get(), kernel32, column) == value.bstrVal);
        VariantClear(&value);
    }

    VARIANT value = {};
    CHECK(SUCCEEDED(f.folder->GetDetailsEx(kernel32, &PKEY_PropList_PreviewDetails, &value)) &&
        value.vt == VT_BSTR && wcsncmp(value.bstrVal, L"prop:", 5) == 0);
    VariantClear(&value);
    CHECK(FAILED(f.folder->GetDetailsEx(kernel32, &PKEY_Size, &value)));
}

void TestIcons(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    PCUITEMID_CHILD item = items.front().get();
    ComPtr<IExtractIconW> icon;
    CHECK(SUCCEEDED(f.folder->GetUIObjectOf(nullptr, 1, &item, IID_IExtractIconW, nullptr, &icon)));
    if (icon) {
        wchar_t location[MAX_PATH] = {};
        int index = 0;
        UINT flags = 0;
        CHECK(SUCCEEDED(icon->GetIconLocation(0, location, ARRAYSIZE(location), &index, &flags)));
    }
}

void TestContextMenu(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    PCUITEMID_CHILD item = items.front().get();
    ComPtr<IContextMenu> menu;
    CHECK(SUCCEEDED(f.folder->GetUIObjectOf(nullptr, 1, &item, IID_IContextMenu, nullptr, &menu)));
    if (!menu) {
        return;
    }
    ComPtr<IContextMenu2> menu2;
    CHECK(FAILED(menu.As(&menu2)));

    constexpr UINT kFirst = 100;
    wil::unique_hmenu full(CreatePopupMenu());
    CHECK(menu->QueryContextMenu(full.get(), 0, kFirst, kFirst + 50, CMF_NORMAL) == MAKE_HRESULT(0, 0, 4));
    CHECK(GetMenuItemCount(full.get()) == 4);
    CHECK(GetMenuDefaultItem(full.get(), FALSE, 0) == kFirst);

    // Double-click and Enter ask for the default command only.
    wil::unique_hmenu defaultOnly(CreatePopupMenu());
    CHECK(menu->QueryContextMenu(defaultOnly.get(), 0, kFirst, kFirst + 50, CMF_DEFAULTONLY) == MAKE_HRESULT(0, 0, 1));
    CHECK(GetMenuItemCount(defaultOnly.get()) == 1);
    CHECK(GetMenuDefaultItem(defaultOnly.get(), FALSE, 0) == kFirst);

    wil::unique_hmenu noDefault(CreatePopupMenu());
    CHECK(SUCCEEDED(menu->QueryContextMenu(noDefault.get(), 0, kFirst, kFirst + 50, CMF_NODEFAULT)));
    CHECK(GetMenuDefaultItem(noDefault.get(), FALSE, 0) == static_cast<UINT>(-1));

    for (UINT id = 0; id < 4; ++id) {
        CHECK(menu->GetCommandString(id, GCS_VALIDATEW, nullptr, nullptr, 0) == S_OK);
    }
    CHECK(menu->GetCommandString(4, GCS_VALIDATEW, nullptr, nullptr, 0) == S_FALSE);

    wchar_t verbW[64] = {};
    CHECK(SUCCEEDED(menu->GetCommandString(2, GCS_VERBW, nullptr, reinterpret_cast<LPSTR>(verbW), ARRAYSIZE(verbW))));
    CHECK(std::wstring(verbW) == L"unload");
    char verbA[64] = {};
    CHECK(SUCCEEDED(menu->GetCommandString(2, GCS_VERBA, nullptr, verbA, ARRAYSIZE(verbA))));
    CHECK(std::string(verbA) == "unload");
    char helpA[256] = {};
    CHECK(SUCCEEDED(menu->GetCommandString(2, GCS_HELPTEXTA, nullptr, helpA, ARRAYSIZE(helpA))) && helpA[0]);

    CHECK(FAILED(InvokeVerb(f.folder.Get(), item, "nosuchverb", nullptr)));
    CHECK(FAILED(InvokeVerb(f.folder.Get(), item, "unload", L"nosuchverb")));
}

void TestUnload(Fixture& f) {
    // Through an ANSI verb.
    const std::wstring path1 = NextUnloadedSystemDll();
    CHECK(!path1.empty() && LoadLibraryW(path1.c_str()));
    auto item1 = Parse(f.folder.Get(), path1);
    CHECK(item1 && SUCCEEDED(InvokeVerb(f.folder.Get(), item1.get(), "unload", nullptr)));
    CHECK(!GetModuleHandleW(path1.c_str()));

    // Through a Unicode verb, which takes precedence over the ANSI one.
    const std::wstring path2 = NextUnloadedSystemDll();
    CHECK(!path2.empty() && LoadLibraryW(path2.c_str()));
    auto item2 = Parse(f.folder.Get(), path2);
    CHECK(item2 && SUCCEEDED(InvokeVerb(f.folder.Get(), item2.get(), "bogus", L"unload")));
    CHECK(!GetModuleHandleW(path2.c_str()));

    // The extension never unloads itself.
    auto self = Parse(f.folder.Get(), f.dllPath);
    CHECK(self && SUCCEEDED(InvokeVerb(f.folder.Get(), self.get(), "unload", nullptr)));
    CHECK(GetModuleHandleW(f.dllPath.c_str()));

    // A stale item whose address now holds another module unloads nothing.
    const std::wstring path3 = NextUnloadedSystemDll();
    HMODULE other = LoadLibraryW(path3.c_str());
    CHECK(other);
    wchar_t kernel32[MAX_PATH] = {};
    GetModuleFileNameW(GetModuleHandleW(L"kernel32.dll"), kernel32, ARRAYSIZE(kernel32));
    auto stale = MakeRawItem(Pidl::kSignature, Pidl::kVersion, kernel32, (wcslen(kernel32) + 1) * sizeof(wchar_t));
    const UINT64 otherBase = reinterpret_cast<UINT64>(other);
    std::memcpy(stale.data() + sizeof(USHORT) + offsetof(Pidl::PidlData, baseAddress), &otherBase, sizeof(otherBase));
    CHECK(SUCCEEDED(InvokeVerb(f.folder.Get(), AsItem(stale), "unload", nullptr)));
    CHECK(GetModuleHandleW(path3.c_str()) == other);
    FreeLibrary(other);
}

void TestDropLoadsModules(Fixture& f) {
    const std::wstring path = NextUnloadedSystemDll();
    UniqueIdList file(ILCreateFromPathW(path.c_str()));
    CHECK(file);
    if (!file) {
        return;
    }
    PCIDLIST_ABSOLUTE files[] = { file.get() };
    ComPtr<IShellItemArray> array;
    ComPtr<IDataObject> data;
    CHECK(SUCCEEDED(SHCreateShellItemArrayFromIDLists(1, files, &array)));
    CHECK(SUCCEEDED(array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data))));
    ComPtr<IDropTarget> target;
    CHECK(SUCCEEDED(f.folder->CreateViewObject(nullptr, IID_PPV_ARGS(&target))));

    // Loading a module neither copies nor moves the file; a move-only drag is refused.
    DWORD effect = DROPEFFECT_MOVE;
    CHECK(SUCCEEDED(target->DragEnter(data.Get(), MK_LBUTTON, {}, &effect)) && effect == DROPEFFECT_NONE);
    target->DragLeave();

    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    CHECK(SUCCEEDED(target->DragEnter(data.Get(), MK_LBUTTON, {}, &effect)) && effect == DROPEFFECT_COPY);
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    CHECK(SUCCEEDED(target->Drop(data.Get(), 0, {}, &effect)) && effect == DROPEFFECT_COPY);

    // Drop loads on a worker thread.
    CHECK(WaitFor([&] { return GetModuleHandleW(path.c_str()) != nullptr; }, 5000));
    if (HMODULE loaded = GetModuleHandleW(path.c_str())) {
        FreeLibrary(loaded);
    }
}

void TestDropAcceptsOnlyFiles(Fixture& f) {
    ComPtr<IDropTarget> target;
    CHECK(SUCCEEDED(f.folder->CreateViewObject(nullptr, IID_PPV_ARGS(&target))));
    if (!target) {
        return;
    }

    const std::wstring path = NextUnloadedSystemDll();
    auto fileList = MakeFileListData(path);
    CHECK(fileList);
    DWORD effect = DROPEFFECT_COPY;
    CHECK(SUCCEEDED(target->DragEnter(fileList.Get(), MK_LBUTTON, {}, &effect)) && effect == DROPEFFECT_COPY);
    effect = DROPEFFECT_COPY;
    CHECK(SUCCEEDED(target->Drop(fileList.Get(), 0, {}, &effect)) && effect == DROPEFFECT_COPY);
    CHECK(WaitFor([&] { return GetModuleHandleW(path.c_str()) != nullptr; }, 5000));
    if (HMODULE loaded = GetModuleHandleW(path.c_str())) {
        FreeLibrary(loaded);
    }

    // Items without a file system path, like This PC itself, can't be loaded.
    UniqueIdList thisPc;
    CHECK(SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_ComputerFolder, 0, nullptr, thisPc.put())));
    PCIDLIST_ABSOLUTE items[] = { thisPc.get() };
    ComPtr<IShellItemArray> array;
    ComPtr<IDataObject> virtualItems;
    CHECK(SUCCEEDED(SHCreateShellItemArrayFromIDLists(1, items, &array)) &&
        SUCCEEDED(array->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&virtualItems))));
    effect = DROPEFFECT_COPY | DROPEFFECT_LINK;
    CHECK(SUCCEEDED(target->DragEnter(virtualItems.Get(), MK_LBUTTON, {}, &effect)) && effect == DROPEFFECT_NONE);
    target->DragLeave();

    // A drop that only allows moving the files loads nothing.
    const std::wstring movedPath = NextUnloadedSystemDll();
    auto moveOnly = MakeFileListData(movedPath);
    effect = DROPEFFECT_MOVE;
    CHECK(SUCCEEDED(target->Drop(moveOnly.Get(), 0, {}, &effect)) && effect == DROPEFFECT_NONE);
    CHECK(!WaitFor([&] { return GetModuleHandleW(movedPath.c_str()) != nullptr; }, 500));
}

void TestRefreshFollowsViewLifetime(Fixture& f) {
    // Notifications arrive about 700 ms after a module load: the view waits 200 ms for the burst of loads to
    // end, and the shell batches notifications for about 500 ms more, merging duplicates.
    constexpr DWORD kExpectOne = 2500;
    constexpr DWORD kExpectNone = 1500;

    ChangeWatcher watcher(f.folderPidl.get());
    CHECK(watcher.IsRegistered());
    std::vector<wil::unique_hmodule> loaded;
    auto loadNext = [&] {
        loaded.emplace_back(LoadLibraryW(NextUnloadedSystemDll().c_str()));
        CHECK(loaded.back());
    };

    // Without a view, nothing listens for module loads.
    watcher.Count(500);
    loadNext();
    CHECK(watcher.Count(kExpectNone) == 0);

    ComPtr<IShellView> view;
    CHECK(SUCCEEDED(f.folder->CreateViewObject(nullptr, IID_PPV_ARGS(&view))));
    watcher.Count(kExpectNone);

    loadNext();
    loadNext();
    loadNext();
    CHECK(watcher.Count(kExpectOne) == 1);

    loaded.pop_back();
    CHECK(watcher.Count(kExpectOne) == 1);

    // Once the view is gone, module loads no longer cause refreshes.
    view.Reset();
    loadNext();
    CHECK(watcher.Count(kExpectNone) == 0);
}

void TestRegistration(Fixture& f) {
    constexpr wchar_t kScratchKey[] = L"Software\\ExplorerModulesTests.Registration";
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    auto registerServer = reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(GetProcAddress(dll, "DllRegisterServer"));
    auto unregisterServer = reinterpret_cast<HRESULT(STDAPICALLTYPE*)()>(GetProcAddress(dll, "DllUnregisterServer"));
    CHECK(registerServer && unregisterServer);

    // The DLL writes to a scratch key instead of the real HKEY_CURRENT_USER, and doesn't tell Explorer about it.
    ImportPatch noNotify(dll, reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHChangeNotify")),
        reinterpret_cast<void*>(&IgnoreChangeNotify));
    wil::unique_hkey scratch;
    CHECK(noNotify.IsActive());
    CHECK(RegCreateKeyExW(HKEY_CURRENT_USER, kScratchKey, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, scratch.put(),
        nullptr) == ERROR_SUCCESS);
    if (!registerServer || !unregisterServer || !noNotify.IsActive() || !scratch ||
        RegOverridePredefKey(HKEY_CURRENT_USER, scratch.get()) != ERROR_SUCCESS) {
        CHECK(!"cannot isolate the registration");
        return;
    }
    {
        auto restore = wil::scope_exit([] { RegOverridePredefKey(HKEY_CURRENT_USER, nullptr); });

        wchar_t clsid[40] = {};
        StringFromGUID2(CLSID_ModuleFolder, clsid, ARRAYSIZE(clsid));
        const std::wstring classKey = std::wstring(L"Software\\Classes\\CLSID\\") + clsid;
        const std::wstring namespaces = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace";
        const std::wstring namespaceKey = namespaces + L"\\" + clsid;

        CHECK(registerServer() == S_OK);
        CHECK(ReadString(scratch.get(), classKey + L"\\InProcServer32", nullptr) == f.dllPath);
        CHECK(ReadString(scratch.get(), classKey + L"\\InProcServer32", L"ThreadingModel") == L"Apartment");
        CHECK(ReadDword(scratch.get(), classKey + L"\\ShellFolder", L"Attributes") == kFolderAttributes);
        CHECK(ReadString(scratch.get(), namespaceKey, nullptr) == kModuleFolderDisplayName);

        CHECK(unregisterServer() == S_OK);
        CHECK(!KeyExists(scratch.get(), classKey) && !KeyExists(scratch.get(), namespaceKey));
        // Nothing left to remove is not an error.
        CHECK(unregisterServer() == S_OK);

        // A registration that fails partway leaves nothing behind. Here it can't add itself to This PC.
        CHECK(SetKeySecurity(scratch.get(), namespaces, L"D:P(A;;KR;;;WD)"));
        CHECK(registerServer() == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
        CHECK(!KeyExists(scratch.get(), classKey));
        CHECK(SetKeySecurity(scratch.get(), namespaces, L"D:P(A;;KA;;;WD)"));
    }
    scratch.reset();
    CHECK(RegDeleteTreeW(HKEY_CURRENT_USER, kScratchKey) == ERROR_SUCCESS);
}

struct Test {
    const char* name;
    void (*run)(Fixture&);
};

constexpr Test kTests[] = {
    { "Interfaces", TestInterfaces },
    { "Enumeration", TestEnumeration },
    { "EnumeratorPositions", TestEnumeratorPositions },
    { "Attributes", TestAttributes },
    { "MalformedItemsAreRejected", TestMalformedItemsAreRejected },
    { "DisplayNamesAndParsing", TestDisplayNamesAndParsing },
    { "Columns", TestColumns },
    { "Sorting", TestSorting },
    { "SlowColumnsAreThreadSafe", TestSlowColumnsAreThreadSafe },
    { "PropertyKeys", TestPropertyKeys },
    { "Icons", TestIcons },
    { "ContextMenu", TestContextMenu },
    { "Unload", TestUnload },
    { "DropLoadsModules", TestDropLoadsModules },
    { "DropAcceptsOnlyFiles", TestDropAcceptsOnlyFiles },
    { "RefreshFollowsViewLifetime", TestRefreshFollowsViewLifetime },
    { "Registration", TestRegistration },
};
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::printf("Usage: ExplorerModulesTests <path to ExplorerModulesNamespace.dll>\n");
        return 2;
    }
    if (FAILED(OleInitialize(nullptr))) {
        std::printf("OleInitialize failed\n");
        return 2;
    }

    int failedTests = 0;
    {
        Fixture f;
        wchar_t dllPath[MAX_PATH] = {};
        if (!GetFullPathNameW(argv[1], ARRAYSIZE(dllPath), dllPath, nullptr) || !LoadLibraryW(dllPath)) {
            std::printf("Cannot load %ls\n", argv[1]);
            return 2;
        }
        // The loader reports the path with its own casing; use that so comparisons are exact.
        GetModuleFileNameW(GetModuleHandleW(dllPath), dllPath, ARRAYSIZE(dllPath));
        f.dllPath = dllPath;

        // The folder needs a real, otherwise quiet location for its parsing names and change notifications.
        wchar_t tempDir[MAX_PATH] = {};
        GetTempPathW(ARRAYSIZE(tempDir), tempDir);
        f.folderPath = std::wstring(tempDir) + L"ExplorerModulesTests." + std::to_wstring(GetCurrentProcessId());
        CreateDirectoryW(f.folderPath.c_str(), nullptr);
        f.folderPidl.reset(ILCreateFromPathW(f.folderPath.c_str()));
        wil::unique_cotaskmem_string parsingName;
        if (!f.folderPidl ||
            FAILED(SHGetNameFromIDList(f.folderPidl.get(), SIGDN_DESKTOPABSOLUTEPARSING, parsingName.put()))) {
            std::printf("Cannot create the test folder %ls\n", f.folderPath.c_str());
            return 2;
        }
        f.folderParsingName = parsingName.get();
        f.folder = CreateFolder(f.dllPath, f.folderPidl.get());
        if (!f.folder) {
            std::printf("Cannot create the folder object\n");
            return 2;
        }

        for (const auto& test : kTests) {
            const int failuresBefore = g_failures;
            test.run(f);
            const bool passed = g_failures == failuresBefore;
            failedTests += passed ? 0 : 1;
            std::printf("[%s] %s\n", passed ? "PASS" : "FAIL", test.name);
        }
        RemoveDirectoryW(f.folderPath.c_str());
    }
    OleUninitialize();

    std::printf("%d of %zu tests failed\n", failedTests, ARRAYSIZE(kTests));
    return failedTests == 0 ? 0 : 1;
}
