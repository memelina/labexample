#include "HAL9000.h"
#include "syscall.h"
#include "gdtmu.h"
#include "syscall_defs.h"
#include "syscall_func.h"
#include "syscall_no.h"
#include "thread.h"
#include "thread_internal.h"
#include "mmu.h"
#include "vmm.h"
#include "process_internal.h"
#include "dmp_cpu.h"
#include "thread.h"
#include "cal_annotate.h"
#include "cal_assembly.h"
#include "cal_seh.h"
#include "io.h"
#include "iomu.h"

extern void MS_ABI SyscallEntry();

#define SYSCALL_IF_VERSION_KM       SYSCALL_IMPLEMENTED_IF_VERSION

void
MS_ABI
SyscallHandler(
    INOUT   COMPLETE_PROCESSOR_STATE    *CompleteProcessorState
    )
{
    SYSCALL_ID sysCallId;
    PQWORD pSyscallParameters;
    PQWORD pParameters;
    STATUS status;
    REGISTER_AREA* usermodeProcessorState;

    ASSERT(CompleteProcessorState != NULL);
    ASSERT(CpuIntrGetState() == INTR_OFF);
    CpuIntrSetState(INTR_ON);

    LOG_TRACE_USERMODE("The syscall handler has been called!\n");

    status = STATUS_SUCCESS;
    pSyscallParameters = NULL;
    pParameters = NULL;
    usermodeProcessorState = &CompleteProcessorState->RegisterArea;

    __try
    {
        if (LogIsComponentTraced(LogComponentUserMode))
        {
            DumpProcessorState(CompleteProcessorState);
        }
        pParameters = (PQWORD)usermodeProcessorState->RegisterValues[RegisterRbp];
        status = MmuIsBufferValid(pParameters, SHADOW_STACK_SIZE, PAGE_RIGHTS_READ, GetCurrentProcess());
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("MmuIsBufferValid", status);
            __leave;
        }

        sysCallId = usermodeProcessorState->RegisterValues[RegisterR8];

        LOG_TRACE_USERMODE("System call ID is %u\n", sysCallId);
        pSyscallParameters = (PQWORD)usermodeProcessorState->RegisterValues[RegisterRbp] + 1;
        switch (sysCallId)
        {
        case SyscallIdIdentifyVersion:
            status = SyscallValidateInterface((SYSCALL_IF_VERSION)*pSyscallParameters);
            break;
          case SyscallIdProcessExit:
            status = SyscallProcessExit((STATUS)*pSyscallParameters);
            break;
        case SyscallIdThreadExit:
            status = SyscallThreadExit((STATUS)*pSyscallParameters);
            break;
        case SyscallIdFileWrite:
            status = SyscallFileWrite(
                (UM_HANDLE)pSyscallParameters[0],
                (PVOID)pSyscallParameters[1],
                (QWORD)pSyscallParameters[2],
                (QWORD*)pSyscallParameters[3]
            );
            break;
        case SyscallIdGetNumberOfThreadsInInterval:
            status = SyscallGetNumberOfThreadsInInterval(
                (QWORD)pSyscallParameters[0],
                (QWORD)pSyscallParameters[1],
                (QWORD*)pSyscallParameters[2]
            );
            break;
        case SyscallIdVirtualAlloc:
            status = SyscallVirtualAlloc(
                (PVOID)pSyscallParameters[0],
                (QWORD)pSyscallParameters[1],
                (VMM_ALLOC_TYPE)pSyscallParameters[2],
                (PAGE_RIGHTS)pSyscallParameters[3],
                (UM_HANDLE)pSyscallParameters[4],
                0,
                (PVOID*)pSyscallParameters[5]
            );
            break;
        case SyscallIdSwapOut:
            status = SyscallSwapOut((PVOID)pSyscallParameters[0]);
            break;
        // STUDENT TODO: implement the rest of the syscalls 
        default:
            LOG_ERROR("Unimplemented syscall called from User-space!\n");
            status = STATUS_UNSUPPORTED;
            break;
        }

    }
    __finally
    {
        LOG_TRACE_USERMODE("Will set UM RAX to 0x%x\n", status);

        usermodeProcessorState->RegisterValues[RegisterRax] = status;

        CpuIntrSetState(INTR_OFF);
    }
}

void
SyscallPreinitSystem(
    void
    )
{

}

STATUS
SyscallInitSystem(
    void
    )
{
    return STATUS_SUCCESS;
}

STATUS
SyscallUninitSystem(
    void
    )
{
    return STATUS_SUCCESS;
}

void
SyscallCpuInit(
    void
    )
{
    IA32_STAR_MSR_DATA starMsr;
    WORD kmCsSelector;
    WORD umCsSelector;

    memzero(&starMsr, sizeof(IA32_STAR_MSR_DATA));

    kmCsSelector = GdtMuGetCS64Supervisor();
    ASSERT(kmCsSelector + 0x8 == GdtMuGetDS64Supervisor());

    umCsSelector = GdtMuGetCS32Usermode();
    ASSERT(umCsSelector + 0x8 == GdtMuGetDS32Usermode());
    ASSERT(umCsSelector + 0x10 == GdtMuGetCS64Usermode());
    AsmWriteMsr(IA32_LSTAR, (QWORD) SyscallEntry);

    LOG_TRACE_USERMODE("Successfully set LSTAR to 0x%X\n", (QWORD) SyscallEntry);
    AsmWriteMsr(IA32_FMASK, RFLAGS_INTERRUPT_FLAG_BIT);

    LOG_TRACE_USERMODE("Successfully set FMASK to 0x%X\n", RFLAGS_INTERRUPT_FLAG_BIT);
    starMsr.SyscallCsDs = kmCsSelector;
    starMsr.SysretCsDs = umCsSelector;

    AsmWriteMsr(IA32_STAR, starMsr.Raw);

    LOG_TRACE_USERMODE("Successfully set STAR to 0x%X\n", starMsr.Raw);
}

