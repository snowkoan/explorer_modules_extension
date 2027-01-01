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
#include <thumbcache.h>
#include <winver.h>
#include <wil/resource.h>
#include <wrl.h>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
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

std::wstring ModulePath(HMODULE module) {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, ARRAYSIZE(path));
    return path;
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

// Views ask for folders and other items alike; the navigation pane asks for folders only.
std::vector<UniqueIdList> Enumerate(IShellFolder* folder, SHCONTF flags = SHCONTF_FOLDERS | SHCONTF_NONFOLDERS) {
    std::vector<UniqueIdList> items;
    ComPtr<IEnumIDList> enumerator;
    if (folder->EnumObjects(nullptr, flags, &enumerator) != S_OK) {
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

UINT ColumnCount(IShellFolder2* folder) {
    UINT count = 0;
    SHCOLSTATEF state = 0;
    while (SUCCEEDED(folder->GetDefaultColumnState(count, &state))) {
        ++count;
    }
    return count;
}

// The index of the column with the title, or UINT_MAX.
UINT Column(IShellFolder2* folder, const wchar_t* title) {
    for (UINT column = 0;; ++column) {
        const std::wstring header = Details(folder, nullptr, column);
        if (header == title) {
            return column;
        }
        if (header == L"<failed>") {
            return UINT_MAX;
        }
    }
}

std::wstring Details(IShellFolder2* folder, PCUITEMID_CHILD item, const wchar_t* title) {
    return Details(folder, item, Column(folder, title));
}

bool IsUnloaded(IShellFolder2* folder, PCUITEMID_CHILD item) {
    return !Details(folder, item, L"Unloaded").empty();
}

// Unique among the folder's items; for unloaded modules, it ends with |<load time>.
std::wstring ParsingNameOf(IShellFolder* folder, PCUITEMID_CHILD item) {
    return DisplayName(folder, item, SHGDN_INFOLDER | SHGDN_FORPARSING);
}

std::wstring PathOf(IShellFolder* folder, PCUITEMID_CHILD item) {
    const std::wstring name = ParsingNameOf(folder, item);
    return name.substr(0, name.find(L'|'));
}

UniqueIdList Parse(IShellFolder* folder, std::wstring name) {
    LPITEMIDLIST pidl = nullptr;
    if (FAILED(folder->ParseDisplayName(nullptr, nullptr, name.data(), nullptr, &pidl, nullptr))) {
        return nullptr;
    }
    return UniqueIdList(pidl);
}

// The folder of an item, the way a view opens it.
ComPtr<IShellFolder2> BindTo(IShellFolder* folder, LPCITEMIDLIST pidl) {
    ComPtr<IShellFolder2> child;
    if (!pidl || FAILED(folder->BindToObject(pidl, nullptr, IID_PPV_ARGS(&child)))) {
        return nullptr;
    }
    return child;
}

// Whether two ID lists are the same bytes. ILIsEqual would ask the folders above them, which here include a file
// system folder that doesn't know our items.
bool SameIds(LPCITEMIDLIST a, LPCITEMIDLIST b) {
    return a && b && ILGetSize(a) == ILGetSize(b) && std::memcmp(a, b, ILGetSize(a)) == 0;
}

UINT IdCount(LPCITEMIDLIST pidl) {
    UINT count = 0;
    for (; pidl && pidl->mkid.cb; pidl = ILNext(pidl)) {
        ++count;
    }
    return count;
}

// Export names are ASCII.
std::string Narrow(const std::wstring& text) {
    std::string narrow;
    for (wchar_t c : text) {
        narrow.push_back(static_cast<char>(c));
    }
    return narrow;
}

PCUITEMID_CHILD FindByFileName(const std::vector<UniqueIdList>& items, IShellFolder* folder, const wchar_t* name) {
    for (const auto& item : items) {
        if (EqualsIgnoreCase(FileNameOf(PathOf(folder, item.get())), name)) {
            return item.get();
        }
    }
    return nullptr;
}

// The items that show the same load of a module as item, loaded or unloaded.
std::vector<PCUITEMID_CHILD> FindLoad(const std::vector<UniqueIdList>& items, IShellFolder* folder,
    PCUITEMID_CHILD item) {
    std::vector<PCUITEMID_CHILD> found;
    for (const auto& candidate : items) {
        if (folder->CompareIDs(SHCIDS_CANONICALONLY, candidate.get(), item) == S_OK) {
            found.push_back(candidate.get());
        }
    }
    return found;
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

// Runs this thread's messages until the condition holds or the time is up, and returns whether it holds.
bool PumpUntil(const std::function<bool()>& condition, DWORD milliseconds) {
    const ULONGLONG end = GetTickCount64() + milliseconds;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (condition()) {
            return true;
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= end) {
            return false;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, static_cast<DWORD>(std::min<ULONGLONG>(end - now, 50)),
            QS_ALLINPUT);
    }
}

// System DLLs this process doesn't load by itself, for loading and unloading in tests.
std::wstring NextUnloadedSystemDll() {
    static const wchar_t* const kCandidates[] = {
        L"msimg32.dll", L"wtsapi32.dll", L"dwmapi.dll", L"winmm.dll", L"netapi32.dll", L"mpr.dll", L"hid.dll",
        L"credui.dll", L"dxva2.dll", L"winusb.dll", L"wkscli.dll", L"pdh.dll", L"rasapi32.dll", L"mscms.dll",
        L"cabinet.dll", L"wevtapi.dll", L"dbghelp.dll", L"imagehlp.dll", L"fltlib.dll",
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

// Runs a command on the selected items, without UI. site stands for the view, which menus can ask for its window.
HRESULT InvokeVerb(IShellFolder* folder, std::vector<PCUITEMID_CHILD> items, const char* verbA,
    const wchar_t* verbW, IUnknown* site = nullptr) {
    ComPtr<IContextMenu> menu;
    HRESULT hr = folder->GetUIObjectOf(nullptr, static_cast<UINT>(items.size()), items.data(), IID_IContextMenu,
        nullptr, &menu);
    if (FAILED(hr)) {
        return hr;
    }
    if (site) {
        IUnknown_SetSite(menu.Get(), site);
    }
    CMINVOKECOMMANDINFOEX info = { sizeof(info) };
    info.fMask = CMIC_MASK_FLAG_NO_UI | (verbW ? CMIC_MASK_UNICODE : 0);
    info.lpVerb = verbA;
    info.lpVerbW = verbW;
    return menu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
}

HRESULT InvokeVerb(IShellFolder* folder, PCUITEMID_CHILD item, const char* verbA, const wchar_t* verbW,
    IUnknown* site = nullptr) {
    return InvokeVerb(folder, std::vector<PCUITEMID_CHILD>{ item }, verbA, verbW, site);
}

// The view a FakeBrowser shows. It records the items it is asked to select.
class FakeView final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IShellView> {
public:
    std::vector<UniqueIdList> selected;

    IFACEMETHODIMP SelectItem(PCUITEMID_CHILD item, SVSIF) override {
        selected.emplace_back(ILClone(item));
        return S_OK;
    }
    IFACEMETHODIMP GetWindow(HWND*) override { return E_NOTIMPL; }
    IFACEMETHODIMP ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP TranslateAccelerator(MSG*) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnableModeless(BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP UIActivate(UINT) override { return E_NOTIMPL; }
    IFACEMETHODIMP Refresh() override { return E_NOTIMPL; }
    IFACEMETHODIMP CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*, RECT*, HWND*) override {
        return E_NOTIMPL;
    }
    IFACEMETHODIMP DestroyViewWindow() override { return E_NOTIMPL; }
    IFACEMETHODIMP GetCurrentInfo(LPFOLDERSETTINGS) override { return E_NOTIMPL; }
    IFACEMETHODIMP AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) override { return E_NOTIMPL; }
    IFACEMETHODIMP SaveViewState() override { return E_NOTIMPL; }
    IFACEMETHODIMP GetItemObject(UINT, REFIID, void** ppv) override {
        *ppv = nullptr;
        return E_NOTIMPL;
    }
};

// The shell browser of a view's window, as a context menu finds it through its site. It records where it is asked
// to browse instead of going there, and shows a new view each time.
class FakeBrowser final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IServiceProvider, IShellBrowser> {
public:
    struct Browse {
        UniqueIdList pidl;
        UINT flags;
    };
    std::vector<Browse> browsed;
    ComPtr<FakeView> view = Microsoft::WRL::Make<FakeView>();

    IUnknown* AsSite() {
        return static_cast<IServiceProvider*>(this);
    }

    // IServiceProvider
    IFACEMETHODIMP QueryService(REFGUID service, REFIID riid, void** ppv) override {
        if (IsEqualGUID(service, SID_SShellBrowser)) {
            return QueryInterface(riid, ppv);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    // IShellBrowser
    IFACEMETHODIMP BrowseObject(LPCITEMIDLIST pidl, UINT flags) override {
        browsed.push_back({ UniqueIdList(ILClone(pidl)), flags });
        view = Microsoft::WRL::Make<FakeView>();
        return S_OK;
    }
    IFACEMETHODIMP GetWindow(HWND*) override { return E_NOTIMPL; }
    IFACEMETHODIMP ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetMenuSB(HMENU, HOLEMENU, HWND) override { return E_NOTIMPL; }
    IFACEMETHODIMP RemoveMenusSB(HMENU) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetStatusTextSB(LPCWSTR) override { return E_NOTIMPL; }
    IFACEMETHODIMP EnableModelessSB(BOOL) override { return E_NOTIMPL; }
    IFACEMETHODIMP TranslateAcceleratorSB(MSG*, WORD) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetViewStateStream(DWORD, IStream**) override { return E_NOTIMPL; }
    IFACEMETHODIMP GetControlWindow(UINT, HWND*) override { return E_NOTIMPL; }
    IFACEMETHODIMP SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT*) override { return E_NOTIMPL; }
    IFACEMETHODIMP QueryActiveShellView(IShellView** result) override { return view.CopyTo(result); }
    IFACEMETHODIMP OnViewWindowActive(IShellView*) override { return E_NOTIMPL; }
    IFACEMETHODIMP SetToolbarItems(LPTBBUTTONSB, UINT, UINT) override { return E_NOTIMPL; }
};

// The verb of the command that double-clicking the item runs, or empty if there is none or it is disabled.
std::wstring DefaultVerb(IShellFolder* folder, PCUITEMID_CHILD item) {
    constexpr UINT kFirst = 100;
    ComPtr<IContextMenu> menu;
    wil::unique_hmenu popup(CreatePopupMenu());
    if (FAILED(folder->GetUIObjectOf(nullptr, 1, &item, IID_IContextMenu, nullptr, &menu)) ||
        FAILED(menu->QueryContextMenu(popup.get(), 0, kFirst, kFirst + 50, CMF_DEFAULTONLY))) {
        return {};
    }
    const UINT id = GetMenuDefaultItem(popup.get(), FALSE, 0);
    wchar_t verb[64] = {};
    if (id == static_cast<UINT>(-1) || FAILED(menu->GetCommandString(id - kFirst, GCS_VERBW, nullptr,
            reinterpret_cast<LPSTR>(verb), ARRAYSIZE(verb)))) {
        return {};
    }
    return verb;
}

// Whether the item's context menu has an enabled Unload command.
bool CanUnload(IShellFolder* folder, PCUITEMID_CHILD item) {
    constexpr UINT kFirst = 100;
    ComPtr<IContextMenu> menu;
    wil::unique_hmenu popup(CreatePopupMenu());
    if (FAILED(folder->GetUIObjectOf(nullptr, 1, &item, IID_IContextMenu, nullptr, &menu)) ||
        FAILED(menu->QueryContextMenu(popup.get(), 0, kFirst, kFirst + 50, CMF_NORMAL))) {
        return false;
    }
    for (int i = 0; i < GetMenuItemCount(popup.get()); ++i) {
        wchar_t verb[64] = {};
        if (SUCCEEDED(menu->GetCommandString(GetMenuItemID(popup.get(), i) - kFirst, GCS_VERBW, nullptr,
                reinterpret_cast<LPSTR>(verb), ARRAYSIZE(verb))) && std::wstring(verb) == L"unload") {
            return !(GetMenuState(popup.get(), i, MF_BYPOSITION) & MF_GRAYED);
        }
    }
    return false;
}

// Builds an item ID, followed by the ID list's terminator, from a header and the strings after it.
template <typename Header>
std::vector<BYTE> MakeRawId(const Header& header, const wchar_t* strings, size_t stringBytes) {
    const USHORT cb = static_cast<USHORT>(sizeof(USHORT) + sizeof(header) + stringBytes);
    std::vector<BYTE> bytes(cb + sizeof(USHORT));
    std::memcpy(bytes.data(), &cb, sizeof(cb));
    std::memcpy(bytes.data() + sizeof(cb), &header, sizeof(header));
    std::memcpy(bytes.data() + sizeof(cb) + sizeof(header), strings, stringBytes);
    return bytes;
}

// Builds a module item ID with our layout from raw parts, so tests can corrupt any field.
std::vector<BYTE> MakeRawItem(DWORD signature, WORD version, const wchar_t* path, size_t pathBytes) {
    const Pidl::PidlData data = { signature, version, 0x10000, 0x2000, 0x01DC000000000000, 0 };
    return MakeRawId(data, path, pathBytes);
}

// Builds the ID of an item inside a module: export 7 at 0x1000, named by the strings.
std::vector<BYTE> MakeRawEntry(DWORD signature, WORD version, ModuleContents::Kind kind, WORD list,
    const wchar_t* strings, size_t stringBytes) {
    const Pidl::EntryData data = { signature, version, static_cast<WORD>(kind), list, 7, 0x1000, 0, 0, 0, 0, 0 };
    return MakeRawId(data, strings, stringBytes);
}

template <typename T>
void SetField(std::vector<BYTE>& item, size_t offset, T value) {
    std::memcpy(item.data() + sizeof(USHORT) + offset, &value, sizeof(value));
}

PCUITEMID_CHILD AsItem(const std::vector<BYTE>& bytes) {
    return reinterpret_cast<PCUITEMID_CHILD>(bytes.data());
}

Pidl::PidlData DataOf(PCUITEMID_CHILD item) {
    Pidl::PidlData data = {};
    std::memcpy(&data, reinterpret_cast<const BYTE*>(item) + sizeof(USHORT), sizeof(data));
    return data;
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

// The files in a data object's CF_HDROP list.
std::vector<std::wstring> FileListOf(IDataObject* data) {
    std::vector<std::wstring> paths;
    FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    STGMEDIUM medium = {};
    if (FAILED(data->GetData(&format, &medium))) {
        return paths;
    }
    auto drop = static_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
        path.resize(DragQueryFileW(drop, i, path.data(), static_cast<UINT>(path.size())));
        paths.push_back(std::move(path));
    }
    ReleaseStgMedium(&medium);
    return paths;
}

IMAGE_NT_HEADERS* HeadersOf(HMODULE module) {
    auto base = reinterpret_cast<BYTE*>(module);
    return reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
}

// Writes to a loaded module's tables, which the loader made read-only.
template <typename T>
void WriteProtected(T* at, T value) {
    DWORD protection = 0;
    VirtualProtect(at, sizeof(T), PAGE_READWRITE, &protection);
    *at = value;
    VirtualProtect(at, sizeof(T), protection, &protection);
}

// Redirects a module's calls to an imported function by rewriting its import address table entry, as a hook does.
class ImportPatch {
public:
    ImportPatch(HMODULE module, void* original, void* replacement) : original_(original) {
        auto base = reinterpret_cast<BYTE*>(module);
        const auto& imports = HeadersOf(module)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        for (auto dll = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); dll->Name; ++dll) {
            for (auto slot = reinterpret_cast<void**>(base + dll->FirstThunk); *slot; ++slot) {
                if (*slot == original) {
                    slot_ = slot;
                    WriteProtected(slot_, replacement);
                    return;
                }
            }
        }
    }

    ~ImportPatch() {
        if (slot_) {
            WriteProtected(slot_, original_);
        }
    }

    bool IsActive() const {
        return slot_ != nullptr;
    }

private:
    void* original_;
    void** slot_ = nullptr;
};

// Points an export somewhere else by rewriting its export table entry, as a hook can, so that GetProcAddress and
// the imports the loader resolves from then on go there.
class ExportPatch {
public:
    ExportPatch(HMODULE module, const char* name, DWORD rva) {
        auto base = reinterpret_cast<BYTE*>(module);
        const auto& directory = HeadersOf(module)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        auto exports = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + directory.VirtualAddress);
        auto names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
        auto nameOrdinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
        auto functions = reinterpret_cast<DWORD*>(base + exports->AddressOfFunctions);
        for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
            if (std::strcmp(reinterpret_cast<const char*>(base + names[i]), name) == 0) {
                entry_ = &functions[nameOrdinals[i]];
                original_ = *entry_;
                WriteProtected(entry_, rva);
                return;
            }
        }
    }

    ~ExportPatch() {
        if (entry_) {
            WriteProtected(entry_, original_);
        }
    }

    bool IsActive() const {
        return entry_ != nullptr;
    }

private:
    DWORD original_ = 0;
    DWORD* entry_ = nullptr;
};

// Overwrites the start of a function with a jump to another one, as inline hooks, such as Detours', do.
class CodePatch {
public:
    CodePatch(void* function, void* destination) : at_(static_cast<BYTE*>(function)) {
        // jmp [rip + 0], followed by the address to jump to: a jump that reaches anywhere.
        Bytes jump = { 0xFF, 0x25, 0, 0, 0, 0 };
        std::memcpy(jump + 6, &destination, sizeof(destination));
        std::memcpy(original_, at_, sizeof(original_));
        Write(jump);
    }

    ~CodePatch() {
        Write(original_);
    }

    static constexpr DWORD kSize = 14;

private:
    using Bytes = BYTE[kSize];

    void Write(const Bytes& bytes) {
        DWORD protection = 0;
        VirtualProtect(at_, kSize, PAGE_EXECUTE_READWRITE, &protection);
        std::memcpy(at_, bytes, kSize);
        VirtualProtect(at_, kSize, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), at_, kSize);
    }

    BYTE* at_;
    Bytes original_ = {};
};

