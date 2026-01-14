#include "HAL9000.h"
#include "mutex.h"
#include "mmu.h"
#include "exe_loader.h"
#include "thread_internal.h"
#include "process_internal.h"
#include "vmm.h"
#include "um_application.h"
#include "bitmap.h"
#include "pte.h"
#include "page_access_tracker.h"
#include "cal_annotate.h"
#include "cal_atomic.h"
#include "cal_seh.h"

typedef struct _PROCESS_SYSTEM_DATA
{
    MUTEX           PidBitmapLock;

    _Guarded_by_(PidBitmapLock)
    BITMAP          PidBitmap;
    BYTE            PidBitmapBuffer[PCID_TOTAL_NO_OF_VALUES/BITS_PER_BYTE];

    PPROCESS        SystemProcess;

    // DO NOT CHANGE THE NAME OF THIS FIELD
    LIST_ENTRY      ProcessList;
    MUTEX           ProcessListLock;
} PROCESS_SYSTEM_DATA, *PPROCESS_SYSTEM_DATA;

// DO NOT CHANGE THE NAME OF THIS VARIABLE
static PROCESS_SYSTEM_DATA m_processData;

static
ALWAYS_INLINE
PID
_ProcessSystemRetrieveNextPid(
    void
    )
{
    PID idx;

    MutexAcquire(&m_processData.PidBitmapLock);
    idx = BitmapScanAndFlip(&m_processData.PidBitmap, 1, FALSE);
    MutexRelease(&m_processData.PidBitmapLock);

    ASSERT(PCID_IS_VALID(idx));

    return idx;
}

static
ALWAYS_INLINE
void
_ProcessSystemFreePid(
    IN      PID             ProcessId
    )
{
    ASSERT(PCID_IS_VALID(ProcessId));

    MutexAcquire(&m_processData.PidBitmapLock);
    ASSERT_INFO(BitmapGetBitValue(&m_processData.PidBitmap, (DWORD) ProcessId),
                "How can we free a process ID which is not used?!");
    BitmapClearBit(&m_processData.PidBitmap, (DWORD) ProcessId);
    MutexRelease(&m_processData.PidBitmapLock);
}

ALWAYS_INLINE
static
void
_ProcessReference(
    INOUT   PPROCESS        Process
    )
{
    ASSERT(NULL != Process);

    RfcReference(&Process->RefCnt);
}

ALWAYS_INLINE
static
void
_ProcessDereference(
    INOUT   PPROCESS        Process
    )
{
    ASSERT(NULL != Process);

    RfcDereference(&Process->RefCnt);
}

static
STATUS
_No_competing_thread_
_ProcessInit(
    IN_Z        char*       Name,
    IN_OPT_Z    char*       Arguments,
    OUT_PTR     PPROCESS*   Process
    );

static
STATUS
_ProcessParseCommandLine(
    INOUT       PPROCESS    Process,
    IN_OPT_Z    char*       CommandLine
    );

static FUNC_FreeFunction            _ProcessDestroy;

_No_competing_thread_
void
ProcessSystemPreinit(
    void
    )
{
    memzero(&m_processData, sizeof(PROCESS_SYSTEM_DATA));

    ASSERT(ARRAYSIZE(m_processData.PidBitmapBuffer) == BitmapPreinit(&m_processData.PidBitmap, PCID_TOTAL_NO_OF_VALUES));

    BitmapInit(&m_processData.PidBitmap, m_processData.PidBitmapBuffer);
    BitmapSetBit(&m_processData.PidBitmap, 0);

    MutexInit(&m_processData.PidBitmapLock, FALSE);
    MutexSetName(&m_processData.PidBitmapLock, "PidBitmap");

    MutexInit(&m_processData.ProcessListLock, FALSE);
    MutexSetName(&m_processData.ProcessListLock, "ProcessList");
    InitializeListHead(&m_processData.ProcessList);
}

void
ProcessSystemGetProcessList(
    OUT PMUTEX*              ListMutex,
    OUT PLIST_ENTRY*         ListHead
    )
{
    ASSERT(ListMutex != NULL);
    ASSERT(ListHead != NULL);

    *ListMutex = &m_processData.ProcessListLock;
    *ListHead = &m_processData.ProcessList;
}

