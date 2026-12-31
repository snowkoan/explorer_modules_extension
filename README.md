# Explorer Modules Namespace Extension

I wanted to better understand how Explorer namespace extensions work so I came up with this project.

A Windows Explorer Namespace Extension that allows you to inspect and interact with the modules (DLLs) currently loaded within the Explorer process.
Written almost exclusively by Github Co-pilot using a mix of Codex 5.2 and Gemini 3.

![Windows](https://img.shields.io/badge/Platform-Windows-0078D6?logo=windows&logoColor=white)
![Language](https://img.shields.io/badge/Language-C++23-00599C?logo=c%2B%2B&logoColor=white)
![Build](https://img.shields.io/badge/Build-CMake-064F8C?logo=cmake&logoColor=white)
![License](https://img.shields.io/badge/License-MIT-green)

## 📋 Overview

This project implements a virtual folder that integrates directly into Windows Explorer under "This PC". It serves two primary purposes:

1.  **Visualization**: Lists all modules (EXEs and DLLs) loaded in the process that shows the folder, with details like base address and memory size. That is normally `explorer.exe`; a file dialog in another program shows that program's modules instead.
2.  **Interaction**: Allows you to dynamically load new modules into the Explorer process simply by dragging and dropping them into the folder. You can also unload modules via the right-click menu, though there is a reasonable chance that you will crash or hang Explorer by doing this.

<img width="2779" height="1079" alt="image" src="https://github.com/user-attachments/assets/f4bb920e-d5b4-428d-a754-ee27ef61a9ff" />
<img width="1525" height="332" alt="image" src="https://github.com/user-attachments/assets/85085d39-5931-402e-bb76-58c05a18ae4c" />

## ✨ Features

-   **Process Inspection**: View a real-time list of all loaded modules in the shell process. The view refreshes itself when modules load or unload.
-   **Detailed Columns**: Displays **Name**, **Base Address**, **Size**, **Path**, **Company**, **Version**, **Architecture**, and **Description** for each module. Company, version, and description also show in the details pane and infotips.
-   **Dynamic Injection**: Drag & drop or copy & paste any DLL file into the folder to call `LoadLibrary` on it immediately.
-   **Context Menu**: **Open file location** (the default, also on double-click), **Properties**, **Unload**, and **Copy path**. Unload asks for confirmation first, because it calls `FreeLibrary` repeatedly to try to unload the module, even if Explorer is still using it. Windows keeps pinned modules loaded, so those won't unload.
-   **User-Level Registration**: Registers in `HKCU`, so **no administrator privileges** are required to install or use it.

## 🚀 Getting Started

### Prerequisites

-   Windows 10/11
-   [Visual Studio 2022](https://visualstudio.microsoft.com/) (or newer) with C++ Desktop Development workload.
-   [CMake](https://cmake.org/) (3.22 or later)

### Installation

1.  **Clone the repository:**
    ```powershell
    git clone --recursive https://github.com/snowkoan/explorer_modules_extension.git
    cd explorer_modules_extension
    ```
    *[WIL](https://github.com/microsoft/wil) is a submodule. If you cloned without `--recursive`, run `git submodule update --init`.*

2.  **Build the project:**
    ```powershell
    cmake -B build
    cmake --build build --config RelWithDebInfo
    ```

3.  **Register the extension:**
    Open a terminal (no admin required) and run:
    ```powershell
    regsvr32 .\build\RelWithDebInfo\ExplorerModulesNamespace.dll
    ```
    *Note: Adjust the path if you built a different configuration (e.g., Debug).*

### Usage

1.  Open **File Explorer** (`Win+E`).
2.  Navigate to **This PC**.
3.  You will see a new folder named **Explorer Modules** in the "Devices and drives" or "Network locations" section.
4.  Open it to see the list of loaded modules.
5.  **To load a new DLL**: Drag a DLL file from another folder and drop it into the **Explorer Modules** window.
6.  **To unload a DLL**: Right-click it and choose **Unload**. This can crash Explorer.

### Tests

The tests load the DLL directly, without registering it, so they don't touch Explorer:

```powershell
ctest --test-dir build -C RelWithDebInfo --output-on-failure
```

### Uninstallation

To remove the extension, simply unregister the DLL:

```powershell
regsvr32 /u .\build\RelWithDebInfo\ExplorerModulesNamespace.dll
```

## 🛠️ Technical Details

This project is a great example of modern C++ COM programming for Windows Shell Extensions.

-   **Language**: C++23 standard.
-   **Frameworks**: Uses [WRL (Windows Runtime Library)](https://learn.microsoft.com/cpp/cppcx/wrl/windows-runtime-library-template-library-wrl) for lightweight COM implementation and [WIL](https://github.com/microsoft/wil) for resource handling and error reporting.
-   **APIs**:
    -   `IShellFolder2` / `SHCreateShellFolderView`: For the folder, its columns, and its view.
    -   `EnumProcessModules`: To enumerate loaded libraries.
    -   `LdrRegisterDllNotification` (undocumented): To refresh the view when modules load or unload.
    -   `IDropTarget`: To handle file drops for module loading.

## 🤝 Contributing

Contributions are welcome! Open an issue to report a problem or suggest a feature, or send a pull request.

## 📄 License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.

## Further Reading

[The Complete Idiot's Guide to Writing Namespace Extensions - Part I
](https://www.codeproject.com/articles/The-Complete-Idiot-s-Guide-to-Writing-Namespace-Ex)