// Changes code that never runs: single bytes of the padding between a module's functions, which MSVC fills with
// int3 (0xCC). A run of 16 of them can't be part of an instruction.
class PaddingPatch {
public:
    // Changes count places, far enough apart to count as separate changes.
    PaddingPatch(HMODULE module, size_t count) {
        constexpr size_t kRun = 16;
        constexpr ptrdiff_t kApart = 64;
        auto base = reinterpret_cast<BYTE*>(module);
        const IMAGE_NT_HEADERS* headers = HeadersOf(module);
        const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(headers);
        for (WORD i = 0; i < headers->FileHeader.NumberOfSections; ++i, ++section) {
            if (!(section->Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
                continue;
            }
            BYTE* const end = base + section->VirtualAddress + section->Misc.VirtualSize;
            for (BYTE* at = base + section->VirtualAddress; at + kRun <= end && changed_.size() < count; ++at) {
                if (std::all_of(at, at + kRun, [](BYTE b) { return b == 0xCC; }) &&
                    (changed_.empty() || at - changed_.back() >= kApart)) {
                    changed_.push_back(at + kRun / 2);
                    Write(changed_.back(), 0x90);
                    at += kRun;
                }
            }
        }
    }

    ~PaddingPatch() {
        for (BYTE* at : changed_) {
            Write(at, 0xCC);
        }
    }

    size_t Count() const {
        return changed_.size();
    }

private:
    static void Write(BYTE* at, BYTE value) {
        DWORD protection = 0;
        VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &protection);
        *at = value;
        VirtualProtect(at, 1, protection, &protection);
        FlushInstructionCache(GetCurrentProcess(), at, 1);
    }

    std::vector<BYTE*> changed_;
};

void STDAPICALLTYPE IgnoreChangeNotify(LONG, UINT, LPCVOID, LPCVOID) {
}

struct ImportSlot {
    std::wstring module;
    // "#12" for an import by ordinal.
    std::wstring name;
    // Of its import address table entry.
    DWORD rva;
    UINT64 address;
};

// A loaded module's imports (not its delay-loaded ones), from the import descriptors in its memory. Each module's
// import lookup table names the functions, and the loader wrote their addresses into its import address table.
std::vector<ImportSlot> ImportSlotsOf(HMODULE module) {
    std::vector<ImportSlot> slots;
    auto base = reinterpret_cast<const BYTE*>(module);
    const auto& imports = HeadersOf(module)->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto dll = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); dll->Name; ++dll) {
        const auto rawModule = reinterpret_cast<const char*>(base + dll->Name);
        const std::wstring moduleName(rawModule, rawModule + std::strlen(rawModule));
        auto lookup = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + dll->OriginalFirstThunk);
        auto slot = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + dll->FirstThunk);
        for (; lookup->u1.AddressOfData; ++lookup, ++slot) {
            std::wstring name;
            if (IMAGE_SNAP_BY_ORDINAL(lookup->u1.Ordinal)) {
                name = L"#" + std::to_wstring(IMAGE_ORDINAL(lookup->u1.Ordinal));
            } else {
                const char* rawName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                    base + lookup->u1.AddressOfData)->Name;
                name.assign(rawName, rawName + std::strlen(rawName));
            }
            slots.push_back({ moduleName, std::move(name), static_cast<DWORD>(reinterpret_cast<const BYTE*>(slot) - base),
                slot->u1.Function });
        }
    }
    return slots;
}

// The loaded module that contains the address, or nullptr.
HMODULE ModuleAt(UINT64 address) {
    HMODULE module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &module);
    return module;
}

std::wstring ModuleFileNameAt(UINT64 address) {
    HMODULE module = ModuleAt(address);
    return module ? FileNameOf(ModulePath(module)) : std::wstring();
}

// The absolute ID list of a loaded module's item, which opening the module browses to.
UniqueIdList AbsoluteIdOf(Fixture& f, HMODULE module) {
    auto item = Parse(f.folder.Get(), ModulePath(module));
    return UniqueIdList(item ? ILCombine(f.folderPidl.get(), item.get()) : nullptr);
}

UINT64 HexValue(const std::wstring& text) {
    return wcstoull(text.c_str(), nullptr, 16);
}

// The Hooks column of a loaded module. Listing the folder has it checked again.
std::wstring HooksOf(Fixture& f, const std::wstring& path) {
    Enumerate(f.folder.Get());
    auto item = Parse(f.folder.Get(), path);
    return item ? Details(f.folder.Get(), item.get(), L"Hooks") : L"<failed>";
}

// What shows when the pointer rests on an item, or "" if nothing does.
std::wstring InfoTipOf(IShellFolder* folder, PCUITEMID_CHILD item) {
    ComPtr<IQueryInfo> info;
    wil::unique_cotaskmem_string tip;
    if (FAILED(folder->GetUIObjectOf(nullptr, 1, &item, IID_IQueryInfo, nullptr, &info)) ||
        FAILED(info->GetInfoTip(QITIPF_DEFAULT, &tip)) || !tip) {
        return {};
    }
    return tip.get();
}

// The mode that a view of the folder starts in when the user hasn't chosen one for it, or FLVM_UNSPECIFIED if the
// folder doesn't say. The view asks its callback, in either of two ways, which must agree.
FOLDERLOGICALVIEWMODE DefaultViewModeOf(IShellFolder* folder) {
    ComPtr<IShellView> view;
    ComPtr<IShellFolderView> folderView;
    ComPtr<IShellFolderViewCB> callback;
    // Taking the callback out of the view is the only way to reach it; it goes back right away.
    if (FAILED(folder->CreateViewObject(nullptr, IID_PPV_ARGS(&view))) || FAILED(view.As(&folderView)) ||
        FAILED(folderView->SetCallback(nullptr, &callback)) || !callback) {
        return FLVM_UNSPECIFIED;
    }
    ComPtr<IShellFolderViewCB> none;
    folderView->SetCallback(callback.Get(), &none);
    FOLDERVIEWMODE mode = FVM_AUTO;
    ComPtr<IFolderViewSettings> settings;
    FOLDERLOGICALVIEWMODE logicalMode = FLVM_UNSPECIFIED;
    if (callback->MessageSFVCB(SFVM_DEFVIEWMODE, 0, reinterpret_cast<LPARAM>(&mode)) != S_OK ||
        FAILED(callback.As(&settings)) || FAILED(settings->GetViewMode(&logicalMode)) ||
        (mode == FVM_DETAILS) != (logicalMode == FLVM_DETAILS)) {
        return FLVM_UNSPECIFIED;
    }
    return logicalMode;
}

// Where opening an item in a view's window goes: the folder it browses to, and the item it selects there once the
// new view shows, if any.
struct Opened {
    UniqueIdList folder;
    UniqueIdList selected;
};

Opened Open(IShellFolder* folder, PCUITEMID_CHILD item) {
    Opened opened;
    auto browser = Microsoft::WRL::Make<FakeBrowser>();
    if (FAILED(InvokeVerb(folder, item, "open", nullptr, browser->AsSite())) || browser->browsed.size() != 1) {
        return opened;
    }
    opened.folder = std::move(browser->browsed.front().pidl);
    // It selects on a timer of this thread.
    const auto view = browser->view;
    if (PumpUntil([&] { return !view->selected.empty(); }, 2000)) {
        opened.selected = std::move(view->selected.front());
    }
    return opened;
}

// Whether opening the item goes to the export at address: to the Exports list of the module address is in, with
// the export selected.
bool OpensExportAt(Fixture& f, IShellFolder* folder, PCUITEMID_CHILD item, UINT64 address) {
    const auto opened = Open(folder, item);
    auto list = Parse(f.folder.Get(), ModulePath(ModuleAt(address)) + L"\\Exports");
    auto exports = BindTo(f.folder.Get(), list.get());
    const UniqueIdList expected(list ? ILCombine(f.folderPidl.get(), list.get()) : nullptr);
    return exports && opened.selected && SameIds(opened.folder.get(), expected.get()) &&
        HexValue(Details(exports.Get(), opened.selected.get(), L"Address")) == address;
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

struct Notification {
    LONG event;
    UniqueIdList item;
    UniqueIdList newItem;
};

// Collects the change notifications about a folder and its items, the way a view of the folder sees them.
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
            SHCNE_CREATE | SHCNE_MKDIR | SHCNE_DELETE | SHCNE_RMDIR | SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER |
                SHCNE_UPDATEITEM | SHCNE_UPDATEDIR, kMessage, 1, &entry);
    }

    ~ChangeWatcher() {
        if (registration_) {
            SHChangeNotifyDeregister(registration_);
        }
    }

    bool IsRegistered() const {
        return registration_ != 0;
    }

    // Pumps messages for the given time and returns the notifications that arrived.
    std::vector<Notification> Collect(DWORD milliseconds) {
        notifications_.clear();
        PumpUntil([] { return false; }, milliseconds);
        return std::move(notifications_);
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
                self->notifications_.push_back({ event, UniqueIdList(pidls[0] ? ILClone(pidls[0]) : nullptr),
                    UniqueIdList(pidls[1] ? ILClone(pidls[1]) : nullptr) });
                SHChangeNotification_Unlock(lock);
            }
            return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    wil::unique_hwnd window_;
    ULONG registration_ = 0;
    std::vector<Notification> notifications_;
};