_No_competing_thread_
STATUS
ProcessSystemInitSystemProcess(
    void
    )
{
    STATUS status;
    PPROCESS pProcess;

    status = _ProcessInit("System", NULL, &pProcess);
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("_ProcessInit", status);
        return status;
    }
    m_processData.SystemProcess = pProcess;

    LOG_TRACE_PROCESS("Will initialize virtual space for system process!\n");

    MmuInitAddressSpaceForSystemProcess();
    ProcessInsertThreadInList(pProcess, GetCurrentThread());

    return status;
}

PPROCESS
ProcessRetrieveSystemProcess(
    void
    )
{
    return m_processData.SystemProcess;
}

STATUS
ProcessExecuteForEachProcessEntry(
    IN      PFUNC_ListFunction  Function,
    IN_OPT  PVOID               Context
    )
{
    STATUS status;

    if (NULL == Function)
    {
        return STATUS_INVALID_PARAMETER1;
    }

    status = STATUS_SUCCESS;

    MutexAcquire(&m_processData.ProcessListLock);
    status = ForEachElementExecute(&m_processData.ProcessList,
                                   Function,
                                   Context,
                                   FALSE
                                   );
    MutexRelease(&m_processData.ProcessListLock);

    return status;
}

WARNING_PUSH
MSVC_WARNING_DISABLE(26130)

void
ProcessActivatePagingTables(
    IN      PPROCESS            Process,
    IN      BOOLEAN             InvalidateAddressSpace
    )
{
    ASSERT(Process != NULL);

    ASSERT(PCID_IS_VALID(Process->Id));

    VmmChangeCr3(Process->PagingData->Data.BasePhysicalAddress,
                 (PCID)Process->Id,
                 InvalidateAddressSpace);
}
WARNING_POP

STATUS
ProcessCreate(
    IN_Z        char*       PathToExe,
    IN_OPT_Z    char*       Arguments,
    OUT_PTR     PPROCESS*   Process
    )
{
    STATUS status;
    PPROCESS pProcess;

    if (PathToExe == NULL)
    {
        return STATUS_INVALID_PARAMETER1;
    }

    if (Process == NULL)
    {
        return STATUS_INVALID_PARAMETER3;
    }

    LOG_FUNC_START;

    status = STATUS_SUCCESS;
    pProcess = NULL;

    __try
    {
    
        status = _ProcessInit(strrchr(PathToExe, '\\') + 1,
                              Arguments,
                              &pProcess);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("_ProcessInit", status);
            __leave;
        }
        LOG_TRACE_PROCESS("Successfully initialized process!\n");

        status = UmApplicationRetrieveHeader(PathToExe, pProcess);
        if (!SUCCEEDED(status))
        {
            LOG_TRACE_USERMODE("[ERROR]UmApplicationRetrieveHeader failed with status 0x%x\n", status);
            __leave;
        }
        LOG_TRACE_PROCESS("Successfully retrieved process executable header!\n");

        status = MmuCreateAddressSpaceForProcess(pProcess);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("MmuCreateVirtualSpaceForProcess", status);
            __leave;
        }
        LOG_TRACE_PROCESS("Successfully created VA space for process!\n");

        status = UmApplicationRun(pProcess, FALSE, NULL);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("UmApplicationRun", status);
            __leave;
        }

        LOG_TRACE_PROCESS("Successfully ran UM application!\n");
    }
    __finally
    {
        if (!SUCCEEDED(status))
        {
            if (pProcess != NULL)
            {
                _ProcessDereference(pProcess);
                pProcess = NULL;
            }
        }
        else
        {
            ASSERT(pProcess != NULL);
            _ProcessReference(pProcess);
            *Process = pProcess;
        }
    }

    LOG_FUNC_END;

    return status;
}

