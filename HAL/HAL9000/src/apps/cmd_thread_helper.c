#include "HAL9000.h"
#include "cmd_thread_helper.h"
#include "thread_internal.h"
#include "process_internal.h"
#include "print.h"
#include "smp.h"
#include "list.h"
#include "cpumu.h"
#include "display.h"
#include "test_thread.h"
#include "isr.h"
#include "iomu.h"
#include "dmp_cpu.h"
#include "strutils.h"
#include "smp.h"
#include "ex_timer.h"
#include "vmm.h"
#include "pit.h"
#include "cal_annotate.h"
#include "cal_assembly.h"
#include "cal_seh.h"


WARNING_PUSH
MSVC_WARNING_DISABLE(4212)
MSVC_WARNING_DISABLE(4029)

static FUNC_IpcProcessEvent _CmdIpiCmd;

#define CPU_BOUND_CPU_USAGE         (100 * MS_IN_US)
#define IO_BOUND_CPU_USAGE          (0 * MS_IN_US)
#define IO_BOUND_EVENT_TIMES        25

typedef struct _BOUND_THREAD_CTX
{
    DWORD                   CpuUsage;
    DWORD                   EventWaitTimes;
    EX_EVENT                Event;
} BOUND_THREAD_CTX, *PBOUND_THREAD_CTX;

static FUNC_ThreadStart     _ThreadCpuBound;
static FUNC_ThreadStart     _ThreadIoBound;

static
void
_CmdHelperPrintThreadFunctions(
    void
    );

ALWAYS_INLINE
static
const char*
_CmdThreadStateToName(
    IN      THREAD_STATE        State
    )
{
    static const char __stateNames[ThreadStateReserved][10] = { "Running", "Ready", "Blocked", "Dying" };

    ASSERT( State < ThreadStateReserved);

    return __stateNames[State];
}

static
void
_CmdReadAndDumpCpuid(
    IN      DWORD               Index,
    IN      DWORD               SubIndex
    );

static FUNC_ListFunction _CmdThreadPrint;

void
(CDECL CmdListCpus)(
    IN          QWORD       NumberOfParameters
    )
{
    PLIST_ENTRY pCpuListHead;
    PLIST_ENTRY pCurEntry;

    ASSERT(NumberOfParameters == 0);

    pCpuListHead = NULL;

    SmpGetCpuList(&pCpuListHead);

    printf("\n");

    printColor(MAGENTA_COLOR, "%8s", "Apic ID|");
    printColor(MAGENTA_COLOR, "%4s", "BSP|");
    printColor(MAGENTA_COLOR, "%13s", "Idle|");
    printColor(MAGENTA_COLOR, "%13s", "Kernel|");
    printColor(MAGENTA_COLOR, "%13s", "Total|");
    printColor(MAGENTA_COLOR, "%7s", "%|");
    printColor(MAGENTA_COLOR, "%7s", "#PF|");
    printColor(MAGENTA_COLOR, "%15s", "Current Thread|");

    for(pCurEntry = pCpuListHead->Flink;
        pCurEntry != pCpuListHead;
        pCurEntry = pCurEntry->Flink)
    {
        PPCPU pCpu = CONTAINING_RECORD( pCurEntry, PCPU, ListEntry);
        QWORD totalTicks = pCpu->ThreadData.IdleTicks + pCpu->ThreadData.KernelTicks;
        QWORD percentage = 0 != totalTicks ? ( pCpu->ThreadData.IdleTicks * 10000 ) / totalTicks : 0;

        printf("%7x%c", pCpu->ApicId, '|' );
        printf("%3s%c", pCpu->BspProcessor ? "YES" : "NO", '|');
        printf("%12U%c", pCpu->ThreadData.IdleTicks, '|');
        printf("%12U%c", pCpu->ThreadData.KernelTicks, '|');
        printf("%12U%c", totalTicks, '|');
        printf("%3d.%02d%c", percentage / 100, percentage % 100, '|');
        printf("%6U%c", pCpu->PageFaults, '|' );
        printf("%14s%c", pCpu->ThreadData.CurrentThread->Name, '|');
    }
}