// Whether one of the notifications is the event for the loaded module at path. Renames are to its unloaded item.
bool HasNotification(const Fixture& f, const std::vector<Notification>& notifications, LONG event,
    const std::wstring& path) {
    for (const auto& notification : notifications) {
        if (notification.event != event || !notification.item ||
            !ILIsParent(f.folderPidl.get(), notification.item.get(), TRUE)) {
            continue;
        }
        PCUITEMID_CHILD item = ILFindLastID(notification.item.get());
        if (!EqualsIgnoreCase(PathOf(f.folder.Get(), item), path) || IsUnloaded(f.folder.Get(), item)) {
            continue;
        }
        if (event != SHCNE_RENAMEFOLDER) {
            return true;
        }
        PCUITEMID_CHILD newItem = notification.newItem ? ILFindLastID(notification.newItem.get()) : nullptr;
        if (newItem && IsUnloaded(f.folder.Get(), newItem) &&
            f.folder->CompareIDs(SHCIDS_CANONICALONLY, item, newItem) == S_OK) {
            return true;
        }
    }
    return false;
}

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

    // Modules are folders, so the navigation pane, which asks for folders only, lists them too.
    CHECK(Enumerate(f.folder.Get(), SHCONTF_FOLDERS).size() == items.size());
    ComPtr<IEnumIDList> enumerator;
    CHECK(f.folder->EnumObjects(nullptr, SHCONTF_NONFOLDERS, &enumerator) == S_FALSE && !enumerator);
}

void TestEnumeratorPositions(Fixture& f) {
    ComPtr<IEnumIDList> enumerator;
    CHECK(f.folder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS, &enumerator) == S_OK);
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
    CHECK(SUCCEEDED(f.folder->GetAttributesOf(1, &item, &attributes)) && attributes == kItemAttributes);
    attributes = SFGAO_CANCOPY | SFGAO_GHOSTED;
    CHECK(SUCCEEDED(f.folder->GetAttributesOf(1, &item, &attributes)) && attributes == SFGAO_CANCOPY);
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
        MakeRawItem(Pidl::kSignature, Pidl::kVersion - 1, path, pathBytes),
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
        const std::wstring parsingName = ParsingNameOf(f.folder.Get(), item.get());
        const std::wstring path = PathOf(f.folder.Get(), item.get());
        CHECK(!PathIsRelativeW(path.c_str()));
        CHECK(DisplayName(f.folder.Get(), item.get(), SHGDN_NORMAL) == FileNameOf(path));

        const std::wstring full = DisplayName(f.folder.Get(), item.get(), SHGDN_FORPARSING);
        CHECK(full == f.folderParsingName + L"\\" + parsingName);

        auto parsed = Parse(f.folder.Get(), parsingName);
        CHECK(parsed && f.folder->CompareIDs(SHCIDS_ALLFIELDS, parsed.get(), item.get()) == S_OK);
        parsingNames.push_back(parsingName);
    }
    std::sort(parsingNames.begin(), parsingNames.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    CHECK(std::adjacent_find(parsingNames.begin(), parsingNames.end(), EqualsIgnoreCase) == parsingNames.end());

    CHECK(!Parse(f.folder.Get(), L"kernel32.dll"));
    CHECK(!Parse(f.folder.Get(), L"C:\\does\\not\\exist.dll"));
    // Unloaded modules are named by path and load time.
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    CHECK(!Parse(f.folder.Get(), kernel32 + L"|0"));
    CHECK(!Parse(f.folder.Get(), kernel32 + L"|not a time"));
}

void TestColumns(Fixture& f) {
    const wchar_t* const kTitles[] = {
        L"Name", L"Loaded", L"Unloaded", L"Load reason", L"Loaded by", L"Registered as", L"Signed by",
        L"Protections", L"Hooks", L"References", L"Description", L"Base Address", L"Path", L"Size", L"Company",
        L"Version", L"Architecture", L"COM classes",
    };
    // These read the image file, its memory, or the registry, so the view fetches them off the UI thread.
    const std::wstring kSlowTitles[] = {
        L"Registered as", L"Signed by", L"Protections", L"Hooks", L"Description", L"Company", L"Version",
        L"Architecture", L"COM classes",
    };
    // These, and the ones after them, are only shown when the user adds them.
    const UINT firstOptional = Column(f.folder.Get(), L"Size");
    CHECK(ColumnCount(f.folder.Get()) == ARRAYSIZE(kTitles));
    for (UINT column = 0; column < ARRAYSIZE(kTitles); ++column) {
        SHCOLSTATEF state = 0;
        CHECK(Details(f.folder.Get(), nullptr, column) == kTitles[column]);
        CHECK(SUCCEEDED(f.folder->GetDefaultColumnState(column, &state)));
        CHECK(((state & SHCOLSTATE_SLOW) != 0) == std::ranges::contains(kSlowTitles, kTitles[column]));
        CHECK(((state & SHCOLSTATE_ONBYDEFAULT) != 0) == (column < firstOptional));
    }

    auto items = Enumerate(f.folder.Get());
    auto kernel32 = FindByFileName(items, f.folder.Get(), L"kernel32.dll");
    CHECK(kernel32);
    if (kernel32) {
        const std::wstring path = PathOf(f.folder.Get(), kernel32);
        CHECK(Details(f.folder.Get(), kernel32, L"Name") == FileNameOf(path));
        CHECK(Details(f.folder.Get(), kernel32, L"Path") == path);
        CHECK(Details(f.folder.Get(), kernel32, L"Company") == L"Microsoft Corporation");
        CHECK(Details(f.folder.Get(), kernel32, L"Signed by") == L"Microsoft Windows");
        CHECK(!Details(f.folder.Get(), kernel32, L"Loaded").empty());
        CHECK(Details(f.folder.Get(), kernel32, L"Unloaded").empty());
#if defined(_M_X64)
        CHECK(Details(f.folder.Get(), kernel32, L"Architecture") == L"x64");
#endif
    }
    auto self = FindByFileName(items, f.folder.Get(), FileNameOf(f.dllPath).c_str());
    CHECK(self && Details(f.folder.Get(), self, L"Signed by") == L"Not signed");
    auto exe = FindByFileName(items, f.folder.Get(), FileNameOf(ModulePath(nullptr)).c_str());
    CHECK(exe && Details(f.folder.Get(), exe, L"Load reason") == L"Process executable");

    // A static import names the module that imported it.
    size_t staticImports = 0;
    for (const auto& item : items) {
        const std::wstring importer = Details(f.folder.Get(), item.get(), L"Loaded by");
        if (Details(f.folder.Get(), item.get(), L"Load reason") == L"Static import" && !importer.empty()) {
            ++staticImports;
            CHECK(FindByFileName(items, f.folder.Get(), importer.c_str()) != nullptr);
        }
    }
    CHECK(staticImports > 0);
}

void TestLoadedBy(Fixture& f) {
    // Who called LoadLibrary: this program, then nothing else that isn't the loader.
    const std::wstring path = NextUnloadedSystemDll();
    wil::unique_hmodule module(LoadLibraryW(path.c_str()));
    auto item = Parse(f.folder.Get(), path);
    CHECK(item);
    if (!item) {
        return;
    }
    CHECK(Details(f.folder.Get(), item.get(), L"Load reason") == L"LoadLibrary");
    CHECK(EqualsIgnoreCase(Details(f.folder.Get(), item.get(), L"Loaded by"), FileNameOf(ModulePath(nullptr))));

    // Modules loaded by a drop name this extension, which loads them on its own thread.
    const std::wstring dropped = NextUnloadedSystemDll();
    ComPtr<IDropTarget> target;
    auto fileList = MakeFileListData(dropped);
    DWORD effect = DROPEFFECT_COPY;
    CHECK(SUCCEEDED(f.folder->CreateViewObject(nullptr, IID_PPV_ARGS(&target))) && fileList &&
        SUCCEEDED(target->Drop(fileList.Get(), 0, {}, &effect)));
    CHECK(WaitFor([&] { return GetModuleHandleW(dropped.c_str()) != nullptr; }, 5000));
    auto droppedItem = Parse(f.folder.Get(), dropped);
    CHECK(droppedItem && Details(f.folder.Get(), droppedItem.get(), L"Loaded by").starts_with(FileNameOf(f.dllPath)));
    if (HMODULE loaded = GetModuleHandleW(dropped.c_str())) {
        FreeLibrary(loaded);
    }
}

void TestSorting(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    std::vector<PCUITEMID_CHILD> sorted;
    for (const auto& item : items) {
        sorted.push_back(item.get());
    }
    const UINT baseAddress = Column(f.folder.Get(), L"Base Address");
    const UINT size = Column(f.folder.Get(), L"Size");
    const UINT loaded = Column(f.folder.Get(), L"Loaded");
    const UINT references = Column(f.folder.Get(), L"References");
    for (UINT column = 0; column < ColumnCount(f.folder.Get()); ++column) {
        std::sort(sorted.begin(), sorted.end(), [&](PCUITEMID_CHILD a, PCUITEMID_CHILD b) {
            return CompareCode(f.folder->CompareIDs(column, a, b)) < 0;
        });
        for (size_t i = 1; i < sorted.size(); ++i) {
            CHECK(CompareCode(f.folder->CompareIDs(column, sorted[i - 1], sorted[i])) < 0);
            CHECK(CompareCode(f.folder->CompareIDs(column, sorted[i], sorted[i - 1])) > 0);
        }
        // Numeric columns sort by value, not by their text. A module loaded again often gets the address it had.
        for (size_t i = 1; column == baseAddress && i < sorted.size(); ++i) {
            CHECK(wcstoull(Details(f.folder.Get(), sorted[i - 1], column).c_str(), nullptr, 16) <=
                wcstoull(Details(f.folder.Get(), sorted[i], column).c_str(), nullptr, 16));
        }
        for (size_t i = 1; column == size && i < sorted.size(); ++i) {
            CHECK(wcstoul(Details(f.folder.Get(), sorted[i - 1], column).c_str(), nullptr, 16) <=
                wcstoul(Details(f.folder.Get(), sorted[i], column).c_str(), nullptr, 16));
        }
        for (size_t i = 1; column == loaded && i < sorted.size(); ++i) {
            CHECK(DataOf(sorted[i - 1]).loadTime <= DataOf(sorted[i]).loadTime);
        }
        // Pinned modules count as the most references.
        auto count = [&](PCUITEMID_CHILD item) {
            const std::wstring text = Details(f.folder.Get(), item, column);
            return text == L"Pinned" ? LLONG_MAX : text.empty() ? -1 : std::stoll(text);
        };
        for (size_t i = 1; column == references && i < sorted.size(); ++i) {
            CHECK(count(sorted[i - 1]) <= count(sorted[i]));
        }
    }

    // An item is one load of a module: the module loaded again, at another time or address, is another item. The
    // same load once the module unloaded is the same item, changed.
    const wchar_t path[] = L"C:\\x.dll";
    auto first = MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, sizeof(path));
    auto later = first;
    SetField(later, offsetof(Pidl::PidlData, loadTime), DataOf(AsItem(first)).loadTime + 1);
    auto moved = first;
    SetField(moved, offsetof(Pidl::PidlData, baseAddress), UINT64{ 0x20000 });
    auto unloaded = first;
    SetField(unloaded, offsetof(Pidl::PidlData, unloadTime), DataOf(AsItem(first)).loadTime + 1);
    CHECK(f.folder->CompareIDs(SHCIDS_CANONICALONLY, AsItem(first), AsItem(later)) != S_OK);
    CHECK(f.folder->CompareIDs(SHCIDS_CANONICALONLY, AsItem(first), AsItem(moved)) != S_OK);
    CHECK(f.folder->CompareIDs(SHCIDS_CANONICALONLY, AsItem(first), AsItem(unloaded)) == S_OK);
    CHECK(f.folder->CompareIDs(SHCIDS_ALLFIELDS, AsItem(first), AsItem(unloaded)) != S_OK);
}

