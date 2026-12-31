# Explorer Modules Namespace Extension

![Windows](https://img.shields.io/badge/Platform-Windows-0078D6?logo=windows&logoColor=white)
![Language](https://img.shields.io/badge/Language-C++23-00599C?logo=c%2B%2B&logoColor=white)
![Build](https://img.shields.io/badge/Build-CMake-064F8C?logo=cmake&logoColor=white)
![License](https://img.shields.io/badge/License-MIT-green)

A folder in Windows Explorer that shows the modules (DLLs and EXEs) loaded into Explorer itself: when and why each one loaded, who loaded it, who signed it, and what keeps it loaded. You can also drag and drop a DLL onto the folder to load it into Explorer, or unload one.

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
| **Signed by** | Who signed the file, from its own signature or a Windows catalog. Group by this column to see third-party modules apart from Windows' own. |
| **References** | How many references keep it loaded, or **Pinned** if it can't be unloaded. |
| **Description** | What the file says it is, from its version information. |
| **Base Address** | Where it is in memory. |
| **Path** | Where the file is. |

You can add **Size**, **Company**, **Version**, and **Architecture** by right-clicking a column header.

The list keeps itself up to date as modules load and unload. Modules that unload don't disappear right away: they stay listed, dimmed, for half an hour, with the time they unloaded. A module that loads again gets a new row, so a DLL that keeps coming and going is easy to spot.

The history starts when Explorer first uses the folder, usually when you open it. For modules that loaded before that, **Loaded by** only knows the importing module, if any.

The folder shows the modules of whichever program displays it. That is usually Explorer, but an Open or Save dialog in another program shows that program's modules.

## 🖱️ What you can do

- **Load a DLL into Explorer**: drag it onto the folder, or copy it and paste it into the folder.
- **Copy module files**: drag rows to another folder, or press Ctrl+C.
- **Right-click a module** for **Open file location** (also what double-clicking does), **Copy**, **Copy path**, **Unload**, and **Properties**.
- **Unload a module**: **Unload** calls `FreeLibrary` until all of the module's references are released, including the ones that code in Explorer still relies on. **That can crash Explorer**, so it asks first, showing how many references each module has. Windows never unloads pinned modules, or the ones Explorer loaded at startup because it imports them (directly or through other modules), so Unload is disabled for those, and for this extension itself.

## 🚀 Getting started

### Prerequisites

- Windows 10 or 11
- [Visual Studio 2022](https://visualstudio.microsoft.com/) or newer, with the **Desktop development with C++** workload
- [CMake](https://cmake.org/) 3.22 or later

### Build

```powershell
git clone --recursive https://github.com/snowkoan/explorer_modules_extension.git
cd explorer_modules_extension
cmake -B build
cmake --build build --config RelWithDebInfo
```

The project uses [WIL](https://github.com/microsoft/wil) as a submodule. If you cloned without `--recursive`, run `git submodule update --init` first. Alternatively, `.\build.bat` fetches the submodule if needed and builds Debug; `.\build.bat release` builds Release. Adjust the paths below to match.

### Install

Registration is per user, so it doesn't need administrator rights:

```powershell
regsvr32 .\build\RelWithDebInfo\ExplorerModulesNamespace.dll
```

Then open File Explorer (`Win+E`), go to **This PC**, and open **Explorer Modules**, listed under "Devices and drives" or "Network locations".

### Uninstall

```powershell
regsvr32 /u .\build\RelWithDebInfo\ExplorerModulesNamespace.dll
```

Once Explorer has used the folder, the DLL stays loaded until Explorer restarts (see "How it works" below). To delete or rebuild the DLL, restart Explorer after unregistering it: in Task Manager, right-click **Windows Explorer** and choose **Restart**.

### Tests

```powershell
ctest --test-dir build -C RelWithDebInfo --output-on-failure
```

The tests load the DLL directly, without registering it, and use it the way Explorer does. They don't touch Explorer, and the registration test writes only to a scratch registry key, which it deletes.

## 🛠️ How it works

A namespace extension is a COM object that Explorer treats as a folder. Registering the DLL adds its class to **This PC**. When you open the folder, Explorer loads the DLL into its own process and asks the object for its items, and for their columns, icons, and context menus. It shows them in the same view it uses for ordinary folders. The items aren't files: each is an ID that the folder makes up for one load of a module, and Explorer hands it back whenever it asks about the item.

Most of what the folder shows comes from the Windows module loader:

- `EnumProcessModules` lists the loaded modules.
- The loader's own record of each module gives its load time, load reason, importer, and reference count. These records are undocumented, so the extension reads only fields whose layout has been stable since Windows 8. It reads them with `ReadProcessMemory`, so a module that unloads meanwhile can't crash it.
- `LdrRegisterDllNotification` reports each load and unload as it happens. The extension records which modules were on the stack for each load (**Loaded by**) and keeps each unloaded module (the dimmed rows), and it tells the view about both.
- `WinVerifyTrust` and the catalog APIs check signatures. They don't check whether certificates were revoked, so nothing goes to the network.

From the moment Explorer first uses the folder, the loader calls into the extension for every module that loads or unloads, so the extension keeps itself loaded until Explorer exits.

The code is C++23, with [WRL](https://learn.microsoft.com/cpp/cppcx/wrl/windows-runtime-library-template-library-wrl) for COM and [WIL](https://github.com/microsoft/wil) for resource handling and error reporting. [AGENTS.md](AGENTS.md) describes how the code is organized and its conventions.

## 🤝 Contributing

Contributions are welcome! Open an issue to report a problem or suggest a feature, or send a pull request.

## 📄 License

This project is licensed under the MIT License; see the [LICENSE](LICENSE) file.

## 📚 Further reading

- [The Complete Idiot's Guide to Writing Namespace Extensions - Part I](https://www.codeproject.com/articles/The-Complete-Idiot-s-Guide-to-Writing-Namespace-Ex)
