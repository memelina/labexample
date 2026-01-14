#include "HAL9000.h"
#include "vmm.h"
#include "synch.h"
#include "pmm.h"
#include "bitmap.h"
#include "cpumu.h"
#include "mtrr.h"
#include "io.h"
#include "vm_reservation_space.h"
#include "thread_internal.h"
#include "process_internal.h"
#include "page_access_tracker.h"
#include "mdl.h"
#include "cal_annotate.h"
#include "cal_assembly.h"
#include "cal_seh.h"

#define VMM_SIZE_FOR_RESERVATION_METADATA            (5*TB_SIZE)

typedef struct _VMM_DATA
{
    VMM_RESERVATION_SPACE   VmmReservationSpace;
    BYTE                    WriteBackIndex;
    BYTE                    UncacheableIndex;
} VMM_DATA, *PVMM_DATA;

typedef
BOOLEAN
(CDECL FUNC_PageWalkCallback)(
    IN      PML4                    Cr3,
    IN      PVOID                   PageTable,
    IN      PVOID                   VirtualAddress,
    IN      BYTE                    PageLevel,
    IN_OPT  PVOID                   Context
    );

typedef FUNC_PageWalkCallback *PFUNC_PageWalkCallback;

typedef struct _VMM_MAP_UNMAP_PAGE_WALK_CONTEXT
{

    PPAGING_DATA                    PagingData;
    PHYSICAL_ADDRESS                PhysicalAddressBase;
    PVOID                           VirtualAddressBase;

    PAGE_RIGHTS                     PageRights;
    BOOLEAN                         Invalidate;
    BOOLEAN                         Uncacheable;
    BOOLEAN                         ReleaseMemory;
} VMM_MAP_UNMAP_PAGE_WALK_CONTEXT, *PVMM_MAP_UNMAP_PAGE_WALK_CONTEXT;

typedef struct _VMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT
{
    PHYSICAL_ADDRESS                PhysicalAddress;
    BOOLEAN                         Accessed;
    BOOLEAN                         Dirty;
    BOOLEAN                         ClearAccessed;
    BOOLEAN                         ClearDirty;
} VMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT, *PVMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT;

static VMM_DATA m_vmmData;

static
void
_VmSetupPagingStructure(
    IN      PPAGING_DATA            PagingData,
    IN      PVOID                   PagingStructure
    );

static
BOOL_SUCCESS
BOOLEAN
_VmDeterminePatIndices(
    IN      QWORD                   PatValues,
    OUT     PBYTE                   WbIndex,
    OUT     PBYTE                   UcIndex
    );

static
void
_VmWalkPagingTables(
    IN      PML4                        Cr3,
    IN      PVOID                       BaseAddress,
    IN      QWORD                       Size,
    IN      PFUNC_PageWalkCallback      WalkCallback,
    IN_OPT  PVOID                       Context
    );

static FUNC_PageWalkCallback            _VmMapPage;
static FUNC_PageWalkCallback            _VmUnmapPage;
static FUNC_PageWalkCallback            _VmRetrievePhyAccess;

ALWAYS_INLINE
static
PHYSICAL_ADDRESS
_VmRetrieveNextPhysicalAddressForPagingStructure(
    IN      PPAGING_DATA            PagingData
    )
{
    QWORD nextAddress;
    DWORD currentIndex;

    ASSERT( NULL != PagingData );

    currentIndex = PagingData->CurrentIndex;

    ASSERT( currentIndex < PagingData->NumberOfFrames );

    nextAddress = (QWORD) PagingData->BasePhysicalAddress + currentIndex * PAGE_SIZE;
    PagingData->CurrentIndex++;

    return (PHYSICAL_ADDRESS) nextAddress;
}

ALWAYS_INLINE
static
BOOLEAN
_VmIsKernelAddress(
    IN      PVOID                   Address
    )
{
    return IsBooleanFlagOn((QWORD)Address, (QWORD)1 << VA_HIGHEST_VALID_BIT);
}

ALWAYS_INLINE
static
BOOLEAN
_VmIsKernelRange(
    IN      PVOID                   Address,
    IN      QWORD                   RangeSize
    )
{
    ASSERT(RangeSize != 0);
    return _VmIsKernelAddress(Address) || _VmIsKernelAddress(PtrOffset(Address, RangeSize - 1));
}

ALWAYS_INLINE
static
PTR_SUCCESS
PVMM_RESERVATION_SPACE
_VmmRetrieveReservationSpaceForAddress(
    IN      PVOID           VirtualAddress
    )
{
    if (_VmIsKernelAddress(VirtualAddress))
    {
        return &m_vmmData.VmmReservationSpace;
    }
    else
    {
        PTHREAD pThread;
        pThread = GetCurrentThread();

        ASSERT(pThread != NULL);
        ASSERT(pThread->Process != NULL);

        return pThread->Process->VaSpace;
    }
}

_No_competing_thread_
void
VmmPreinit(
    void
    )
{
    memzero(&m_vmmData, sizeof(VMM_DATA));
}