void TestSlowColumnsAreThreadSafe(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    std::vector<UINT> slowColumns;
    for (UINT column = 0; column < ColumnCount(f.folder.Get()); ++column) {
        SHCOLSTATEF state = 0;
        if (SUCCEEDED(f.folder->GetDefaultColumnState(column, &state)) && (state & SHCOLSTATE_SLOW)) {
            slowColumns.push_back(column);
        }
    }
    // Several threads read the image info and signature caches while they fill, as background threads of the
    // view do.
    std::vector<std::vector<std::wstring>> results(8);
    std::vector<std::thread> threads;
    for (auto& result : results) {
        threads.emplace_back([&] {
            for (const auto& item : items) {
                for (UINT column : slowColumns) {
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
    const UINT count = ColumnCount(f.folder.Get());
    CHECK(SUCCEEDED(f.folder->MapColumnToSCID(Column(f.folder.Get(), L"Name"), &key)) &&
        IsEqualPropertyKey(key, PKEY_ItemNameDisplay));
    CHECK(SUCCEEDED(f.folder->MapColumnToSCID(Column(f.folder.Get(), L"Company"), &key)) &&
        IsEqualPropertyKey(key, PKEY_Company));
    CHECK(f.folder->MapColumnToSCID(Column(f.folder.Get(), L"Base Address"), &key) == E_NOTIMPL);
    CHECK(f.folder->MapColumnToSCID(count, &key) == E_INVALIDARG);

    auto items = Enumerate(f.folder.Get());
    auto kernel32 = FindByFileName(items, f.folder.Get(), L"kernel32.dll");
    CHECK(kernel32);
    if (!kernel32) {
        return;
    }
    // Every mapped column has the same value through either interface.
    for (UINT column = 0; column < count; ++column) {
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

ComPtr<IExtractIconW> IconOf(IShellFolder* folder, PCUITEMID_CHILD item) {
    ComPtr<IExtractIconW> icon;
    CHECK(SUCCEEDED(folder->GetUIObjectOf(nullptr, 1, &item, IID_IExtractIconW, nullptr, &icon)));
    return icon;
}

void TestIcons(Fixture& f) {
    wchar_t location[MAX_PATH] = {};
    int index = -1;
    UINT flags = 0;
    HICON largeIcon = nullptr;
    HICON smallIcon = nullptr;

    // Modules with icons show their own.
    const std::wstring shell32 = ModulePath(GetModuleHandleW(L"shell32.dll"));
    auto item = Parse(f.folder.Get(), shell32);
    auto icon = item ? IconOf(f.folder.Get(), item.get()) : nullptr;
    if (icon) {
        CHECK(icon->GetIconLocation(0, location, ARRAYSIZE(location), &index, &flags) == S_OK);
        CHECK(EqualsIgnoreCase(location, shell32) && index == 0 && (flags & GIL_PERINSTANCE));
        // The caller extracts it from the file.
        CHECK(icon->Extract(location, index, &largeIcon, &smallIcon, MAKELONG(32, 16)) == S_FALSE);
    }

    // Others show the icon of their file type.
    const std::wstring ntdll = ModulePath(GetModuleHandleW(L"ntdll.dll"));
    item = Parse(f.folder.Get(), ntdll);
    icon = item ? IconOf(f.folder.Get(), item.get()) : nullptr;
    if (icon) {
        CHECK(icon->GetIconLocation(0, location, ARRAYSIZE(location), &index, &flags) == S_OK);
        CHECK(!EqualsIgnoreCase(location, ntdll));
    }

    // Finding out takes reading the file, which views do off the UI thread. The module must be one that no earlier
    // test read the image of.
    const std::wstring path = NextUnloadedSystemDll();
    wil::unique_hmodule module(LoadLibraryW(path.c_str()));
    item = Parse(f.folder.Get(), path);
    icon = item ? IconOf(f.folder.Get(), item.get()) : nullptr;
    if (icon) {
        CHECK(icon->GetIconLocation(GIL_ASYNC, location, ARRAYSIZE(location), &index, &flags) == E_PENDING);
        CHECK(icon->GetIconLocation(0, location, ARRAYSIZE(location), &index, &flags) == S_OK);
        CHECK(icon->GetIconLocation(GIL_ASYNC, location, ARRAYSIZE(location), &index, &flags) == S_OK);
    }
}

void TestDataObject(Fixture& f) {
    auto items = Enumerate(f.folder.Get());
    PCUITEMID_CHILD selection[] = {
        FindByFileName(items, f.folder.Get(), L"kernel32.dll"),
        FindByFileName(items, f.folder.Get(), L"shell32.dll"),
    };
    CHECK(selection[0] && selection[1]);
    if (!selection[0] || !selection[1]) {
        return;
    }
    // Dragging or copying items hands out their module files.
    ComPtr<IDataObject> data;
    CHECK(SUCCEEDED(f.folder->GetUIObjectOf(nullptr, 2, selection, IID_IDataObject, nullptr, &data)));
    auto files = data ? FileListOf(data.Get()) : std::vector<std::wstring>();
    CHECK(files.size() == 2);
    for (PCUITEMID_CHILD item : selection) {
        const std::wstring path = PathOf(f.folder.Get(), item);
        CHECK(std::ranges::any_of(files, [&](const std::wstring& file) { return EqualsIgnoreCase(file, path); }));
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
    constexpr UINT kCommands = 6;
    wil::unique_hmenu full(CreatePopupMenu());
    CHECK(menu->QueryContextMenu(full.get(), 0, kFirst, kFirst + 50, CMF_NORMAL) == MAKE_HRESULT(0, 0, kCommands));
    CHECK(GetMenuItemCount(full.get()) == kCommands);
    CHECK(GetMenuDefaultItem(full.get(), FALSE, 0) == kFirst);

    // Double-click and Enter ask for the default command only.
    wil::unique_hmenu defaultOnly(CreatePopupMenu());
    CHECK(menu->QueryContextMenu(defaultOnly.get(), 0, kFirst, kFirst + 50, CMF_DEFAULTONLY) == MAKE_HRESULT(0, 0, 1));
    CHECK(GetMenuItemCount(defaultOnly.get()) == 1);
    CHECK(GetMenuDefaultItem(defaultOnly.get(), FALSE, 0) == kFirst);

    wil::unique_hmenu noDefault(CreatePopupMenu());
    CHECK(SUCCEEDED(menu->QueryContextMenu(noDefault.get(), 0, kFirst, kFirst + 50, CMF_NODEFAULT)));
    CHECK(GetMenuDefaultItem(noDefault.get(), FALSE, 0) == static_cast<UINT>(-1));

    // Open, the default, opens the module like a folder.
    const wchar_t* const kVerbs[kCommands] = {
        L"open", L"openlocation", L"copy", L"copypath", L"unload", L"properties",
    };
    for (UINT id = 0; id < kCommands; ++id) {
        CHECK(menu->GetCommandString(id, GCS_VALIDATEW, nullptr, nullptr, 0) == S_OK);
        wchar_t verbW[64] = {};
        CHECK(SUCCEEDED(menu->GetCommandString(id, GCS_VERBW, nullptr, reinterpret_cast<LPSTR>(verbW),
            ARRAYSIZE(verbW))) && std::wstring(verbW) == kVerbs[id]);
    }
    CHECK(menu->GetCommandString(kCommands, GCS_VALIDATEW, nullptr, nullptr, 0) == S_FALSE);

    char verbA[64] = {};
    CHECK(SUCCEEDED(menu->GetCommandString(4, GCS_VERBA, nullptr, verbA, ARRAYSIZE(verbA))));
    CHECK(std::string(verbA) == "unload");
    char helpA[256] = {};
    CHECK(SUCCEEDED(menu->GetCommandString(4, GCS_HELPTEXTA, nullptr, helpA, ARRAYSIZE(helpA))) && helpA[0]);

    CHECK(FAILED(InvokeVerb(f.folder.Get(), item, "nosuchverb", nullptr)));
    CHECK(FAILED(InvokeVerb(f.folder.Get(), item, "unload", L"nosuchverb")));
}

void TestModuleFolders(Fixture& f) {
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    auto module = Parse(f.folder.Get(), kernel32);
    auto folder = module ? BindTo(f.folder.Get(), module.get()) : nullptr;
    CHECK(folder);
    if (!folder) {
        return;
    }
    UniqueIdList modulePidl(ILCombine(f.folderPidl.get(), module.get()));
    ComPtr<IPersistFolder2> persist;
    UniqueIdList current;
    CHECK(SUCCEEDED(folder.As(&persist)) && SUCCEEDED(persist->GetCurFolder(current.put())) &&
        SameIds(current.get(), modulePidl.get()));

    // A module holds three lists, which are folders.
    auto lists = Enumerate(folder.Get(), SHCONTF_FOLDERS);
    CHECK(lists.size() == 3);
    CHECK(Enumerate(folder.Get(), SHCONTF_NONFOLDERS).empty());
    if (lists.size() != 3) {
        return;
    }
    CHECK(DisplayName(folder.Get(), lists[0].get(), SHGDN_NORMAL) == L"Exports");
    CHECK(DisplayName(folder.Get(), lists[1].get(), SHGDN_NORMAL) == L"Imports");
    CHECK(DisplayName(folder.Get(), lists[2].get(), SHGDN_NORMAL) == L"Sections");
    SFGAOF attributes = 0;
    CHECK(SUCCEEDED(folder->GetAttributesOf(0, nullptr, &attributes)) &&
        attributes == (SFGAO_FOLDER | SFGAO_HASSUBFOLDER));
    PCUITEMID_CHILD exportsItem = lists[0].get();
    attributes = 0;
    CHECK(SUCCEEDED(folder->GetAttributesOf(1, &exportsItem, &attributes)) && attributes == SFGAO_FOLDER);

    // Lists look and open like any folder: they have a folder's icon, and their default command is Open.
    ComPtr<IExtractIconW> icon;
    CHECK(SUCCEEDED(folder->GetUIObjectOf(nullptr, 1, &exportsItem, IID_IExtractIconW, nullptr, &icon)));
    CHECK(DefaultVerb(folder.Get(), exportsItem) == L"open");
    auto listBrowser = Microsoft::WRL::Make<FakeBrowser>();
    UniqueIdList exportsPidl(ILCombine(modulePidl.get(), exportsItem));
    CHECK(SUCCEEDED(InvokeVerb(folder.Get(), exportsItem, "open", nullptr, listBrowser->AsSite())));
    CHECK(listBrowser->browsed.size() == 1 && SameIds(listBrowser->browsed[0].pidl.get(), exportsPidl.get()));

    // Lists hold no folders: the navigation pane gets nothing from them.
    auto exports = BindTo(folder.Get(), exportsItem);
    CHECK(exports);
    if (!exports) {
        return;
    }
    attributes = 0;
    CHECK(SUCCEEDED(exports->GetAttributesOf(0, nullptr, &attributes)) && attributes == SFGAO_FOLDER);
    CHECK(Enumerate(exports.Get(), SHCONTF_FOLDERS).empty());
    auto entries = Enumerate(exports.Get(), SHCONTF_NONFOLDERS);
    CHECK(!entries.empty());
    if (entries.empty()) {
        return;
    }
    PCUITEMID_CHILD entry = entries.front().get();
    attributes = 0;
    CHECK(SUCCEEDED(exports->GetAttributesOf(1, &entry, &attributes)) && attributes == 0);
    ComPtr<IShellFolder> inside;
    CHECK(FAILED(exports->BindToObject(entry, nullptr, IID_PPV_ARGS(&inside))));

    // Items of one level aren't items of another.
    STRRET name = {};
    CHECK(FAILED(exports->GetDisplayNameOf(exportsItem, SHGDN_NORMAL, &name)));
    CHECK(FAILED(folder->GetDisplayNameOf(entry, SHGDN_NORMAL, &name)));
    CHECK(FAILED(f.folder->GetDisplayNameOf(entry, SHGDN_NORMAL, &name)));
    CHECK(FAILED(folder->GetDisplayNameOf(module.get(), SHGDN_NORMAL, &name)));

    // Opening a module, which double-click does, browses to it in the view's window, or to several in new ones.
    auto browser = Microsoft::WRL::Make<FakeBrowser>();
    CHECK(SUCCEEDED(InvokeVerb(f.folder.Get(), module.get(), "open", nullptr, browser->AsSite())));
    CHECK(browser->browsed.size() == 1 && SameIds(browser->browsed[0].pidl.get(), modulePidl.get()) &&
        browser->browsed[0].flags == (SBSP_DEFBROWSER | SBSP_ABSOLUTE));
    auto shell32 = Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"shell32.dll")));
    browser->browsed.clear();
    CHECK(shell32 && SUCCEEDED(InvokeVerb(f.folder.Get(), { module.get(), shell32.get() }, "open", nullptr,
        browser->AsSite())));
    CHECK(browser->browsed.size() == 2 && std::ranges::all_of(browser->browsed,
        [](const FakeBrowser::Browse& browse) { return browse.flags == (SBSP_NEWBROWSER | SBSP_ABSOLUTE); }));
}

void TestExports(Fixture& f) {
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto exportsPidl = Parse(f.folder.Get(), ModulePath(kernel32) + L"\\Exports");
    auto exports = BindTo(f.folder.Get(), exportsPidl.get());
    CHECK(exports);
    if (!exports) {
        return;
    }
    const wchar_t* const kTitles[] = {
        L"Name", L"Ordinal", L"Address", L"Forwarded to", L"Status", L"Hooked to", L"RVA",
    };
    CHECK(ColumnCount(exports.Get()) == ARRAYSIZE(kTitles));
    for (UINT column = 0; column < ARRAYSIZE(kTitles); ++column) {
        CHECK(Details(exports.Get(), nullptr, column) == kTitles[column]);
    }

    // The loader finds the same addresses, by name and by ordinal. Forwarded exports have none of their own; the
    // loader resolves them to the export they forward to, in another module. Nothing redirects them.
    auto items = Enumerate(exports.Get());
    CHECK(items.size() > 1000);
    size_t forwarded = 0;
    size_t checked = 0;
    for (const auto& item : items) {
        const std::wstring name = Details(exports.Get(), item.get(), L"Name");
        const std::wstring address = Details(exports.Get(), item.get(), L"Address");
        const std::wstring forwardedTo = Details(exports.Get(), item.get(), L"Forwarded to");
        const auto ordinal = static_cast<WORD>(wcstoul(Details(exports.Get(), item.get(), L"Ordinal").c_str(),
            nullptr, 10));
        CHECK(DisplayName(exports.Get(), item.get(), SHGDN_NORMAL) == name);
        CHECK(Details(exports.Get(), item.get(), L"Status").empty());
        if (!forwardedTo.empty()) {
            ++forwarded;
            CHECK(address.empty() && forwardedTo.find(L'.') != std::wstring::npos);
            continue;
        }
        const UINT64 value = wcstoull(address.c_str(), nullptr, 16);
        CHECK(reinterpret_cast<UINT64>(GetProcAddress(kernel32, MAKEINTRESOURCEA(ordinal))) == value);
        if (!name.starts_with(L"#")) {
            CHECK(reinterpret_cast<UINT64>(GetProcAddress(kernel32, Narrow(name).c_str())) == value);
        }
        ++checked;
    }
    CHECK(forwarded > 0 && checked > 0);
}

void TestForwardedExports(Fixture& f) {
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto exports = BindTo(f.folder.Get(), Parse(f.folder.Get(), ModulePath(kernel32) + L"\\Exports").get());
    CHECK(exports);
    if (!exports) {
        return;
    }
    // kernel32 forwards some functions to ntdll. Opening one goes where the loader resolves it.
    auto forwarded = Parse(exports.Get(), L"AcquireSRWLockExclusive");
    CHECK(forwarded);
    if (!forwarded) {
        return;
    }
    CHECK(EqualsIgnoreCase(Details(exports.Get(), forwarded.get(), L"Forwarded to"),
        L"NTDLL.RtlAcquireSRWLockExclusive"));
    CHECK(InfoTipOf(exports.Get(), forwarded.get()) == L"Forwarded to " +
        Details(exports.Get(), forwarded.get(), L"Forwarded to") + L": this module has no code for it. The loader "
        L"hands out that export, of another module, instead.");
    CHECK(DefaultVerb(exports.Get(), forwarded.get()) == L"open");
    const auto address = reinterpret_cast<UINT64>(GetProcAddress(kernel32, "AcquireSRWLockExclusive"));
    CHECK(ModuleAt(address) == GetModuleHandleW(L"ntdll.dll"));
    CHECK(OpensExportAt(f, exports.Get(), forwarded.get(), address));

    // An export that is where it says leads nowhere else, so it has no menu.
    auto own = Parse(exports.Get(), L"CreateFileW");
    CHECK(own && Details(exports.Get(), own.get(), L"Forwarded to").empty());
    PCUITEMID_CHILD ownItem = own.get();
    ComPtr<IContextMenu> menu;
    CHECK(own && FAILED(exports->GetUIObjectOf(nullptr, 1, &ownItem, IID_IContextMenu, nullptr, &menu)));

    // Several exports open the places that those with one lead to, without selecting anything.
    std::vector<PCUITEMID_CHILD> both = { forwarded.get(), own.get() };
    auto browser = Microsoft::WRL::Make<FakeBrowser>();
    CHECK(SUCCEEDED(InvokeVerb(exports.Get(), both, "open", nullptr, browser->AsSite())));
    CHECK(browser->browsed.size() == 1);
    CHECK(!PumpUntil([&] { return !browser->view->selected.empty(); }, 300));
}

void TestSections(Fixture& f) {
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto sectionsPidl = Parse(f.folder.Get(), ModulePath(kernel32) + L"\\Sections");
    auto sections = BindTo(f.folder.Get(), sectionsPidl.get());
    CHECK(sections);
    if (!sections) {
        return;
    }
    const wchar_t* const kTitles[] = {
        L"Name", L"Address", L"Size", L"Access", L"Changed", L"RVA", L"Characteristics",
    };
    CHECK(ColumnCount(sections.Get()) == ARRAYSIZE(kTitles));
    for (UINT column = 0; column < ARRAYSIZE(kTitles); ++column) {
        CHECK(Details(sections.Get(), nullptr, column) == kTitles[column]);
    }
    // Sections are listed in the order they are in memory.
    ULONG sort = 0;
    ULONG display = 0;
    CHECK(SUCCEEDED(sections->GetDefaultColumn(0, &sort, &display)) && sort == Column(sections.Get(), L"Address"));

    // The loader mapped the same sections, which the section table in the loaded image describes.
    auto items = Enumerate(sections.Get());
    auto base = reinterpret_cast<const BYTE*>(kernel32);
    auto headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const WORD count = headers->FileHeader.NumberOfSections;
    CHECK(items.size() == count);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(headers);
    for (WORD i = 0; i < count && i < items.size(); ++i, ++section) {
        PCUITEMID_CHILD item = items[i].get();
        const auto rawName = reinterpret_cast<const char*>(section->Name);
        const std::wstring name(rawName, rawName + strnlen(rawName, IMAGE_SIZEOF_SHORT_NAME));
        CHECK(Details(sections.Get(), item, L"Name") == name);
        CHECK(wcstoull(Details(sections.Get(), item, L"Address").c_str(), nullptr, 16) ==
            reinterpret_cast<UINT64>(base + section->VirtualAddress));
        CHECK(wcstoul(Details(sections.Get(), item, L"Size").c_str(), nullptr, 16) == section->Misc.VirtualSize);
        CHECK(wcstoul(Details(sections.Get(), item, L"Characteristics").c_str(), nullptr, 16) ==
            section->Characteristics);
        if (name == L".text") {
            CHECK(Details(sections.Get(), item, L"Access") == L"Read, Execute");
        }
    }
}

void TestRedirectedExports(Fixture& f) {
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    auto exports = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Exports").get());
    CHECK(exports);
    if (!exports) {
        return;
    }
    // Each look reads the module's memory again.
    auto unregister = [&] { return Parse(exports.Get(), L"DllUnregisterServer"); };
    {
        // An export's address is in its module, unless something rewrote its export table entry.
        const DWORD outside = HeadersOf(dll)->OptionalHeader.SizeOfImage + 0x1000;
        ExportPatch hook(dll, "DllUnregisterServer", outside);
        CHECK(hook.IsActive());
        auto item = unregister();
        CHECK(item && Details(exports.Get(), item.get(), L"Status") == L"Redirected");
        CHECK(item && HexValue(Details(exports.Get(), item.get(), L"Address")) ==
            reinterpret_cast<UINT64>(dll) + outside);
        CHECK(HooksOf(f, f.dllPath) == L"1 redirected export");
    }
    auto item = unregister();
    CHECK(item && Details(exports.Get(), item.get(), L"Status").empty());
    CHECK(HooksOf(f, f.dllPath).empty());
}

void TestPatchedCode(Fixture& f) {
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    auto exports = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Exports").get());
    auto sections = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Sections").get());
    CHECK(exports && sections);
    if (!exports || !sections) {
        return;
    }
    // Each look reads the module's memory again.
    auto unregister = [&] { return Parse(exports.Get(), L"DllUnregisterServer"); };
    auto text = [&] { return Parse(sections.Get(), L".text"); };
    CHECK(HooksOf(f, f.dllPath).empty());
    {
        CodePatch hook(GetProcAddress(dll, "DllUnregisterServer"), &IgnoreChangeNotify);
        auto item = unregister();
        CHECK(item && Details(exports.Get(), item.get(), L"Status") == L"Patched");
        // Where the jump goes: this program. Opening the export goes there; the function isn't exported, so to the
        // module.
        const std::wstring program = FileNameOf(ModulePath(nullptr));
        CHECK(item && Details(exports.Get(), item.get(), L"Hooked to") == program);
        const std::wstring tip = item ? InfoTipOf(exports.Get(), item.get()) : L"";
        CHECK(tip.starts_with(L"Patched: its code starts with a jump to 0x") &&
            tip.find(L" in " + program + L", so calls") != std::wstring::npos);
        // Sorting by Status puts it before the exports that are fine.
        auto fine = Parse(exports.Get(), L"DllRegisterServer");
        CHECK(item && fine && CompareCode(exports->CompareIDs(Column(exports.Get(), L"Status"), item.get(),
            fine.get())) < 0);
        auto browser = Microsoft::WRL::Make<FakeBrowser>();
        CHECK(item && SUCCEEDED(InvokeVerb(exports.Get(), item.get(), "open", nullptr, browser->AsSite())));
        auto self = AbsoluteIdOf(f, GetModuleHandleW(nullptr));
        CHECK(browser->browsed.size() == 1 && SameIds(browser->browsed[0].pidl.get(), self.get()));
        // The jump's address is the only change, and only its bytes differ from the file.
        auto section = text();
        const std::wstring changed = section ? Details(sections.Get(), section.get(), L"Changed") : L"";
        CHECK(changed.starts_with(L"1 place, ") && wcstoul(changed.c_str() + 9, nullptr, 10) <= CodePatch::kSize);
        CHECK(section && InfoTipOf(sections.Get(), section.get()).starts_with(L"Code.\n1 place in its code, "));
        CHECK(HooksOf(f, f.dllPath) == L"1 patched export");
    }
    // Writing the same bytes back makes the page private, but it holds what the file does again.
    auto item = unregister();
    CHECK(item && Details(exports.Get(), item.get(), L"Status").empty());
    CHECK(item && Details(exports.Get(), item.get(), L"Hooked to").empty());
    CHECK(item && InfoTipOf(exports.Get(), item.get()).starts_with(L"Not hooked: "));
    auto section = text();
    CHECK(section && Details(sections.Get(), section.get(), L"Changed").empty());
    CHECK(section && InfoTipOf(sections.Get(), section.get()) == L"Code.\nIts code is as in the module's file.");
    CHECK(HooksOf(f, f.dllPath).empty());
}

void TestHooksSorting(Fixture& f) {
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    const std::wstring self = ModulePath(nullptr);
    const std::wstring cleanPath = NextUnloadedSystemDll();
    wil::unique_hmodule clean(LoadLibraryW(cleanPath.c_str()));
    CHECK(clean && HooksOf(f, cleanPath).empty() && HooksOf(f, self).empty());

    // The DLL has a hooked function; this program has more changes, but none of them hooks a function.
    CodePatch hook(GetProcAddress(dll, "DllUnregisterServer"), &IgnoreChangeNotify);
    PaddingPatch padding(GetModuleHandleW(nullptr), 3);
    CHECK(padding.Count() == 3);
    CHECK(HooksOf(f, f.dllPath) == L"1 patched export");
    CHECK(HooksOf(f, self) == L"3 other code changes");

    // Sorting puts the most hooked first: by hooked functions, then by other changes, then the modules without.
    auto dllItem = Parse(f.folder.Get(), f.dllPath);
    auto selfItem = Parse(f.folder.Get(), self);
    auto cleanItem = Parse(f.folder.Get(), cleanPath);
    CHECK(dllItem && selfItem && cleanItem);
    if (!dllItem || !selfItem || !cleanItem) {
        return;
    }
    const UINT hooks = Column(f.folder.Get(), L"Hooks");
    CHECK(CompareCode(f.folder->CompareIDs(hooks, dllItem.get(), selfItem.get())) < 0);
    CHECK(CompareCode(f.folder->CompareIDs(hooks, selfItem.get(), cleanItem.get())) < 0);
    CHECK(CompareCode(f.folder->CompareIDs(hooks, cleanItem.get(), dllItem.get())) > 0);
}

void TestImports(Fixture& f) {
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    auto imports = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Imports").get());
    CHECK(imports);
    if (!imports) {
        return;
    }
    const wchar_t* const kTitles[] = {
        L"Name", L"From", L"Delay-loaded", L"Address", L"Goes to", L"Status", L"Slot RVA",
    };
    CHECK(ColumnCount(imports.Get()) == ARRAYSIZE(kTitles));
    for (UINT column = 0; column < ARRAYSIZE(kTitles); ++column) {
        CHECK(Details(imports.Get(), nullptr, column) == kTitles[column]);
    }
    // Sorting by the module they import from keeps each module's imports together.
    ULONG sort = 0;
    ULONG display = 0;
    CHECK(SUCCEEDED(imports->GetDefaultColumn(0, &sort, &display)) && sort == Column(imports.Get(), L"From"));

    // The DLL is loaded, so its imports are read from its memory, with the addresses the loader wrote there. Each
    // goes to the module the address is in, which for a forwarded function, like kernel32's HeapAlloc, is the one
    // it forwards to. The DLL delay-loads nothing.
    const auto slots = ImportSlotsOf(dll);
    const auto items = Enumerate(imports.Get());
    CHECK(!slots.empty() && items.size() == slots.size());
    for (const auto& item : items) {
        const auto rva = static_cast<DWORD>(HexValue(Details(imports.Get(), item.get(), L"Slot RVA")));
        const auto slot = std::ranges::find(slots, rva, &ImportSlot::rva);
        CHECK(slot != slots.end());
        if (slot == slots.end()) {
            continue;
        }
        CHECK(Details(imports.Get(), item.get(), L"Name") == slot->name);
        CHECK(EqualsIgnoreCase(Details(imports.Get(), item.get(), L"From"), slot->module));
        CHECK(HexValue(Details(imports.Get(), item.get(), L"Address")) == slot->address);
        CHECK(Details(imports.Get(), item.get(), L"Goes to") == ModuleFileNameAt(slot->address));
        CHECK(Details(imports.Get(), item.get(), L"Delay-loaded").empty());
        CHECK(Details(imports.Get(), item.get(), L"Status").empty());
    }

    // A module can import functions of the same name from several modules, so an import's parsing name includes
    // the module, the way debuggers write it.
    const auto changeNotify = std::ranges::find(slots, std::wstring(L"SHChangeNotify"), &ImportSlot::name);
    CHECK(changeNotify != slots.end());
    if (changeNotify == slots.end()) {
        return;
    }
    const std::wstring parsingName = changeNotify->module + L"!SHChangeNotify";
    auto import = Parse(imports.Get(), parsingName);
    CHECK(import);
    if (!import) {
        return;
    }
    CHECK(DisplayName(imports.Get(), import.get(), SHGDN_NORMAL) == L"SHChangeNotify");
    CHECK(ParsingNameOf(imports.Get(), import.get()) == parsingName);
    CHECK(DisplayName(imports.Get(), import.get(), SHGDN_FORPARSING) ==
        f.folderParsingName + L"\\" + f.dllPath + L"\\Imports\\" + parsingName);
    CHECK(Parse(imports.Get(), L"shell32.dll!shchangenotify"));
    CHECK(!Parse(imports.Get(), L"SHChangeNotify"));
    CHECK(!Parse(imports.Get(), L"kernel32.dll!SHChangeNotify"));
    auto nested = Parse(f.folder.Get(), f.dllPath + L"\\Imports\\" + parsingName);
    CHECK(nested && IdCount(nested.get()) == 3);

    // An import has nothing inside it. Opening it, which double-clicking does, goes to the function it calls, in
    // its module's exports.
    PCUITEMID_CHILD importItem = import.get();
    SFGAOF attributes = 0;
    CHECK(SUCCEEDED(imports->GetAttributesOf(1, &importItem, &attributes)) && attributes == 0);
    CHECK(DefaultVerb(imports.Get(), importItem) == L"open");
    CHECK(OpensExportAt(f, imports.Get(), importItem, changeNotify->address));
}

void TestRedirectedImports(Fixture& f) {
    HMODULE dll = GetModuleHandleW(f.dllPath.c_str());
    auto imports = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Imports").get());
    CHECK(imports);
    if (!imports) {
        return;
    }
    const auto original = reinterpret_cast<UINT64>(
        GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHChangeNotify"));
    const auto replacement = reinterpret_cast<UINT64>(&IgnoreChangeNotify);
    auto changeNotify = [&] { return Parse(imports.Get(), L"shell32.dll!SHChangeNotify"); };
    {
        // A hook rewrote the DLL's import address table entry, so its calls go to this program instead.
        ImportPatch hook(dll, reinterpret_cast<void*>(original), reinterpret_cast<void*>(replacement));
        CHECK(hook.IsActive());
        auto import = changeNotify();
        CHECK(import);
        if (import) {
            CHECK(Details(imports.Get(), import.get(), L"Status") == L"Redirected");
            CHECK(HexValue(Details(imports.Get(), import.get(), L"Address")) == replacement);
            CHECK(Details(imports.Get(), import.get(), L"Goes to") == FileNameOf(ModulePath(nullptr)));
            const std::wstring tip = InfoTipOf(imports.Get(), import.get());
            CHECK(tip.starts_with(L"Redirected: its import address table entry was changed, so calls go to ") &&
                tip.find(L" in " + FileNameOf(ModulePath(nullptr)) + L" instead of to ") != std::wstring::npos &&
                tip.ends_with(L"!SHChangeNotify."));
            // Opening it goes where its calls go.
            auto browser = Microsoft::WRL::Make<FakeBrowser>();
            CHECK(SUCCEEDED(InvokeVerb(imports.Get(), import.get(), "open", nullptr, browser->AsSite())));
            auto self = AbsoluteIdOf(f, GetModuleHandleW(nullptr));
            CHECK(browser->browsed.size() == 1 && SameIds(browser->browsed[0].pidl.get(), self.get()));
        }
        CHECK(HooksOf(f, f.dllPath) == L"1 redirected import");
    }
    {
        // Hooking code often lives in memory of its own, which belongs to no module. There is nowhere to open.
        const wil::unique_virtualalloc_ptr<void> trampoline(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        ImportPatch hook(dll, reinterpret_cast<void*>(original), trampoline.get());
        auto import = changeNotify();
        CHECK(import && Details(imports.Get(), import.get(), L"Status") == L"Redirected");
        CHECK(import && HexValue(Details(imports.Get(), import.get(), L"Goes to")) ==
            reinterpret_cast<UINT64>(trampoline.get()));
        CHECK(import && InfoTipOf(imports.Get(), import.get()).find(L", which is in no module instead of to ") !=
            std::wstring::npos);
        CHECK(import && DefaultVerb(imports.Get(), import.get()).empty());
    }
    CHECK(HooksOf(f, f.dllPath).empty());
    auto import = changeNotify();
    CHECK(import && Details(imports.Get(), import.get(), L"Status").empty());
    CHECK(import && HexValue(Details(imports.Get(), import.get(), L"Address")) == original);
    CHECK(import && Details(imports.Get(), import.get(), L"Goes to") == ModuleFileNameAt(original));
}

void TestDelayLoadedImports(Fixture& f) {
    // This program delay-loads version.dll (CMakeLists.txt): a delay-loaded import is resolved when it is first
    // called. This one is called; the other is only referred to, so that the program imports it.
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    DWORD handle = 0;
    CHECK(GetFileVersionInfoSizeW(kernel32.c_str(), &handle) > 0);
    [[maybe_unused]] decltype(&VerQueryValueW) volatile neverCalled = &VerQueryValueW;

    const std::wstring self = ModulePath(nullptr);
    auto imports = BindTo(f.folder.Get(), Parse(f.folder.Get(), self + L"\\Imports").get());
    CHECK(imports);
    if (!imports) {
        return;
    }
    auto called = Parse(imports.Get(), L"version.dll!GetFileVersionInfoSizeW");
    auto notCalled = Parse(imports.Get(), L"version.dll!VerQueryValueW");
    CHECK(called && notCalled);
    if (!called || !notCalled) {
        return;
    }
    HMODULE version = GetModuleHandleW(L"version.dll");
    const auto address = reinterpret_cast<UINT64>(GetProcAddress(version, "GetFileVersionInfoSizeW"));
    CHECK(Details(imports.Get(), called.get(), L"Delay-loaded") == L"Yes");
    CHECK(HexValue(Details(imports.Get(), called.get(), L"Address")) == address);
    CHECK(Details(imports.Get(), called.get(), L"Goes to") == ModuleFileNameAt(address));
    CHECK(Details(imports.Get(), called.get(), L"Status").empty());

    // Until then, its import address table entry points to code in this program that resolves it.
    CHECK(Details(imports.Get(), notCalled.get(), L"Delay-loaded") == L"Yes");
    CHECK(Details(imports.Get(), notCalled.get(), L"Status") == L"Not resolved yet");
    CHECK(InfoTipOf(imports.Get(), notCalled.get()).starts_with(L"Not resolved yet: delay-loaded, and not called yet."));
    CHECK(ModuleAt(HexValue(Details(imports.Get(), notCalled.get(), L"Address"))) == GetModuleHandleW(nullptr));
    CHECK(Details(imports.Get(), notCalled.get(), L"Goes to") == FileNameOf(self));
    // Opening it goes to the function it names in the module it imports from, which is loaded (the extension
    // imports it too), or to where that module forwards it, as the loader would resolve it.
    const auto resolved = reinterpret_cast<UINT64>(GetProcAddress(version, "VerQueryValueW"));
    CHECK(OpensExportAt(f, imports.Get(), notCalled.get(), resolved));
}

// Resting the pointer on an item explains what its columns say about it. Exports and imports are covered with the
// states they are in, in the tests above.
void TestInfoTips(Fixture& f) {
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    auto module = BindTo(f.folder.Get(), Parse(f.folder.Get(), kernel32).get());
    auto imports = BindTo(f.folder.Get(), Parse(f.folder.Get(), f.dllPath + L"\\Imports").get());
    auto sections = BindTo(f.folder.Get(), Parse(f.folder.Get(), kernel32 + L"\\Sections").get());
    CHECK(module && imports && sections);
    if (!module || !imports || !sections) {
        return;
    }
    // Each list says what it holds.
    const auto lists = Enumerate(module.Get());
    CHECK(lists.size() == 3);
    for (const auto& list : lists) {
        CHECK(!InfoTipOf(module.Get(), list.get()).empty());
    }

    // An import that goes where it should says so, and where that is.
    auto import = Parse(imports.Get(), L"shell32.dll!SHChangeNotify");
    const auto address = reinterpret_cast<UINT64>(GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHChangeNotify"));
    const std::wstring tip = import ? InfoTipOf(imports.Get(), import.get()) : L"";
    CHECK(tip.starts_with(L"Not hooked: calls go to ") && tip.ends_with(L" in " + ModuleFileNameAt(address) + L"."));

    // Sections say what they usually hold, and code sections whether their code is as in the file.
    auto text = Parse(sections.Get(), L".text");
    auto resources = Parse(sections.Get(), L".rsrc");
    CHECK(text && InfoTipOf(sections.Get(), text.get()).starts_with(L"Code.\n"));
    CHECK(resources && InfoTipOf(sections.Get(), resources.get()).starts_with(L"Resources: "));
}

void TestNestedItems(Fixture& f) {
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    auto module = Parse(f.folder.Get(), kernel32);
    auto exportsList = Parse(f.folder.Get(), kernel32 + L"\\Exports");
    auto sectionsList = Parse(f.folder.Get(), kernel32 + L"\\Sections");
    auto createFile = Parse(f.folder.Get(), kernel32 + L"\\Exports\\CreateFileW");
    CHECK(module && exportsList && sectionsList && createFile);
    if (!module || !exportsList || !sectionsList || !createFile) {
        return;
    }
    CHECK(IdCount(module.get()) == 1 && IdCount(exportsList.get()) == 2 && IdCount(createFile.get()) == 3);

    // Names match ignoring case, like file names. What isn't there, isn't found.
    auto lowerCase = Parse(f.folder.Get(), kernel32 + L"\\exports\\createfilew");
    CHECK(lowerCase && f.folder->CompareIDs(SHCIDS_ALLFIELDS, lowerCase.get(), createFile.get()) == S_OK);
    CHECK(!Parse(f.folder.Get(), kernel32 + L"\\Resources"));
    CHECK(!Parse(f.folder.Get(), kernel32 + L"\\Exports\\NoSuchFunction"));
    CHECK(!Parse(f.folder.Get(), kernel32 + L"\\Exports\\CreateFileW\\More"));
    CHECK(!Parse(f.folder.Get(), kernel32 + L"\\"));

    // Full parsing names go on from the module's, and parse back.
    auto exports = BindTo(f.folder.Get(), exportsList.get());
    PCUITEMID_CHILD createFileItem = ILFindLastID(createFile.get());
    CHECK(exports && DisplayName(exports.Get(), createFileItem, SHGDN_FORPARSING) ==
        f.folderParsingName + L"\\" + kernel32 + L"\\Exports\\CreateFileW");
    CHECK(exports && ParsingNameOf(exports.Get(), createFileItem) == L"CreateFileW");
    CHECK(exports && Parse(exports.Get(), L"CreateFileW"));
    auto module2 = BindTo(f.folder.Get(), module.get());
    CHECK(module2 && DisplayName(module2.Get(), ILFindLastID(exportsList.get()), SHGDN_FORPARSING) ==
        f.folderParsingName + L"\\" + kernel32 + L"\\Exports");

    // Comparing goes on into the module: the module itself first, then what is inside it.
    auto compare = [&](LPARAM lParam, LPCITEMIDLIST a, LPCITEMIDLIST b) {
        return CompareCode(f.folder->CompareIDs(lParam, a, b));
    };
    auto createFileA = Parse(f.folder.Get(), kernel32 + L"\\Exports\\CreateFileA");
    LPCITEMIDLIST ordered[] = { module.get(), exportsList.get(), createFile.get(), createFileA.get() };
    for (LPARAM lParam : { LPARAM{ 0 }, LPARAM{ SHCIDS_CANONICALONLY }, LPARAM{ SHCIDS_ALLFIELDS } }) {
        CHECK(compare(lParam, module.get(), exportsList.get()) < 0);
        CHECK(compare(lParam, exportsList.get(), module.get()) > 0);
        CHECK(compare(lParam, exportsList.get(), createFile.get()) < 0);
        CHECK(compare(lParam, exportsList.get(), sectionsList.get()) ==
            -compare(lParam, sectionsList.get(), exportsList.get()));
        CHECK(compare(lParam, exportsList.get(), sectionsList.get()) != 0);
        CHECK(compare(lParam, createFile.get(), createFileA.get()) != 0);
        for (LPCITEMIDLIST pidl : ordered) {
            CHECK(compare(lParam, pidl, pidl) == 0);
        }
    }
    // Binding goes through every level, but exports have nothing inside them.
    ComPtr<IShellFolder> notAFolder;
    CHECK(FAILED(f.folder->BindToObject(createFile.get(), nullptr, IID_PPV_ARGS(&notAFolder))));
}

void TestMalformedEntriesAreRejected(Fixture& f) {
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    auto modulePidl = Parse(f.folder.Get(), kernel32);
    auto exportsPidl = Parse(f.folder.Get(), kernel32 + L"\\Exports");
    auto module = BindTo(f.folder.Get(), modulePidl.get());
    auto exports = BindTo(f.folder.Get(), exportsPidl.get());
    CHECK(module && exports);
    if (!module || !exports) {
        return;
    }
    using ModuleContents::Kind;
    constexpr DWORD kSignature = Pidl::kEntrySignature;
    constexpr WORD kVersion = Pidl::kEntryVersion;
    // The name, what the export forwards to, and two empty strings, which imports use. Zero-padded, so the cases
    // below can copy more than the strings.
    const wchar_t strings[32] = L"Name\0NTDLL.Name\0\0";
    const size_t stringBytes = sizeof(L"Name\0NTDLL.Name\0\0");
    const size_t nameBytes = sizeof(L"Name");

    auto valid = MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, stringBytes);
    CHECK(DisplayName(exports.Get(), AsItem(valid), SHGDN_NORMAL) == L"Name");
    CHECK(Details(exports.Get(), AsItem(valid), L"Forwarded to") == L"NTDLL.Name");
    // An export with only an ordinal has an empty name.
    const wchar_t emptyStrings[4] = {};
    auto unnamed = MakeRawEntry(kSignature, kVersion, Kind::Export, 0, emptyStrings, sizeof(emptyStrings));
    CHECK(DisplayName(exports.Get(), AsItem(unnamed), SHGDN_NORMAL) == L"#7");

    auto withField = [&](size_t offset, WORD value) {
        auto bytes = MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, stringBytes);
        SetField(bytes, offset, value);
        return bytes;
    };
    const std::vector<BYTE> malformedExports[] = {
        MakeRawEntry(0x12345678, kVersion, Kind::Export, 0, strings, stringBytes),
        MakeRawEntry(kSignature, kVersion + 1, Kind::Export, 0, strings, stringBytes),
        MakeRawEntry(kSignature, kVersion, static_cast<Kind>(0), 0, strings, stringBytes),
        MakeRawEntry(kSignature, kVersion, static_cast<Kind>(5), 0, strings, stringBytes),
        MakeRawEntry(kSignature, kVersion, Kind::Section, 0, strings, stringBytes),      // not in this list
        MakeRawEntry(kSignature, kVersion, Kind::Import, 0, strings, stringBytes),       // not in this list
        MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, stringBytes - 2),   // no last terminator
        MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, nameBytes),         // one string
        MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, stringBytes + 1),   // odd length
        MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, stringBytes + 2),   // a fifth string
        MakeRawEntry(kSignature, kVersion, Kind::Export, 0, strings, 0),                 // no strings
        withField(offsetof(Pidl::EntryData, status), 6),                                 // no such status
        withField(offsetof(Pidl::EntryData, delayLoaded), 2),                            // neither true nor false
        MakeRawItem(Pidl::kSignature, Pidl::kVersion, strings, nameBytes),               // a module
    };
    for (const auto& bytes : malformedExports) {
        PCUITEMID_CHILD item = AsItem(bytes);
        STRRET name = {};
        SHELLDETAILS details = {};
        SFGAOF attributes = 0;
        CHECK(FAILED(exports->GetDisplayNameOf(item, SHGDN_NORMAL, &name)));
        CHECK(FAILED(exports->GetDetailsOf(item, 0, &details)));
        CHECK(FAILED(exports->GetAttributesOf(1, &item, &attributes)));
    }

    // Lists are known by number.
    const wchar_t listName[] = L"Exports\0\0\0";
    auto list = MakeRawEntry(kSignature, kVersion, Kind::List, 1, listName, sizeof(listName));
    CHECK(DisplayName(module.Get(), AsItem(list), SHGDN_NORMAL) == L"Exports");
    for (WORD number : { WORD{ 0 }, WORD{ 4 } }) {
        auto unknown = MakeRawEntry(kSignature, kVersion, Kind::List, number, listName, sizeof(listName));
        STRRET name = {};
        ComPtr<IShellFolder> folder;
        CHECK(FAILED(module->GetDisplayNameOf(AsItem(unknown), SHGDN_NORMAL, &name)));
        CHECK(FAILED(module->BindToObject(AsItem(unknown), nullptr, IID_PPV_ARGS(&folder))));
    }

    // A truncated item ID, shorter than the header.
    const BYTE truncated[] = { 6, 0, 'M', 'O', 'D', 'E', 0, 0 };
    STRRET name = {};
    CHECK(FAILED(exports->GetDisplayNameOf(reinterpret_cast<PCUITEMID_CHILD>(truncated), SHGDN_NORMAL, &name)));
}

void TestReferenceCounts(Fixture& f) {
    const std::wstring path = NextUnloadedSystemDll();
    wil::unique_hmodule module(LoadLibraryW(path.c_str()));
    auto item = Parse(f.folder.Get(), path);
    CHECK(item);
    if (!item) {
        return;
    }
    CHECK(Details(f.folder.Get(), item.get(), L"References") == L"1");
    CHECK(CanUnload(f.folder.Get(), item.get()));
    {
        wil::unique_hmodule again(LoadLibraryW(path.c_str()));
        CHECK(Details(f.folder.Get(), item.get(), L"References") == L"2");
    }
    CHECK(Details(f.folder.Get(), item.get(), L"References") == L"1");

    // FreeLibrary doesn't unload pinned modules, or the ones the process imported when it started. This extension
    // pins itself once the folder is created.
    const std::wstring pinned[] = {
        ModulePath(nullptr), ModulePath(GetModuleHandleW(L"kernel32.dll")),
        ModulePath(GetModuleHandleW(L"shell32.dll")), f.dllPath,
    };
    for (const auto& pinnedPath : pinned) {
        auto pinnedItem = Parse(f.folder.Get(), pinnedPath);
        CHECK(pinnedItem && Details(f.folder.Get(), pinnedItem.get(), L"References") == L"Pinned");
        CHECK(pinnedItem && !CanUnload(f.folder.Get(), pinnedItem.get()));
    }
}

void TestUnload(Fixture& f) {
    // Through an ANSI verb, releasing every reference.
    const std::wstring path1 = NextUnloadedSystemDll();
    CHECK(!path1.empty() && LoadLibraryW(path1.c_str()) && LoadLibraryW(path1.c_str()));
    auto item1 = Parse(f.folder.Get(), path1);
    CHECK(item1 && SUCCEEDED(InvokeVerb(f.folder.Get(), item1.get(), "unload", nullptr)));
    CHECK(!GetModuleHandleW(path1.c_str()));

    // Through a Unicode verb, which takes precedence over the ANSI one.
    const std::wstring path2 = NextUnloadedSystemDll();
    CHECK(!path2.empty() && LoadLibraryW(path2.c_str()));
    auto item2 = Parse(f.folder.Get(), path2);
    CHECK(item2 && SUCCEEDED(InvokeVerb(f.folder.Get(), item2.get(), "bogus", L"unload")));
    CHECK(!GetModuleHandleW(path2.c_str()));

    // The extension never unloads itself, and pinned modules stay.
    auto self = Parse(f.folder.Get(), f.dllPath);
    CHECK(self && SUCCEEDED(InvokeVerb(f.folder.Get(), self.get(), "unload", nullptr)));
    CHECK(GetModuleHandleW(f.dllPath.c_str()));
    auto shell32 = Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"shell32.dll")));
    CHECK(shell32 && SUCCEEDED(InvokeVerb(f.folder.Get(), shell32.get(), "unload", nullptr)));
    CHECK(GetModuleHandleW(L"shell32.dll"));

    // A stale item whose address now holds another module unloads nothing.
    const std::wstring path3 = NextUnloadedSystemDll();
    HMODULE other = LoadLibraryW(path3.c_str());
    CHECK(other);
    const std::wstring kernel32 = ModulePath(GetModuleHandleW(L"kernel32.dll"));
    auto stale = MakeRawItem(Pidl::kSignature, Pidl::kVersion, kernel32.c_str(), (kernel32.size() + 1) * sizeof(wchar_t));
    SetField(stale, offsetof(Pidl::PidlData, baseAddress), reinterpret_cast<UINT64>(other));
    CHECK(SUCCEEDED(InvokeVerb(f.folder.Get(), AsItem(stale), "unload", nullptr)));
    CHECK(GetModuleHandleW(path3.c_str()) == other);
    // So does an item of an earlier load at the same address.
    auto otherItem = Parse(f.folder.Get(), path3);
    CHECK(otherItem);
    if (otherItem) {
        auto earlier = MakeRawItem(Pidl::kSignature, Pidl::kVersion, path3.c_str(), (path3.size() + 1) * sizeof(wchar_t));
        SetField(earlier, offsetof(Pidl::PidlData, baseAddress), reinterpret_cast<UINT64>(other));
        SetField(earlier, offsetof(Pidl::PidlData, loadTime), DataOf(otherItem.get()).loadTime - 1);
        CHECK(SUCCEEDED(InvokeVerb(f.folder.Get(), AsItem(earlier), "unload", nullptr)));
        CHECK(GetModuleHandleW(path3.c_str()) == other);
    }
    FreeLibrary(other);
}

