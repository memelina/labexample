#include "HAL9000.h"
#include "thread_internal.h"
#include "cpumu.h"
#include "mmu.h"
#include "gdtmu.h"
#include "smp.h"
#include "vmm.h"
#include "gs_utils.h"
#include "syscall.h"
#include "cal_annotate.h"
#include "cal_assert.h"
#include "cal_intrin.h"
#include "cal_assembly.h"

#define STACK_MINIMUM_SIZE          PAGE_SIZE
#define STACK_MAXIMUM_SIZE          (16*PAGE_SIZE)

#define TSS_STACK_DEFAULT_SIZE      (3*PAGE_SIZE)

#define IA32_EXPECTED_PAT_VALUES    0x0007040600070406ULL

#define HAL9000_USED_XCR0_FEATURES           (XCR0_SAVED_STATE_x87_MMX | XCR0_SAVED_STATE_SSE)

typedef struct _CPUMU_DATA
{
    CPUID_BASIC_INFORMATION                         BasicInformation;
    CPUID_FEATURE_INFORMATION                       FeatureInformation;
    CPUID_MONITOR_LEAF                              MonitorLeaf;
    CPUID_STRUCTURED_EXTENDED_FEATURE_FLAGS_LEAF    StructuredExtendedFeatures;
    CPUID_EXTENDED_CPUID_INFORMATION                ExtendedCpuidInformation;
    CPUID_EXTENDED_FEATURE_INFORMATION              ExtendedFeatureInformation;
    CPUID_EXTENDED_STATE_ENUMERATION_MAIN_LEAF      ExtendedStateMainLeaf;
} CPUMU_DATA, *PCPMU_DATA;

static CPUMU_DATA m_cpuMuData;

static
void
_CpuValidateCurrentCpu(
    void
    );

static
ALWAYS_INLINE
void
_CpuActivateAvailableFeatures(
    void
    )
{
    QWORD cr4FlagsToActivate;
    QWORD eferFlagsToActivate;

    cr4FlagsToActivate = 0;
    eferFlagsToActivate = 0;

    // CR4
    cr4FlagsToActivate |= ((m_cpuMuData.StructuredExtendedFeatures.ebx.SMEP) ? CR4_SMEP : 0);

    AsmWriteCr4(AsmReadCr4() | cr4FlagsToActivate);

    LOGL("CR4 is 0x%X\n", AsmReadCr4());

    // EFER
    eferFlagsToActivate |= ((m_cpuMuData.ExtendedFeatureInformation.edx.Syscall) ? IA32_EFER_SCE : 0);

    AsmWriteMsr(IA32_EFER, AsmReadMsr(IA32_EFER) | eferFlagsToActivate);

    LOG("EFER is 0x%X\n", AsmReadMsr(IA32_EFER));
}

ALWAYS_INLINE
static
void
_CpuMuCollectBasicInformation(
    void
    )
{
    AsmCpuid((int*) &m_cpuMuData.BasicInformation, CpuidIdxBasicInformation);

    if (m_cpuMuData.BasicInformation.MaxValueForBasicInfo >= CpuidIdxFeatureInformation)
    {
        AsmCpuid((int*)&m_cpuMuData.FeatureInformation, CpuidIdxFeatureInformation);
    }

    if (m_cpuMuData.BasicInformation.MaxValueForBasicInfo >= CpuidIdxMonitorLeaf)
    {
        AsmCpuid((int*)&m_cpuMuData.MonitorLeaf, CpuidIdxMonitorLeaf);
    }

    if (m_cpuMuData.BasicInformation.MaxValueForBasicInfo >= CpuidIdxStructuredExtendedFeaturesLeaf)
    {
        AsmCpuid((int*)&m_cpuMuData.StructuredExtendedFeatures, CpuidIdxStructuredExtendedFeaturesLeaf);
    }

    if (m_cpuMuData.BasicInformation.MaxValueForBasicInfo >= CpuidIdxExtendedStateEnumerationMainLeaf)
    {
        AsmCpuidex((int*)&m_cpuMuData.ExtendedStateMainLeaf, CpuidIdxExtendedStateEnumerationMainLeaf, 0x0);
    }
}

ALWAYS_INLINE
static
void
_CpuMuCollectExtendedInformation(
    void
    )
{
    AsmCpuid((int*) &m_cpuMuData.ExtendedCpuidInformation, CpuidIdxExtendedMaxFunction);

    if (m_cpuMuData.ExtendedCpuidInformation.MaxValueForExtendedInfo >= CpuidIdxExtendedFeatureInformation)
    {
        AsmCpuid((int*) &m_cpuMuData.ExtendedFeatureInformation, CpuidIdxExtendedFeatureInformation);
    }
}

typedef struct _DUMMY_THREAD
{
    REF_COUNT               RefCnt;

    struct _THREAD* Self;
} DUMMY_THREAD;
static_assert(sizeof(DUMMY_THREAD) == FIELD_OFFSET(THREAD, Id) && FIELD_OFFSET(DUMMY_THREAD, Self) == FIELD_OFFSET(THREAD, Self),
    "Safety measure, if someone modified the THREAD structure we may need to modify this DUMMY_THREAD as well");