void
(CDECL CmdListThreads)(
    IN          QWORD       NumberOfParameters
    )
{
    STATUS status;

    ASSERT(NumberOfParameters == 0);

    LOG("%7s", "TID|");
    LOG("%20s", "Name|");
    LOG("%5s", "Prio|");
    LOG("%8s", "State|");
    LOG("%10s", "Cmp ticks|");
    LOG("%10s", "Prt ticks|");
    LOG("%10s", "Ttl ticks|");
    LOG("%10s", "Process|");
    LOG("\n");

    status = ThreadExecuteForEachThreadEntry(_CmdThreadPrint, NULL );
    ASSERT( SUCCEEDED(status));
}

void
(CDECL CmdYield)(
    IN          QWORD       NumberOfParameters
    )
{
    ASSERT(NumberOfParameters == 0);

    printf("Will yield CPU\n");

    ThreadYield();
}

void
(CDECL CmdRunTest)(
    IN          QWORD       NumberOfParameters,
    IN_Z        char*       TestName,
    IN_Z        char*       NumberOfThreadsString
    )
{
    BOOLEAN bFoundTest;
    DWORD noOfThreads;

    ASSERT(1 <= NumberOfParameters && NumberOfParameters <= 2);
    bFoundTest = FALSE;

    if (NumberOfParameters >= 2)
    {
        atoi32(&noOfThreads, NumberOfThreadsString, BASE_TEN);
    }
    else
    {
        noOfThreads = SmpGetNumberOfActiveCpus() * 2;
    }

    for (DWORD i = 0; i < THREADS_TOTAL_NO_OF_TESTS; ++i)
    {
        if (0 == stricmp(THREADS_TEST[i].TestName, TestName))
        {
            printf("Will run test [%s] on %d threads\n", TestName, noOfThreads);
            TestThreadFunctionality(&THREADS_TEST[i], NULL, noOfThreads);
            bFoundTest = TRUE;
            break;
        }
    }

    if (!bFoundTest)
    {
        pwarn("Test [%s] does not exist. Try one of the following tests:\n", TestName);
        _CmdHelperPrintThreadFunctions();
    }
    else
    {
        printf("Finished running test [%s]\n", TestName);
    }
}

void
(CDECL CmdSendIpi)(
    IN          QWORD               NumberOfParameters,
    IN_Z        char*               SendModeString,
    IN_Z        char*               DestinationString,
    IN_Z        char*               WaitForTerminationString
    )
{
    STATUS status;
    SMP_IPI_SEND_MODE sendMode;
    SMP_DESTINATION destination;
    BOOLEAN bWaitForAll;

    ASSERT(1 <= NumberOfParameters && NumberOfParameters <= 3);

    UNREFERENCED_PARAMETER(WaitForTerminationString);

    atoi32(&sendMode, SendModeString, BASE_TEN);
    memzero(&destination, sizeof(SMP_DESTINATION));
    bWaitForAll = FALSE;

    if (NumberOfParameters >= 2)
    {
        DWORD temp;

        atoi32(&temp, DestinationString, BASE_HEXA);
        if (temp > MAX_BYTE)
        {
            perror("Destination must be between 0 and FF\n");
            return;
        }

        destination.Group.Affinity = (CPU_AFFINITY)temp;
        bWaitForAll = (NumberOfParameters == 3);
    }

    status = SmpSendGenericIpiEx(_CmdIpiCmd, NULL, NULL, NULL, bWaitForAll, sendMode, destination);
    if (!SUCCEEDED(status))
    {
        perror("SmpSendGenericIpiEx failed with status 0x%x\n", status);
    }
    else
    {
        printf("SmpSendGenericIpiEx finished successfully!\n");
    }
}