void TestUnloadedModules(Fixture& f) {
    const std::wstring path = NextUnloadedSystemDll();
    HMODULE module = LoadLibraryW(path.c_str());
    auto loadedItem = Parse(f.folder.Get(), path);
    CHECK(module && loadedItem);
    if (!module || !loadedItem) {
        return;
    }
    FreeLibrary(module);
    CHECK(!GetModuleHandleW(path.c_str()));

    // The module is still listed, dimmed, with when it unloaded and why it had loaded.
    auto items = Enumerate(f.folder.Get());
    auto found = FindLoad(items, f.folder.Get(), loadedItem.get());
    CHECK(found.size() == 1);
    if (found.size() != 1) {
        return;
    }
    PCUITEMID_CHILD unloaded = found.front();
    CHECK(f.folder->CompareIDs(SHCIDS_ALLFIELDS, unloaded, loadedItem.get()) != S_OK);
    CHECK(IsUnloaded(f.folder.Get(), unloaded));
    CHECK(Details(f.folder.Get(), unloaded, L"Loaded") == Details(f.folder.Get(), loadedItem.get(), L"Loaded"));
    CHECK(Details(f.folder.Get(), unloaded, L"Load reason") == L"LoadLibrary");
    CHECK(EqualsIgnoreCase(Details(f.folder.Get(), unloaded, L"Loaded by"), FileNameOf(ModulePath(nullptr))));
    CHECK(Details(f.folder.Get(), unloaded, L"References").empty());
    SFGAOF attributes = 0;
    CHECK(SUCCEEDED(f.folder->GetAttributesOf(1, &unloaded, &attributes)) &&
        attributes == (kItemAttributes | SFGAO_GHOSTED));
    CHECK(!CanUnload(f.folder.Get(), unloaded));

    // Its parsing name tells it apart from later loads of the module.
    const std::wstring parsingName = ParsingNameOf(f.folder.Get(), unloaded);
    CHECK(parsingName.size() > path.size() && parsingName[path.size()] == L'|');
    auto parsed = Parse(f.folder.Get(), parsingName);
    CHECK(parsed && f.folder->CompareIDs(SHCIDS_ALLFIELDS, parsed.get(), unloaded) == S_OK);
    CHECK(!Parse(f.folder.Get(), path));
    // Its file is still there to open. Without the module's memory, its imports have only names.
    CHECK(Parse(f.folder.Get(), parsingName + L"\\Sections"));
    auto unloadedImports = BindTo(f.folder.Get(), Parse(f.folder.Get(), parsingName + L"\\Imports").get());
    const auto imports = unloadedImports ? Enumerate(unloadedImports.Get()) : std::vector<UniqueIdList>();
    CHECK(!imports.empty() && std::ranges::all_of(imports, [&](const UniqueIdList& import) {
        return !Details(unloadedImports.Get(), import.get(), L"Name").empty() &&
            Details(unloadedImports.Get(), import.get(), L"Address").empty() &&
            Details(unloadedImports.Get(), import.get(), L"Goes to").empty() &&
            Details(unloadedImports.Get(), import.get(), L"Status").empty();
    }));

    // Loaded again, right away and likely at the same address, the module is another item.
    module = LoadLibraryW(path.c_str());
    auto reloaded = Parse(f.folder.Get(), path);
    CHECK(reloaded && f.folder->CompareIDs(SHCIDS_CANONICALONLY, reloaded.get(), unloaded) != S_OK);
    items = Enumerate(f.folder.Get());
    CHECK(FindLoad(items, f.folder.Get(), loadedItem.get()).size() == 1);
    if (reloaded) {
        auto current = FindLoad(items, f.folder.Get(), reloaded.get());
        CHECK(current.size() == 1 && !IsUnloaded(f.folder.Get(), current.front()));
        // A selection is dimmed only if all of it is.
        PCUITEMID_CHILD both[] = { unloaded, reloaded.get() };
        attributes = 0;
        CHECK(SUCCEEDED(f.folder->GetAttributesOf(2, both, &attributes)) && !(attributes & SFGAO_GHOSTED));
    }
    FreeLibrary(module);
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

void TestViewNotifications(Fixture& f) {
    // Notifications arrive about 700 ms after a module loads: the view waits 200 ms for the burst of loads to
    // end, and the shell batches notifications for about 500 ms more.
    constexpr DWORD kExpectSome = 2500;
    constexpr DWORD kExpectNone = 1500;

    ChangeWatcher watcher(f.folderPidl.get());
    CHECK(watcher.IsRegistered());
    std::vector<std::pair<std::wstring, wil::unique_hmodule>> loaded;
    auto loadNext = [&] {
        std::wstring path = NextUnloadedSystemDll();
        wil::unique_hmodule module(LoadLibraryW(path.c_str()));
        CHECK(module);
        loaded.emplace_back(std::move(path), std::move(module));
    };

    // Without a view, nothing listens for module loads.
    watcher.Collect(500);
    loadNext();
    CHECK(watcher.Collect(kExpectNone).empty());

    ComPtr<IShellView> view;
    CHECK(SUCCEEDED(f.folder->CreateViewObject(nullptr, IID_PPV_ARGS(&view))));
    watcher.Collect(kExpectNone);

    // Each module that loads is added.
    loadNext();
    loadNext();
    loadNext();
    auto notifications = watcher.Collect(kExpectSome);
    for (size_t i = 1; i < loaded.size(); ++i) {
        CHECK(HasNotification(f, notifications, SHCNE_MKDIR, loaded[i].first));
    }
    CHECK(std::ranges::none_of(notifications, [](const Notification& n) { return n.event == SHCNE_UPDATEDIR; }));

    // A module that unloads stays, as its unloaded item.
    const std::wstring unloadedPath = loaded.back().first;
    loaded.pop_back();
    notifications = watcher.Collect(kExpectSome);
    CHECK(HasNotification(f, notifications, SHCNE_RENAMEFOLDER, unloadedPath));

    // Once the view is gone, module loads no longer cause notifications.
    view.Reset();
    loadNext();
    CHECK(watcher.Collect(kExpectNone).empty());
}

// The folders show their columns, so their views start in Details, unless the user chose otherwise for a folder.
// The lists' views can't be created here: a view binds its folder's parent from the desktop, and a list's parent
// is a module, which the file system folder that the test folder is in doesn't know. They are created the same way
// as the view of the module's own folder.
void TestDetailsView(Fixture& f) {
    auto module = BindTo(f.folder.Get(), Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"kernel32.dll"))).get());
    CHECK(DefaultViewModeOf(f.folder.Get()) == FLVM_DETAILS);
    CHECK(module && DefaultViewModeOf(module.Get()) == FLVM_DETAILS);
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

        // Registering again drops values that earlier versions wrote, like this one, which hid the modules from the
        // navigation pane.
        const DWORD noSubfolders = FWF_NOSUBFOLDERS;
        CHECK(RegSetKeyValueW(scratch.get(), (classKey + L"\\ShellFolder").c_str(), L"FolderValueFlags", REG_DWORD,
            &noSubfolders, sizeof(noSubfolders)) == ERROR_SUCCESS);
        CHECK(registerServer() == S_OK);
        CHECK(ReadDword(scratch.get(), classKey + L"\\ShellFolder", L"FolderValueFlags") == 0xFFFFFFFF);
        CHECK(ReadDword(scratch.get(), classKey + L"\\ShellFolder", L"Attributes") == kFolderAttributes);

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

