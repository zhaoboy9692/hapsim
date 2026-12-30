#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  HITRACE_FLAG_DEFAULT = 0,
  HITRACE_FLAG_INCLUDE_ASYNC = 1 << 0,
} HiTrace_Flag;

typedef struct {
  uint64_t hi;
  uint64_t lo;
} HiTraceId;

void OH_HiTrace_StartTrace(const char *name);
void OH_HiTrace_FinishTrace(void);
HiTraceId OH_HiTrace_BeginChain(const char *name, int flags);
void OH_HiTrace_EndChain(void);
bool OH_HiTrace_IsIdValid(const HiTraceId *id);

#ifdef __cplusplus
}
#endif