void
(CDECL CmdListCpuInterrupts)(
    IN          QWORD       NumberOfParameters
    )
{
    PLIST_ENTRY pCpuListHead;
    PLIST_ENTRY pCurEntry;
    QWORD grandTotal[NO_OF_TOTAL_INTERRUPTS] = { 0 };
    QWORD total = 0;

    ASSERT(NumberOfParameters == 0);

    pCpuListHead = NULL;

    SmpGetCpuList(&pCpuListHead);

    for (pCurEntry = pCpuListHead->Flink;
         pCurEntry != pCpuListHead;
         pCurEntry = pCurEntry->Flink)
    {
        PPCPU pCpu = CONTAINING_RECORD(pCurEntry, PCPU, ListEntry);

        LOG("Interrupts on CPU 0x%02x\n", pCpu->ApicId );
        for (DWORD i = 0; i < NO_OF_TOTAL_INTERRUPTS; ++i)
        {
            if (0 != pCpu->InterruptsTriggered[i])
            {
                LOG("%12u [0x%02x]\n", pCpu->InterruptsTriggered[i], i, pCpu->ApicId );
                grandTotal[i] = grandTotal[i] + pCpu->InterruptsTriggered[i];
                total = total + pCpu->InterruptsTriggered[i];
            }
        }

        LOG("\n");
    }

    LOG("Total interrupts:\n");
    for (DWORD i = 0; i < NO_OF_TOTAL_INTERRUPTS; ++i)
    {
        if (0 != grandTotal[i])
        {
            LOG("%12u [0x%02x]\n", grandTotal[i], i);
        }
    }
    LOG("%12u [TOTAL]\n", total );
}

void
(CDECL CmdTestTimer)(
    IN          QWORD               NumberOfParameters,
    IN_Z        char*               TimerTypeString,
    IN_Z        char*               RelativeTimeString,
    IN_Z        char*               NumberOfTimesString
    )
{
    STATUS status;
    EX_TIMER timer;
    QWORD timeToWaitUs;
    DWORD i;
    DWORD noOfTimesToWait;
    DATETIME systemTimeBeginning;
    DATETIME systemTimeEnd;
    char tmpBuffer[MAX_PATH];
    EX_TIMER_TYPE timerMode;
    QWORD relativeTimeUs;
    DWORD noOfTimesToExecute;

    ASSERT(1 <= NumberOfParameters && NumberOfParameters <= 3);

    atoi32(&timerMode, TimerTypeString, BASE_TEN);
    relativeTimeUs = 10 * SEC_IN_US;
    noOfTimesToExecute = 1;

    if (NumberOfParameters >= 2)
    {
        atoi64(&relativeTimeUs, RelativeTimeString, BASE_TEN);

        if (NumberOfParameters >= 3)
        {
            atoi32(&noOfTimesToExecute, NumberOfTimesString, BASE_TEN);
        }
    }

    status = STATUS_SUCCESS;

    printf("Will start a timer of type %u, relative time %U for %u times\n",
           timerMode, relativeTimeUs, noOfTimesToExecute);

    timeToWaitUs = (timerMode == ExTimerTypeAbsolute) ? IomuGetSystemTimeUs() + relativeTimeUs : relativeTimeUs;
    noOfTimesToWait = (timerMode == ExTimerTypeRelativePeriodic) ? noOfTimesToExecute : 1;

    status = ExTimerInit(&timer,
                         timerMode,
                         timeToWaitUs
                         );
    if (!SUCCEEDED(status))
    {
        perror("ExTimerInit failed with status 0x%x\n", status);
        return;
    }

    systemTimeBeginning = IoGetCurrentDateTime();

    ExTimerStart(&timer);

    for (i = 0; i < noOfTimesToExecute; ++i)
    {
        ExTimerWait(&timer);
        printf("Tick at %U us\n", IomuGetSystemTimeUs());
    }

    systemTimeEnd = IoGetCurrentDateTime();

    ExTimerUninit(&timer);
    printf("Timer finished\n");

    TimeGetStringFormattedBuffer(systemTimeBeginning, tmpBuffer, MAX_PATH);
    printf("Timer started at [%s]\n", tmpBuffer);
    TimeGetStringFormattedBuffer(systemTimeEnd, tmpBuffer, MAX_PATH);
    printf("Timer ended at [%s]\n", tmpBuffer);
}