void
ProcessWaitForTermination(
    IN          PPROCESS    Process,
    OUT         STATUS*     TerminationStatus
    )
{
    ASSERT(Process != NULL);
    ASSERT(TerminationStatus != NULL);

    ExEventWaitForSignal(&Process->TerminationEvt);
    *TerminationStatus = Process->TerminationStatus;
}

void
ProcessCloseHandle(
    _Pre_valid_ _Post_invalid_
                PPROCESS    Process
    )
{
    ASSERT(Process != NULL);

    _ProcessDereference(Process);
}

const
char*
ProcessGetName(
    IN_OPT      PPROCESS    Process
    )
{
    return (Process == NULL) ? GetCurrentThread()->Process->ProcessName : Process->ProcessName;
}

PID
ProcessGetId(
    IN_OPT      PPROCESS    Process
    )
{
    return (Process == NULL) ? GetCurrentThread()->Process->Id : Process->Id;
}

BOOLEAN
ProcessIsSystem(
    IN_OPT      PPROCESS    Process
    )
{
    PID pid = (Process == NULL) ? GetCurrentThread()->Process->Id : Process->Id;

    return m_processData.SystemProcess->Id == pid;
}

void
ProcessTerminate(
    INOUT       PPROCESS    Process
    )
{
    PTHREAD pCurrentThread;
    BOOLEAN bFoundCurThreadInProcess;
    INTR_STATE oldState;

    if (NULL == Process)
    {
        Process = GetCurrentProcess();
    }

    ASSERT(Process != NULL);
    ASSERT(!ProcessIsSystem(Process));

    pCurrentThread = GetCurrentThread();
    bFoundCurThreadInProcess = FALSE;
    LockAcquire(&Process->ThreadListLock, &oldState);
    for (PLIST_ENTRY pEntry = Process->ThreadList.Flink;
         pEntry != &Process->ThreadList;
         pEntry = pEntry->Flink)
    {
        PTHREAD pThread = CONTAINING_RECORD(pEntry, THREAD, ProcessList);

        if (pThread == pCurrentThread)
        {
            LOG_TRACE_PROCESS("Current thread in process we are about to terminate, will use ThreadExit at the end of the loop!\n");
            bFoundCurThreadInProcess = TRUE;
            continue;
        }

        ThreadTerminate(pThread);
    }
    LockRelease(&Process->ThreadListLock, oldState);

    if (bFoundCurThreadInProcess)
    {
        ThreadExit(STATUS_JOB_INTERRUPTED);
        NOT_REACHED;
    }
}

PPROCESS
GetCurrentProcess(
    void
    )
{
    PTHREAD pThread = GetCurrentThread();
    ASSERT(pThread != NULL);

    return pThread->Process;
}

