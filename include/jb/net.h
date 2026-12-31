#ifndef JB_NET_H
#define JB_NET_H

/** @file net.h
 * Network address type shared by the servers, their transports and sockets.
 * The fields and values are those of hal_net_endpoint_t in JaszczurHAL.
 */
#include "jb/abi.h"
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Bytes of an IPv4 address. */
#define JB_NET_IPV4_BYTES 4u

/** Bytes of an IPv6 address and capacity of jb_net_endpoint_t::addr. */
#define JB_NET_IPV6_BYTES 16u

/** Timeout of a call that waits without a limit. */
#define JB_NET_TIMEOUT_FOREVER UINT32_MAX

/** Address family. The values do not depend on the AF_* numbers of the system. */
typedef enum {
  JB_NET_AF_UNSPEC = 0, /**< Unspecified or not yet bound. */
  JB_NET_AF_INET = 2,   /**< IPv4. */
  JB_NET_AF_INET6 = 10  /**< IPv6. */
} jb_net_family_t;

/** Address, port and IPv6 scope of one end of a connection. */
typedef struct {
  jb_net_family_t family;          /**< Address family. */
  uint8_t addr[JB_NET_IPV6_BYTES]; /**< Address bytes in network order. */
  uint8_t addr_len;                /**< Meaningful bytes of addr. */
  uint16_t port;                   /**< Port in host order. */
  uint32_t scope_id;               /**< IPv6 interface scope, else zero. */
} jb_net_endpoint_t;

/* -fshort-enums (the ARM EABI default) stores the family in one byte. */
JB_STATIC_ASSERT(JB_ALIGNOF(jb_net_endpoint_t) == JB_ALIGNOF(uint32_t) &&
                     offsetof(jb_net_endpoint_t, addr) == sizeof(jb_net_family_t) &&
                     offsetof(jb_net_endpoint_t, port) ==
                         ((sizeof(jb_net_family_t) + JB_NET_IPV6_BYTES + 2u) & ~(size_t)1u) &&
                     offsetof(jb_net_endpoint_t, scope_id) ==
                         ((offsetof(jb_net_endpoint_t, port) + 5u) & ~(size_t)3u) &&
                     sizeof(jb_net_endpoint_t) == offsetof(jb_net_endpoint_t, scope_id) + 4u,
                 "jb requires natural jb_net_endpoint_t layout");

/** Tell whether two endpoints name the same address, whatever their ports are.
 * @param first Endpoint; NULL never equals anything.
 * @param second Endpoint; NULL never equals anything.
 * @return true for the same family, address bytes and, for IPv6, scope.
 */
static inline bool jb_net_same_address(const jb_net_endpoint_t *first,
                                       const jb_net_endpoint_t *second) {
  return first != NULL && second != NULL && first->family == second->family &&
         first->addr_len == second->addr_len && first->addr_len <= sizeof(first->addr) &&
         (first->family != JB_NET_AF_INET6 || first->scope_id == second->scope_id) &&
         memcmp(first->addr, second->addr, first->addr_len) == 0;
}

#ifdef __cplusplus
}
#endif

#endif