void
(CDECL CmdCpuid)(
    IN          QWORD               NumberOfParameters,
    IN_Z        char*               IndexString,
    IN_Z        char*               SubIndexString
    )
{
    ASSERT(0 <= NumberOfParameters && NumberOfParameters <= 2);

    if ( NumberOfParameters >= 1 )
    {
        DWORD index;
        DWORD subIdx;

        atoi32(&index, IndexString, BASE_HEXA);
        if (NumberOfParameters >= 2)
        {
            atoi32(&subIdx, SubIndexString, BASE_HEXA);
        }
        else
        {
            subIdx = 0;
        }

        _CmdReadAndDumpCpuid(index, subIdx);
    }
    else
    {
        CPUID_INFO cpuId;

        AsmCpuid(cpuId.values, CpuidIdxBasicInformation);

        for( DWORD i = 0; i <= cpuId.BasicInformation.MaxValueForBasicInfo; ++i )
        {
            _CmdReadAndDumpCpuid(i, 0);
        }

        AsmCpuid( cpuId.values, CpuidIdxFeatureInformation );

        if (cpuId.FeatureInformation.ecx.HV)
        {
            for (DWORD i = 0x40000000; i <= 0x40000020; ++i)
            {
                _CmdReadAndDumpCpuid(i, 0);
            }
        }

        AsmCpuid(cpuId.values, CpuidIdxExtendedMaxFunction);

        for( DWORD i = 0x80000000; i <= cpuId.ExtendedInformation.MaxValueForExtendedInfo; ++i )
        {
            _CmdReadAndDumpCpuid(i, 0);
        }
    }
}

void
(CDECL CmdRdmsr)(
    IN      QWORD       NumberOfParameters,
    IN_Z    char*       IndexString
    )
{
    DWORD index;

    ASSERT(NumberOfParameters == 1);

    atoi32(&index, IndexString, BASE_HEXA);

    QWORD value = AsmReadMsr(index);

    LOG("RDMSR[%x] = 0x%X\n", index, value );
}

void
(CDECL CmdWrmsr)(
    IN      QWORD       NumberOfParameters,
    IN_Z    char*       IndexString,
    IN_Z    char*       ValueString
    )
{
    DWORD index;
    QWORD value;

    ASSERT(NumberOfParameters == 2);

    atoi32(&index, IndexString, BASE_HEXA);
    atoi64(&value, ValueString, BASE_HEXA);

    LOG("WRMSR[%x] = 0x%X\n", index, value);

    AsmWriteMsr(index, value );
}

void
(CDECL CmdCheckAd)(
    IN      QWORD       NumberOfParameters
    )
{
    DWORD dirtyCount;
    DWORD accessedCount;
    volatile BYTE* pData;
    PML4 cr3;

    ASSERT(NumberOfParameters == 0);

    dirtyCount = 0;
    accessedCount = 0;
    pData = NULL;
    cr3.Raw = (QWORD) AsmReadCr3();

    pData = ExAllocatePoolWithTag(PoolAllocateZeroMemory, PAGE_SIZE, HEAP_TEMP_TAG, PAGE_SIZE);
    if (pData == NULL)
    {
        return;
    }

    __try
    {
        for (DWORD i = 0; i < PAGE_SIZE; ++i)
        {
            BOOLEAN bAccessed = FALSE;
            BOOLEAN bDirty = FALSE;

            PHYSICAL_ADDRESS pAddr = VmmGetPhysicalAddressEx(cr3,
                                                             (PVOID) pData,
                                                             &bAccessed,
                                                             &bDirty);
            ASSERT(pAddr != NULL);

            accessedCount += (bAccessed == TRUE);
            dirtyCount += (bDirty == TRUE);

        }
    }
    __finally
    {
        ASSERT(pData != NULL);
            ExFreePoolWithTag((PVOID)pData, HEAP_TEMP_TAG);
            pData = NULL;
        }

    LOG("A/D: %u/%u\n", accessedCount, dirtyCount);
}