_No_competing_thread_
STATUS
VmmInit(
    IN      PVOID                   BaseAddress
    )
{
    if (BaseAddress == NULL)
    {
        return STATUS_INVALID_PARAMETER1;
    }

    VmReservationSpaceInit(BaseAddress,
                           NULL,
                           VMM_SIZE_FOR_RESERVATION_METADATA,
                           &m_vmmData.VmmReservationSpace);

    return STATUS_SUCCESS;
}

PTR_SUCCESS
PVOID
VmmMapMemoryEx(
    IN      PPAGING_DATA            PagingData,
    IN      PHYSICAL_ADDRESS        PhysicalAddress,
    IN      QWORD                   Size,
    IN      PAGE_RIGHTS             PageRights,
    IN      BOOLEAN                 Invalidate,
    IN      BOOLEAN                 Uncacheable
    )
{
    PVOID pVirtualAddress;

    if (PagingData == NULL)
    {
        return NULL;
    }

    if (!IsAddressAligned(PhysicalAddress, PAGE_SIZE))
    {
        return NULL;
    }

    if ((0 == Size) || (!IsAddressAligned(Size, PAGE_SIZE)))
    {
        return NULL;
    }

    pVirtualAddress = VmReservationSpaceDetermineNextFreeVirtualAddress(&m_vmmData.VmmReservationSpace, Size);
    LOG_TRACE_VMM("Virtual address: 0x%X\n", pVirtualAddress);
    ASSERT(IsAddressAligned(pVirtualAddress, PAGE_SIZE));

    VmmMapMemoryInternal(PagingData,
                         PhysicalAddress,
                         Size,
                         pVirtualAddress,
                         PageRights,
                         Invalidate,
                         Uncacheable
                         );

    return pVirtualAddress;
}

void
VmmMapMemoryInternal(
    IN      PPAGING_DATA            PagingData,
    IN      PHYSICAL_ADDRESS        PhysicalAddress,
    IN      QWORD                   Size,
    IN      PVOID                   BaseAddress,
    IN      PAGE_RIGHTS             PageRights,
    IN      BOOLEAN                 Invalidate,
    IN      BOOLEAN                 Uncacheable
    )
{
    VMM_MAP_UNMAP_PAGE_WALK_CONTEXT ctx = { 0 };
    PML4 cr3;

    ASSERT(PagingData != NULL);
    ASSERT(IsAddressAligned(PhysicalAddress, PAGE_SIZE));
    ASSERT(0 != Size && IsAddressAligned(Size, PAGE_SIZE));

    ctx.PagingData = PagingData;
    ctx.PhysicalAddressBase = PhysicalAddress;
    ctx.VirtualAddressBase = BaseAddress;
    ctx.PageRights = PageRights;
    ctx.Invalidate = Invalidate;
    ctx.Uncacheable = Uncacheable;

    cr3.Raw = (QWORD) PagingData->BasePhysicalAddress;

    _VmWalkPagingTables(cr3,
                        BaseAddress,
                        Size,
                        _VmMapPage,
                        &ctx);
}

void
VmmUnmapMemoryEx(
    IN      PML4                    Cr3,
    IN      PVOID                   VirtualAddress,
    IN      QWORD                   Size,
    IN      BOOLEAN                 ReleaseMemory
    )
{
    VMM_MAP_UNMAP_PAGE_WALK_CONTEXT ctx = { 0 };

    if ((NULL == VirtualAddress) || (!IsAddressAligned(VirtualAddress, PAGE_SIZE)))
    {
        return;
    }

    if ((0 == Size) || (!IsAddressAligned(Size, PAGE_SIZE)))
    {
        return;
    }

    ctx.ReleaseMemory = ReleaseMemory;

    _VmWalkPagingTables(Cr3,
                        VirtualAddress,
                        Size,
                        _VmUnmapPage,
                        &ctx);
}

PTR_SUCCESS
PHYSICAL_ADDRESS
VmmGetPhysicalAddressEx(
    IN      PML4                    Cr3,
    IN      PVOID                   VirtualAddress,
    OUT_OPT BOOLEAN*                Accessed,
    OUT_OPT BOOLEAN*                Dirty
    )
{
    VMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT ctx = { 0 };

    ASSERT(NULL != VirtualAddress);
    ASSERT(IsAddressAligned(VirtualAddress, PAGE_SIZE));

    ctx.ClearAccessed = Accessed != NULL;
    ctx.ClearDirty = Dirty != NULL;

    _VmWalkPagingTables(Cr3,
                        VirtualAddress,
                        PAGE_SIZE,
                        _VmRetrievePhyAccess,
                        &ctx
                        );

    if (Accessed != NULL)
    {
        *Accessed = ctx.Accessed;
    }

    if (Dirty != NULL)
    {
        *Dirty = ctx.Dirty;
    }

    return ctx.PhysicalAddress;
}

_No_competing_thread_
STATUS
VmmPreparePagingData(
    void
    )
{
    QWORD ia32PatValues;
    BOOLEAN bResult;

    ia32PatValues = 0;
    bResult = FALSE;

    ia32PatValues = AsmReadMsr(IA32_PAT);
    bResult = _VmDeterminePatIndices(ia32PatValues,
                                     &m_vmmData.WriteBackIndex,
                                     &m_vmmData.UncacheableIndex
    );
    if (!bResult)
    {
        LOG_ERROR("_VmDeterminePatIndices failed!\n");
        return STATUS_PAT_LAYOUT_NOT_COMPATIBLE;
    }

    LOG("IA32_PAT: 0x%X\n", ia32PatValues);
    LOG("WbIndex: %u\n", m_vmmData.WriteBackIndex);
    LOG("UcIndex: %u\n", m_vmmData.UncacheableIndex);

    return STATUS_SUCCESS;
}