static DUMMY_THREAD __dummySelfThread = { .Self = NULL };

void
CpuMuPreinit(
    void
    )
{
    static PCPU* __dummySelfCpu = NULL;

    memzero(&m_cpuMuData, sizeof(CPUMU_DATA));
    _CpuMuCollectBasicInformation();
    _CpuMuCollectExtendedInformation();
    SetCurrentPcpu(&__dummySelfCpu);
    AsmWriteMsr(IA32_FS_BASE_MSR, (QWORD) &__dummySelfThread);
}

void
CpuMuValidateConfiguration(
    void
    )
{
    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.APIC, "We cannot wake up APs without APIC!");

    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.MSR, "We cannot do anything without MSRs!");

    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.TSC, "We need a way to measure time!");

    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.PAT, "We need PAT!");

    ASSERT( IA32_EXPECTED_PAT_VALUES == AsmReadMsr(IA32_PAT) );

    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.SSE, "We need SFENCE support!");

    ASSERT_INFO( m_cpuMuData.FeatureInformation.edx.SSE2, "We need LFENCE/MFENCE support");

#if INCLUDE_FP_SUPPORT
    ASSERT_INFO( m_cpuMuData.FeatureInformation.ecx.XSAVE, "We need XSAVE/XRSTOR support");

    ASSERT_INFO(IsBooleanFlagOn(
        DWORDS_TO_QWORD(m_cpuMuData.ExtendedStateMainLeaf.Xcr0FeatureSupportHigh, m_cpuMuData.ExtendedStateMainLeaf.Xcr0FeatureSupportLow),
        HAL9000_USED_XCR0_FEATURES),
        "We need to support 0x%X, however we only have support for 0x%X\n",
        HAL9000_USED_XCR0_FEATURES,
        DWORDS_TO_QWORD(m_cpuMuData.ExtendedStateMainLeaf.Xcr0FeatureSupportHigh, m_cpuMuData.ExtendedStateMainLeaf.Xcr0FeatureSupportLow));
#endif

    ASSERT_INFO( m_cpuMuData.ExtendedFeatureInformation.edx.Syscall, "We need SYSCALL/SYSRET support");
}

STATUS
CpuMuSetMonitorFilterSize(
    IN          WORD        FilterSize
    )
{
    if (!m_cpuMuData.FeatureInformation.ecx.MONITOR)
    {

        return STATUS_CPU_MONITOR_NOT_SUPPORTED;
    }

    if (FilterSize < m_cpuMuData.MonitorLeaf.eax.SmallestMonitorLineSize)
    {
        return STATUS_CPU_MONITOR_FILTER_SIZE_TOO_SMALL;
    }

    if (FilterSize > m_cpuMuData.MonitorLeaf.ebx.LargestMonitorLineSize)
    {
        return STATUS_CPU_MONITOR_FILTER_SIZE_TOO_LARGE;
    }

    AsmWriteMsr( IA32_MONITOR_FILTER_SIZE_MSR, FilterSize);

    return STATUS_SUCCESS;
}

STATUS
CpuMuAllocAndInitCpu(
    OUT_PTR     PPCPU*      PhysicalCpu,
    IN _Strict_type_match_
                APIC_ID     ApicId,
    IN          DWORD       StackSize,
    IN          BYTE        NoOfTssStacks
    )
{
    STATUS status;
    PPCPU pPcpu;

    LOG_FUNC_START;

    status = STATUS_SUCCESS;
    pPcpu = NULL;

    status = CpuMuAllocCpu(&pPcpu, ApicId, StackSize, NoOfTssStacks);
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("CpuMuAllocCpu", status);
        return status;
    }

    status = CpuMuInitCpu(pPcpu, TRUE);
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("CpuMuInitCpu", status );
        return status;
    }

    *PhysicalCpu = pPcpu;

    LOG_FUNC_END;

    return status;
}

