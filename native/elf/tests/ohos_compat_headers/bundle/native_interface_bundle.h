#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  char *bundleName;
  char *fingerprint;
} OH_NativeBundle_ApplicationInfo;

typedef struct {
  char *bundleName;
  char *moduleName;
  char *abilityName;
} OH_NativeBundle_ElementName;

OH_NativeBundle_ApplicationInfo OH_NativeBundle_GetCurrentApplicationInfo(void);
OH_NativeBundle_ElementName OH_NativeBundle_GetMainElementName(void);
char *OH_NativeBundle_GetAppId(void);
bool OH_NativeBundle_IsDebugMode(bool *isDebugMode);

#ifdef __cplusplus
}
#endif