void
(CDECL CmdSpawnThreads)(
    IN      QWORD       NumberOfParameters,
    IN_Z    char*       CpuBoundString,
    IN_Z    char*       IoBoundString
    )
{
    DWORD cpuBound;
    DWORD ioBound;
    PTHREAD* pThreads;
    PBOUND_THREAD_CTX pCtx;
    STATUS status;

    ASSERT(NumberOfParameters == 2);

    atoi32(&cpuBound, CpuBoundString, BASE_TEN);
    atoi32(&ioBound, IoBoundString, BASE_TEN);

    pThreads = NULL;
    pCtx = NULL;

    LOG("Will spawn %u CPU bound threads and %u IO bound threads\n",
        cpuBound, ioBound);

    if (cpuBound == 0 || ioBound == 0)
    {
        return;
    }

    __try
    {
        pThreads = ExAllocatePoolWithTag(PoolAllocateZeroMemory,
                                         sizeof(PTHREAD) * (cpuBound + ioBound),
                                         HEAP_TEST_TAG,
                                         0);
        if (pThreads == NULL)
        {
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", sizeof(PTHREAD) * (cpuBound + ioBound));
            __leave;
        }

        pCtx = ExAllocatePoolWithTag(PoolAllocateZeroMemory,
                                     sizeof(BOUND_THREAD_CTX) * (cpuBound + ioBound),
                                     HEAP_TEST_TAG,
                                     0);
        if (pCtx == NULL)
        {
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", sizeof(BOUND_THREAD_CTX) * (cpuBound + ioBound));
            __leave;
        }
        for (DWORD i = 0; i < cpuBound; ++i)
        {
            char thName[MAX_PATH];

            snprintf(thName, MAX_PATH, "CPU-bound-%u", i);

            pCtx[i].CpuUsage = CPU_BOUND_CPU_USAGE;

            status = ThreadCreate(thName,
                                  ThreadPriorityDefault,
                                  _ThreadCpuBound,
                                  &pCtx[i],
                                  &pThreads[i]);
            if (!SUCCEEDED(status))
            {
                LOG_FUNC_ERROR("ThreadCreate", status);
                __leave;
            }
        }

        for (DWORD i = 0; i < ioBound; ++i)
        {
            char thName[MAX_PATH];

            snprintf(thName, MAX_PATH, "IO-bound-%u", i);

            pCtx[i+cpuBound].EventWaitTimes = IO_BOUND_EVENT_TIMES;
            pCtx[i+cpuBound].CpuUsage = IO_BOUND_CPU_USAGE;
            ExEventInit(&pCtx[i+cpuBound].Event, ExEventTypeSynchronization, FALSE);
            ExEventSetName(&pCtx[i+cpuBound].Event, "CmdSpawnThread");

            status = ThreadCreate(thName,
                                  ThreadPriorityDefault,
                                  _ThreadIoBound,
                                  &pCtx[i+cpuBound],
                                  &pThreads[i+cpuBound]);
            if (!SUCCEEDED(status))
            {
                LOG_FUNC_ERROR("ThreadCreate", status);
                __leave;
            }
        }
        for (DWORD i = 0; i < IO_BOUND_EVENT_TIMES; ++i)
        {
            PitSleep(50 * MS_IN_US);
            for (DWORD j = 0; j < ioBound; ++j)
            {
                ExEventSignal(&pCtx[j+cpuBound].Event);
            }
        }
        for (DWORD i = 0; i < cpuBound + ioBound; ++i)
        {
            ThreadWaitForTermination(pThreads[i],
                                     &status);
        }
        for (DWORD i = 0; i < ioBound; ++i)
        {
            ExEventDestroy(&pCtx[i+cpuBound].Event);
        }
        CmdListThreads(0);
        for (DWORD i = 0; i < cpuBound + ioBound; ++i)
        {
            ThreadCloseHandle(pThreads[i]);
        }
    }
    __finally
    {
        if (pCtx != NULL)
        {
            ExFreePoolWithTag(pCtx, HEAP_TEST_TAG);
            pCtx = NULL;
        }

        if (pThreads != NULL)
        {
            ExFreePoolWithTag(pThreads, HEAP_TEST_TAG);
            pThreads = NULL;
        }
    }



}

