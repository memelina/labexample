#pragma once



typedef enum _EXE_FORMAT
{
    ExecutableFormatELF,
    ExecutableFormatPE,
    ExecutableFormatUnknown
} EXE_FORMAT;

typedef PVOID EXE_LOADER_CONTEXT;

STATUS
ExecutableLoaderPreinit(
    EXE_LOADER_CONTEXT *Context
    );

STATUS
ExecutableLoaderInit(
    EXE_LOADER_CONTEXT Context,
    PVOID Image,
    DWORD ImageSize
    );

STATUS
ExectuableLoaderInitFromPEHeader(
    EXE_LOADER_CONTEXT *Context,
    PPE_NT_HEADER_INFO HeaderInfo
    );

STATUS
ExectuableLoaderInitFromElfHeader(
    EXE_LOADER_CONTEXT *Context,
    PVOID PhysicalImageBase,
    PVOID VirtualImageBase,
    DWORD ImageSize,
    PVOID HeaderInfo
    );

STATUS
ExecutableLoaderGetFormat(
    EXE_LOADER_CONTEXT Context,
    EXE_FORMAT *Format
    );
STATUS
ExecutableLoaderGetPhysicalImageBase(
    EXE_LOADER_CONTEXT Context,
    PVOID *ImageBase
    );

STATUS
ExecutableLoaderGetVirtualImageBase(
    EXE_LOADER_CONTEXT Context,
    PVOID *ImageBase
    );

STATUS
ExecutableLoaderGetImageSize(
    EXE_LOADER_CONTEXT Context,
    DWORD *Size 
    );

STATUS
ExecutableLoaderGetEntryPoint(
    EXE_LOADER_CONTEXT Context,
    PVOID *EntryPoint
    );
STATUS
ExecutableLoaderMemoryMap(
    EXE_LOADER_CONTEXT Context,
    PPAGING_LOCK_DATA PagingData
    );

STATUS
ExecutableLoaderUninit(
    EXE_LOADER_CONTEXT *Context
    );