STATUS
VmmSetupPageTables(
    INOUT   PPAGING_DATA            PagingDataWhereToMap,
    OUT     PPAGING_DATA            PagingData,
    IN      PHYSICAL_ADDRESS        BasePhysicalAddress,
    IN      DWORD                   FramesReserved,
    IN      BOOLEAN                 KernelStructures
    )
{
    DWORD sizeReservedForPagingStructures;
    PVOID pBaseVirtualAddress;

    ASSERT(PagingDataWhereToMap != NULL);
    ASSERT(PagingData != NULL);
    ASSERT(BasePhysicalAddress != NULL);
    ASSERT(FramesReserved != 0);

    pBaseVirtualAddress = (PVOID) PA2VA(BasePhysicalAddress);

    ASSERT(FramesReserved <= MAX_DWORD / PAGE_SIZE);
    sizeReservedForPagingStructures = FramesReserved * PAGE_SIZE;
    PagingData->CurrentIndex = 1;
    PagingData->NumberOfFrames = FramesReserved;
    PagingData->BasePhysicalAddress = BasePhysicalAddress;
    PagingData->KernelSpace = KernelStructures;

    LOG_TRACE_VMM("Will setup paging tables at physical address: 0x%X\n", PagingData->BasePhysicalAddress);
    LOG_TRACE_VMM("BaseAddress: 0x%X\n", pBaseVirtualAddress);
    LOG_TRACE_VMM("Size of paging tables: 0x%x\n", sizeReservedForPagingStructures);

    VmmMapMemoryInternal(PagingDataWhereToMap,
                         PagingData->BasePhysicalAddress,
                         sizeReservedForPagingStructures,
                         pBaseVirtualAddress,
                         PAGE_RIGHTS_READWRITE,
                         TRUE,
                         FALSE
                         );
    LOG_TRACE_VMM("VmmMapMemoryInternal finished\n");

    if (PagingDataWhereToMap != PagingData)
    {
        memzero(pBaseVirtualAddress, PAGE_SIZE);
    }

    return STATUS_SUCCESS;
}

void
VmmChangeCr3(
    IN      PHYSICAL_ADDRESS        Pml4Base,
    IN_RANGE(PCID_FIRST_VALID_VALUE, PCID_TOTAL_NO_OF_VALUES - 1)
            PCID                    Pcid,
    IN      BOOLEAN                 Invalidate
    )
{
    ASSERT(IsAddressAligned(Pml4Base,PAGE_SIZE));
    ASSERT(PCID_IS_VALID(Pcid));
    AsmWriteCr3((Invalidate ? 0 : MOV_TO_CR3_DO_NOT_INVALIDATE_PCID_MAPPINGS) | (QWORD)Pml4Base | Pcid);
}

_No_competing_thread_
void
VmmInitReservationSystem(
    void
    )
{
    VmReservationSpaceFinishInit(&m_vmmData.VmmReservationSpace);
}

static
void
_VmmMapDescribedRegion(
    IN      PVOID                   BaseAddress,
    IN      PMDL                    Mdl,
    IN      PAGE_RIGHTS             Rights,
    IN_OPT  PPAGING_LOCK_DATA       PagingData
    )
{
    QWORD currentOffset = 0;

    ASSERT(BaseAddress != NULL);
    ASSERT(IsAddressAligned(BaseAddress, PAGE_SIZE));
    ASSERT(Mdl != NULL);

    for (DWORD i = 0;
         i < MdlGetNumberOfPairs(Mdl);
         ++i)
    {
        PHYSICAL_ADDRESS alignedPa;
        QWORD alignedPaSize;
        PMDL_TRANSLATION_PAIR pMdlPair;

        pMdlPair = MdlGetTranslationPair(Mdl, i);

        alignedPa = (PHYSICAL_ADDRESS)AlignAddressLower(pMdlPair->Address, PAGE_SIZE);
        alignedPaSize = AlignAddressUpper(pMdlPair->NumberOfBytes + AddressOffset(pMdlPair->Address, PAGE_SIZE), PAGE_SIZE);

        MmuMapMemoryInternal(alignedPa,
                             alignedPaSize,
                             Rights,
                             PtrOffset(BaseAddress, currentOffset),
                             FALSE,
                             FALSE,
                             PagingData);
        currentOffset += alignedPaSize;
    }
}

