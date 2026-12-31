# Copilot Instructions — Explorer Modules Namespace Extension

## Project Overview

Windows Explorer namespace extension (COM in-proc server DLL) that adds a virtual "Explorer Modules" folder under "This PC". It lists all DLLs/EXEs loaded in the process that hosts the folder (`explorer.exe`, or any program showing it, such as a file dialog) and supports drag-and-drop loading and right-click unloading of modules. Written in C++23, built with CMake, targets Windows 10/11.

## Architecture

| Component | Files | Role |
|---|---|---|
| **DLL entry & registration** | `src/dllmain.cpp` | Standard COM entry points (`DllGetClassObject`, `DllRegisterServer`, etc.). Class objects come from WRL (`CoCreatableClass(ModuleFolder)` in `ModuleFolder.cpp`). Registers in `HKCU` — no admin required; a registration that fails partway removes what it wrote. |
| **Shell folder** | `src/ModuleFolder.{h,cpp}` | Core class implementing `IShellFolder2`, `IPersistFolder2`, `IDropTarget`. Handles enumeration, columns and their property keys, item icons, context menus, and drag-drop. |
| **View callback** | `src/FolderViewCallback.{h,cpp}` | `IShellFolderViewCB` passed to `SHCreateShellFolderView`; the view owns it, so it lives exactly as long as the view. While alive, it registers for DLL notifications and refreshes the view (debounced) when modules load or unload. |
| **Item enumeration** | `src/EnumIDList.{h,cpp}` | `IEnumIDList` implementation returned by `EnumObjects`. Enumerates a fixed list of items that clones share; `Next` hands out copies. |
| **Context Menu** | `src/ItemContextMenu.{h,cpp}` | `IContextMenu` for right-click operations (Open file location (default), Properties, Unload, Copy path). Unload asks for confirmation unless invoked with `CMIC_MASK_FLAG_NO_UI`. |
| **Custom PIDLs** | `src/Pidl.{h,cpp}` | Packed binary format (`'MODL'` signature) embedding module path, base address, and size. LE layout is `[cb][signature][version][baseAddress][size][path]`. Structure definition is in `Pidl.h`. |
| **Module inspection** | `src/ModuleHelpers.{h,cpp}` | Business logic: `GetLoadedModules()`, `FindLoadedModule()`, `GetImageInfo()` (PE header + version resources, cached process-wide and thread-safe), `LoadModules()`, `UnloadLibrary()`. |
| **DLL notifications** | `src/DllNotification.{h,cpp}`, `src/NtDll.h` | RAII wrapper over the undocumented `LdrRegisterDllNotification` (ntdll). Callbacks run under the loader lock, so they only re-arm a threadpool timer. `NtDll.h` contains the NT type definitions. |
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
- **RAII:** Use WIL wrappers (`wil::unique_hfile`, `wil::unique_hkey`, `wil::srwlock`, `wil::unique_cotaskmem_string`, ...). Use `Pidl::UniqueAbsolute` and `Pidl::UniqueChild` for owned PIDLs; `wil::unique_cotaskmem_ptr<ITEMIDLIST_ABSOLUTE>` drops the `__unaligned` qualifier and fails to compile under `/WX`.
- **PIDL types:** The DLL builds with `STRICT_TYPED_ITEMIDS`, so absolute, relative, and child PIDLs are distinct types. Use the matching `IL*` helpers (`ILCloneFull`, `ILCloneChild`, ...) rather than casts.
- **Paths:** Don't use `MAX_PATH` buffers; module and file paths can be longer. Use `wil::GetModuleFileNameW` (with `<wil/stl.h>` for `std::wstring`) and shell items (`SIGDN_FILESYSPATH`).
- **Threading:** `GetDetailsOf` may run on view background threads for `SHCOLSTATE_SLOW` columns, so anything it touches must be thread-safe.
- **Anonymous namespaces:** Internal-linkage helpers and constants go in anonymous namespaces, not `static`.
- **PIDL format:** Items are identified by custom PIDLs with a `0x4C444F4D` (`MODL`) signature. Always validate with `Pidl::IsOurPidl()` before accessing data; it also checks the version and that the path is NUL-terminated within `cb`. Layout: `[cb][signature][version][baseAddress][size][path]`. Bump `Pidl::kVersion` when the layout changes.
- **Logging:** Use `Log::Write(Log::Level::X, L"format", ...)`. Levels: `Critical`, `Error`, `Warn`, `Info`, `Trace`. Messages above `kMaxLogLevel` (Info by default) are dropped inline, but their arguments are still evaluated; wrap calls with expensive arguments (like `IidNames::ToString`) in `if constexpr (Log::IsEnabled(level))`. Arguments go through C varargs, so pass `c_str()`, not `std::wstring`.
- **String constants:** Use `constexpr wchar_t kName[]` with `k`-prefix naming for constants (`inline constexpr` in headers).

## CLSID & Registration

- **CLSID:** `{6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11}` — the `__declspec(uuid)` of `ModuleFolder` in `ModuleFolder.h`; `CLSID_ModuleFolder` is `__uuidof(ModuleFolder)`.
- **Namespace parent:** "My Computer" `{20D04FE0-3AEA-1069-A2D8-08002B30309D}`.
- Registration writes to `HKCU\Software\Classes\CLSID\{...}` and `HKCU\...\Explorer\MyComputer\NameSpace\{...}`.

## Adding a New Column

1. Add an entry to the `kColumns` table in `src/ModuleFolder.cpp`: title, column state (`kTextColumn`, or `kSlowTextColumn` if it does I/O), the standard `PROPERTYKEY` the column shows (or `nullptr` if none fits), a lambda returning the text for a PIDL, and optionally a comparator lambda (omit it to sort by the text with `StrCmpLogicalW`).
2. Everything else (`GetDetailsOf`, `GetDetailsEx`, `MapColumnToSCID`, `GetDefaultColumnState`, sorting in `CompareIDs`, the column count) is driven by the table. The view reads mapped columns through `GetDetailsEx` and unmapped ones through `GetDetailsOf`.
3. To show the property in the details pane, infotips, or tiles, add it to the matching list in `kPropertyLists`.

## Testing & Debugging

- **Tests:** `tests/ExplorerModulesTests.cpp` loads the DLL without registering it and drives it through its COM interfaces the way Explorer does (enumeration, parsing, columns, property keys, icons, context menu, drop, view refresh, registration). Run with `ctest --test-dir build -C Debug --output-on-failure`, or run `build\Debug\ExplorerModulesTests.exe` directly. They load and unload system DLLs in the test process only. The registration test redirects `HKEY_CURRENT_USER` to a scratch key with `RegOverridePredefKey` and patches out the DLL's `SHChangeNotify`, so neither the real registry nor Explorer sees it.
- For anything visual, test manually by registering the DLL and opening "This PC" in Explorer.
- Attach a debugger to `explorer.exe` or use **DebugView** to see `Log::Write` output (prefixed `[ExplorerModules]`).
- To iterate quickly: unregister → restart Explorer (so it releases the DLL) → rebuild → re-register.
