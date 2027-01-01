cmake_minimum_required(VERSION 3.25)
project(ExplorerModulesNamespace LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Link the C runtime statically, so the DLL loads into Explorer without a Visual C++ runtime installed. This has to
# be set before the first add_library().
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Control Flow Guard: indirect calls check that they go to the start of a function. Every object file linked into
# the DLL must be compiled with it, LIEF's included, so it is set for all targets, before any is added.
if (MSVC)
    add_compile_options(/guard:cf)
endif()

add_library(ExplorerModulesNamespace SHARED
    src/ExplorerModulesNamespace.def
    src/CodeCheck.cpp
    src/dllmain.cpp
    src/DllNotification.cpp
    src/EnumIDList.cpp
    src/FolderHelpers.cpp
    src/FolderViewCallback.cpp
    src/IidNames.cpp
    src/ImportCheck.cpp
    src/ItemContextMenu.cpp
    src/Loader.cpp
    src/Log.cpp
    src/ModuleContents.cpp
    src/ModuleContentsFolder.cpp
    src/ModuleFolder.cpp
    src/ModuleHelpers.cpp
    src/ModuleHistory.cpp
    src/ModuleIcon.cpp
    src/ModuleThumbnail.cpp
    src/OpenContextMenu.cpp
    src/Pidl.cpp
    src/Registrations.cpp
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

# LIEF reads modules, from their files or their memory, for the Exports, Imports, and Sections folders inside each
# module. Build only its PE support, which needs its COFF support, as a static library. SYSTEM keeps its headers'
# warnings out of our /W4 /WX build.
if (NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/external/lief/CMakeLists.txt)
    message(FATAL_ERROR "LIEF submodule is missing. Run: git submodule update --init")
endif()
set(LIEF_ELF OFF)
set(LIEF_MACHO OFF)
set(LIEF_DEX OFF)
set(LIEF_ART OFF)
set(LIEF_C_API OFF)
set(LIEF_EXAMPLES OFF)
set(LIEF_ENABLE_JSON OFF)
set(LIEF_LOGGING OFF)
set(LIEF_USE_CCACHE OFF)
set(LIEF_INSTALL OFF)
add_subdirectory(external/lief EXCLUDE_FROM_ALL SYSTEM)
target_link_libraries(ExplorerModulesNamespace PRIVATE LIEF::LIEF)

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
    # /guard:cf marks the DLL as using Control Flow Guard and lists its functions, which incremental linking can't
    # do. /CETCOMPAT marks it as working with CET shadow stacks, with which the processor checks that functions
    # return where they were called from. Both show in the DLL's Protections column.
    # /DEBUG also stops the linker from removing unused functions (/OPT:REF) and merging identical ones (/OPT:ICF),
    # so turn those back on for optimized builds.
    target_link_options(ExplorerModulesNamespace PRIVATE
        /DEBUG
        /guard:cf
        /CETCOMPAT
        /INCREMENTAL:NO
        $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
        $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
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
target_link_libraries(ExplorerModulesTests PRIVATE Shlwapi Ole32 Propsys Shell32 Version delayimp)
# For the tests of delay-loaded imports, which look at this program's own.
target_link_options(ExplorerModulesTests PRIVATE /DELAYLOAD:version.dll)
add_dependencies(ExplorerModulesTests ExplorerModulesNamespace)
add_test(NAME ExplorerModulesTests COMMAND ExplorerModulesTests $<TARGET_FILE:ExplorerModulesNamespace>)
