#ifndef JB_SERIAL_H
#define JB_SERIAL_H

/** @file serial.h
 * Host serial I/O and USB serial enumeration for Linux and Windows.
 * Enable JHBASE_HOST and link jb::host.
 */
#include "jb/status.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** An owned serial port. Serialize all operations on the same handle. */
typedef struct jb_serial jb_serial_t;

/** Identity reported by the OS for a USB serial port. */
typedef struct jb_serial_usb_port {
  const char *device;        /**< UTF-8 device path or COM name, accepted by jb_serial_open. */
  const char *serial_number; /**< UTF-8 USB serial number, or NULL when unavailable. */
  uint16_t vid;              /**< USB vendor ID. */
  uint16_t pid;              /**< USB product ID. */
} jb_serial_usb_port_t;

/** Receive one port. The record and strings are valid only during the call.
 * Return HAL_OK to continue or another status to stop. A callback must not
 * throw across the C API. */
typedef hal_status_t (*jb_serial_usb_port_fn)(void *context, const jb_serial_usb_port_t *port);

/** Visit present USB serial ports in unspecified order, without opening them.
 * A device with several serial interfaces can yield several ports with the
 * same VID, PID and serial number. Devices may appear or disappear during a call.
 * @param visit Required callback.
 * @param context Passed unchanged to visit. May be NULL.
 * @return HAL_OK even if no port is present, HAL_EINVAL for a NULL callback,
 * the first non-HAL_OK callback status, or a system error. */
hal_status_t jb_serial_usb_visit(jb_serial_usb_port_fn visit, void *context);

/** Open an 8N1 port with flow control disabled. Use an absolute device path
 * on Linux or a COM name on Windows. Linux uses an advisory exclusive lock
 * compatible with pyserial. Windows requests exclusive access from the OS.
 * Baud must be positive and supported. Set *port to NULL on failure. */
hal_status_t jb_serial_open(const char *device, uint32_t baud, jb_serial_t **port);

/** Set DTR and RTS. A driver without modem control can reject this request. */
hal_status_t jb_serial_set_lines(jb_serial_t *port, bool dtr, bool rts);

/** Read or write up to size bytes. HAL_OK reports a positive count for a
 * nonempty buffer, which may be shorter than size. A zero-byte transfer
 * succeeds. Timeout is in milliseconds, at most INT32_MAX. A zero timeout
 * polls on reads and returns HAL_EAGAIN if no data is ready. A nonempty write
 * requires a positive timeout. A positive timeout with no progress returns
 * HAL_ETIMEOUT. The count is initialized to zero, including on error. */
hal_status_t jb_serial_read(jb_serial_t *port, void *data, size_t size, uint32_t timeout_ms,
                            size_t *count);
hal_status_t jb_serial_write(jb_serial_t *port, const void *data, size_t size, uint32_t timeout_ms,
                             size_t *count);

/** Close and release the port. NULL is accepted. */
void jb_serial_close(jb_serial_t *port);

#ifdef __cplusplus
}
#endif

#endif