PTR_SUCCESS
PVOID
VmmAllocRegionEx(
    IN_OPT  PVOID                   BaseAddress,
    IN      QWORD                   Size,
    IN      VMM_ALLOC_TYPE          AllocType,
    IN      PAGE_RIGHTS             Rights,
    IN      BOOLEAN                 Uncacheable,
    IN_OPT  PFILE_OBJECT            FileObject,
    IN_OPT  PVMM_RESERVATION_SPACE  VaSpace,
    IN_OPT  PPAGING_LOCK_DATA       PagingData,
    IN_OPT  PMDL                    Mdl
    )
{
    PVOID pBaseAddress;
    QWORD alignedSize;
    STATUS status;
    PVMM_RESERVATION_SPACE pVaSpace;
    PHYSICAL_ADDRESS pa;

    ASSERT(Size != 0);
    ASSERT(IsFlagOn(AllocType, VMM_ALLOC_TYPE_COMMIT | VMM_ALLOC_TYPE_RESERVE));
    ASSERT(Mdl == NULL || IsBooleanFlagOn(AllocType, VMM_ALLOC_TYPE_NOT_LAZY));
    ASSERT(!IsBooleanFlagOn(AllocType, VMM_ALLOC_TYPE_ZERO));
    ASSERT((Mdl == NULL) || (FileObject == NULL));

    status = STATUS_SUCCESS;
    pBaseAddress = NULL;
    pa = NULL;
    alignedSize = 0;

    pVaSpace = (VaSpace == NULL) ? &m_vmmData.VmmReservationSpace : VaSpace;
    ASSERT(pVaSpace != NULL);

    __try
    {
        status = VmReservationSpaceAllocRegion(pVaSpace,
                                               BaseAddress,
                                               Size,
                                               AllocType,
                                               Rights,
                                               Uncacheable,
                                               FileObject,
                                               &pBaseAddress,
                                               &alignedSize);
        if (!SUCCEEDED(status))
        {
            LOG_FUNC_ERROR("VmReservationSpaceAllocRegion", status);
            __leave;
        }
        ASSERT(NULL != pBaseAddress);

        if (IsBooleanFlagOn(AllocType, VMM_ALLOC_TYPE_NOT_LAZY))
        {
            ASSERT(IsBooleanFlagOn(AllocType, VMM_ALLOC_TYPE_COMMIT));

            if (Mdl != NULL)
            {
            
                ASSERT(Mdl->ByteCount <= alignedSize);

                _VmmMapDescribedRegion(pBaseAddress, Mdl, Rights, PagingData);
            }
            else
            {
                ASSERT(alignedSize / PAGE_SIZE <= MAX_DWORD);
                DWORD noOfFrames = (DWORD)(alignedSize / PAGE_SIZE);

                pa = PmmReserveMemory(noOfFrames);
                if (NULL == pa)
                {
                    LOG_ERROR("PmmReserverMemory failed!\n");
                    __leave;
                }

                MmuMapMemoryInternal(pa,
                                     alignedSize,
                                     Rights,
                                     pBaseAddress,
                                     TRUE,
                                     Uncacheable,
                                     PagingData
                );
                if (FileObject != NULL)
                {
                    QWORD fileOffset;
                    QWORD bytesRead;
                    fileOffset = 0;

                    status = IoReadFile(FileObject,
                                        alignedSize,
                                        &fileOffset,
                                        pBaseAddress,
                                        &bytesRead);
                    if (!SUCCEEDED(status))
                    {
                        LOG_FUNC_ERROR("IoReadFile", status);
                        __leave;
                    }

                    LOG_TRACE_VMM("File size is 0x%X, bytes read are 0x%X\n", alignedSize, bytesRead);

                    // zero the rest of the file
                    ASSERT(alignedSize - bytesRead <= MAX_DWORD);
                    memzero(PtrOffset(pBaseAddress, bytesRead), (DWORD)(alignedSize - bytesRead));
                }
            }
        }

    }
    __finally
    {
        if (!SUCCEEDED(status))
        {
            LOG_ERROR("We failed with status 0x%x\n", status);

            if (pBaseAddress != NULL)
            {
                PVOID pAlignedAddress;

                VmReservationSpaceFreeRegion(pVaSpace,
                                             pBaseAddress,
                                             0,
                                             VMM_FREE_TYPE_RELEASE,
                                             &pAlignedAddress,
                                             &alignedSize
                                             );
                ASSERT(pAlignedAddress == pBaseAddress);
                pBaseAddress = NULL;

                if (pa != NULL)
                {
                    MmuUnmapMemoryEx(pAlignedAddress, (DWORD) alignedSize, TRUE, PagingData);
                    pa = NULL;
                }
            }
            ASSERT(pa == NULL);
        }
        else
        {
            if (IsBooleanFlagOn(Rights, PAGE_RIGHTS_EXECUTE | PAGE_RIGHTS_WRITE))
            {
                LOG_WARNING("Successfully mapped W+X memory at 0x%X of size 0x%X\n",
                            pBaseAddress, alignedSize);
            }
        }
    }

    return pBaseAddress;
}

