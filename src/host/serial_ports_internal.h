#ifndef JB_SERIAL_PORTS_INTERNAL_H
#define JB_SERIAL_PORTS_INTERNAL_H

/* The enumeration reproduces pyserial 3.5 serial.tools.list_ports. The
 * helpers below are platform neutral so that the tests can check them on
 * every host. */

#include "jb/serial.h"
#include <wchar.h>

/* The DCB fields of a valid format as pyserial sets them: ByteSize, Parity
 * (NOPARITY 0, ODDPARITY 1, EVENPARITY 2), fParity and StopBits (ONESTOPBIT 0,
 * TWOSTOPBITS 2). */
typedef struct jb_serial_win_frame {
  uint8_t byte_size;
  uint8_t parity;
  uint8_t stop_bits;
  bool check_parity;
} jb_serial_win_frame_t;

jb_serial_win_frame_t jb_serial_win_frame(const jb_serial_format_t *format);

#ifndef _WIN32
/* The termios CSIZE, PARENB, PARODD and CSTOPB bits of a valid format, as
 * pyserial sets them. */
unsigned jb_serial_linux_frame(const jb_serial_format_t *format);
#endif

/* Python str.strip() of UTF-8 text. False for invalid UTF-8. */
bool jb_serial_python_strip(const char *text, size_t length, size_t *start, size_t *stripped);

/* ListPortInfo.usb_info(): "USB VID:PID=..." with SER= and LOCATION= for
 * the fields that are not NULL. *text is allocated with malloc. */
hal_status_t jb_serial_usb_info(const jb_serial_port_info_t *port, char **text);

/* ListPortInfo.usb_description(), with "None" for a missing product when
 * the port has an interface string, as Python formats it. *text is
 * allocated with malloc. */
hal_status_t jb_serial_usb_description(const jb_serial_port_info_t *port, const char *name,
                                       char **text);

/* A match of pyserial's Windows pattern
 * VID_([0-9a-f]{4})(&PID_([0-9a-f]{4}))?(&MI_(\d{2}))?(\\(.*))? (re.I, search). */
typedef struct jb_serial_usb_id {
  uint16_t vid;
  uint16_t pid;
  bool has_pid;
  bool has_interface;
  unsigned interface_number;
  const wchar_t *instance; /* Text after the backslash, or NULL. */
  size_t instance_length;  /* Up to a line feed, which (.*) does not match. */
} jb_serial_usb_id_t;

bool jb_serial_win_usb_id(const wchar_t *id, jb_serial_usb_id_t *match);

/* pyserial's VID_([0-9a-f]{4})\+PID_([0-9a-f]{4})(\+(\w+))? (re.I, search). */
bool jb_serial_win_ftdi_id(const wchar_t *id, uint16_t *vid, uint16_t *pid, const wchar_t **serial,
                           size_t *serial_length);

/* re.match(r'^\w+$') on a device instance ID, whose characters are ASCII. */
bool jb_serial_win_word(const wchar_t *text, size_t length);

/* The location pyserial builds from the first string of SPDRP_LOCATION_PATHS
 * and the interface number of the last composite function it saw in the
 * device class (NULL for none). *present is false where pyserial sets none. */
hal_status_t jb_serial_win_location(const wchar_t *paths, const unsigned *interface_number,
                                    char *location, size_t capacity, bool *present);

typedef enum jb_serial_win_parent {
  JB_SERIAL_WIN_PARENT_OK,
  JB_SERIAL_WIN_PARENT_NONE, /* The node has no parent. */
  JB_SERIAL_WIN_PARENT_ERROR
} jb_serial_win_parent_t;

enum { JB_SERIAL_WIN_ID_CAPACITY = 250 }; /* pyserial's buffer, in characters */

/* Find the parent of a device node and its device instance ID. */
typedef jb_serial_win_parent_t (*jb_serial_win_parent_fn)(void *context, uintptr_t node,
                                                          uintptr_t *parent,
                                                          wchar_t id[JB_SERIAL_WIN_ID_CAPACITY]);

/* get_parent_serial_number(): the USB serial number of the closest parent
 * with the same VID and PID. The result can be empty. HAL_EIO where pyserial
 * raises an exception. */
hal_status_t jb_serial_win_parent_serial(uintptr_t node, uint16_t vid, bool has_pid, uint16_t pid,
                                         jb_serial_win_parent_fn parent, void *context,
                                         wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY]);

#ifndef _WIN32
enum { JB_SERIAL_PATH_CAPACITY = 4096 };

/* Python 3.12 os.path.realpath(path) (strict=False) of an absolute path:
 * symbolic links that cannot be resolved leave the rest of the path as it
 * is. HAL_EOVERFLOW for a result that does not fit or more than 40 links. */
hal_status_t jb_serial_python_realpath(const char *path, char resolved[JB_SERIAL_PATH_CAPACITY]);

/* Enumerate the ports of dev_path against the sysfs tty class directory. */
hal_status_t jb_serial_linux_visit(const char *dev_path, const char *tty_class,
                                   jb_serial_port_fn visit, void *context);
#endif

#endif
