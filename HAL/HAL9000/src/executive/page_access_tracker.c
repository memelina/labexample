#include "HAL9000.h"
#include "page_access_tracker.h"
#include "process_internal.h"
#include "thread.h"
#include "synch.h"
#include "rtc.h"

PPAGE_TRACKING_DATA
PageAccessTrackerAlloc(
    void
    )
{
    PPAGE_TRACKING_DATA tracker;

    tracker = ExAllocatePoolWithTag(0, sizeof(PAGE_TRACKING_DATA), HEAP_TEMP_TAG, 0);
    if (tracker == NULL) {
        return NULL;
    }

    memzero(tracker, sizeof(PAGE_TRACKING_DATA));

    tracker->Pages = ExAllocatePoolWithTag(0, sizeof(PAGE_ACCESS_INFO) * MAX_TRACKED_PAGES, HEAP_TEMP_TAG, 0);
    if (tracker->Pages == NULL) {
        ExFreePoolWithTag(tracker, HEAP_TEMP_TAG);
        return NULL;
    }

    memzero(tracker->Pages, sizeof(PAGE_ACCESS_INFO) * MAX_TRACKED_PAGES);

    tracker->PageCount = 0;
    tracker->LastLogTickCount = RtcGetTickCount();

    SpinlockInit(&tracker->AccessLock);

    return tracker;
}

void
PageAccessTrackerFree(
    IN      PPAGE_TRACKING_DATA     Tracker
    )
{
    if (Tracker == NULL) {
        return;
    }

    if (Tracker->Pages != NULL) {
        ExFreePoolWithTag(Tracker->Pages, HEAP_TEMP_TAG);
    }

    ExFreePoolWithTag(Tracker, HEAP_TEMP_TAG);
}

void
PageAccessTrackerAdd(
    IN      PPAGE_TRACKING_DATA     Tracker,
    IN      QWORD                   VirtualAddress,
    IN      QWORD                   PhysicalAddress
    )
{
    INTR_STATE oldState;

    if (Tracker == NULL || Tracker->PageCount >= MAX_TRACKED_PAGES) {
        return;
    }

    SpinlockAcquire(&Tracker->AccessLock, &oldState);

    if (Tracker->PageCount < MAX_TRACKED_PAGES) {
        Tracker->Pages[Tracker->PageCount].VirtualAddress = VirtualAddress;
        Tracker->Pages[Tracker->PageCount].PhysicalAddress = PhysicalAddress;
        Tracker->Pages[Tracker->PageCount].AccessCount = 0;
        Tracker->PageCount++;
    }

    SpinlockRelease(&Tracker->AccessLock, oldState);
}

void
PageAccessTrackerIncrementAccess(
    IN      PPAGE_TRACKING_DATA     Tracker,
    IN      QWORD                   VirtualAddress
    )
{
    DWORD i;
    INTR_STATE oldState;

    if (Tracker == NULL) {
        return;
    }

    SpinlockAcquire(&Tracker->AccessLock, &oldState);

    for (i = 0; i < Tracker->PageCount; i++) {
        if (Tracker->Pages[i].VirtualAddress == VirtualAddress) {
            Tracker->Pages[i].AccessCount++;
            break;
        }
    }

    SpinlockRelease(&Tracker->AccessLock, oldState);
}

void
PageAccessTrackerLogAndReset(
    IN      PPAGE_TRACKING_DATA     Tracker
    )
{
    DWORD i;
    INTR_STATE oldState;

    if (Tracker == NULL) {
        return;
    }

    SpinlockAcquire(&Tracker->AccessLock, &oldState);

    for (i = 0; i < Tracker->PageCount; i++) {
        if (Tracker->Pages[i].AccessCount > 0) {
            LOG("Page VA: 0x%llX PA: 0x%llX AccessCount: %llu\n",
                Tracker->Pages[i].VirtualAddress,
                Tracker->Pages[i].PhysicalAddress,
                Tracker->Pages[i].AccessCount);
            Tracker->Pages[i].AccessCount = 0;
        }
    }

    Tracker->LastLogTickCount = RtcGetTickCount();

    SpinlockRelease(&Tracker->AccessLock, oldState);
}