void
VmmFreeRegionEx(
    IN      PVOID                   Address,
    _When_(VMM_FREE_TYPE_RELEASE == FreeType, _Reserved_)
    _When_(VMM_FREE_TYPE_RELEASE != FreeType, IN)
            QWORD                   Size,
    IN      VMM_FREE_TYPE           FreeType,
    IN      BOOLEAN                 Release,
    IN_OPT  PVMM_RESERVATION_SPACE  VaSpace,
    IN_OPT  PPAGING_LOCK_DATA       PagingData
    )
{
    PVOID alignedAddress;
    QWORD alignedSize;

    ASSERT(Address != NULL);
    ASSERT(IsBooleanFlagOn( FreeType, VMM_FREE_TYPE_RELEASE ) ^ IsBooleanFlagOn(FreeType, VMM_FREE_TYPE_DECOMMIT ));
    ASSERT((IsBooleanFlagOn(FreeType, VMM_FREE_TYPE_RELEASE) && (Size == 0))
           || (IsBooleanFlagOn(FreeType, VMM_FREE_TYPE_DECOMMIT) && (Size != 0)));

    alignedAddress = NULL;
    alignedSize = 0;

    VmReservationSpaceFreeRegion((VaSpace == NULL) ? &m_vmmData.VmmReservationSpace : VaSpace,
                                 Address,
                                 Size,
                                 FreeType,
                                 &alignedAddress,
                                 &alignedSize);

    if (IsFlagOn(FreeType, VMM_FREE_TYPE_DECOMMIT | VMM_FREE_TYPE_RELEASE ))
    {
        ASSERT( NULL != alignedAddress);
        ASSERT( 0 != alignedSize);

        LOG_TRACE_VMM("Will free %U bytes of memory starting from VA: 0x%X\n", alignedSize, alignedAddress );
        MmuUnmapMemoryEx(alignedAddress,
                         alignedSize,
                         Release,
                         PagingData);
    }
}

BOOLEAN
VmmSolvePageFault(
    IN      PVOID                   FaultingAddress,
    IN      PAGE_RIGHTS             RightsRequested,
    IN      PPAGING_LOCK_DATA       PagingData
    )
{
    BOOLEAN bSolvedPageFault;
    BOOLEAN bAccessValid;
    STATUS status;
    PPCPU pCpu;
    PAGE_RIGHTS pageRights;
    BOOLEAN uncacheable;
    PFILE_OBJECT pBackingFile;
    QWORD fileOffset;
    BOOLEAN bKernelAddress;
    QWORD bytesReadFromFile;

    ASSERT(INTR_OFF == CpuIntrGetState());
    ASSERT(PagingData != NULL);
    if (NULL == (PVOID) AlignAddressLower(FaultingAddress, PAGE_SIZE))
    {
        return FALSE;
    }

    bKernelAddress = _VmIsKernelAddress(FaultingAddress);

    if (bKernelAddress && !PagingData->Data.KernelSpace)
    {
        LOG_TRACE_VMM("User code should not access KM pages!\n");
        return FALSE;
    }
    else if (!bKernelAddress && PagingData->Data.KernelSpace)
    {
        LOG_ERROR("Kernel code should not access UM pages!\n");
        return FALSE;
    }

    bSolvedPageFault = FALSE;
    bAccessValid = FALSE;
    status = STATUS_SUCCESS;
    pCpu = GetCurrentPcpu();
    pageRights = 0;
    uncacheable = FALSE;
    pBackingFile = NULL;
    fileOffset = 0;
    bytesReadFromFile = 0;

    bAccessValid = VmReservationCanAddressBeAccessed(_VmmRetrieveReservationSpaceForAddress(FaultingAddress),
                                                     FaultingAddress,
                                                     RightsRequested,
                                                     &pageRights,
                                                     &uncacheable,
                                                     &pBackingFile,
                                                     &fileOffset);

    __try
    {
        if (bAccessValid)
        {
            PHYSICAL_ADDRESS pa;
            PVOID alignedAddress;

            pa = PmmReserveMemory(1);
            ASSERT(NULL != pa);

            alignedAddress = (PVOID)AlignAddressLower(FaultingAddress, PAGE_SIZE);
            MmuMapMemoryInternal(pa,
                                 PAGE_SIZE,
                                 pageRights,
                                 alignedAddress,
                                 TRUE,
                                 uncacheable,
                                 PagingData
                                 );

            if (pBackingFile != NULL)
            {
                LOGL("Will read data from file 0x%X and offset 0x%X\n", pBackingFile, fileOffset);

                status = IoReadFile(pBackingFile,
                                    PAGE_SIZE,
                                    &fileOffset,
                                    alignedAddress,
                                    &bytesReadFromFile);
                if (!SUCCEEDED(status))
                {
                    LOG_FUNC_ERROR("IoReadFile", status);
                    __leave;
                }

                LOGL("Bytes read 0x%X\n", bytesReadFromFile);
                ASSERT(bytesReadFromFile <= PAGE_SIZE);
            }

    
            if (bytesReadFromFile != PAGE_SIZE)
            {
                AsmWriteCr0(AsmReadCr0() & ~CR0_WP);
                memzero(PtrOffset(alignedAddress, bytesReadFromFile), PAGE_SIZE - (DWORD)bytesReadFromFile);
                AsmWriteCr0(AsmReadCr0() | CR0_WP);
            }

            if (NULL != pCpu)
            {
                pCpu->PageFaults = pCpu->PageFaults + 1;
            }

            if (!bKernelAddress && PagingData != NULL) {
                PTHREAD pThread = GetCurrentThread();
                if (pThread != NULL && pThread->Process != NULL && pThread->Process->PageAccessTracker != NULL) {
                    QWORD alignedAddrValue = (QWORD)AlignAddressLower(FaultingAddress, PAGE_SIZE);
                    PageAccessTrackerIncrementAccess(pThread->Process->PageAccessTracker, alignedAddrValue);
                }
            }

            bSolvedPageFault = TRUE;
        }
    }
    __finally
    {

    }

    return bSolvedPageFault;
}

