#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <database/preferences/oh_preferences_option.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OH_Preferences OH_Preferences;

OH_Preferences *OH_Preferences_Open(OH_PreferencesOption *option, int *errCode);
int OH_Preferences_Close(OH_Preferences *preference);
int OH_Preferences_SetBool(OH_Preferences *preference, const char *key, bool value);
int OH_Preferences_GetBool(OH_Preferences *preference, const char *key, bool *value);
int OH_Preferences_SetString(OH_Preferences *preference, const char *key, const char *value);
int OH_Preferences_GetString(OH_Preferences *preference, const char *key, char **value, uint32_t *valueLen);
void OH_Preferences_FreeString(char *string);

#ifdef __cplusplus
}
#endif