static
STATUS
_No_competing_thread_
_ProcessInit(
    IN_Z        char*       Name,
    IN_OPT_Z    char*       Arguments,
    OUT_PTR     PPROCESS*   Process
    )
{
    PPROCESS pProcess;
    STATUS status;
    DWORD nameSize;
    BOOLEAN bRefCntInitialized;

    ASSERT(Name != NULL);
    ASSERT(Process != NULL);

    pProcess = NULL;
    status = STATUS_SUCCESS;
    nameSize = (strlen(Name)+1)*sizeof(char);
    bRefCntInitialized = FALSE;

    __try
    {
        pProcess = ExAllocatePoolWithTag(PoolAllocateZeroMemory, sizeof(PROCESS), HEAP_PROCESS_TAG, 0);
        if (pProcess == NULL)
        {
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", sizeof(PROCESS));
            status = STATUS_HEAP_INSUFFICIENT_RESOURCES;
            __leave;
        }

        RfcPreInit(&pProcess->RefCnt);

        status = RfcInit(&pProcess->RefCnt, _ProcessDestroy, NULL);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("RfcInit", status);
            __leave;
        }
        bRefCntInitialized = TRUE;

        status = ExEventInit(&pProcess->TerminationEvt,
                             ExEventTypeNotification,
                             FALSE);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("ExEventInit", status);
            __leave;
        }
        ExEventSetName(&pProcess->TerminationEvt, "ProcTerminate");

        InitializeListHead(&pProcess->NextProcess);

        status = ExecutableLoaderPreinit(&(pProcess->LoaderContext)); 
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("ExecutableLoaderPreinit", status);
            __leave;
        }

        pProcess->ProcessName = ExAllocatePoolWithTag(PoolAllocateZeroMemory, nameSize, HEAP_PROCESS_TAG, 0);
        if (NULL == pProcess->ProcessName)
        {
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", nameSize);
            status = STATUS_HEAP_INSUFFICIENT_RESOURCES;
            __leave;
        }
        strcpy(pProcess->ProcessName, Name);

        status = _ProcessParseCommandLine(pProcess, Arguments);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("_ProcessParseCommandLine", status);
            __leave;
        }
        LOG_TRACE_PROCESS("Successfully parsed process command line!\n");

        InitializeListHead(&pProcess->ThreadList);
        LockInit(&pProcess->ThreadListLock);
        LockSetName(&pProcess->ThreadListLock, "ProcThrList");

        if (strcmp(Name, "System") != 0) {
            pProcess->PageAccessTracker = PageAccessTrackerAlloc();
        }

        pProcess->Id = _ProcessSystemRetrieveNextPid();

        MutexAcquire(&m_processData.ProcessListLock);
        InsertTailList(&m_processData.ProcessList, &pProcess->NextProcess);
        MutexRelease(&m_processData.ProcessListLock);

        LOG_TRACE_PROCESS("Process with PID 0x%X created\n", pProcess->Id);
    }
    __finally
    {
        if (!SUCCEEDED(status))
        {
            if (pProcess != NULL)
            {
                bRefCntInitialized ? _ProcessDereference(pProcess) : _ProcessDestroy(pProcess, NULL);
                pProcess = NULL;
            }
        }
        else
        {
            *Process = pProcess;
        }
    }

    return status;
}

static
STATUS
_ProcessParseCommandLine(
    INOUT       PPROCESS    Process,
    IN_OPT_Z    char*       CommandLine
    )
{
    DWORD fullCmdLineSize;
    STATUS status;
    char* pFullCmdLine;
    DWORD noOfArgs;

    ASSERT(Process != NULL);
    ASSERT(Process->ProcessName != NULL);
    fullCmdLineSize = strlen(Process->ProcessName) +
                        (CommandLine != NULL ? strlen(CommandLine) + 1 : 0) +
                        1;
    pFullCmdLine = NULL;
    status = STATUS_SUCCESS;
    noOfArgs = 0;

    __try
    {
        pFullCmdLine = ExAllocatePoolWithTag(PoolAllocateZeroMemory, fullCmdLineSize, HEAP_PROCESS_TAG, 0);
        if (pFullCmdLine == NULL)
        {
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", fullCmdLineSize);
            status = STATUS_HEAP_INSUFFICIENT_RESOURCES;
            __leave;
        }

        status = snprintf(pFullCmdLine, fullCmdLineSize,
                          CommandLine != NULL ? "%s %s" : "%s",
                          Process->ProcessName, CommandLine);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("snprintf", status);
            __leave;
        }

        LOG_TRACE_PROCESS("Full process command line is [%s]\n", pFullCmdLine);

        noOfArgs = ((CommandLine != NULL) ? strcelem(CommandLine, ' ') : 0);
        ASSERT(noOfArgs != INVALID_STRING_SIZE);

        LOG_TRACE_PROCESS("Process has %u arguments without the process name!\n", noOfArgs);
    }
    __finally
    {
        if (!SUCCEEDED(status))
        {
            if (pFullCmdLine != NULL)
            {
                ExFreePoolWithTag(pFullCmdLine, HEAP_PROCESS_TAG);
                pFullCmdLine = NULL;
            }
        }
        else
        {
            Process->FullCommandLine = pFullCmdLine;
            Process->NumberOfArguments = noOfArgs + 1;
        }
    }

    return status;
}

