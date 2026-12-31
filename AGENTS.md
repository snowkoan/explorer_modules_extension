# Copilot Instructions — Explorer Modules Namespace Extension

## Project Overview

Windows Explorer namespace extension (COM in-proc server DLL) that adds a virtual "Explorer Modules" folder under "This PC". It lists all DLLs/EXEs loaded in the process that hosts the folder (`explorer.exe`, or any program showing it, such as a file dialog): when and why each loaded, who loaded it, who signed it, and how many references keep it loaded. Modules that unloaded stay listed, dimmed, for a while. It supports drag-and-drop loading, dragging or copying module files out, and right-click unloading of modules. Written in C++23, built with CMake, targets Windows 10/11.

## Architecture

| Component | Files | Role |
|---|---|---|
| **DLL entry & registration** | `src/dllmain.cpp` | Standard COM entry points (`DllGetClassObject`, `DllRegisterServer`, etc.). Class objects come from WRL (`CoCreatableClass(ModuleFolder)` in `ModuleFolder.cpp`). Registers in `HKCU` — no admin required; a registration that fails partway removes what it wrote. |
| **Shell folder** | `src/ModuleFolder.{h,cpp}` | Core class implementing `IShellFolder2`, `IPersistFolder2`, `IDropTarget`. Handles enumeration (loaded modules, then recently unloaded ones), parsing, columns and their property keys, item icons, data objects, context menus, and drag-drop. |
| **View callback** | `src/FolderViewCallback.{h,cpp}` | `IShellFolderViewCB` passed to `SHCreateShellFolderView`; the view owns it, so it lives exactly as long as the view. While alive, it subscribes to `ModuleHistory` and, debounced by 200 ms, sends `SHCNE_CREATE` for each module that loaded and `SHCNE_RENAMEITEM` (loaded item → unloaded item) for each one that unloaded, so the view updates those rows in place. |
| **Item enumeration** | `src/EnumIDList.{h,cpp}` | `IEnumIDList` implementation returned by `EnumObjects`. Enumerates a fixed list of items that clones share; `Next` hands out copies. |
| **Context Menu** | `src/ItemContextMenu.{h,cpp}` | `IContextMenu` for right-click operations: Open file location (default), Copy (the module files, for Ctrl+C), Copy path, Unload, Properties. Unload is disabled when none of the selected modules can unload (pinned, this extension, or not loaded), and asks for confirmation, listing reference counts, unless invoked with `CMIC_MASK_FLAG_NO_UI`. |
| **Custom PIDLs** | `src/Pidl.{h,cpp}` | Packed binary format (`'MODL'` signature, version 2) embedding module path, base address, size, load time, and unload time. LE layout is `[cb][signature][version][baseAddress][size][loadTime][unloadTime][path]`. Structure definition is in `Pidl.h`. |
| **Module inspection** | `src/ModuleHelpers.{h,cpp}` | Business logic: `GetLoadedModules()`, `FindLoadedModule()`, `GetImageInfo()` (PE header, version resources, and whether the file has an icon; cached process-wide and thread-safe), `LoadModules()`, `UnloadLibrary()`. |
| **Loader records** | `src/Loader.{h,cpp}` | Reads what the loader records about a loaded module from its undocumented structures (`LDR_MODULE_ENTRY` and `LDR_DDAG_NODE_START` in `NtDll.h`: the leading fields of `LDR_DATA_TABLE_ENTRY` and `LDR_DDAG_NODE`, with `static_assert`ed offsets): load reason, load time, reference count (`ULONG_MAX` = pinned), flags, and the importing module. Found through `LdrFindEntryForAddress` and read with `ReadProcessMemory`, so a module unloading meanwhile can't crash it. |
| **Module history** | `src/ModuleHistory.{h,cpp}` | Records every load (with the stack of the code that caused it) and unload from the first folder creation on, keeps unloaded modules for 30 minutes (at most 100), and passes events to subscribers. Starting it pins this DLL, because the loader calls into it from then on. |
| **Signatures** | `src/Signature.{h,cpp}` | Authenticode check with `WinVerifyTrust`: the file's embedded signature, else a catalog signature (as most Windows files have). Reports the signer's name. No revocation checks, so no network access. |
| **Item icons** | `src/ModuleIcon.{h,cpp}` | `IExtractIconW` for an item: the module's own first icon if it has one, else the `.dll`/`.exe` type icon. Returns `E_PENDING` for `GIL_ASYNC` until the file was read. |
| **DLL notifications** | `src/DllNotification.{h,cpp}`, `src/NtDll.h` | RAII wrapper over ntdll's `LdrRegisterDllNotification` (documented, but without an SDK header or import library), used by `ModuleHistory`. Callbacks run under the loader lock, so they must not load modules or wait on other threads: `ModuleHistory` only records the event, and the view callback re-arms a threadpool timer. `NtDll.h` contains the NT type definitions. |
| **Diagnostics** | `src/Log.{h,cpp}`, `src/IidNames.{h,cpp}` | `OutputDebugStringW`-based logging with compile-time level filter (`kMaxLogLevel`). IID-to-name lookup for debug output. |


