// Decompresses big reads of a WUA in the processor's spare time (see decode_workers.cpp).
#pragma once
#include "wua.h"
#include <stdint.h>

bool decodeWorkersStart(); // false: out of memory
void decodeWorkersStop();
int decodeWorkersRun(void *, const WuaJob *jobs, int count); // a WuaDecodeFn; one call at a time
void decodeWorkersStats(uint32_t *batches, uint32_t *boosts, uint32_t *longestMs);
