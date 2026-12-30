#pragma once
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  QOS_BACKGROUND = 0,
  QOS_UTILITY = 1,
  QOS_DEFAULT = 2,
  QOS_USER_INITIATED = 3,
  QOS_DEADLINE_REQUEST = 4,
  QOS_USER_INTERACTIVE = 5,
} QoS_Level;

int OH_QoS_SetThreadQoS(QoS_Level level);
int OH_QoS_ResetThreadQoS(void);
int OH_QoS_GetThreadQoS(QoS_Level *level);

#ifdef __cplusplus
}
#endif
