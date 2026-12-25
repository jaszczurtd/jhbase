#ifndef JB_SERIAL_H
#define JB_SERIAL_H

/** @file serial.h
 * Host serial I/O and serial port enumeration for Linux and Windows.
 * Enable JHBASE_HOST and link jb::host.
 */
#include "jb/status.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** An owned serial port. Serialize all operations on the same handle. */
typedef struct jb_serial jb_serial_t;

/** One serial port with the fields of pyserial 3.5
 * `serial.tools.list_ports.comports()`. Each string is UTF-8 and holds the
 * value pyserial reports for the same port, or is NULL where pyserial reports
 * None. */
typedef struct jb_serial_port_info {
  /** `/dev` path on Linux or the PortName of the device on Windows, which is
   * empty when the device has none. */
  const char *device;
  const char *description; /**< Short name of the port, `n/a` when unknown. */
  /** Hardware summary, `n/a` when unknown. NULL for a Linux PNP port without
   * an `id` attribute. */
  const char *hwid;
  const char *serial_number; /**< USB serial number; it can be empty. */
  const char *location;      /**< USB location, such as `3-2.1:1.0`. */
  const char *manufacturer;  /**< USB manufacturer string, Windows SPDRP_MFG. */
  const char *product;       /**< USB product string; NULL on Windows. */
  const char *interface;     /**< USB interface string; NULL on Windows. */
  /** Windows only: bus-reported description of the USB device whose VID, PID
   * and serial number the port reports. It is the USB product string, which
   * the port itself does not carry on Windows. NULL elsewhere and when empty. */
  const char *bus_description;
  uint16_t vid; /**< USB vendor ID, valid when has_vid. */
  uint16_t pid; /**< USB product ID, valid when has_pid. */
  bool has_vid; /**< pyserial reports a vendor ID. */
  bool has_pid; /**< pyserial reports a product ID. */
} jb_serial_port_info_t;

/** Receive one port. The record and strings are valid only during the call.
 * Return HAL_OK to continue or another status to stop. A callback must not
 * throw across the C API. */
typedef hal_status_t (*jb_serial_port_fn)(void *context, const jb_serial_port_info_t *port);

/** Visit the serial ports pyserial 3.5 `comports()` lists, in unspecified
 * order, without opening them. Linux lists the /dev entries named ttyS*,
 * ttyUSB*, ttyXRUSB*, ttyACM*, ttyAMA*, rfcomm* and ttyAP* whose sysfs device
 * is not a platform device. Windows lists the Ports and Modem class devices
 * without an LPT PortName. A device with several serial interfaces can yield
 * several ports with the same VID, PID and serial number. Devices may appear
 * or disappear during a call.
 *
 * Where pyserial raises an exception for the whole list, Linux skips only the
 * port: a USB port whose bNumInterfaces, idVendor or idProduct cannot be read,
 * or whose ID is not a hexadecimal number from 0 through 0xFFFF, and a /dev
 * link to a PNP port without an `id` attribute. Text that is not valid UTF-8
 * on Linux or UTF-16 on Windows counts as missing, and a device name that is
 * not valid skips the port.
 * @param visit Required callback.
 * @param context Passed unchanged to visit. May be NULL.
 * @return HAL_OK even if no port is present, HAL_EINVAL for a NULL callback,
 * the first non-HAL_OK callback status, or a system error. */
hal_status_t jb_serial_visit(jb_serial_port_fn visit, void *context);

/** Open an 8N1 port with flow control disabled. Use an absolute device path
 * on Linux or a COM name on Windows. Linux uses an advisory exclusive lock
 * compatible with pyserial. Windows requests exclusive access from the OS.
 * Baud must be positive and supported. Set *port to NULL on failure. */
hal_status_t jb_serial_open(const char *device, uint32_t baud, jb_serial_t **port);

/** Parity bit of a serial frame. */
typedef enum {
  JB_SERIAL_PARITY_NONE,
  JB_SERIAL_PARITY_EVEN,
  JB_SERIAL_PARITY_ODD
} jb_serial_parity_t;

/** Line speed and frame of a port, as baudrate, bytesize, parity and
 * stopbits in pyserial. */
typedef struct jb_serial_format {
  uint32_t baud;     /**< Bits per second, positive. */
  uint8_t data_bits; /**< 5 to 8. */
  jb_serial_parity_t parity;
  uint8_t stop_bits; /**< 1 or 2. */
} jb_serial_format_t;

/** Change the line speed and frame of an open port, as pyserial does when a
 * setting changes: the port stays open and DTR, RTS, flow control and the
 * hangup setting keep their state. The receiver passes a byte with a parity
 * error on unchanged, as pyserial does. A USB bridge applies the setting to
 * its own UART. HAL_EINVAL for a NULL argument or a field out of range, and
 * for a format the driver rejects, such as 5 data bits with 2 stop bits on
 * Windows. */
hal_status_t jb_serial_set_format(jb_serial_t *port, const jb_serial_format_t *format);

/** Set DTR and RTS. A driver without modem control can reject this request. */
hal_status_t jb_serial_set_lines(jb_serial_t *port, bool dtr, bool rts);

/** Choose whether the last close of the port lowers DTR and RTS: the HUPCL
 * flag on Linux, which is usually set. With hangup false the lines keep their
 * state after jb_serial_close. Windows has no such setting and returns
 * HAL_EUNSUPPORTED. */
hal_status_t jb_serial_set_hangup(jb_serial_t *port, bool hangup);

/** Read or write up to size bytes. HAL_OK reports a positive count for a
 * nonempty buffer, which may be shorter than size. A zero-byte transfer
 * succeeds. Timeout is in milliseconds, at most INT32_MAX. A zero timeout
 * polls on reads and returns HAL_EAGAIN if no data is ready. A nonempty write
 * requires a positive timeout. A positive timeout with no progress returns
 * HAL_ETIMEOUT. A transfer that fails after moving bytes returns HAL_OK with
 * their count, and the next call reports the failure. The count is
 * initialized to zero, including on error. */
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