PVMM_RESERVATION_SPACE
VmmRetrieveReservationSpaceForSystemProcess(
    void
    )
{
    return &m_vmmData.VmmReservationSpace;
}

STATUS
VmmCreateVirtualAddressSpace(
    OUT_PTR struct _VMM_RESERVATION_SPACE** ReservationSpace,
    IN      QWORD                           ReservationMetadataSize,
    IN      PVOID                           StartOfVirtualAddressSpace
    )
{
    STATUS status;
    PVMM_RESERVATION_SPACE pProcessVaHeader;
    PVOID pReservationMetadataStart;

    if (ReservationSpace == NULL)
    {
        return STATUS_INVALID_PARAMETER1;
    }

    if (ReservationSpace == 0)
    {
        return STATUS_INVALID_PARAMETER2;
    }

    if (StartOfVirtualAddressSpace == NULL)
    {
        return STATUS_INVALID_PARAMETER3;
    }

    status = STATUS_SUCCESS;
    pProcessVaHeader = NULL;
    pReservationMetadataStart = NULL;

    __try
    {
        pProcessVaHeader = ExAllocatePoolWithTag(PoolAllocateZeroMemory, sizeof(VMM_RESERVATION_SPACE), HEAP_PROCESS_TAG, 0);
        if (pProcessVaHeader == NULL)
        {
            status = STATUS_INSUFFICIENT_MEMORY;
            LOG_FUNC_ERROR_ALLOC("ExAllocatePoolWithTag", sizeof(VMM_RESERVATION_SPACE));
            __leave;
        }

        pReservationMetadataStart = VmmAllocRegionEx(NULL,
                                                     ReservationMetadataSize,
                                                     VMM_ALLOC_TYPE_RESERVE | VMM_ALLOC_TYPE_COMMIT,
                                                     PAGE_RIGHTS_READWRITE,
                                                     FALSE,
                                                     NULL,
                                                     NULL,
                                                     NULL,
                                                     NULL);
        if (pReservationMetadataStart == NULL)
        {
            status = STATUS_INSUFFICIENT_MEMORY;
            LOG_FUNC_ERROR_ALLOC("VmmAllocRegionEx", ReservationMetadataSize);
            __leave;
        }

        VmReservationSpaceInit(pReservationMetadataStart,
                               StartOfVirtualAddressSpace,
                               ReservationMetadataSize,
                               pProcessVaHeader);
        VmReservationSpaceFinishInit(pProcessVaHeader);
    }
    __finally
    {
        if (!SUCCEEDED(status))
        {
            if (pReservationMetadataStart != NULL)
            {
                VmmFreeRegion(pReservationMetadataStart, 0, VMM_FREE_TYPE_RELEASE);
                pReservationMetadataStart = NULL;
            }

            if (pProcessVaHeader != NULL)
            {
                ExFreePoolWithTag(pProcessVaHeader, HEAP_PROCESS_TAG);
                pProcessVaHeader = NULL;
            }
        }
        else
        {
            *ReservationSpace = pProcessVaHeader;
        }
    }

    return status;
}

void
VmmDestroyVirtualAddressSpace(
    _Pre_valid_ _Post_ptr_invalid_
        struct _VMM_RESERVATION_SPACE*      ReservationSpace
    )
{
    ASSERT(ReservationSpace != NULL);

    if (ReservationSpace->ReservationList != NULL)
    {
      
        VmmFreeRegion(ReservationSpace->ReservationList, 0, VMM_FREE_TYPE_RELEASE);
        ReservationSpace->ReservationList = NULL;
    }

    RwSpinlockDestroy(&ReservationSpace->ReservationLock);

    ExFreePoolWithTag(ReservationSpace, HEAP_PROCESS_TAG);
}

STATUS
VmmIsBufferValid(
    IN          PVOID                               Buffer,
    IN          QWORD                               BufferSize,
    IN          PAGE_RIGHTS                         RightsRequested,
    IN          PVMM_RESERVATION_SPACE              ReservationSpace,
    IN          BOOLEAN                             KernelAccess
    )
{
    STATUS status;
    PAGE_RIGHTS rightsGranted;

    ASSERT(Buffer != NULL);
    ASSERT(BufferSize != 0);
    ASSERT(ReservationSpace != NULL);

    if (!KernelAccess && _VmIsKernelRange(Buffer, BufferSize))
    {
       
        LOG_TRACE_VMM("Usermode code should not be accessing kernel memory between 0x%X -> 0x%X\n",
                  BufferSize, PtrOffset(BufferSize, BufferSize - 1));
        return STATUS_MEMORY_PREVENTS_USERMODE_ACCESS;
    }

    status = VmReservationReturnRightsForAddress(ReservationSpace,
                                                 Buffer,
                                                 BufferSize,
                                                 &rightsGranted);
    if (!SUCCEEDED(status))
    {
        LOG_TRACE_VMM("VmReservationReturnRightsForAddress", status);
        return status;
    }

    if (!IsBooleanFlagOn(rightsGranted, RightsRequested))
    {
        LOG_ERROR("The VA space has paging rights of 0x%x, but we requested 0x%x. Will certainly not allow!\n",
                  rightsGranted, RightsRequested);
        return STATUS_MEMORY_INSUFFICIENT_ACCESS_RIGHTS;
    }

    return STATUS_SUCCESS;
}

