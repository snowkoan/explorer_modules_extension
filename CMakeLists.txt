cmake_minimum_required(VERSION 3.22)
project(ExplorerModulesNamespace LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# This has to be set before the first call to add_library() (!)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(ExplorerModulesNamespace SHARED
    src/ExplorerModulesNamespace.def
    src/dllmain.cpp
    src/ClassFactory.cpp
    src/DllNotification.cpp
    src/ItemContextMenu.cpp
    src/IidNames.cpp
    src/Log.cpp
    src/ModuleFolder.cpp
    src/ModuleHelpers.cpp
    src/Pidl.cpp
    src/EnumIDList.cpp
    resources/namespace.rc
)

target_include_directories(ExplorerModulesNamespace PRIVATE src)

# WIL is header-only. Its own CMakeLists needs CMake 3.29 and builds its tests, so only use its headers.
set(WIL_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/external/wil/include)
if (NOT EXISTS ${WIL_INCLUDE_DIR}/wil/resource.h)
    message(FATAL_ERROR "WIL submodule is missing. Run: git submodule update --init")
endif()
target_include_directories(ExplorerModulesNamespace SYSTEM PRIVATE ${WIL_INCLUDE_DIR})

target_compile_features(ExplorerModulesNamespace PRIVATE cxx_std_20)

target_compile_definitions(ExplorerModulesNamespace PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

if (MSVC)
    target_compile_options(ExplorerModulesNamespace PRIVATE
        /W4 /WX /sdl /wd4324 /Zi
    )
    target_link_options(ExplorerModulesNamespace PRIVATE
        /DEBUG
    )
endif()

target_link_libraries(ExplorerModulesNamespace PRIVATE
    Shlwapi
    Psapi
    Ole32
    Shell32
    RuntimeObject
    Version
)
