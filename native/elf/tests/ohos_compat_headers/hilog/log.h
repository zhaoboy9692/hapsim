#pragma once
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  LOG_APP = 0,
} LogType;

typedef enum {
  LOG_DEBUG = 3,
  LOG_INFO = 4,
  LOG_WARN = 5,
  LOG_ERROR = 6,
  LOG_FATAL = 7,
} LogLevel;

int OH_LOG_Print(LogType type, LogLevel level, unsigned int domain, const char *tag,
                 const char *fmt, ...);

#ifdef __cplusplus
}
#endif
