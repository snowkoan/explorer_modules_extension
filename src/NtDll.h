#pragma once

#include <windows.h>
#include <winternl.h>
#include <cstddef>

// Definitions for ntdll's loader functions, which the Windows SDK doesn't declare.

// DLL load and unload notifications (LdrRegisterDllNotification). Microsoft documents these, but ships no header or
// import library for them.
typedef struct _LDR_DLL_LOADED_NOTIFICATION_DATA {
    ULONG Flags;
    PCUNICODE_STRING FullDllName;
    PCUNICODE_STRING BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
} LDR_DLL_LOADED_NOTIFICATION_DATA, *PLDR_DLL_LOADED_NOTIFICATION_DATA;

typedef struct _LDR_DLL_UNLOADED_NOTIFICATION_DATA {
    ULONG Flags;
    PCUNICODE_STRING FullDllName;
    PCUNICODE_STRING BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
} LDR_DLL_UNLOADED_NOTIFICATION_DATA, *PLDR_DLL_UNLOADED_NOTIFICATION_DATA;

typedef union _LDR_DLL_NOTIFICATION_DATA {
    LDR_DLL_LOADED_NOTIFICATION_DATA Loaded;
    LDR_DLL_UNLOADED_NOTIFICATION_DATA Unloaded;
} LDR_DLL_NOTIFICATION_DATA, *PCLDR_DLL_NOTIFICATION_DATA;

typedef VOID (CALLBACK *PLDR_DLL_NOTIFICATION_FUNCTION)(
    _In_     ULONG                       NotificationReason,
    _In_     PCLDR_DLL_NOTIFICATION_DATA NotificationData,
    _In_opt_ PVOID                       Context
);

// Reason codes
#ifndef LDR_DLL_NOTIFICATION_REASON_LOADED
#define LDR_DLL_NOTIFICATION_REASON_LOADED 1
#endif

#ifndef LDR_DLL_NOTIFICATION_REASON_UNLOADED
#define LDR_DLL_NOTIFICATION_REASON_UNLOADED 2
#endif

typedef NTSTATUS (NTAPI *LdrRegisterDllNotification_t)(
    _In_     ULONG                          Flags,
    _In_     PLDR_DLL_NOTIFICATION_FUNCTION NotificationFunction,
    _In_opt_ PVOID                          Context,
    _Out_    PVOID                          *Cookie
);

typedef NTSTATUS (NTAPI *LdrUnregisterDllNotification_t)(
    _In_     PVOID Cookie
);

// The loader's own records of loaded modules. These are undocumented: winternl.h declares only a few of their fields.
// Only the start of each structure is declared, up to the last field this extension reads; that part has been
// stable since Windows 8, and the static_asserts below pin its offsets. Read them only through Loader.h.

// The start of a module's node in the loader's dependency graph (LDR_DDAG_NODE).
typedef struct _LDR_DDAG_NODE_START {
    LIST_ENTRY Modules;
    PVOID ServiceTagList;
    // References that FreeLibrary releases; ULONG_MAX once the module is pinned. Modules that load together because
    // they import each other share one node, and so one count.
    ULONG LoadCount;
} LDR_DDAG_NODE_START;

typedef struct _LDR_BALANCED_NODE {
    PVOID Children[2];
    ULONG_PTR ParentValue;
} LDR_BALANCED_NODE;

// The start of the loader's record of a loaded module (LDR_DATA_TABLE_ENTRY).
typedef struct _LDR_MODULE_ENTRY {
    LIST_ENTRY InLoadOrderLinks;
    LIST_ENTRY InMemoryOrderLinks;
    LIST_ENTRY InInitializationOrderLinks;
    PVOID DllBase;
    PVOID EntryPoint;
    ULONG SizeOfImage;
    UNICODE_STRING FullDllName;
    UNICODE_STRING BaseDllName;
    ULONG Flags;
    USHORT ObsoleteLoadCount;
    USHORT TlsIndex;
    LIST_ENTRY HashLinks;
    ULONG TimeDateStamp;
    PVOID EntryPointActivationContext;
    PVOID Lock;
    LDR_DDAG_NODE_START* DdagNode;
    LIST_ENTRY NodeModuleLink;
    PVOID LoadContext;
    // The module whose imports caused this one to load; null for LoadLibrary.
    PVOID ParentDllBase;
    PVOID SwitchBackContext;
    LDR_BALANCED_NODE BaseAddressIndexNode;
    LDR_BALANCED_NODE MappingInfoIndexNode;
    ULONG_PTR OriginalBase;
    // System time (UTC) of the load, with the resolution of the system clock.
    LARGE_INTEGER LoadTime;
    ULONG BaseNameHashValue;
    // LDR_DLL_LOAD_REASON: Loader::LoadReason.
    LONG LoadReason;
} LDR_MODULE_ENTRY;

// Flags: the process imported the module at startup, directly or through its imports. FreeLibrary doesn't
// unload these.
#define LDR_ENTRY_PROCESS_STATIC_IMPORT 0x00000020

#ifdef _WIN64
static_assert(offsetof(LDR_MODULE_ENTRY, Flags) == 0x68);
static_assert(offsetof(LDR_MODULE_ENTRY, DdagNode) == 0x98);
static_assert(offsetof(LDR_MODULE_ENTRY, ParentDllBase) == 0xb8);
static_assert(offsetof(LDR_MODULE_ENTRY, LoadTime) == 0x100);
static_assert(offsetof(LDR_MODULE_ENTRY, LoadReason) == 0x10c);
static_assert(offsetof(LDR_DDAG_NODE_START, LoadCount) == 0x18);
#endif

// Finds the module that contains Address. The entry isn't referenced: it is freed if the module unloads.
typedef NTSTATUS (NTAPI *LdrFindEntryForAddress_t)(
    _In_  PVOID              Address,
    _Out_ LDR_MODULE_ENTRY** Entry
);
