#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int32_t OH_AbilityRuntime_ApplicationContextGetBundleName(char *buffer, int32_t bufferSize,
                                                          int32_t *writeLength);

#ifdef __cplusplus
}
#endif
