#pragma once
#include <netdb.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  NETCONN_BEARER_CELLULAR = 0,
  NETCONN_BEARER_WIFI = 1,
  NETCONN_BEARER_ETHERNET = 3,
} NetConn_NetBearerType;

typedef struct {
  int32_t netId;
} NetConn_NetHandle;

typedef struct {
  uint32_t linkUpBandwidthKbps;
  uint32_t linkDownBandwidthKbps;
  int32_t netCaps[32];
  int32_t netCapsSize;
  int32_t bearerTypes[32];
  int32_t bearerTypesSize;
} NetConn_NetCapabilities;

int32_t OH_NetConn_HasDefaultNet(int32_t *hasDefaultNet);
int32_t OH_NetConn_GetDefaultNet(NetConn_NetHandle *netHandle);
int32_t OH_NetConn_GetNetCapabilities(NetConn_NetHandle *netHandle, NetConn_NetCapabilities *netAllCapabilities);
int32_t OH_NetConn_GetAddrInfo(char *host, char *serv, struct addrinfo *hint,
                               struct addrinfo **res, int32_t netId);
int32_t OH_NetConn_FreeDnsResult(struct addrinfo *res);

#ifdef __cplusplus
}
#endif
