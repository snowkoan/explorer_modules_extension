#include "Registrations.h"
#include "Log.h"

#include <windows.h>
#include <shlwapi.h>
#include <wil/resource.h>
#include <algorithm>
#include <map>
#include <memory>
#include <set>

namespace Registrations {
namespace {
// The kinds of extension points, in the order Find lists them.
enum class Point {
    AppInit,
    ShellServiceObject,
    ShellExecuteHook,
    Namespace,
    IconOverlay,
    ContextMenu,
    DragAndDrop,
    DropHandler,
    PropertySheet,
    CopyHook,
    IconHandler,
    Infotip,
    Thumbnail,
    Preview,
    PropertyHandler,
};

constexpr const wchar_t* kPointNames[] = {
    L"AppInit DLL",
    L"Shell service object",
    L"ShellExecute hook",
    L"Namespace",
    L"Icon overlay",
    L"Context menu",
    L"Drag and drop menu",
    L"Drop handler",
    L"Property sheet",
    L"Copy hook",
    L"Icon handler",
    L"Infotip",
    L"Thumbnail",
    L"Preview",
    L"Property handler",
};
static_assert(ARRAYSIZE(kPointNames) == static_cast<size_t>(Point::PropertyHandler) + 1);

// The handlers that a file type, or a kind of item such as folders or drives, registers under its "shellex" key.
// A "...Handlers" key holds several, as subkeys with a CLSID as their default value or as their name. The others
// hold one CLSID, as their default value; those named by a GUID are named by the interface the handler implements.
struct ShellexKey {
    const wchar_t* name;
    Point point;
    bool several;
};

constexpr ShellexKey kShellexKeys[] = {
    { L"ContextMenuHandlers", Point::ContextMenu, true },
    { L"DragDropHandlers", Point::DragAndDrop, true },
    { L"PropertySheetHandlers", Point::PropertySheet, true },
    { L"CopyHookHandlers", Point::CopyHook, true },
    { L"IconHandler", Point::IconHandler, false },
    { L"DropHandler", Point::DropHandler, false },
    { L"{00021500-0000-0000-C000-000000000046}", Point::Infotip, false },   // IQueryInfo
    { L"{e357fccd-a995-4576-b01f-234630154e96}", Point::Thumbnail, false }, // IThumbnailProvider
    { L"{BB2E617C-0920-11d1-9A0B-00C04FC2D6C1}", Point::Thumbnail, false }, // IExtractImage
    { L"{8895b1c6-b41f-4c1c-a562-0d564250836f}", Point::Preview, false },   // IPreviewHandler
};

constexpr wchar_t kExplorer[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer";
constexpr wchar_t kApproved[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Approved";
constexpr wchar_t kDelayLoadedServiceObjects[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\ShellServiceObjectDelayLoad";
constexpr wchar_t kPropertyHandlers[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\PropertySystem\\PropertyHandlers";
constexpr wchar_t kWindows[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Windows";

// Orders strings ignoring case, the way the registry and the file system compare names.
struct LessIgnoreCase {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()),
            TRUE) == CSTR_LESS_THAN;
    }
};

// What Find looks things up in, read from the registry at once.
struct Snapshot {
    // The CLSIDs of the COM classes that each module file implements, by the file's full path.
    std::map<std::wstring, std::vector<std::wstring>, LessIgnoreCase> classesByPath;
    // The names of those classes, by CLSID.
    std::map<std::wstring, std::wstring, LessIgnoreCase> names;
    // The extension points that name each CLSID.
    std::map<std::wstring, std::set<Point>, LessIgnoreCase> pointsByClass;
    // The modules that the loader loads into every process that uses user32.dll, if that is turned on.
    std::set<std::wstring, LessIgnoreCase> appInitDlls;
};

wil::unique_hkey OpenKey(HKEY key, const wchar_t* subKey) {
    wil::unique_hkey opened;
    if (key) {
        RegOpenKeyExW(key, subKey, 0, KEY_READ, &opened);
    }
    return opened;
}

// A string value, or an empty string if there is none. REG_EXPAND_SZ values are expanded.
std::wstring ReadString(HKEY key, const wchar_t* subKey, const wchar_t* name) {
    constexpr DWORD kFlags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
    DWORD bytes = 0;
    LSTATUS status = RegGetValueW(key, subKey, name, kFlags, nullptr, nullptr, &bytes);
    std::wstring value;
    // Expanding can need more room than the first call said.
    while (status == ERROR_SUCCESS || status == ERROR_MORE_DATA) {
        value.resize(bytes / sizeof(wchar_t) + 1);
        bytes = static_cast<DWORD>(value.size() * sizeof(wchar_t));
        status = RegGetValueW(key, subKey, name, kFlags, nullptr, value.data(), &bytes);
        if (status == ERROR_SUCCESS) {
            value.resize(wcsnlen(value.c_str(), value.size()));
            return value;
        }
    }
    return {};
}

// The names of key's subkeys, which are at most 255 characters.
std::vector<std::wstring> SubKeys(HKEY key) {
    std::vector<std::wstring> names;
    wchar_t name[256];
    for (DWORD index = 0; key; ++index) {
        DWORD length = ARRAYSIZE(name);
        const LSTATUS status = RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_SUCCESS) {
            names.emplace_back(name, length);
        } else if (status != ERROR_MORE_DATA) {
            break;
        }
    }
    return names;
}

// The names of key's values, which are at most 16383 characters.
std::vector<std::wstring> ValueNames(HKEY key) {
    std::vector<std::wstring> names;
    std::wstring name(16384, L'\0');
    for (DWORD index = 0; key; ++index) {
        DWORD length = static_cast<DWORD>(name.size());
        const LSTATUS status = RegEnumValueW(key, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_SUCCESS) {
            names.emplace_back(name.c_str(), length);
        } else if (status != ERROR_MORE_DATA) {
            break;
        }
    }
    return names;
}

bool IsClsid(const std::wstring& text) {
    return text.size() == 38 && text.front() == L'{' && text.back() == L'}';
}

// A module path as the registry writes it can be quoted, relative to the system directory, or use short names.
std::wstring FullPath(std::wstring path) {
    const size_t start = path.find_first_not_of(L" \"");
    const size_t end = path.find_last_not_of(L" \"");
    if (start == std::wstring::npos) {
        return {};
    }
    path = path.substr(start, end - start + 1);
    if (PathIsRelativeW(path.c_str())) {
        std::wstring system(MAX_PATH, L'\0');
        system.resize(GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size())));
        path = system + L"\\" + path;
    }
    if (path.find(L'~') != std::wstring::npos) {
        std::wstring longPath(GetLongPathNameW(path.c_str(), nullptr, 0), L'\0');
        if (!longPath.empty() && GetLongPathNameW(path.c_str(), longPath.data(), static_cast<DWORD>(longPath.size()))) {
            longPath.resize(wcslen(longPath.c_str()));
            path = std::move(longPath);
        }
    }
    return path;
}

void AddPoint(Snapshot& snapshot, const std::wstring& clsid, Point point) {
    if (IsClsid(clsid)) {
        snapshot.pointsByClass[clsid].insert(point);
    }
}

void ReadClasses(Snapshot& snapshot) {
    const auto classes = OpenKey(HKEY_CLASSES_ROOT, L"CLSID");
    for (auto& clsid : SubKeys(classes.get())) {
        const auto server = FullPath(ReadString(classes.get(), (clsid + L"\\InprocServer32").c_str(), nullptr));
        if (server.empty()) {
            continue;
        }
        if (auto name = ReadString(classes.get(), clsid.c_str(), nullptr); !name.empty()) {
            snapshot.names.emplace(clsid, std::move(name));
        }
        snapshot.classesByPath[server].push_back(std::move(clsid));
    }
    // Shell extensions without a name of their own usually have one in the list of approved ones.
    for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
        const auto approved = OpenKey(root, kApproved);
        for (const auto& clsid : ValueNames(approved.get())) {
            if (auto name = ReadString(approved.get(), nullptr, clsid.c_str()); !name.empty()) {
                snapshot.names.try_emplace(clsid, std::move(name));
            }
        }
    }
}