// What a loaded module's headers say about its protections, in the words of the Protections column.
std::wstring ProtectionsOf(HMODULE module) {
    auto base = reinterpret_cast<const BYTE*>(module);
    const auto& optional = HeadersOf(module)->OptionalHeader;
    const WORD flags = optional.DllCharacteristics;
    // CET shadow stack compatibility is a flag in the debug directory.
    bool cet = false;
    const auto& debug = optional.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    auto entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + debug.VirtualAddress);
    for (DWORD i = 0; debug.VirtualAddress && i < debug.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i) {
        if (entries[i].Type == IMAGE_DEBUG_TYPE_EX_DLLCHARACTERISTICS && entries[i].AddressOfRawData) {
            cet = (*reinterpret_cast<const DWORD*>(base + entries[i].AddressOfRawData) &
                IMAGE_DLLCHARACTERISTICS_EX_CET_COMPAT) != 0;
        }
    }
    std::wstring text;
    auto add = [&](const wchar_t* part) { text += (text.empty() ? L"" : L", ") + std::wstring(part); };
    if (flags & IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE) {
        add(sizeof(void*) == 8 && !(flags & IMAGE_DLLCHARACTERISTICS_HIGH_ENTROPY_VA) ? L"ASLR (low entropy)" : L"ASLR");
    }
    if (flags & IMAGE_DLLCHARACTERISTICS_GUARD_CF) {
        add(L"CFG");
    }
    if (cet) {
        add(L"CET");
    }
    return text.empty() ? L"None" : text;
}

