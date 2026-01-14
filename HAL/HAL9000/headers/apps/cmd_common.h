#pragma once

#include "cal_annotate.h"
#include "cal_warning.h"


MSVC_WARNING_DISABLE(28208)
MSVC_WARNING_DISABLE(28250)
MSVC_WARNING_DISABLE(28251)
MSVC_WARNING_DISABLE(28253)

typedef
void
(CDECL FUNC_GenericCommand)(
    IN      QWORD           NumberOfParameters,
    ...
    );

typedef FUNC_GenericCommand*    PFUNC_GenericCommand;