// The handlers registered under key\shellex.
void ReadShellex(Snapshot& snapshot, HKEY root, const std::wstring& key) {
    const auto shellex = OpenKey(root, (key + L"\\shellex").c_str());
    if (!shellex) {
        return;
    }
    for (const ShellexKey& handler : kShellexKeys) {
        if (!handler.several) {
            AddPoint(snapshot, ReadString(shellex.get(), handler.name, nullptr), handler.point);
            continue;
        }
        const auto handlers = OpenKey(shellex.get(), handler.name);
        for (const auto& name : SubKeys(handlers.get())) {
            const auto clsid = ReadString(handlers.get(), name.c_str(), nullptr);
            AddPoint(snapshot, IsClsid(clsid) ? clsid : name, handler.point);
        }
    }
}

// Every file type and kind of item can have handlers: the keys at the top of HKEY_CLASSES_ROOT, those for kinds of
// files ("SystemFileAssociations\image"), and the background of folders.
void ReadAllShellex(Snapshot& snapshot) {
    for (const auto& key : SubKeys(HKEY_CLASSES_ROOT)) {
        ReadShellex(snapshot, HKEY_CLASSES_ROOT, key);
    }
    const auto associations = OpenKey(HKEY_CLASSES_ROOT, L"SystemFileAssociations");
    for (const auto& key : SubKeys(associations.get())) {
        ReadShellex(snapshot, associations.get(), key);
    }
    ReadShellex(snapshot, HKEY_CLASSES_ROOT, L"Directory\\Background");
}