static
void
_CmdHelperPrintThreadFunctions(
    void
    )
{
    DWORD i;

    for (i = 0; i < THREADS_TOTAL_NO_OF_TESTS; ++i)
    {
        printf("%2u. %s\n", i, THREADS_TEST[i].TestName);
    }
}

static
STATUS
(CDECL _CmdThreadPrint) (
    IN      PLIST_ENTRY     ListEntry,
    IN_OPT  PVOID           FunctionContext
    )
{
    PTHREAD pThread;

    ASSERT( NULL != ListEntry );
    ASSERT( NULL == FunctionContext );

    pThread = CONTAINING_RECORD(ListEntry, THREAD, AllList );

    LOG("%6x%c", pThread->Id, '|');
    LOG("%19s%c", pThread->Name, '|');
    LOG("%4U%c", pThread->Priority, '|');
    LOG("%7s%c", _CmdThreadStateToName(pThread->State), '|');
    LOG("%9U%c", pThread->TickCountCompleted, '|');
    LOG("%9U%c", pThread->TickCountEarly, '|');
    LOG("%9U%c", pThread->TickCountCompleted + pThread->TickCountEarly, '|');
    LOG("%9x%c", pThread->Process->Id, '|');
    LOG("\n");

    return STATUS_SUCCESS;
}

static
void
_CmdReadAndDumpCpuid(
    IN      DWORD               Index,
    IN      DWORD               SubIndex
    )
{
    CPUID_INFO cpuidInfo;

    AsmCpuidex(cpuidInfo.values, Index, SubIndex );

    DumpCpuidValues(Index, SubIndex, cpuidInfo );
}

static
STATUS
(CDECL _CmdIpiCmd)(
    IN_OPT  PVOID   Context
    )
{
    PCPU* pCpu;

    ASSERT(NULL == Context);

    pCpu = GetCurrentPcpu();
    ASSERT( NULL != pCpu );

    printf("Hello from CPU 0x%02x [0x%02x]\n", pCpu->ApicId, pCpu->LogicalApicId);

    return STATUS_SUCCESS;
}

static
ALWAYS_INLINE
void
_ThreadBusyWait(
    IN      QWORD       Microseconds
    )
{
    QWORD start = IomuGetSystemTimeUs();

    while (IomuGetSystemTimeUs() < start + Microseconds);
}

STATUS
(CDECL MS_ABI _ThreadCpuBound)(
    IN_OPT      PVOID       Context
    )
{
    PBOUND_THREAD_CTX pCtx = (PBOUND_THREAD_CTX) Context;

    ASSERT(Context != NULL);

    _ThreadBusyWait(pCtx->CpuUsage);

    return STATUS_SUCCESS;
}

STATUS
(CDECL MS_ABI _ThreadIoBound)(
    IN_OPT      PVOID       Context
    )
{
    PBOUND_THREAD_CTX pCtx = (PBOUND_THREAD_CTX) Context;

    ASSERT(Context != NULL);

    for (DWORD i = 0; i < pCtx->EventWaitTimes; ++i)
    {
        ExEventWaitForSignal(&pCtx->Event);
        _ThreadBusyWait(pCtx->CpuUsage);
    }

    return STATUS_SUCCESS;
}

static FUNC_ThreadStart _TestDescendentsLeafThread;
static FUNC_ThreadStart _TestDescendentsMiddleThread;
static FUNC_ThreadStart _TestDescendentsFirstThread;

STATUS
(CDECL MS_ABI _TestDescendentsLeafThread)(
    IN_OPT      PVOID       Context
    )
{
    UNREFERENCED_PARAMETER(Context);

    printf("Leaf thread executing\n");
    return STATUS_SUCCESS;
}