void TestProtections(Fixture& f) {
    // The extension is built with all of them (CMakeLists.txt).
    auto self = Parse(f.folder.Get(), f.dllPath);
    CHECK(self && Details(f.folder.Get(), self.get(), L"Protections") == L"ASLR, CFG, CET");

    // The column reads each module's file; its headers are the same in memory.
    size_t checked = 0;
    for (const auto& item : Enumerate(f.folder.Get())) {
        if (IsUnloaded(f.folder.Get(), item.get())) {
            continue;
        }
        HMODULE module = GetModuleHandleW(PathOf(f.folder.Get(), item.get()).c_str());
        CHECK(module && Details(f.folder.Get(), item.get(), L"Protections") == ProtectionsOf(module));
        ++checked;
    }
    CHECK(checked > 10);
}

bool SetString(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(root, key.c_str(), name, REG_SZ, value.c_str(),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

void TestRegisteredAs(Fixture& f) {
    // The registry the DLL reads is scratch keys, filled with registrations of modules this program loaded.
    constexpr wchar_t kScratchKey[] = L"Software\\ExplorerModulesTests.Registrations";
    const std::wstring scratch = kScratchKey;
    auto create = [&](const wchar_t* name) {
        wil::unique_hkey key;
        CHECK(RegCreateKeyExW(HKEY_CURRENT_USER, (scratch + name).c_str(), 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
            key.put(), nullptr) == ERROR_SUCCESS);
        return key;
    };
    wil::unique_hkey classes = create(L"\\Classes");
    wil::unique_hkey machine = create(L"\\Machine");
    wil::unique_hkey user = create(L"\\User");
    auto deleteScratch = wil::scope_exit([&] {
        classes.reset();
        machine.reset();
        user.reset();
        RegDeleteTreeW(HKEY_CURRENT_USER, kScratchKey);
    });

    // The extension implements five classes: one is a context menu handler, one an icon overlay named only in the
    // list of approved extensions. kernel32 implements one that no extension point uses, and Windows loads shell32
    // into every process that uses user32.
    const std::wstring quotedDll = L"\"" + f.dllPath + L"\"";
    constexpr wchar_t kMenu[] = L"{A1B2C3D4-0000-4000-8000-000000000001}";
    constexpr wchar_t kOverlay[] = L"{A1B2C3D4-0000-4000-8000-000000000002}";
    constexpr wchar_t kKernelClass[] = L"{A1B2C3D4-0000-4000-8000-000000000004}";
    const std::pair<const wchar_t*, const wchar_t*> dllClasses[] = {
        { kMenu, L"Test context menu" },
        { kOverlay, nullptr },
        { L"{A1B2C3D4-0000-4000-8000-000000000003}", L"Plain class" },
        { L"{A1B2C3D4-0000-4000-8000-000000000005}", L"Zeta" },
        { L"{A1B2C3D4-0000-4000-8000-000000000006}", L"Zulu" },
    };
    bool written = true;
    for (const auto& [clsid, name] : dllClasses) {
        const std::wstring key = std::wstring(L"CLSID\\") + clsid;
        written &= SetString(classes.get(), key + L"\\InprocServer32", nullptr, quotedDll);
        if (name) {
            written &= SetString(classes.get(), key, nullptr, name);
        }
    }
    written &= SetString(classes.get(), std::wstring(L"CLSID\\") + kKernelClass + L"\\InprocServer32", nullptr,
        L"kernel32.dll");
    written &= SetString(classes.get(), L"*\\shellex\\ContextMenuHandlers\\Test", nullptr, kMenu);
    written &= SetString(machine.get(), L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved",
        kOverlay, L"Approved overlay");
    written &= SetString(user.get(),
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\ShellIconOverlayIdentifiers\\ Test", nullptr,
        kOverlay);
    const std::wstring windows = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Windows";
    const DWORD loadAppInit = 1;
    written &= RegSetKeyValueW(machine.get(), windows.c_str(), L"LoadAppInit_DLLs", REG_DWORD, &loadAppInit,
        sizeof(loadAppInit)) == ERROR_SUCCESS;
    written &= SetString(machine.get(), windows, L"AppInit_DLLs", L"shell32.dll,C:\\NoSuchDirectory\\x.dll");
    CHECK(written);

    auto dll = Parse(f.folder.Get(), f.dllPath);
    auto kernel32 = Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"kernel32.dll")));
    auto shell32 = Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"shell32.dll")));
    auto ntdll = Parse(f.folder.Get(), ModulePath(GetModuleHandleW(L"ntdll.dll")));
    CHECK(dll && kernel32 && shell32 && ntdll);
    if (!dll || !kernel32 || !shell32 || !ntdll) {
        return;
    }
    auto text = [&](const UniqueIdList& item, const wchar_t* title) {
        return Details(f.folder.Get(), item.get(), title);
    };
    {
        // Nothing else in this program reads the registry meanwhile.
        CHECK(RegOverridePredefKey(HKEY_CLASSES_ROOT, classes.get()) == ERROR_SUCCESS);
        CHECK(RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine.get()) == ERROR_SUCCESS);
        CHECK(RegOverridePredefKey(HKEY_CURRENT_USER, user.get()) == ERROR_SUCCESS);
        auto restore = wil::scope_exit([] {
            RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
            RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
            RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
        });
        // Listing the folder reads the registry again.
        Enumerate(f.folder.Get());
        CHECK(text(dll, L"Registered as") == L"Icon overlay, Context menu");
        CHECK(text(dll, L"COM classes") == L"Approved overlay; Plain class; Test context menu; and 2 more");
        CHECK(text(kernel32, L"Registered as") == L"COM server");
        CHECK(text(kernel32, L"COM classes") == kKernelClass);
        CHECK(text(shell32, L"Registered as") == L"AppInit DLL");
        CHECK(text(shell32, L"COM classes").empty());
        CHECK(text(ntdll, L"Registered as").empty() && text(ntdll, L"COM classes").empty());
    }
    Enumerate(f.folder.Get());
    CHECK(text(dll, L"COM classes").find(L"Test context menu") == std::wstring::npos);
}