void ReadExplorer(Snapshot& snapshot, HKEY root) {
    const auto explorer = OpenKey(root, kExplorer);
    if (!explorer) {
        return;
    }
    const auto overlays = OpenKey(explorer.get(), L"ShellIconOverlayIdentifiers");
    for (const auto& name : SubKeys(overlays.get())) {
        AddPoint(snapshot, ReadString(overlays.get(), name.c_str(), nullptr), Point::IconOverlay);
    }
    const auto serviceObjects = OpenKey(explorer.get(), L"ShellServiceObjects");
    for (const auto& clsid : SubKeys(serviceObjects.get())) {
        AddPoint(snapshot, clsid, Point::ShellServiceObject);
    }
    const auto executeHooks = OpenKey(explorer.get(), L"ShellExecuteHooks");
    for (const auto& clsid : ValueNames(executeHooks.get())) {
        AddPoint(snapshot, clsid, Point::ShellExecuteHook);
    }
    // Folders in Explorer's namespace: "MyComputer\NameSpace", "Desktop\NameSpace", and so on.
    for (const auto& place : SubKeys(explorer.get())) {
        const auto folders = OpenKey(explorer.get(), (place + L"\\NameSpace").c_str());
        for (const auto& clsid : SubKeys(folders.get())) {
            AddPoint(snapshot, clsid, Point::Namespace);
        }
    }
}

