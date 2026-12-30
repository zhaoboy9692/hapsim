#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  TEL_RADIO_SUCCESS = 0,
  TEL_REG_STATE_IN_SERVICE = 1,
};

typedef struct {
  char longOperatorName_[64];
  char shortOperatorName_[64];
  char plmnNumeric_[6];
  bool isRoaming_;
  int32_t regState_;
  int32_t cfgTech_;
  int32_t nsaState_;
  bool isCaActive_;
  bool isEmergency_;
} Telephony_NetworkState;

int32_t OH_Telephony_GetNetworkState(Telephony_NetworkState *state);

#ifdef __cplusplus
}
#endif
