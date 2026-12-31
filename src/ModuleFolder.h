#pragma once

#include "Pidl.h"

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>

inline constexpr wchar_t kModuleFolderDisplayName[] = L"Explorer Modules";

// Attributes of the folder itself. Explorer reads them from the registry (written by DllRegisterServer)
// without loading the DLL, and GetAttributesOf returns them when asked about the folder.
inline constexpr SFGAOF kFolderAttributes = SFGAO_FOLDER | SFGAO_DROPTARGET;

// The "Explorer Modules" folder. It lists the modules loaded in the process that hosts it, usually explorer.exe,
// and loads modules dropped on it.
//
// ChainInterfaces makes QueryInterface answer for each base interface too, from a single vtable.
class __declspec(uuid("6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11")) ModuleFolder final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        Microsoft::WRL::ChainInterfaces<IShellFolder2, IShellFolder>,
        Microsoft::WRL::ChainInterfaces<IPersistFolder2, IPersistFolder, IPersist>,
        IDropTarget> {
public:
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

    // IDropTarget
    IFACEMETHODIMP DragEnter(IDataObject* dataObject, DWORD keyState, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragOver(DWORD keyState, POINTL pt, DWORD* effect) override;
    IFACEMETHODIMP DragLeave() override;
    IFACEMETHODIMP Drop(IDataObject* dataObject, DWORD keyState, POINTL pt, DWORD* effect) override;

private:
    Pidl::UniqueAbsolute rootPidl_;
    // Whether the data being dragged over the folder is files it can load.
    bool canDrop_ = false;
    // Owner window given when the drop target was requested, for error messages about dropped modules. It may be
    // destroyed by the time they show, so check IsWindow before use.
    HWND dropOwner_ = nullptr;
};

inline constexpr CLSID CLSID_ModuleFolder = __uuidof(ModuleFolder);