void ReadMachineWide(Snapshot& snapshot) {
    const auto delayLoaded = OpenKey(HKEY_LOCAL_MACHINE, kDelayLoadedServiceObjects);
    for (const auto& name : ValueNames(delayLoaded.get())) {
        AddPoint(snapshot, ReadString(delayLoaded.get(), nullptr, name.c_str()), Point::ShellServiceObject);
    }
    // Property handlers are registered by file extension.
    const auto propertyHandlers = OpenKey(HKEY_LOCAL_MACHINE, kPropertyHandlers);
    for (const auto& extension : SubKeys(propertyHandlers.get())) {
        AddPoint(snapshot, ReadString(propertyHandlers.get(), extension.c_str(), nullptr), Point::PropertyHandler);
    }
    // A list of paths separated by spaces or commas, used only if LoadAppInit_DLLs is set.
    DWORD load = 0;
    DWORD bytes = sizeof(load);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kWindows, L"LoadAppInit_DLLs", RRF_RT_REG_DWORD, nullptr, &load, &bytes) !=
        ERROR_SUCCESS || load == 0) {
        return;
    }
    const std::wstring list = ReadString(HKEY_LOCAL_MACHINE, kWindows, L"AppInit_DLLs");
    for (size_t start = 0; start < list.size();) {
        const size_t end = std::min(list.find_first_of(L" ,", start), list.size());
        if (auto path = FullPath(list.substr(start, end - start)); !path.empty()) {
            snapshot.appInitDlls.insert(std::move(path));
        }
        start = end + 1;
    }
}

std::shared_ptr<const Snapshot> ReadSnapshot() {
    const ULONGLONG start = GetTickCount64();
    auto snapshot = std::make_shared<Snapshot>();
    ReadClasses(*snapshot);
    ReadAllShellex(*snapshot);
    ReadExplorer(*snapshot, HKEY_LOCAL_MACHINE);
    ReadExplorer(*snapshot, HKEY_CURRENT_USER);
    ReadMachineWide(*snapshot);
    Log::Write(Log::Level::Info, L"Read registrations of %zu modules in %llu ms", snapshot->classesByPath.size(),
        GetTickCount64() - start);
    return snapshot;
}

// The snapshot that Find uses, read again after Refresh.
class Cache {
public:
    std::shared_ptr<const Snapshot> Get() {
        if (auto snapshot = Current()) {
            return snapshot;
        }
        // One thread reads the registry; the others wait for it, then use what it read.
        auto reading = readLock_.lock_exclusive();
        if (auto snapshot = Current()) {
            return snapshot;
        }
        {
            // Other threads wait for this read. A Refresh while reading makes the next Get read again.
            auto lock = lock_.lock_exclusive();
            snapshot_.reset();
            stale_ = false;
        }
        auto snapshot = ReadSnapshot();
        auto lock = lock_.lock_exclusive();
        snapshot_ = snapshot;
        return snapshot;
    }

    void Refresh() {
        auto lock = lock_.lock_exclusive();
        stale_ = true;
    }

private:
    std::shared_ptr<const Snapshot> Current() {
        auto lock = lock_.lock_shared();
        return stale_ ? nullptr : snapshot_;
    }

    wil::srwlock readLock_;
    wil::srwlock lock_;
    std::shared_ptr<const Snapshot> snapshot_;
    bool stale_ = true;
};

Cache g_cache;
} // namespace

Result Find(const std::wstring& path) {
    const auto snapshot = g_cache.Get();
    std::set<Point> points;
    if (snapshot->appInitDlls.contains(path)) {
        points.insert(Point::AppInit);
    }
    Result result;
    if (const auto classes = snapshot->classesByPath.find(path); classes != snapshot->classesByPath.end()) {
        for (const auto& clsid : classes->second) {
            if (const auto found = snapshot->pointsByClass.find(clsid); found != snapshot->pointsByClass.end()) {
                points.insert(found->second.begin(), found->second.end());
            }
            const auto name = snapshot->names.find(clsid);
            result.classes.push_back(name != snapshot->names.end() ? name->second : clsid);
        }
    }
    std::ranges::sort(result.classes, [](const std::wstring& a, const std::wstring& b) {
        return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
    });
    result.classes.erase(std::unique(result.classes.begin(), result.classes.end()), result.classes.end());
    for (Point point : points) {
        result.extensionPoints.push_back(kPointNames[static_cast<size_t>(point)]);
    }
    return result;
}

void Refresh() {
    g_cache.Refresh();
}
} // namespace Registrations
