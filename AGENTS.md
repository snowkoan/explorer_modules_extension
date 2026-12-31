# Copilot Instructions — Explorer Modules Namespace Extension

## Project Overview

Windows Explorer namespace extension (COM in-proc server DLL) that adds a virtual "Explorer Modules" folder under "This PC". It lists all DLLs/EXEs loaded in the `explorer.exe` process and supports drag-and-drop loading and right-click unloading of modules. Written in C++20, built with CMake, targets Windows 10/11.

## Architecture

| Component | Files | Role |
|---|---|---|
| **DLL entry & registration** | `src/dllmain.cpp`, `src/ClassFactory.cpp` | Standard COM entry points (`DllGetClassObject`, `DllRegisterServer`, etc.). Registers in `HKCU` — no admin required. |
| **Shell folder** | `src/ModuleFolder.{h,cpp}` | Core class implementing `IShellFolder2`, `IPersistFolder2`, `IDropTarget`, `IShellFolderViewCB`. Handles enumeration, columns, context menus, and drag-drop. |
| **Item enumeration** | `src/EnumIDList.{h,cpp}` | `IEnumIDList` implementation returned by `EnumObjects`. Deep-clones PIDLs. |
| **Context Menu** | `src/ItemContextMenu.{h,cpp}` | Implementation of `IContextMenu` family for right-click operations (Explore, Properties, Unload, Copy Path). |
| **Custom PIDLs** | `src/Pidl.{h,cpp}` | Packed binary format (`'MODL'` signature) embedding module path, base address, and size. LE layout is `[cb][signature][version][baseAddress][size][path]`. Structure definition is in `Pidl.h`. |
| **Module inspection** | `src/ModuleHelpers.{h,cpp}` | Business logic: `GetLoadedModules()`, `FindLoadedModule()`, `GetImageInfo()` (PE header + version resources, cached process-wide and thread-safe), `LoadModulesIf()`, `UnloadLibrary()`. |
| **DLL notifications** | `src/DllNotification.{h,cpp}`, `src/NtDll.h` | Uses undocumented `LdrRegisterDllNotification` (ntdll) to auto-refresh the folder view when modules load/unload. `NtDll.h` contains the NT type definitions. |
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
- **Dependencies:** [WIL](https://github.com/microsoft/wil) as a git submodule in `external/wil` (header-only; only its `include` directory is used). Clone with `--recursive` or run `git submodule update --init`; `build.bat` does this automatically.
- **Runtime:** Static CRT (`/MT` / `/MTd`) — the DLL has no vcruntime dependency.
- **Output:** `build\<Config>\ExplorerModulesNamespace.dll`
- **Registration:** `regsvr32 .\build\Debug\ExplorerModulesNamespace.dll` (unregister with `/u`).

## Key Conventions

- **COM via WRL:** All COM classes use `Microsoft::WRL::RuntimeClass<ClassicCom, ...>` for ref-counting and `QueryInterface`. Never raw `AddRef`/`Release` implementations. When implementing a derived interface, list it with `ChainInterfaces<Derived, Base...>` so `QueryInterface` also answers for its bases (e.g. `IPersist`).
- **HRESULT everywhere:** Every COM method returns `HRESULT`. Log failures with `Log::Write` before returning.
- **RAII:** Prefer WIL wrappers in new code (`wil::unique_hfile`, `wil::srwlock`, `wil::unique_cotaskmem_string`, ...). Use `Pidl::UniqueAbsolute` for owned absolute PIDLs; `wil::unique_cotaskmem_ptr<ITEMIDLIST_ABSOLUTE>` drops the `__unaligned` qualifier and fails to compile under `/WX`. Older code still uses `ScopedKey` (`dllmain.cpp`) and `Pidl::Clone`/`Pidl::Free` pairs.
- **Threading:** `GetDetailsOf` may run on view background threads for `SHCOLSTATE_SLOW` columns, so anything it touches must be thread-safe.
- **Anonymous namespaces:** Internal-linkage helpers and constants go in anonymous namespaces, not `static`.
- **PIDL format:** Items are identified by custom PIDLs with a `0x4C444F4D` (`MODL`) signature. Always validate with `Pidl::IsOurPidl()` before accessing data; it also checks the version and that the path is NUL-terminated within `cb`. Layout: `[cb][signature][version][baseAddress][size][path]`. Bump `Pidl::kVersion` when the layout changes.
- **Logging:** Use `Log::Write(Log::Level::X, L"format", ...)`. Levels: `Critical`, `Error`, `Warn`, `Info`, `Trace`. Trace is compiled out by default.
- **String constants:** Use `constexpr wchar_t kName[]` with `k`-prefix naming for constants.

## CLSID & Registration

- **CLSID:** `{6B4E2E3B-3D6B-4D4E-9A1C-0F0C8D8E8F11}` — defined in `ModuleFolder.h`.
- **Namespace parent:** "My Computer" `{20D04FE0-3AEA-1069-A2D8-08002B30309D}`.
- Registration writes to `HKCU\Software\Classes\CLSID\{...}` and `HKCU\...\Explorer\MyComputer\NameSpace\{...}`.

## Adding a New Column

1. Add an entry to the `kColumns` table in `src/ModuleFolder.cpp`: title, column state (`kTextColumn`, or `kSlowTextColumn` if it does I/O), a lambda returning the text for a PIDL, and optionally a comparator lambda (omit it to sort by the text with `StrCmpLogicalW`).
2. Everything else (`GetDetailsOf`, `GetDefaultColumnState`, sorting in `CompareIDs`, the column count) is driven by the table.

## Testing & Debugging

- No automated test suite; test manually by registering the DLL and opening "This PC" in Explorer.
- Attach a debugger to `explorer.exe` or use **DebugView** to see `Log::Write` output (prefixed `[ExplorerModules]`).
- To iterate quickly: unregister → rebuild → re-register → restart Explorer or `SHChangeNotify`.