STATUS
(CDECL MS_ABI _TestDescendentsMiddleThread)(
    IN_OPT      PVOID       Context
    )
{
    STATUS status;
    PTHREAD pThread;

    UNREFERENCED_PARAMETER(Context);

    printf("Middle thread creating a child thread\n");
    status = ThreadCreate("TestDesc-Middle-Child",
                          ThreadPriorityDefault,
                          _TestDescendentsLeafThread,
                          NULL,
                          &pThread);
    if (!SUCCEEDED(status))
    {
        printf("ERROR: Middle thread failed to create child\n");
        return status;
    }
    ThreadWaitForTermination(pThread, &status);
    printf("Middle thread's child completed\n");
    ThreadCloseHandle(pThread);

    printf("Middle thread finished\n");
    return STATUS_SUCCESS;
}

STATUS
(CDECL MS_ABI _TestDescendentsFirstThread)(
    IN_OPT      PVOID       Context
    )
{
    STATUS status;
    PTHREAD pThread;
    DWORD i;
    STATUS childStatus;

    UNREFERENCED_PARAMETER(Context);

    printf("First thread creating 10 child threads\n");
    for (i = 0; i < 10; ++i)
    {
        char threadName[MAX_PATH];

        snprintf(threadName, MAX_PATH, "TestDesc-First-Child-%u", i);

        status = ThreadCreate(threadName,
                              ThreadPriorityDefault,
                              _TestDescendentsLeafThread,
                              NULL,
                              &pThread);
        if (!SUCCEEDED(status))
        {
            printf("ERROR: First thread failed to create child %u\n", i);
            return status;
        }
        ThreadWaitForTermination(pThread, &childStatus);
        ThreadCloseHandle(pThread);
    }

    printf("First thread finished\n");
    return STATUS_SUCCESS;
}

void
(CDECL CmdTestDescendents)(
    IN      QWORD       NumberOfParameters
    )
{
    STATUS status;
    PTHREAD pThread1;
    PTHREAD pThread2;
    PTHREAD pThread3;
    STATUS exitStatus;

    ASSERT(NumberOfParameters == 0);

    printf("Starting descendant count test\n");
    printf("Creating 3 threads with the following hierarchy:\n");
    printf("  Thread 1: will create 10 additional threads\n");
    printf("  Thread 2: will create 1 additional thread (which also creates another)\n");
    printf("  Thread 3: will not create any additional threads\n\n");
    status = ThreadCreate("TestDesc-Thread1",
                          ThreadPriorityDefault,
                          _TestDescendentsFirstThread,
                          NULL,
                          &pThread1);
    if (!SUCCEEDED(status))
    {
        printf("ERROR: Failed to create Thread 1\n");
        return;
    }
    status = ThreadCreate("TestDesc-Thread2",
                          ThreadPriorityDefault,
                          _TestDescendentsMiddleThread,
                          NULL,
                          &pThread2);
    if (!SUCCEEDED(status))
    {
        printf("ERROR: Failed to create Thread 2\n");
        ThreadCloseHandle(pThread1);
        return;
    }
    status = ThreadCreate("TestDesc-Thread3",
                          ThreadPriorityDefault,
                          _TestDescendentsLeafThread,
                          NULL,
                          &pThread3);
    if (!SUCCEEDED(status))
    {
        printf("ERROR: Failed to create Thread 3\n");
        ThreadCloseHandle(pThread1);
        ThreadCloseHandle(pThread2);
        return;
    }
    printf("Waiting for threads to complete...\n\n");
    
    ThreadWaitForTermination(pThread1, &exitStatus);
    printf("Thread 1 completed with status 0x%x\n", exitStatus);
    
    ThreadWaitForTermination(pThread2, &exitStatus);
    printf("Thread 2 completed with status 0x%x\n", exitStatus);
    
    ThreadWaitForTermination(pThread3, &exitStatus);
    printf("Thread 3 completed with status 0x%x\n", exitStatus);
    printf("\nFinal thread list:\n");
    CmdListThreads(0);
    ThreadCloseHandle(pThread1);
    ThreadCloseHandle(pThread2);
    ThreadCloseHandle(pThread3);

    printf("\nDescendant count test completed\n");
}