void
ProcessInsertThreadInList(
    INOUT   PPROCESS            Process,
    INOUT   struct _THREAD*     Thread
    )
{
    DWORD activeThreads;
    INTR_STATE oldState;

    ASSERT(Process != NULL);
    ASSERT(Thread != NULL);

    LOG_TRACE_PROCESS("Will insert thread [%s] in process [%s]\n",
                      ThreadGetName(Thread), ProcessGetName(Process));

    Thread->Process = Process;

    LockAcquire(&Process->ThreadListLock, &oldState);

    ASSERT(Process->NumberOfThreads < MAX_DWORD);
    Process->NumberOfThreads++;

    activeThreads = AtomicIncrement32(&Process->ActiveThreads);
    ASSERT(activeThreads <= Process->NumberOfThreads);

    InsertTailList(&Process->ThreadList, &Thread->ProcessList);
    _ProcessReference(Process);

    LockRelease(&Process->ThreadListLock, oldState);
}

void
ProcessNotifyThreadTermination(
    IN      struct _THREAD*     Thread
    )
{
    PPROCESS pProcess;
    DWORD activeThreads;

    ASSERT(Thread != NULL);

    pProcess = Thread->Process;
    ASSERT(pProcess != NULL);

    activeThreads = AtomicDecrement32(&pProcess->ActiveThreads);
    if (activeThreads == 0)
    {
        LOG_TRACE_PROCESS("Last thread [%s] is finishing in process [%s]\n",
                          Thread->Name, pProcess->ProcessName);

        pProcess->TerminationStatus = Thread->ExitStatus;
        ExEventSignal(&pProcess->TerminationEvt);
    }
}

void
ProcessRemoveThreadFromList(
    INOUT   struct _THREAD*     Thread
    )
{
    PPROCESS pProcess;
    DWORD remainingThreads;
    INTR_STATE oldState;

    ASSERT(Thread != NULL);

    pProcess = Thread->Process;
    ASSERT(pProcess != NULL);

    LockAcquire(&pProcess->ThreadListLock, &oldState);

    remainingThreads = AtomicDecrement32(&pProcess->NumberOfThreads);
    ASSERT_INFO(remainingThreads != MAX_DWORD,
                "If the process already had ZERO threads what thread can we remove??");

    RemoveEntryList(&Thread->ProcessList);
    _ProcessDereference(pProcess);

    LockRelease(&pProcess->ThreadListLock, oldState);

    if (remainingThreads == 0)
    {
        _ProcessDereference(pProcess);
    }
}

static
void
_ProcessDestroy(
    IN      PVOID                   Object,
    IN_OPT  PVOID                   Context
    )
{
    PPROCESS Process = (PPROCESS) CONTAINING_RECORD(Object, PROCESS, RefCnt);

    ASSERT(NULL != Process);
    ASSERT(!ProcessIsSystem(Process));
    ASSERT(NULL == Context);

    ASSERT(Process->NumberOfThreads == 0);

    LOG_TRACE_PROCESS("Will destroy process with PID 0x%X\n", Process->Id);

    MutexAcquire(&m_processData.ProcessListLock);
    RemoveEntryList(&Process->NextProcess);
    MutexRelease(&m_processData.ProcessListLock);

    ExEventDestroy(&Process->TerminationEvt);
    LockDestroy(&Process->ThreadListLock);

    if (NULL != Process->FullCommandLine)
    {
        ExFreePoolWithTag(Process->FullCommandLine, HEAP_PROCESS_TAG);
        Process->FullCommandLine = NULL;
    }

    if (NULL != Process->ProcessName)
    {
        ExFreePoolWithTag(Process->ProcessName, HEAP_PROCESS_TAG);
        Process->ProcessName = NULL;
    }

    if (NULL != Process->LoaderContext)
    {
        ExecutableLoaderUninit(&(Process->LoaderContext));
    }

 
    MmuDestroyAddressSpaceForProcess(Process);

    if (Process->PageAccessTracker != NULL) {
        PageAccessTrackerFree(Process->PageAccessTracker);
        Process->PageAccessTracker = NULL;
    }

    if (Process->Id != 0)
    {
        _ProcessSystemFreePid(Process->Id);
    }

    ExFreePoolWithTag(Process, HEAP_PROCESS_TAG);
}