STATUS
SyscallValidateInterface(
    IN  SYSCALL_IF_VERSION          InterfaceVersion
)
{
    LOG_TRACE_USERMODE("Will check interface version 0x%x from UM against 0x%x from KM\n",
        InterfaceVersion, SYSCALL_IF_VERSION_KM);

    if (InterfaceVersion != SYSCALL_IF_VERSION_KM)
    {
        LOG_ERROR("Usermode interface 0x%x incompatible with KM!\n", InterfaceVersion);
        return STATUS_INCOMPATIBLE_INTERFACE;
    }

    return STATUS_SUCCESS;
}

STATUS
SyscallProcessExit(
    IN      STATUS                  ExitStatus
)
{
    PPROCESS Process;
    Process = GetCurrentProcess();
    Process->TerminationStatus = ExitStatus;
    ProcessTerminate(Process);
    return STATUS_SUCCESS;
}

STATUS
SyscallThreadExit(
    IN  STATUS                      ExitStatus
)
{
    ThreadExit(ExitStatus);
    return STATUS_SUCCESS;
}

STATUS
SyscallFileWrite(
    IN  UM_HANDLE                   FileHandle,
    IN_READS_BYTES(BytesToWrite)
    PVOID                       Buffer,
    IN  QWORD                       BytesToWrite,
    OUT QWORD* BytesWritten
)
{
    STATUS status;

    if (BytesWritten == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    status = MmuIsBufferValid(Buffer, BytesToWrite, PAGE_RIGHTS_READ, GetCurrentProcess());
    if (!SUCCEEDED(status)) {
        LOG_FUNC_ERROR("MmuIsBufferValid", status);
        *BytesWritten = 0;
        return status;
    }

    if (FileHandle == UM_FILE_HANDLE_STDOUT) {
        *BytesWritten = BytesToWrite;
        LOG("[%s]:[%s]\n", ProcessGetName(NULL), Buffer);
        return STATUS_SUCCESS;
    }

    *BytesWritten = BytesToWrite;
    return STATUS_SUCCESS;
}

STATUS
SyscallGetNumberOfThreadsInInterval(
    IN      QWORD                   StartCreateTime,
    IN      QWORD                   EndCreateTime,
    OUT     QWORD*                  NumberOfThreads
)
{
    STATUS status;

    if (NumberOfThreads == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    status = MmuIsBufferValid(NumberOfThreads, sizeof(QWORD), PAGE_RIGHTS_WRITE, GetCurrentProcess());
    if (!SUCCEEDED(status)) {
        LOG_FUNC_ERROR("MmuIsBufferValid", status);
        return status;
    }

    if (StartCreateTime > EndCreateTime) {
        *NumberOfThreads = 0;
        return STATUS_INVALID_PARAMETER1;
    }

    *NumberOfThreads = ThreadGetNumberOfThreadsInInterval(StartCreateTime, EndCreateTime);
    
    return STATUS_SUCCESS;
}

STATUS
SyscallVirtualAlloc(
    IN_OPT      PVOID                   BaseAddress,
    IN          QWORD                   Size,
    IN          VMM_ALLOC_TYPE          AllocType,
    IN          PAGE_RIGHTS             PageRights,
    IN_OPT      UM_HANDLE               FileHandle,
    IN_OPT      QWORD                   Key,
    OUT         PVOID*                  AllocatedAddress
)
{
    PPROCESS pProcess;
    PVOID pAllocated;

    UNREFERENCED_PARAMETER(FileHandle);
    UNREFERENCED_PARAMETER(Key);

    if (AllocatedAddress == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    if (Size == 0) {
        return STATUS_INVALID_PARAMETER1;
    }

    pProcess = GetCurrentProcess();

    pAllocated = VmmAllocRegionEx(
        BaseAddress,
        Size,
        AllocType,
        PageRights,
        FALSE,
        NULL,
        pProcess->VaSpace,
        pProcess->PagingData,
        NULL
    );

    if (pAllocated == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    *AllocatedAddress = pAllocated;
    return STATUS_SUCCESS;
}

STATUS
SyscallSwapOut(
    IN      PVOID                   VirtualAddress
)
{
    STATUS status;
    PPROCESS pProcess;
    PFILE_OBJECT pSwapFile;
    PHYSICAL_ADDRESS physicalAddress;
    QWORD offset;
    QWORD bytesWritten;

    if (VirtualAddress == NULL) {
        return STATUS_INVALID_PARAMETER1;
    }

    pProcess = GetCurrentProcess();
    pSwapFile = IomuGetSwapFile();

    if (pSwapFile == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    physicalAddress = MmuGetPhysicalAddressEx(
        VirtualAddress,
        pProcess->PagingData,
        0
    );

    if (physicalAddress == NULL) {
        return STATUS_UNSUCCESSFUL;
    }

    offset = 0;

    status = IoWriteFile(
        pSwapFile,
        PAGE_SIZE,
        &offset,
        (PVOID)physicalAddress,
        &bytesWritten
    );

    if (!SUCCEEDED(status) || bytesWritten != PAGE_SIZE) {
        return STATUS_UNSUCCESSFUL;
    }

    MmuUnmapMemoryEx(
        VirtualAddress,
        PAGE_SIZE,
        FALSE,
        pProcess->PagingData
    );

    return STATUS_SUCCESS;
}

// STUDENT TODO: implement the rest of the syscalls