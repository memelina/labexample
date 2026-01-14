#pragma once

#include "synch.h"

#define MAX_TRACKED_PAGES 1024

typedef struct _PAGE_ACCESS_INFO {
    QWORD VirtualAddress;
    QWORD PhysicalAddress;
    QWORD AccessCount;
} PAGE_ACCESS_INFO, *PPAGE_ACCESS_INFO;

typedef struct _PAGE_TRACKING_DATA {
    PPAGE_ACCESS_INFO Pages;
    DWORD PageCount;
    QWORD LastLogTickCount;
    SPINLOCK AccessLock;
} PAGE_TRACKING_DATA, *PPAGE_TRACKING_DATA;

PPAGE_TRACKING_DATA
PageAccessTrackerAlloc(
    void
    );

void
PageAccessTrackerFree(
    IN      PPAGE_TRACKING_DATA     Tracker
    );

void
PageAccessTrackerAdd(
    IN      PPAGE_TRACKING_DATA     Tracker,
    IN      QWORD                   VirtualAddress,
    IN      QWORD                   PhysicalAddress
    );

void
PageAccessTrackerIncrementAccess(
    IN      PPAGE_TRACKING_DATA     Tracker,
    IN      QWORD                   VirtualAddress
    );

void
PageAccessTrackerLogAndReset(
    IN      PPAGE_TRACKING_DATA     Tracker
    );
