#pragma once
#ifdef __cplusplus
extern "C" {
#endif

const char *OH_GetProductModel(void);
const char *OH_GetBrand(void);
const char *OH_GetDistributionOSName(void);
const char *OH_GetOSFullName(void);
const char *OH_GetVersionId(void);
int OH_GetSdkApiVersion(void);

#ifdef __cplusplus
}
#endif
