#include "HAL9000.h"

#include "bootinfo.h"

#include "system.h"
#include "cmd_interpreter.h"
#include "common_lib.h"
#include "hal_assert.h"
#include "synch.h"
#include "cpumu.h"

#include "display.h"
#include "log.h"
#include "print.h"
#include "cal_annotate.h"
#include "cal_assembly.h"
#include "cal_atomic.h"

int _fltused = 1;

void
MS_ABI
Entry64(
    IN  int                       argc,
    IN  HAL_BOOT_INFORMATION*     argv
    )
{
    STATUS status;
    COMMON_LIB_INIT initSettings;

    if (!IS_STACK_ALIGNED) AsmHalt();

    status = STATUS_SUCCESS;
    memzero(&initSettings, sizeof(COMMON_LIB_INIT));

    initSettings.Size = sizeof(COMMON_LIB_INIT);
    initSettings.AssertFunction = Hal9000Assert;

    CpuMuPreinit();

    status = CpuMuSetMonitorFilterSize(sizeof(MONITOR_LOCK));
    initSettings.MonitorSupport = SUCCEEDED(status);

    status = CommonLibInit(&initSettings);
    if (!SUCCEEDED(status))
    {
     
        AsmHalt();
    }
    if (argc != 1 || argv == NULL)
    {
        AsmHalt();
    }

    if (!SUCCEEDED(ValidateHalBootInformation(argv)))
    {
        AsmHalt();
    }

    gVirtualToPhysicalOffset = argv->VirtualToPhysicalOffset;
    gAcpiRsdpAddress = argv->AcpiRsdp;
    SystemPreinit(argv);

    status = SystemInit(argv);

    ASSERT(SUCCEEDED(status));

    LOGL("InitSystem executed successfully\n");

#ifdef TST
    TestRunAllFunctional();
    TestRunAllPerformance();
    KeyboardResetSystem();
#endif

    CmdRun();
    SystemUninit();

    AsmHalt();
}