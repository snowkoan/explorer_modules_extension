#pragma once

#include "ModuleContents.h"
#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <optional>
#include <string>
#include <vector>

// A folder inside a module: the module's own folder, which holds the Exports, Imports, and Sections lists, or one of
// those lists. The lists of a loaded module are read from its memory, and those of a module that unloaded from its
// file (ModuleContents.h).
//
// Opening a module in the Explorer Modules folder creates its folder (ModuleFolder::BindToObject), and opening a
// list creates the list's folder the same way. They are never created from the registry, so the CLSID is only
// what GetClassID reports.
class __declspec(uuid("17EDCFAC-1E29-44F2-A9B5-58A37CC99E0A")) ModuleContentsFolder final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        Microsoft::WRL::ChainInterfaces<IShellFolder2, IShellFolder>,
        Microsoft::WRL::ChainInterfaces<IPersistFolder2, IPersistFolder, IPersist>> {
public:
    // pidl is the folder's absolute ID list, and parsingName its full parsing name, which those of its items extend.
    // modulePath and baseAddress are the module's file and where it is or was loaded, and loaded whether it still
    // is. list is the list the folder shows, or nullopt for the module's own folder.
    HRESULT RuntimeClassInitialize(PCIDLIST_ABSOLUTE pidl, std::wstring parsingName, std::wstring modulePath,
        void* baseAddress, bool loaded, std::optional<ModuleContents::List> list);

    // IPersist
    IFACEMETHODIMP GetClassID(CLSID* classId) override;

    // IPersistFolder, IPersistFolder2
    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE pidl) override;
    IFACEMETHODIMP GetCurFolder(PIDLIST_ABSOLUTE* pidl) override;

    // IShellFolder
    IFACEMETHODIMP ParseDisplayName(HWND hwnd, IBindCtx* bindCtx, LPWSTR displayName,
        ULONG* eaten, PIDLIST_RELATIVE* pidl, ULONG* attributes) override;
    IFACEMETHODIMP EnumObjects(HWND hwnd, SHCONTF flags, IEnumIDList** enumIdList) override;
    IFACEMETHODIMP BindToObject(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid, void** ppv) override;
    IFACEMETHODIMP BindToStorage(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid, void** ppv) override;
    IFACEMETHODIMP CompareIDs(LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) override;
    IFACEMETHODIMP CreateViewObject(HWND hwnd, REFIID riid, void** ppv) override;
    IFACEMETHODIMP GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) override;
    IFACEMETHODIMP GetUIObjectOf(HWND hwnd, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
        REFIID riid, UINT* rgfReserved, void** ppv) override;
    IFACEMETHODIMP GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF flags, STRRET* name) override;
    IFACEMETHODIMP SetNameOf(HWND hwnd, PCUITEMID_CHILD pidl, LPCWSTR name, SHGDNF flags,
        PITEMID_CHILD* newPidl) override;

    // IShellFolder2
    IFACEMETHODIMP GetDefaultSearchGUID(GUID* pguid) override;
    IFACEMETHODIMP EnumSearches(IEnumExtraSearch** ppenum) override;
    IFACEMETHODIMP GetDefaultColumn(DWORD reserved, ULONG* sort, ULONG* display) override;
    IFACEMETHODIMP GetDefaultColumnState(UINT column, SHCOLSTATEF* state) override;
    IFACEMETHODIMP GetDetailsEx(PCUITEMID_CHILD pidl, const SHCOLUMNID* pscid, VARIANT* pv) override;
    IFACEMETHODIMP GetDetailsOf(PCUITEMID_CHILD pidl, UINT column, SHELLDETAILS* details) override;
    IFACEMETHODIMP MapColumnToSCID(UINT column, SHCOLUMNID* pscid) override;

private:
    // The item of this folder that the first ID of pidl is, or nullopt if it isn't one.
    std::optional<ModuleContents::Entry> EntryOf(PCUIDLIST_RELATIVE pidl) const;
    bool AreItems(UINT cidl, PCUITEMID_CHILD_ARRAY apidl) const;
    // This folder's items. nullopt if they can't be read from the module.
    std::optional<std::vector<ModuleContents::Entry>> ReadEntries() const;
    // The absolute ID lists of the modules that these imports open, each once.
    std::vector<Pidl::UniqueAbsolute> ImportedModules(UINT cidl, PCUITEMID_CHILD_ARRAY apidl) const;

    Pidl::UniqueAbsolute pidl_;
    std::wstring parsingName_;
    std::wstring modulePath_;
    void* baseAddress_ = nullptr;
    bool loaded_ = false;
    std::optional<ModuleContents::List> list_;
};