static
void
_VmSetupPagingStructure(
    IN      PPAGING_DATA            PagingData,
    IN      PVOID                   PagingStructure
    )
{
    PHYSICAL_ADDRESS physicalAddr;
    PTE_MAP_FLAGS flags = { 0 };

    ASSERT(NULL != PagingData);
    ASSERT(NULL != PagingStructure);

    physicalAddr = _VmRetrieveNextPhysicalAddressForPagingStructure(PagingData);
    flags.Writable = TRUE;
    flags.Executable = TRUE;
    flags.PagingStructure = TRUE;
    flags.UserAccess = !PagingData->KernelSpace;
    PteMap(PagingStructure, physicalAddr, flags);

    PageInvalidateTlb((PVOID)PA2VA(physicalAddr));
    memzero((PVOID)PA2VA(physicalAddr), PAGE_SIZE);
}

static
BOOL_SUCCESS
BOOLEAN
_VmDeterminePatIndices(
    IN      QWORD                   PatValues,
    OUT     PBYTE                   WbIndex,
    OUT     PBYTE                   UcIndex
    )
{
    BOOLEAN bFoundWb;
    BOOLEAN bFoundUc;
    PBYTE patArrayValue;

    ASSERT( NULL != WbIndex );
    ASSERT( NULL != UcIndex );

    bFoundWb = bFoundUc = FALSE;
    patArrayValue = (PBYTE) &PatValues;

    for (BYTE i = 0; i < sizeof(QWORD); ++i)
    {
        if (MemoryCachingStrongUncacheable == patArrayValue[i] )
        {
            if (!bFoundUc)
            {
                bFoundUc = TRUE;
                *UcIndex = i;
            }
        }
        else if (MemoryCachingWriteBack == patArrayValue[i])
        {
            if( !bFoundWb)
            {
                bFoundWb = TRUE;
                *WbIndex = i;
            }
        }
    }

    return bFoundWb && bFoundUc;
}

static
void
_VmWalkPagingTables(
    IN      PML4                        Cr3,
    IN      PVOID                       BaseAddress,
    IN      QWORD                       Size,
    IN      PFUNC_PageWalkCallback      WalkCallback,
    IN_OPT  PVOID                       Context
    )
{

    for(QWORD offset = 0;
        offset < Size;
        offset = offset + PAGE_SIZE)
    {
        WORD offsets[4];
        BOOLEAN bContinue;
        PVOID currentVa;
        PHYSICAL_ADDRESS curStructPa;
        currentVa = PtrOffset(BaseAddress, offset);

        offsets[0] = MASK_PML4_OFFSET(currentVa);
        offsets[1] = MASK_PDPTE_OFFSET(currentVa);
        offsets[2] = MASK_PDE_OFFSET(currentVa);
        offsets[3] = MASK_PTE_OFFSET(currentVa);

        bContinue = FALSE;

        curStructPa = (PHYSICAL_ADDRESS)(Cr3.Pcide.PhysicalAddress << SHIFT_FOR_PHYSICAL_ADDR);

        for (BYTE i = PAGING_TABLES_FIRST_LEVEL;
             i <= PAGING_TABLES_LAST_LEVEL;
             ++i)
        {
            PT_ENTRY* pCurrentEntry;

            pCurrentEntry = (PT_ENTRY*)PA2VA(curStructPa);

            pCurrentEntry = &(pCurrentEntry[offsets[i-1]]);

            if (!WalkCallback(Cr3,
                              pCurrentEntry,
                              currentVa,
                              i,
                              Context))
            {
                bContinue = TRUE;
                break;
            }

            if (i != PAGING_TABLES_LAST_LEVEL)
            {
                ASSERT(((PD_ENTRY_PT*)pCurrentEntry)->PageSize == 0);
            }

            curStructPa = PteGetPhysicalAddress(pCurrentEntry);
        }

        if (bContinue)
        {
            continue;
        }
    }
}

