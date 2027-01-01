# Explorer Modules Namespace Extension

![Windows](https://img.shields.io/badge/Platform-Windows-0078D6?logo=windows&logoColor=white)
![Language](https://img.shields.io/badge/Language-C++23-00599C?logo=c%2B%2B&logoColor=white)
![Build](https://img.shields.io/badge/Build-CMake-064F8C?logo=cmake&logoColor=white)
![License](https://img.shields.io/badge/License-MIT-green)

A folder in Windows Explorer that shows the modules (DLLs and EXEs) loaded into Explorer itself: when and why each one loaded, who loaded it, what registered it there, who signed it, how well it is protected against exploits, whether anything hooked it, and what keeps it loaded. Open a module to see the functions it exports and imports, where calls to them really go, and the sections it is made of. You can also drag and drop a DLL onto the folder to load it into Explorer, or unload one.

I wanted to better understand how Explorer namespace extensions work, so I came up with this project. It was written almost exclusively by GitHub Copilot, using a mix of Codex 5.2 and Gemini 3.

<img width="2779" height="1079" alt="The Explorer Modules folder" src="https://github.com/user-attachments/assets/f4bb920e-d5b4-428d-a754-ee27ef61a9ff" />
<img width="1525" height="332" alt="The Explorer Modules folder under This PC" src="https://github.com/user-attachments/assets/85085d39-5931-402e-bb76-58c05a18ae4c" />

## 📋 What it shows

Explorer is a busy process. Besides its own code, it hosts the shell extensions of programs that add a context menu entry, an icon overlay, a preview, or a cloud storage folder. They all load into `explorer.exe` as DLLs, and they come and go as you browse. The **Explorer Modules** folder, under **This PC**, lists them, one row per module:

| Column | What it tells you |
|---|---|
| **Name** | The module's file name. |
| **Loaded** | When it loaded. Sort by it, newest first, to see what the last thing you did brought in. |
| **Unloaded** | When it unloaded, for modules that are gone (see below). |
| **Load reason** | How it loaded: because another module imports it (static import, delay load, forwarded export), or because code asked for it (`LoadLibrary`). |
| **Loaded by** | Who caused it: the module that imports it, or the modules that were running when it loaded, nearest first, such as `Windows.Storage.dll ← SHELL32.dll ← explorer.exe`. |
| **Registered as** | Why Explorer loads it, according to the registry: the kinds of shell extension it provides, such as **Context menu**, **Icon overlay**, **Thumbnail**, or **Namespace** (a folder like this one); **AppInit DLL** if Windows loads it into every program; or **COM server** if it implements COM classes that no extension point names. |
| **Signed by** | Who signed the file, from its own signature or a Windows catalog. Group by this column to see third-party modules apart from Windows' own. |
| **Protections** | Which exploit mitigations the module opted into: **ASLR** (it can load at a random address; "low entropy" if only in the first 4 GB), **CFG** (Control Flow Guard checks where indirect calls go), and **CET** (it works with the processor's shadow stack, which checks where returns go). DEP isn't listed, because 64-bit programs always use it. |
| **Hooks** | What was changed in the module since it loaded, to send calls elsewhere: redirected imports and exports, patched exports, and other changes to its code (see "Spotting hooks" below). Empty if nothing was. Sorting by it lists the most hooked modules first: by how many of their functions were hooked, then by other changes. |
| **References** | How many references keep it loaded, or **Pinned** if it can't be unloaded. |
| **Description** | What the file says it is, from its version information. |
| **Base Address** | Where it is in memory. |
| **Path** | Where the file is. |

You can add **Size**, **Company**, **Version**, **Architecture**, and **COM classes** (the names of the COM classes the module implements) by right-clicking a column header.

The folder, and the folders inside modules, open in the **Details** view, since the columns are what they are about. If you choose another view for a folder, Explorer remembers it for that folder.

In the **Large icons** and **Extra large icons** views, each module's thumbnail is a map of it in memory: its sections are bands, from its start down, colored by what they hold (code blue, writable data amber, read-only data green, headers gray), and changed code is marked red. Bigger sections get taller bands, but even the smallest gets a few pixels.

The list keeps itself up to date as modules load and unload. Modules that unload don't disappear right away: they stay listed, dimmed, for half an hour, with the time they unloaded. A module that loads again gets a new row, so a DLL that keeps coming and going is easy to spot.

The history starts when Explorer first uses the folder, usually when you open it. For modules that loaded before that, **Loaded by** only knows the importing module, if any.

The folder shows the modules of whichever program displays it. That is usually Explorer, but an Open or Save dialog in another program shows that program's modules.

### Inside a module

Each module is a folder too. Double-click it, or expand it in the navigation pane, to find three lists:

- **Exports**: the functions (and data) the module offers to other modules, with each one's **Ordinal**, the number it can also be imported by, and its **Address** in memory. Some exports are only forwarded to a function of another module, shown in **Forwarded to**; the loader hands out that function instead. Double-click a forwarded export to go to that function.
- **Imports**: the functions the module uses from other modules, one row per function, sorted by the module it imports it **From**, so each module's imports are together. **Address** is where calls to the function actually go, and **Goes to** is the module that address is in. That isn't always the module it imports from: Windows forwards many functions to other modules, such as kernel32's `HeapAlloc` to ntdll. **Delay-loaded** imports are looked up the first time they are called rather than when the module loads. Double-click an import to go to the function it calls: the folder opens that module's exports with the function selected. From there, you can open that module's imports in turn, to follow how modules depend on each other.
- **Sections**: the parts the module is made of, such as `.text` for its code and `.data` for its variables, with each one's **Address**, **Size**, and **Access**: whether the module's code may read, write, or execute it. For a loaded module, **Changed** shows how many places in a section's code, and how many bytes, differ from the file.

The addresses are where the module is loaded, or was, for modules that unloaded. You can add each item's **RVA**, its address relative to the start of the module, as a column; for imports, **Slot RVA** is where the module keeps the function's address.

Rest the pointer on a list, export, import, or section for a sentence about what its columns mean for it: that a forwarded export has no code of its own, where a hooked function's calls go instead, or what a section usually holds.

#### Spotting hooks

For a module that is loaded, the lists are read from its memory rather than its file, so they show what changed after it loaded. Security products, debugging tools, and Windows' own compatibility fixes often change what a module does, in one of two ways: they rewrite the tables its calls go through, or they overwrite the start of a function with a jump to their own code (an "inline hook"). The **Status** column of Exports and Imports shows what the extension found:

| Status | Meaning |
|---|---|
| (empty) | It goes where it should. Also empty for modules that unloaded, whose files say nothing about where calls go. |
| **Redirected** | It goes somewhere other than the function it names: something rewrote its table entry. |
| **Patched** | An export whose code starts differently than in the file, usually with a jump to hooking code. |
| **Not resolved yet** | A delay-loaded import that hasn't been called yet. Until then, it goes to code in the module itself that looks the function up. |
| **Module not loaded** | The module it imports from isn't loaded, so there is nothing to compare with. This is usually a delay-loaded import whose module failed to load. |

Sorting by **Status** puts these first, the most serious first: patched, then redirected, then the rest.

For redirected and patched exports, **Hooked to** shows the module that calls end up in instead, or the address if that memory belongs to no module, which is where hooking code often lives. For imports, **Goes to** shows where calls go whether or not they were redirected. Double-click a hooked function to go to where its calls go: to the function there, or to the module if the function isn't one of its exports.

To find rewritten code, the extension compares the module's code in memory with its file. It only needs to look at the pages that something wrote to: Windows shares a module's unchanged pages with its file, and the first write to a page gives the process a private copy, which `QueryWorkingSetEx` tells apart. The places that the loader itself fills in, such as the addresses it adjusts when a module doesn't load at its preferred address, are skipped. A change at the start of an export makes it **Patched**; the module's **Hooks** column counts the rest as other code changes, and its sections' **Changed** column shows where they are. Breakpoints set by a debugger, and hotpatches that Windows Update applies without a restart, count as changes too.

The lists show the module as it was when you opened them; press F5 to read it again. Likewise, the **Hooks** and **Registered as** columns are read again when you press F5 in the module list.

## 🖱️ What you can do

- **Load a DLL into Explorer**: drag it onto the folder, or copy it and paste it into the folder.
- **Copy module files**: drag rows to another folder, or press Ctrl+C.
- **Right-click a module** for **Open** (also what double-clicking does), **Open file location**, **Copy**, **Copy path**, **Unload**, and **Properties**.
- **Unload a module**: **Unload** calls `FreeLibrary` until all of the module's references are released, including the ones that code in Explorer still relies on. **That can crash Explorer**, so it asks first, showing how many references each module has. Windows never unloads pinned modules, or the ones Explorer loaded at startup because it imports them (directly or through other modules), so Unload is disabled for those, and for this extension itself.

## 🚀 Getting started

### Prerequisites

- Windows 10 or 11
- [Visual Studio 2022](https://visualstudio.microsoft.com/) or newer, with the **Desktop development with C++** workload
- [CMake](https://cmake.org/) 3.25 or later

### Build

```powershell
git clone --recursive https://github.com/snowkoan/explorer_modules_extension.git
cd explorer_modules_extension
cmake -B build
cmake --build build --config Release
```

The project uses [WIL](https://github.com/microsoft/wil) and [LIEF](https://github.com/lief-project/LIEF) as submodules. If you cloned without `--recursive`, run `git submodule update --init` first. Alternatively, `.\build.bat release` fetches the submodules if needed and does both CMake steps. The first build takes a few minutes, mostly for LIEF, which builds along with the project.

Release builds are optimized and also write symbols (`.pdb`), for debugging inside Explorer. For a Debug build, use `--config Debug` (or just `.\build.bat`) and `Debug` in the paths below.

### Install

Registration is per user, so it doesn't need administrator rights:

```powershell
regsvr32 .\build\Release\ExplorerModulesNamespace.dll
```

Then open File Explorer (`Win+E`), go to **This PC**, and open **Explorer Modules**, listed under "Devices and drives" or "Network locations".

### Uninstall

```powershell
regsvr32 /u .\build\Release\ExplorerModulesNamespace.dll
```

Once Explorer has used the folder, the DLL stays loaded until Explorer restarts (see "How it works" below). To delete or rebuild the DLL, restart Explorer after unregistering it: in Task Manager, right-click **Windows Explorer** and choose **Restart**.

### Tests

```powershell
ctest --test-dir build -C Release --output-on-failure
```

The tests load the DLL directly, without registering it, and use it the way Explorer does. They don't touch Explorer. The tests that involve the registry have the DLL use scratch registry keys instead of the real ones, and delete them afterwards. To run a single test, pass its name to the test program:

```powershell
.\build\Release\ExplorerModulesTests.exe .\build\Release\ExplorerModulesNamespace.dll Thumbnails
```

## 🛠️ How it works

A namespace extension is a COM object that Explorer treats as a folder. Registering the DLL adds its class to **This PC**. When you open the folder, Explorer loads the DLL into its own process and asks the object for its items, and for their columns, icons, and context menus. It shows them in the same view it uses for ordinary folders. The items aren't files: each is an ID that the folder makes up for one load of a module, and Explorer hands it back whenever it asks about the item.

Most of what the folder shows comes from the Windows module loader:

- `EnumProcessModules` lists the loaded modules.
- The loader's own record of each module gives its load time, load reason, importer, and reference count. These records are undocumented, so the extension reads only fields whose layout has been stable since Windows 8. It reads them with `ReadProcessMemory`, so a module that unloads meanwhile can't crash it.
- `LdrRegisterDllNotification` reports each load and unload as it happens. The extension records which modules were on the stack for each load (**Loaded by**) and keeps each unloaded module (the dimmed rows), and it tells the view about both.
- `WinVerifyTrust` and the catalog APIs check signatures. They don't check whether certificates were revoked, so nothing goes to the network.
- The registry says which modules implement which COM classes, and which of those classes Explorer uses where: as context menu handlers of a file type, as icon overlays, as folders in its namespace, and so on. The extension reads all of that at once, in the background, when the list is first shown, and again when you press F5.

From the moment Explorer first uses the folder, the loader calls into the extension for every module that loads or unloads, so the extension keeps itself loaded until Explorer exits.

When you open a module, Explorer asks the folder for the module's own folder, and the extension creates one that reads the module. Modules are Portable Executable (PE) files, a format with a long tail of variations, so rather than parse it itself, the extension uses [LIEF](https://lief.re), a library for reading executable files. For a module that is loaded, the extension copies its memory with `ReadProcessMemory`, again so that a module unloading meanwhile can't crash it, and LIEF reads the copy, which holds the addresses the loader filled in. For a module that unloaded, LIEF reads its file.

To check an import, the extension asks `GetProcAddress` for the function it names, from the module it names. `GetProcAddress` follows forwarded functions and API sets (names such as `api-ms-win-core-synch-l1-2-0.dll`, which the loader maps to the module that implements them) the way the loader does, so it finds the same address unless something changed the import's table entry since. An export is redirected if its table entry points outside its module. Going to a forwarded export follows the forwarders itself, through the export lists it reads, and only through modules that are already loaded, because `GetProcAddress` could load the module a forwarder names.

A module's **Protections** are flags in its headers, which the compiler and linker set. The extension itself is built with all three.

The code is C++23, with [WRL](https://learn.microsoft.com/cpp/cppcx/wrl/windows-runtime-library-template-library-wrl) for COM, [WIL](https://github.com/microsoft/wil) for resource handling and error reporting, and LIEF for reading modules. [AGENTS.md](AGENTS.md) describes how the code is organized and its conventions.

## 🤝 Contributing

Contributions are welcome! Open an issue to report a problem or suggest a feature, or send a pull request.

## 📄 License

This project is licensed under the MIT License; see the [LICENSE](LICENSE) file.

## 📚 Further reading

- [The Complete Idiot's Guide to Writing Namespace Extensions - Part I](https://www.codeproject.com/articles/The-Complete-Idiot-s-Guide-to-Writing-Namespace-Ex)