## Build

```powershell
# Debug (default):
.\build.bat
# Release:
.\build.bat release
# Or manually:
cmake -S . -B build
cmake --build build --config Debug
```

- **Toolchain:** Visual Studio 2022+, CMake 3.22+, MSVC with `/W4 /WX` (warnings-as-errors).
- **Language:** C++23 (`CMAKE_CXX_STANDARD 23`). Visual Studio 2022 has no stable C++23 switch, so CMake compiles with `/std:c++latest`, which can change with compiler updates.
- **Dependencies:** [WIL](https://github.com/microsoft/wil) as a git submodule in `external/wil` (header-only; only its `include` directory is used). Clone with `--recursive` or run `git submodule update --init`; `build.bat` does this automatically.
- **Runtime:** Static CRT (`/MT` / `/MTd`) — the DLL has no vcruntime dependency.
- **Output:** `build\<Config>\ExplorerModulesNamespace.dll`
- **Registration:** `regsvr32 .\build\Debug\ExplorerModulesNamespace.dll` (unregister with `/u`).

## Key Conventions

- **COM via WRL:** All COM classes use `Microsoft::WRL::RuntimeClass<ClassicCom, ...>` for ref-counting and `QueryInterface`. Never raw `AddRef`/`Release` implementations. When implementing a derived interface, list it with `ChainInterfaces<Derived, Base...>` so `QueryInterface` also answers for its bases (e.g. `IPersist`).
- **HRESULT everywhere:** Every COM method returns `HRESULT`. Log failures with `Log::Write` before returning, or use WIL's `RETURN_IF_FAILED` & co., whose failures are routed to `Log` (`dllmain.cpp`).
- **No exceptions across COM boundaries:** Methods that can throw (anything allocating or using STL containers) are function-try-blocks ending in `CATCH_RETURN()`. Detached threads catch with `CATCH_LOG()`.
- **RAII:** Use WIL wrappers (`wil::unique_hfile`, `wil::unique_hkey`, `wil::srwlock`, `wil::unique_cotaskmem_string`, ...). Use `Pidl::UniqueAbsolute` and `Pidl::UniqueChild` for owned PIDLs; `wil::unique_cotaskmem_ptr<ITEMIDLIST_ABSOLUTE>` loses the `__unaligned` qualifier and fails to compile under `/WX`.
- **PIDL types:** The DLL builds with `STRICT_TYPED_ITEMIDS`, so absolute, relative, and child PIDLs are distinct types. Use the matching `IL*` helpers (`ILCloneFull`, `ILCloneChild`, ...) rather than casts.
- **Paths:** Don't use `MAX_PATH` buffers; module and file paths can be longer. Use `wil::GetModuleFileNameW` (with `<wil/stl.h>` for `std::wstring`) and shell items (`SIGDN_FILESYSPATH`).
- **Threading:** `GetDetailsOf` may run on view background threads for `SHCOLSTATE_SLOW` columns, so anything it touches must be thread-safe.
- **Anonymous namespaces:** Internal-linkage helpers and constants go in anonymous namespaces, not `static`.
- **PIDL format:** Items are identified by custom PIDLs with a `0x4C444F4D` (`MODL`) signature. Always validate with `Pidl::IsOurPidl()` before accessing data; it also checks the version and that the path is NUL-terminated within `cb`. Layout: `[cb][signature][version][baseAddress][size][loadTime][unloadTime][path]`. Bump `Pidl::kVersion` when the layout changes.
- **Item identity:** An item is one load of a module: path, load time, and base address (`CompareIDs` with `SHCIDS_CANONICALONLY`). A DLL that is unloaded and loaded again usually gets the same base address, so the load time tells the loads apart. The loader's own load time only has the system clock's resolution (about 1 ms), so use `ModuleHistory::LoadTimeOf`, which returns the precise time recorded for loads it saw. Unloaded items have a nonzero `unloadTime`, are `SFGAO_GHOSTED`, and have the parsing name `path|<load time as 16 hex digits>`; loaded items' parsing name is the path.
- **Undocumented loader data:** Read loader structures only through `Loader`, which copies them with `ReadProcessMemory`; never dereference them directly, since the loader can free them at any time. Their layouts live in `NtDll.h`.
- **Logging:** Use `Log::Write(Log::Level::X, L"format", ...)`. Levels: `Critical`, `Error`, `Warn`, `Info`, `Trace`. Messages above `kMaxLogLevel` (Info by default) are discarded inline, but their arguments are still evaluated; wrap calls with expensive arguments (like `IidNames::ToString`) in `if constexpr (Log::IsEnabled(level))`. Arguments go through C varargs, so pass `c_str()`, not `std::wstring`.
- **String constants:** Use `constexpr wchar_t kName[]` with `k`-prefix naming for constants (`inline constexpr` in headers).

## CLSID & Registration

- **CLSID:** `{6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11}` — the `__declspec(uuid)` of `ModuleFolder` in `ModuleFolder.h`; `CLSID_ModuleFolder` is `__uuidof(ModuleFolder)`.
- **Namespace parent:** "My Computer" `{20D04FE0-3AEA-1069-A2D8-08002B30309D}`.
- Registration writes to `HKCU\Software\Classes\CLSID\{...}` and `HKCU\...\Explorer\MyComputer\NameSpace\{...}`.

## Adding a New Column

1. Add an entry to the `kColumns` table in `src/ModuleFolder.cpp`: title, column state (`kTextColumn`, or `kSlowTextColumn` if it does I/O; the `kOptional...` variants for columns that are off by default), default width in characters, the standard `PROPERTYKEY` the column shows (or `nullptr` if none fits), a lambda returning the text for a PIDL, and optionally a comparator lambda (omit it to sort by the text with `StrCmpLogicalW`). The text must make sense for unloaded items too.
2. Everything else (`GetDetailsOf`, `GetDetailsEx`, `MapColumnToSCID`, `GetDefaultColumnState`, sorting in `CompareIDs`, the column count) is driven by the table. The view reads mapped columns through `GetDetailsEx` and unmapped ones through `GetDetailsOf`.
3. To show the property in the details pane, infotips, or tiles, add it to the matching list in `kPropertyLists`.

## Testing & Debugging

- **Tests:** `tests/ExplorerModulesTests.cpp` loads the DLL without registering it and drives it through its COM interfaces the way Explorer does (enumeration, parsing, columns, load reasons and loaders, signers, reference counts, icons, data objects, context menu, unloading, unloaded items, drag and drop, view change notifications, registration). Run with `ctest --test-dir build -C Debug --output-on-failure`, or run `build\Debug\ExplorerModulesTests.exe` directly. They load and unload system DLLs in the test process only. The registration test redirects `HKEY_CURRENT_USER` to a scratch key with `RegOverridePredefKey` and patches out the DLL's `SHChangeNotify`, so neither the real registry nor Explorer sees it.
- There is no test that hosts the folder's view (`DefView`). The view enumerates whatever the folder's ID list binds to, not the folder object that created it, and it loads the folder's server from the `InProcServer32` path registered for the CLSID. Hosting it therefore needs a CLSID registered in the real `HKCU`, which the tests avoid.
- For anything visual, test manually by registering the DLL and opening "This PC" in Explorer.
- Attach a debugger to `explorer.exe` or use **DebugView** to see `Log::Write` output (prefixed `[ExplorerModules]`).
- To iterate quickly: unregister → restart Explorer (so it releases the DLL) → rebuild → re-register.
