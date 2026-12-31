cmake_minimum_required(VERSION 3.22)
project(ExplorerModulesNamespace LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Link the C runtime statically, so the DLL loads into Explorer without a Visual C++ runtime installed. This has to
# be set before the first add_library().
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(ExplorerModulesNamespace SHARED
    src/ExplorerModulesNamespace.def
    src/dllmain.cpp
    src/DllNotification.cpp
    src/EnumIDList.cpp
    src/FolderViewCallback.cpp
    src/IidNames.cpp
    src/ItemContextMenu.cpp
    src/Loader.cpp
    src/Log.cpp
    src/ModuleFolder.cpp
    src/ModuleHelpers.cpp
    src/ModuleHistory.cpp
    src/ModuleIcon.cpp
    src/Pidl.cpp
    src/Signature.cpp
    resources/namespace.rc
)

target_include_directories(ExplorerModulesNamespace PRIVATE src)

# WIL is header-only. Its own CMakeLists needs CMake 3.29 and builds its tests, so only use its headers.
set(WIL_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/external/wil/include)
if (NOT EXISTS ${WIL_INCLUDE_DIR}/wil/resource.h)
    message(FATAL_ERROR "WIL submodule is missing. Run: git submodule update --init")
endif()
target_include_directories(ExplorerModulesNamespace SYSTEM PRIVATE ${WIL_INCLUDE_DIR})

target_compile_definitions(ExplorerModulesNamespace PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    # Distinct types for absolute, relative, and child PIDLs, so mixing them up doesn't compile.
    STRICT_TYPED_ITEMIDS
)

# All level 4 warnings, as errors. /sdl adds security checks; /Zi and /DEBUG write symbols in every configuration,
# for debugging Explorer.
if (MSVC)
    target_compile_options(ExplorerModulesNamespace PRIVATE
        /W4 /WX /sdl /Zi
    )
    target_link_options(ExplorerModulesNamespace PRIVATE
        /DEBUG
    )
endif()

target_link_libraries(ExplorerModulesNamespace PRIVATE
    Shlwapi
    Psapi
    Ole32
    Propsys
    Shell32
    RuntimeObject
    Version
    Wintrust
    Crypt32
)

# Loads the DLL without registering it; run with: ctest --test-dir build -C Debug
enable_testing()
add_executable(ExplorerModulesTests tests/ExplorerModulesTests.cpp)
target_include_directories(ExplorerModulesTests PRIVATE src)
target_include_directories(ExplorerModulesTests SYSTEM PRIVATE ${WIL_INCLUDE_DIR})
target_compile_definitions(ExplorerModulesTests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if (MSVC)
    target_compile_options(ExplorerModulesTests PRIVATE /W4 /WX /sdl)
endif()
target_link_libraries(ExplorerModulesTests PRIVATE Shlwapi Ole32 Propsys Shell32)
add_dependencies(ExplorerModulesTests ExplorerModulesNamespace)
add_test(NAME ExplorerModulesTests COMMAND ExplorerModulesTests $<TARGET_FILE:ExplorerModulesNamespace>)
