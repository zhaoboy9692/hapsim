#pragma once
#ifdef __cplusplus
extern "C" {
#endif

typedef struct OH_PreferencesOption OH_PreferencesOption;

OH_PreferencesOption *OH_PreferencesOption_Create(void);
int OH_PreferencesOption_SetFileName(OH_PreferencesOption *option, const char *fileName);
int OH_PreferencesOption_Destroy(OH_PreferencesOption *option);

#ifdef __cplusplus
}
#endif
