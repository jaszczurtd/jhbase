#ifndef JB_SOCKET_HOST_H
#define JB_SOCKET_HOST_H

/** @file socket_host.h
 * Hooks of jb/socket.h for Linux and Windows programs, and the name lookup of
 * the system. Enable JHBASE_HOST and link jb::host.
 */
#include "jb/socket.h"
#include "jb/thread.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Hooks of a pool in a host program. The context is a required jb_mutex_t
 * that only this pool uses. The clock is jb_monotonic_ms(), and the ready hook
 * starts Winsock once for the process; it then stays started. */
extern const jb_socket_hooks_t jb_socket_host_hooks;

/** Look a name up. The call waits for the system, possibly for many seconds,
 * and cannot be interrupted.
 * @param pool Prepared pool; the lookup takes none of its sockets.
 * @param hostname Name, or an IPv4 or IPv6 literal.
 * @param family JB_NET_AF_UNSPEC for both families, or one family.
 * @param results Receives every address once, with port 0; NULL only when
 *        capacity is zero.
 * @param capacity Number of results that fit.
 * @param out_count Receives the number of addresses, also with HAL_EOVERFLOW.
 * @return HAL_OK, HAL_EINVAL, HAL_EOVERFLOW when the results do not fit and
 *         none was written, HAL_ENOENT for an unknown name, HAL_EAGAIN for a
 *         temporary failure, HAL_ENOMEM, HAL_EUNSUPPORTED, HAL_EIO, or the
 *         status of the ready hook.
 */
hal_status_t jb_net_resolve(jb_socket_pool_t *pool, const char *hostname, jb_net_family_t family,
                            jb_net_endpoint_t *results, size_t capacity, size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif
