#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  OH_HUKS_SUCCESS = 0,
  OH_HUKS_ALG_AES = 20,
  OH_HUKS_AES_KEY_SIZE_256 = 256,
  OH_HUKS_TAG_ALGORITHM = (2u << 28) | 1u,
  OH_HUKS_TAG_KEY_SIZE = (2u << 28) | 3u,
};

struct OH_Huks_Result {
  int32_t errorCode;
  const char *errorMsg;
  uint8_t *data;
};

struct OH_Huks_Blob {
  uint32_t size;
  uint8_t *data;
};

struct OH_Huks_Param {
  uint32_t tag;
  union {
    bool boolParam;
    int32_t int32Param;
    uint32_t uint32Param;
    uint64_t uint64Param;
    struct OH_Huks_Blob blob;
  };
};

struct OH_Huks_ParamSet {
  uint32_t paramSetSize;
  uint32_t paramsCnt;
  struct OH_Huks_Param params[];
};

struct OH_Huks_Result OH_Huks_InitParamSet(struct OH_Huks_ParamSet **paramSet);
struct OH_Huks_Result OH_Huks_AddParams(struct OH_Huks_ParamSet *paramSet,
                                        const struct OH_Huks_Param *params, uint32_t paramCnt);
struct OH_Huks_Result OH_Huks_BuildParamSet(struct OH_Huks_ParamSet **paramSet);
void OH_Huks_FreeParamSet(struct OH_Huks_ParamSet **paramSet);
struct OH_Huks_Result OH_Huks_GetParam(const struct OH_Huks_ParamSet *paramSet,
                                       uint32_t tag, struct OH_Huks_Param **param);

#ifdef __cplusplus
}
#endif
