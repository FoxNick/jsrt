#ifndef __JSRT_STD_STREAMS_H__
#define __JSRT_STD_STREAMS_H__

#include "../runtime.h"

void JSRT_RuntimeSetupStdStreams(JSRT_Runtime* rt);

void JSRT_StreamsInitCompressionStream(JSRT_Runtime* rt);
void JSRT_StreamsInitDecompressionStream(JSRT_Runtime* rt);

#endif