// The pixels of a 32-bit bitmap, top row first, as 0xAARRGGBB.
std::vector<DWORD> PixelsOf(HBITMAP bitmap, SIZE* size) {
    BITMAP info = {};
    if (!bitmap || !GetObjectW(bitmap, sizeof(info), &info)) {
        return {};
    }
    *size = { info.bmWidth, std::abs(info.bmHeight) };
    BITMAPINFO header = {};
    header.bmiHeader.biSize = sizeof(header.bmiHeader);
    header.bmiHeader.biWidth = size->cx;
    header.bmiHeader.biHeight = -size->cy;
    header.bmiHeader.biPlanes = 1;
    header.bmiHeader.biBitCount = 32;
    header.bmiHeader.biCompression = BI_RGB;
    std::vector<DWORD> pixels(static_cast<size_t>(size->cx) * size->cy);
    const wil::unique_hdc dc(CreateCompatibleDC(nullptr));
    if (GetDIBits(dc.get(), bitmap, 0, size->cy, pixels.data(), &header, DIB_RGB_COLORS) != size->cy) {
        return {};
    }
    return pixels;
}

void TestThumbnails(Fixture& f) {
    // The colors of ModuleThumbnail.cpp, opaque.
    constexpr DWORD kCode = 0xFF0067C0;
    constexpr DWORD kWritableData = 0xFFF7A600;
    constexpr DWORD kReadOnlyData = 0xFF498205;
    constexpr DWORD kHeaders = 0xFF8A8886;
    constexpr DWORD kChanged = 0xFFE81123;

    auto module = Parse(f.folder.Get(), f.dllPath);
    CHECK(module);
    if (!module) {
        return;
    }
    PCUITEMID_CHILD item = module.get();
    auto thumbnail = [&](PCUITEMID_CHILD of, UINT size, SIZE* bitmapSize) {
        ComPtr<IThumbnailProvider> provider;
        wil::unique_hbitmap bitmap;
        WTS_ALPHATYPE alpha = WTSAT_UNKNOWN;
        if (FAILED(f.folder->GetUIObjectOf(nullptr, 1, &of, IID_IThumbnailProvider, nullptr, &provider)) ||
            FAILED(provider->GetThumbnail(size, &bitmap, &alpha)) || alpha != WTSAT_ARGB) {
            return std::vector<DWORD>();
        }
        return PixelsOf(bitmap.get(), bitmapSize);
    };

    // A square with the map on a card, and nothing around it. It shows every kind of section, and no changes.
    SIZE size = {};
    auto pixels = thumbnail(item, 128, &size);
    CHECK(!pixels.empty() && size.cx == 128 && size.cy == 128);
    CHECK(!pixels.empty() && pixels.front() == 0 && pixels.back() == 0);
    for (DWORD color : { kCode, kWritableData, kReadOnlyData, kHeaders }) {
        CHECK(std::ranges::contains(pixels, color));
    }
    CHECK(!std::ranges::contains(pixels, kChanged));
    {
        // Changed code is marked.
        CodePatch hook(GetProcAddress(GetModuleHandleW(f.dllPath.c_str()), "DllUnregisterServer"),
            &IgnoreChangeNotify);
        CHECK(std::ranges::contains(thumbnail(item, 128, &size), kChanged));
    }
    CHECK(!std::ranges::contains(thumbnail(item, 128, &size), kChanged));
    // Older callers ask in two steps. The size comes with the first; the second can run in the background.
    ComPtr<IExtractImage> extract;
    CHECK(SUCCEEDED(f.folder->GetUIObjectOf(nullptr, 1, &item, IID_IExtractImage, nullptr, &extract)));
    if (extract) {
        wchar_t location[MAX_PATH] = {};
        DWORD priority = 0;
        const SIZE wanted = { 96, 96 };
        DWORD flags = IEIFLAG_ASYNC;
        CHECK(extract->GetLocation(location, ARRAYSIZE(location), &priority, &wanted, 32, &flags) == E_PENDING);
        flags = 0;
        CHECK(extract->GetLocation(location, ARRAYSIZE(location), &priority, &wanted, 32, &flags) == S_OK);
        wil::unique_hbitmap image;
        CHECK(SUCCEEDED(extract->Extract(&image)) && !PixelsOf(image.get(), &size).empty() && size.cx == 96);
    }

    // The shell's image factory, which views use, gets it from the folder.
    ComPtr<IShellItemImageFactory> factory;
    wil::unique_hbitmap shellImage;
    CHECK(SUCCEEDED(SHCreateItemWithParent(f.folderPidl.get(), f.folder.Get(), item, IID_PPV_ARGS(&factory))));
    CHECK(factory && SUCCEEDED(factory->GetImage({ 64, 64 }, SIIGBF_THUMBNAILONLY, &shellImage)));

    // A module whose file is gone has none.
    const wchar_t path[] = L"C:\\NoSuchDirectory\\x.dll";
    auto gone = MakeRawItem(Pidl::kSignature, Pidl::kVersion, path, sizeof(path));
    SetField(gone, offsetof(Pidl::PidlData, unloadTime), DataOf(AsItem(gone)).loadTime + 1);
    CHECK(thumbnail(AsItem(gone), 128, &size).empty());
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
    { "Protections", TestProtections },
    { "RegisteredAs", TestRegisteredAs },
    { "Icons", TestIcons },
    { "Thumbnails", TestThumbnails },
    { "LoadedBy", TestLoadedBy },
    { "Sorting", TestSorting },
    { "SlowColumnsAreThreadSafe", TestSlowColumnsAreThreadSafe },
    { "PropertyKeys", TestPropertyKeys },
    { "DataObject", TestDataObject },
    { "ContextMenu", TestContextMenu },
    { "ModuleFolders", TestModuleFolders },
    { "Exports", TestExports },
    { "ForwardedExports", TestForwardedExports },
    { "RedirectedExports", TestRedirectedExports },
    { "PatchedCode", TestPatchedCode },
    { "HooksSorting", TestHooksSorting },
    { "Imports", TestImports },
    { "RedirectedImports", TestRedirectedImports },
    { "DelayLoadedImports", TestDelayLoadedImports },
    { "Sections", TestSections },
    { "InfoTips", TestInfoTips },
    { "NestedItems", TestNestedItems },
    { "MalformedEntriesAreRejected", TestMalformedEntriesAreRejected },
    { "ReferenceCounts", TestReferenceCounts },
    { "Unload", TestUnload },
    { "UnloadedModules", TestUnloadedModules },
    { "DropLoadsModules", TestDropLoadsModules },
    { "DropAcceptsOnlyFiles", TestDropAcceptsOnlyFiles },
    { "ViewNotifications", TestViewNotifications },
    { "DetailsView", TestDetailsView },
    { "Registration", TestRegistration },
};
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 && argc != 3) {
        std::printf("Usage: ExplorerModulesTests <path to ExplorerModulesNamespace.dll> [test name]\n");
        return 2;
    }
    const std::string only = argc == 3 ? Narrow(argv[2]) : std::string();
    if (FAILED(OleInitialize(nullptr))) {
        std::printf("OleInitialize failed\n");
        return 2;
    }

    int failedTests = 0;
    int ranTests = 0;
    {
        Fixture f;
        wchar_t dllPath[MAX_PATH] = {};
        if (!GetFullPathNameW(argv[1], ARRAYSIZE(dllPath), dllPath, nullptr) || !LoadLibraryW(dllPath)) {
            std::printf("Cannot load %ls\n", argv[1]);
            return 2;
        }
        // The loader reports the path with its own casing; use that so comparisons are exact.
        f.dllPath = ModulePath(GetModuleHandleW(dllPath));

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
            if (!only.empty() && only != test.name) {
                continue;
            }
            ++ranTests;
            const int failuresBefore = g_failures;
            const ULONGLONG start = GetTickCount64();
            test.run(f);
            const bool passed = g_failures == failuresBefore;
            failedTests += passed ? 0 : 1;
            std::printf("[%s] %s (%llu ms)\n", passed ? "PASS" : "FAIL", test.name, GetTickCount64() - start);
        }
        RemoveDirectoryW(f.folderPath.c_str());
    }
    OleUninitialize();

    std::printf("%d of %d tests failed\n", failedTests, ranTests);
    return failedTests == 0 ? 0 : 1;
}