STATUS
CpuMuAllocCpu(
    OUT_PTR     PPCPU*      PhysicalCpu,
    IN _Strict_type_match_
                APIC_ID     ApicId,
    IN          DWORD       StackSize,
    IN          BYTE        NumberOfTssStacks
    )
{
    STATUS status;
    PCPU* pPcpu;

    LOG_FUNC_START;

    ASSERT(NULL != PhysicalCpu);
    ASSERT(0 != StackSize);
    ASSERT( NumberOfTssStacks <= NO_OF_IST );

    status = STATUS_SUCCESS;
    pPcpu = NULL;

    pPcpu = ExAllocatePoolWithTag(PoolAllocateZeroMemory, sizeof(PCPU), HEAP_CPU_TAG, 0);
    if (NULL == pPcpu)
    {
        LOG_FUNC_ERROR_ALLOC("HeapAllocatePoolWithTag", sizeof(PCPU));
        return STATUS_MEMORY_CANNOT_BE_MAPPED;
    }

    pPcpu->Self = pPcpu;
    pPcpu->ApicId = ApicId;
    pPcpu->LogicalApicId = ( 1U << ApicId );

    LOG("APIC ID: 0x%02x, logical ID: 0x%02x\n", pPcpu->ApicId, pPcpu->LogicalApicId );

    pPcpu->StackTop = MmuAllocStack(StackSize, TRUE, FALSE, NULL);
    if (NULL == pPcpu->StackTop)
    {
        LOG_FUNC_ERROR_ALLOC("MmuAllocStack", StackSize);
        return STATUS_MEMORY_CANNOT_BE_COMMITED;
    }
    pPcpu->StackSize = StackSize;

    for (DWORD i = 0; i < NumberOfTssStacks; ++i)
    {
        pPcpu->TssStacks[i] = MmuAllocStack(TSS_STACK_DEFAULT_SIZE, TRUE, FALSE, NULL);
        if (NULL == pPcpu->TssStacks[i])
        {
            LOG_FUNC_ERROR_ALLOC("MmuAllocStack", TSS_STACK_DEFAULT_SIZE);
            return STATUS_MEMORY_CANNOT_BE_COMMITED;
        }
    }
    pPcpu->NumberOfTssStacks = NumberOfTssStacks;

    status = GdtMuInstallTssDescriptor(&pPcpu->Tss, NumberOfTssStacks, pPcpu->TssStacks, &pPcpu->TrSelector);
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("GdtMuInstallTssDescriptor", status);
        return status;
    }

    InitializeListHead(&pPcpu->EventList);
    LockInit(&pPcpu->EventListLock);
    LockSetName(&pPcpu->EventListLock, "EventList");
    pPcpu->NoOfEventsInList = 0;

    *PhysicalCpu = pPcpu;

    LOG_FUNC_END;

    return status;
}

STATUS
CpuMuInitCpu(
    IN          PPCPU       PhysicalCpu,
    IN          BOOLEAN     ChangeStack
    )
{
    STATUS status;

    ASSERT( NULL != PhysicalCpu );
    _CpuValidateCurrentCpu();

    LOG_FUNC_START;

    status = STATUS_SUCCESS;
    __ltr(PhysicalCpu->TrSelector);
    SetCurrentPcpu(PhysicalCpu);
    SetCurrentThread((PTHREAD)&__dummySelfThread);
    if (ChangeStack)
    {
        LOGPL("Will change to stack: 0x%X\n", PhysicalCpu->StackTop );
        CpuMuChangeStack(PhysicalCpu->StackTop);
    }

    _CpuActivateAvailableFeatures();

    status = SmpCpuInit();
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("SmpCpuInit", status);
        return status;
    }

    SyscallCpuInit();
    status = ThreadSystemInitMainForCurrentCPU();
    if (!SUCCEEDED(status))
    {
        LOG_FUNC_ERROR("ThreadSystemInitForCurrentCPU", status);
        return status;
    }
    SmpNotifyCpuWakeup();

    LOG_FUNC_END;

    return status;

}

void
CpuMuChangeStack(
    IN          PVOID       NewStack
    )
{
    PVOID oldStackBase = (PVOID)AlignAddressUpper(IntrinAddressOfReturnAddress, PAGE_SIZE);

    ASSERT( NULL != NewStack );
    __changeStack(oldStackBase, NewStack);
    GSNotifyStackChange(oldStackBase, NewStack, PAGE_SIZE);
}

BOOLEAN
CpuMuIsPcidFeaturePresent(
    void
    )
{
    return (m_cpuMuData.FeatureInformation.ecx.PCID == 1);
}

STATUS
CpuMuActivateFpuFeatures(
    void
    )
{
    return HalSetActiveFpuFeatures(HAL9000_USED_XCR0_FEATURES);
}

static
void
_CpuValidateCurrentCpu(
    void
    )
{
    QWORD cr0;
    QWORD cr4;
    QWORD cr8;
    QWORD eferMsr;
    QWORD ia32PatValues;

    
    cr0 = AsmReadCr0();
    cr4 = AsmReadCr4();
    cr8 = AsmReadCr8();
    eferMsr = AsmReadMsr(IA32_EFER);
    ia32PatValues = AsmReadMsr(IA32_PAT);
    ASSERT(IsBooleanFlagOn(cr0, CR0_PG | CR0_PE));
    ASSERT(IsBooleanFlagOn(cr0, CR0_WP));
    ASSERT(!IsFlagOn(cr0, CR0_CD | CR0_NW));
    ASSERT(IsBooleanFlagOn(cr4, CR4_PAE));
    ASSERT(0 == cr8);
    ASSERT(IsBooleanFlagOn(eferMsr, IA32_EFER_LME | IA32_EFER_LMA));
    ASSERT(IsBooleanFlagOn(eferMsr, IA32_EFER_NXE));

    ASSERT(IA32_EXPECTED_PAT_VALUES == ia32PatValues);
}

PVOID
CpuGetCurrent(
    void
    )
{

MSVC_WARNING_SUPPRESS(4306)
    return (PVOID) ( CURRENT_CPU_MASK | CpuGetApicId());
}