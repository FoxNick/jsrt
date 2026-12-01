#ifndef __JSRT_STD_PERFORMANCE_H__
#define __JSRT_STD_PERFORMANCE_H__

#include "../runtime.h"

void JSRT_RuntimeSetupStdPerformance(JSRT_Runtime* rt);

// Returns the current high-resolution time in milliseconds, relative to the
// performance time origin (same basis as performance.now()). Available to other
// std modules (e.g. Event.timeStamp, PerformanceMark entries).
double JSRT_PerformanceNowMs(void);

#endif