#pragma once

#include <windows.h>
#include <shlobj.h>
#include <wrl.h>
#include <map>
#include <string>
#include "ModuleHelpers.h"

// {6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11}
static const CLSID CLSID_ModuleFolder =
{ 0x6b4e2e3b, 0x3d6b, 0x4d4e, { 0x9a, 0x1c, 0x0f, 0x0c, 0x8d, 0x8e, 0x8f, 0x11 } };

static constexpr wchar_t kModuleFolderClsidString[] = L"{6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11}";
static constexpr wchar_t kModuleFolderDisplayName[] = L"Explorer Modules";
static constexpr wchar_t kModuleFolderClassName[] = L"ExplorerModulesNamespace.ModuleFolder";

// The parent folder where this extension is rooted. Currently "My Computer".
// GUID: {20D04FE0-3AEA-1069-A2D8-08002B30309D}
static constexpr wchar_t kNamespaceParentParsingName[] = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";

class ModuleFolder final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
        IShellFolder, // Communication channel between Explorer and the namespace extension
        IShellFolder2, // Extended IShellFolder with more features
        IPersistFolder, // Required for namespace extension initialization
        IPersistFolder2,
        IShellFolderViewCB,
        IDropTarget> {
public:
    ModuleFolder();
    ~ModuleFolder();

    // IPersist
    IFACEMETHODIMP GetClassID(CLSID* classId) override;

    // IPersistFolder
    /// @brief Initializes the folder with the given PIDL. This is called by Explorer when the namespace extension is created.    
    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE pidl) override;

    // IPersistFolder2
    /// @brief Gets the current folder's PIDL.
    IFACEMETHODIMP GetCurFolder(PIDLIST_ABSOLUTE* pidl) override;

    // IShellFolder
    /// @brief Translates a display name into an item identifier list.
    IFACEMETHODIMP ParseDisplayName(HWND hwnd, IBindCtx* bindCtx, LPWSTR displayName,
        ULONG* eaten, PIDLIST_RELATIVE* pidl, ULONG* attributes) override;
    
    /// @brief Allows a client to determine the contents of a folder by creating an item identifier enumeration object.
    IFACEMETHODIMP EnumObjects(HWND hwnd, SHCONTF flags, IEnumIDList** enumIdList) override;
    
    /// @brief Retrieves a handler, typically the Shell folder object that implements IShellFolder for a particular item.
    IFACEMETHODIMP BindToObject(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid, void** ppv) override;
    
    /// @brief Requests a pointer to an object's storage interface.
    IFACEMETHODIMP BindToStorage(PCUIDLIST_RELATIVE pidl, IBindCtx* bindCtx, REFIID riid, void** ppv) override;
    
    /// @brief Determines the relative order of two file objects or folders, given their item identifier lists.
    IFACEMETHODIMP CompareIDs(LPARAM lParam, PCUIDLIST_RELATIVE pidl1, PCUIDLIST_RELATIVE pidl2) override;
    
    /// @brief Requests an object that can be used to obtain information from or interact with a folder object.
    IFACEMETHODIMP CreateViewObject(HWND hwnd, REFIID riid, void** ppv) override;
    
    /// @brief Retrieves the attributes of one or more file objects or subfolders.
    IFACEMETHODIMP GetAttributesOf(UINT cidl, PCUITEMID_CHILD_ARRAY apidl, SFGAOF* rgfInOut) override;
    
    /// @brief Gets an object that can be used to carry out actions on the specified file objects or folders.
    IFACEMETHODIMP GetUIObjectOf(HWND hwnd, UINT cidl, PCUITEMID_CHILD_ARRAY apidl,
        REFIID riid, UINT* rgfReserved, void** ppv) override;
    
    /// @brief Retrieves the display name for the specified file object or subfolder.
    IFACEMETHODIMP GetDisplayNameOf(PCUITEMID_CHILD pidl, SHGDNF flags, STRRET* name) override;
    
    /// @brief Sets the display name of a file object or subfolder, changing the item identifier in the process.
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

    // IShellFolderViewCB
    IFACEMETHODIMP MessageSFVCB(UINT msg, WPARAM wParam, LPARAM lParam) override;

    const ModuleHelpers::ImageInfo& GetImageInfo(const std::wstring& path) {
        auto it = imageInfoCache_.find(path);
        if (it == imageInfoCache_.end()) {
            it = imageInfoCache_.emplace(path, ModuleHelpers::GetImageInfo(path)).first;
        }
        return it->second;
    }

private:
    PIDLIST_ABSOLUTE rootPidl_ = nullptr;
    bool canDrop_ = false;
    std::map<std::wstring, ModuleHelpers::ImageInfo> imageInfoCache_;
};
