#ifndef _WIN32
#define _GNU_SOURCE /* the platform layer calls accept4 */
#endif

#include "jb/socket_host.h"
#include "../socket_platform.h"

#ifndef _WIN32
#include <netdb.h>
#endif

static void host_lock(void *context) { jb_mutex_lock((jb_mutex_t *)context); }

static void host_unlock(void *context) { jb_mutex_unlock((jb_mutex_t *)context); }

static uint32_t host_now_ms(void *context) {
  (void)context;
  return (uint32_t)jb_monotonic_ms();
}

static hal_status_t host_ready(void *context) {
  (void)context;
#ifdef _WIN32
  static jb_mutex_t start_lock = JB_MUTEX_INIT;
  static bool started;
  jb_mutex_lock(&start_lock);
  if (!started) {
    WSADATA data;
    started = WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }
  const bool result = started;
  jb_mutex_unlock(&start_lock);
  return result ? HAL_OK : HAL_EIO;
#else
  return HAL_OK;
#endif
}

const jb_socket_hooks_t jb_socket_host_hooks = {host_lock, host_unlock, host_now_ms, host_ready};

static hal_status_t resolver_status(int result) {
  switch (result) {
  case 0:
    return HAL_OK;
  case EAI_AGAIN:
    return HAL_EAGAIN;
  case EAI_MEMORY:
    return HAL_ENOMEM;
  case EAI_NONAME:
#if defined(EAI_NODATA) && EAI_NODATA != EAI_NONAME
  case EAI_NODATA:
#endif
#ifdef EAI_ADDRFAMILY
  case EAI_ADDRFAMILY:
#endif
#ifdef _WIN32
  case WSANO_DATA:
#endif
    return HAL_ENOENT;
  case EAI_FAMILY:
    return HAL_EUNSUPPORTED;
  default:
    return HAL_EIO;
  }
}

/* Read the address of a node; false for a family without support and for an
 * address that an earlier node has already named. A host database may list one
 * address several times. */
static bool new_address(const struct addrinfo *head, const struct addrinfo *node,
                        jb_net_endpoint_t *out) {
  if (jb_native_endpoint_from(out, node->ai_addr, (size_t)node->ai_addrlen) != HAL_OK)
    return false;
  out->port = 0u;
  for (const struct addrinfo *earlier = head; earlier != node; earlier = earlier->ai_next) {
    jb_net_endpoint_t seen;
    if (jb_native_endpoint_from(&seen, earlier->ai_addr, (size_t)earlier->ai_addrlen) == HAL_OK &&
        jb_net_same_address(&seen, out))
      return false;
  }
  return true;
}

hal_status_t jb_net_resolve(jb_socket_pool_t *pool, const char *hostname, jb_net_family_t family,
                            jb_net_endpoint_t *results, size_t capacity, size_t *out_count) {
  hal_status_t status = jb_net_resolve_check(hostname, family, results, capacity, out_count);
  if (status == HAL_OK)
    status = pool != NULL ? pool->hooks->ready(pool->context) : HAL_EINVAL;
  if (status != HAL_OK)
    return status;
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = jb_native_family(family);
  /* Without a socket type every address comes once for each type. */
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *addresses = NULL;
  status = resolver_status(getaddrinfo(hostname, NULL, &hints, &addresses));
  if (status != HAL_OK)
    return status;
  jb_net_endpoint_t address;
  size_t count = 0u;
  for (const struct addrinfo *node = addresses; node != NULL; node = node->ai_next)
    count += new_address(addresses, node, &address) ? 1u : 0u;
  *out_count = count;
  if (count > capacity)
    status = HAL_EOVERFLOW;
  for (const struct addrinfo *node = addresses; status == HAL_OK && node != NULL;
       node = node->ai_next) {
    if (new_address(addresses, node, &address))
      *results++ = address;
  }
  freeaddrinfo(addresses);
  return status;
}