static
BOOLEAN
(CDECL _VmMapPage)(
    IN      PML4                    Cr3,
    IN      PVOID                   PageTable,
    IN      PVOID                   VirtualAddress,
    IN      BYTE                    PageLevel,
    IN_OPT  PVOID                   Context
    )
{
    PVMM_MAP_UNMAP_PAGE_WALK_CONTEXT pPageContext;

    UNREFERENCED_PARAMETER(Cr3);

    ASSERT(PageTable != NULL);
    ASSERT(VirtualAddress != NULL);
    ASSERT(PAGING_TABLES_FIRST_LEVEL <= PageLevel && PageLevel <= PAGING_TABLES_LAST_LEVEL);

    pPageContext = (PVMM_MAP_UNMAP_PAGE_WALK_CONTEXT) Context;
    ASSERT(pPageContext != NULL);

    if (PteIsPresent(PageTable) &&
        !((PageLevel == PAGING_TABLES_LAST_LEVEL) && pPageContext->Invalidate))
    {
        return TRUE;
    }

    if (PageLevel == PAGING_TABLES_LAST_LEVEL)
    {
        PHYSICAL_ADDRESS physAddr = (PHYSICAL_ADDRESS)(PtrOffset(pPageContext->PhysicalAddressBase,
                                                       PtrDiff(VirtualAddress, pPageContext->VirtualAddressBase)));
        PTE_MAP_FLAGS flags = { 0 };

        flags.Executable = IsBooleanFlagOn(pPageContext->PageRights, PAGE_RIGHTS_EXECUTE);
        flags.Writable = IsBooleanFlagOn(pPageContext->PageRights, PAGE_RIGHTS_WRITE);
        flags.PatIndex = pPageContext->Uncacheable ? m_vmmData.UncacheableIndex : m_vmmData.WriteBackIndex;
        flags.GlobalPage = pPageContext->PagingData->KernelSpace;
        flags.UserAccess = !pPageContext->PagingData->KernelSpace;

        PteMap(PageTable, physAddr, flags);

        PageInvalidateTlb(VirtualAddress);
    }
    else
    {
       
        _VmSetupPagingStructure(pPageContext->PagingData, PageTable);
    }
    return TRUE;
}

static
BOOLEAN
(CDECL _VmUnmapPage)(
    IN      PML4                    Cr3,
    IN      PVOID                   PageTable,
    IN      PVOID                   VirtualAddress,
    IN      BYTE                    PageLevel,
    IN_OPT  PVOID                   Context
    )
{
    PVMM_MAP_UNMAP_PAGE_WALK_CONTEXT pPageContext;

    UNREFERENCED_PARAMETER(Cr3);

    ASSERT(PageTable != NULL);
    ASSERT(VirtualAddress != NULL);
    ASSERT(PAGING_TABLES_FIRST_LEVEL <= PageLevel && PageLevel <= PAGING_TABLES_LAST_LEVEL);

    pPageContext = (PVMM_MAP_UNMAP_PAGE_WALK_CONTEXT) Context;
    ASSERT(pPageContext != NULL);

    if (!PteIsPresent(PageTable))
    {
        return FALSE;
    }

    if (PageLevel == PAGING_TABLES_LAST_LEVEL)
    {
        PHYSICAL_ADDRESS pa = PteGetPhysicalAddress(PageTable);

        PteUnmap(PageTable);

        PageInvalidateTlb(VirtualAddress);

        if (pPageContext->ReleaseMemory)
        {
            MmuReleaseMemory(pa, 1);
        }
    }
    return TRUE;
}

static
BOOLEAN
(CDECL _VmRetrievePhyAccess)(
    IN      PML4                    Cr3,
    IN      PVOID                   PageTable,
    IN      PVOID                   VirtualAddress,
    IN      BYTE                    PageLevel,
    IN_OPT  PVOID                   Context
    )
{
    PVMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT pPageContext;
    BOOLEAN bContinue;

    UNREFERENCED_PARAMETER(Cr3);

    ASSERT(PageTable != NULL);
    ASSERT(VirtualAddress != NULL);
    ASSERT(PAGING_TABLES_FIRST_LEVEL <= PageLevel && PageLevel <= PAGING_TABLES_LAST_LEVEL);

    pPageContext = (PVMM_RETRIEVE_PHYS_ACCESS_PAGE_WALK_CONTEXT) Context;
    ASSERT(pPageContext != NULL);

    bContinue = TRUE;

    if (!PteIsPresent(PageTable))
    {
        pPageContext->PhysicalAddress = NULL;
        return FALSE;
    }

    if (PageLevel < PAGING_TABLES_LAST_LEVEL - 1)
    {
        return TRUE;
    }

    __try
    {
        if (PageLevel == PAGING_TABLES_LAST_LEVEL - 1)
        {
            PD_ENTRY_2MB* pPdEntry = (PD_ENTRY_2MB*) PageTable;

            if (pPdEntry->PageSize == 1)
            {
                pPageContext->PhysicalAddress = PtrOffset(PteLargePageGetPhysicalAddress(PageTable),
                                                          AddressOffset(VirtualAddress, PAGE_2MB_OFFSET + 1));

                bContinue = FALSE;
                __leave;
            }
        }
        else
        {
            ASSERT(PageLevel == PAGING_TABLES_LAST_LEVEL);

            pPageContext->PhysicalAddress = PteGetPhysicalAddress(PageTable);
            bContinue = FALSE;
            __leave;
        }
    }
    __finally
    {
        if (!bContinue)
        {
            BOOLEAN bInvalidatePage = FALSE;
            PT_ENTRY* pPtEntry = (PT_ENTRY*)PageTable;

            pPageContext->Accessed = (BOOLEAN) pPtEntry->Accessed;
            pPageContext->Dirty = (BOOLEAN) pPtEntry->Dirty;

            if (pPageContext->ClearAccessed)
            {
                pPtEntry->Accessed = FALSE;
                bInvalidatePage = TRUE;
            }

            if (pPageContext->ClearDirty)
            {
                pPtEntry->Dirty = FALSE;
                bInvalidatePage = TRUE;
            }

            if (bInvalidatePage)
            {
               
                PageInvalidateTlb(VirtualAddress);

             
            }
        }
    }

    return bContinue;
}