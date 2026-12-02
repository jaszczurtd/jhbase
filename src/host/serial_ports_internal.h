#ifndef JB_SERIAL_PORTS_INTERNAL_H
#define JB_SERIAL_PORTS_INTERNAL_H

#include "jb/serial.h"

#ifdef _WIN32
#include <wchar.h>

typedef struct jb_serial_pnp_id {
  uint16_t vid;
  uint16_t pid;
  bool usb_device;
  const wchar_t *instance;
} jb_serial_pnp_id_t;

/* Recognize the USB and FTDIBUS identities of a Windows COM devnode. */
bool jb_serial_pnp_id(const wchar_t *id, jb_serial_pnp_id_t *parsed);

/* "COM", up to eight digits, and the terminator. */
enum { JB_SERIAL_COM_CAPACITY = 12 };

typedef bool (*jb_serial_win_read_name_fn)(void *context, bool attached,
                                           wchar_t value[JB_SERIAL_COM_CAPACITY]);

/* Read PortName first. The Modem class can also store its COM name in AttachedTo. */
bool jb_serial_win_port_name(bool modem, jb_serial_win_read_name_fn read_name, void *context,
                             char name[JB_SERIAL_COM_CAPACITY]);
#else
enum { JB_USB_SERIAL_CAPACITY = 512 };

/* tty_dir is an open entry under /sys/class/tty. The serial uses caller storage. */
hal_status_t jb_serial_usb_linux_metadata(int tty_dir, jb_serial_usb_port_t *port,
                                          char serial[JB_USB_SERIAL_CAPACITY]);

/* Enumerate the given sysfs tty class directory against /dev. */
hal_status_t jb_serial_usb_linux_visit(const char *tty_path, jb_serial_usb_port_fn visit,
                                       void *context);
#endif

#endif
