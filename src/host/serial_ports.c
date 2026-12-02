#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "filesystem_internal.h"
#include "jb/array.h"
#include "serial_ports_internal.h"
#include <string.h>

static int hex_digit(uint32_t digit) {
  if (digit >= '0' && digit <= '9')
    return (int)(digit - '0');
  if (digit >= 'A' && digit <= 'F')
    return (int)(digit - 'A') + 10;
  if (digit >= 'a' && digit <= 'f')
    return (int)(digit - 'a') + 10;
  return -1;
}

#ifdef _WIN32
#include <windows.h>

#include <cfgmgr32.h>
#include <devguid.h>
#include <setupapi.h>

enum { SERIAL_CAPACITY = 3 * MAX_DEVICE_ID_LEN };

static bool win_hex_id(const wchar_t *text, uint16_t *value) {
  unsigned number = 0;
  for (size_t i = 0; i < 4; ++i) {
    const int digit = hex_digit(text[i]);
    if (digit < 0)
      return false;
    number = number * 16u + (unsigned)digit;
  }
  *value = (uint16_t)number;
  return true;
}

bool jb_serial_pnp_id(const wchar_t *id, jb_serial_pnp_id_t *parsed) {
  const bool usb = _wcsnicmp(id, L"USB\\VID_", 8) == 0;
  const bool ftdi = _wcsnicmp(id, L"FTDIBUS\\VID_", 12) == 0;
  if (!usb && !ftdi)
    return false;
  const wchar_t *vid = id + (usb ? 8 : 12);
  jb_serial_pnp_id_t result = {0};
  if (!win_hex_id(vid, &result.vid) || _wcsnicmp(vid + 4, usb ? L"&PID_" : L"+PID_", 5) != 0 ||
      !win_hex_id(vid + 9, &result.pid))
    return false;
  const wchar_t *part = vid + 13;
  if (*part != L'\\' && *part != L'\0' && *part != (usb ? L'&' : L'+'))
    return false;
  result.usb_device = usb;
  while (*part == L'&') {
    if (_wcsnicmp(part, L"&MI_", 4) == 0)
      result.usb_device = false;
    part += 1 + wcscspn(part + 1, L"&\\");
  }
  const wchar_t *instance = wcschr(part, L'\\');
  if (result.usb_device && instance != NULL && instance[1] != L'\0')
    result.instance = instance + 1;
  *parsed = result;
  return true;
}

static bool usb_serial_number(DEVINST node, const wchar_t *instance, char *serial) {
  ULONG capabilities = 0;
  ULONG size = sizeof capabilities;
  return instance != NULL &&
         CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_CAPABILITIES, NULL, &capabilities, &size,
                                           0) == CR_SUCCESS &&
         (capabilities & CM_DEVCAP_UNIQUEID) != 0 &&
         WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, instance, -1, serial, SERIAL_CAPACITY,
                             NULL, NULL) > 0;
}

static const char *win_serial(DEVINST node, jb_serial_pnp_id_t identity, char *serial) {
  if (identity.usb_device)
    return usb_serial_number(node, identity.instance, serial) ? serial : NULL;
  /* The composite function or FTDI bus node can have its own instance suffix. */
  DEVINST parent;
  while (CM_Get_Parent(&parent, node, 0) == CR_SUCCESS) {
    wchar_t id[MAX_DEVICE_ID_LEN];
    jb_serial_pnp_id_t device;
    if (CM_Get_Device_IDW(parent, id, COUNTOF(id), 0) != CR_SUCCESS ||
        !jb_serial_pnp_id(id, &device) || device.vid != identity.vid || device.pid != identity.pid)
      break;
    if (device.usb_device)
      return usb_serial_number(parent, device.instance, serial) ? serial : NULL;
    node = parent;
  }
  return NULL;
}

typedef struct win_port_device {
  HDEVINFO set;
  SP_DEVINFO_DATA *device;
} win_port_device_t;

static bool win_read_port_name(void *context, bool attached,
                               wchar_t value[JB_SERIAL_COM_CAPACITY]) {
  const win_port_device_t *port_device = context;
  HKEY key = SetupDiOpenDevRegKey(port_device->set, port_device->device, DICS_FLAG_GLOBAL, 0,
                                  attached ? DIREG_DRV : DIREG_DEV, KEY_QUERY_VALUE);
  if (key == INVALID_HANDLE_VALUE)
    return false;
  DWORD bytes = JB_SERIAL_COM_CAPACITY * sizeof *value;
  const LSTATUS status = RegGetValueW(key, NULL, attached ? L"AttachedTo" : L"PortName",
                                      RRF_RT_REG_SZ, NULL, value, &bytes);
  RegCloseKey(key);
  return status == ERROR_SUCCESS;
}

static bool win_com_name(const wchar_t *value, char *name) {
  if (_wcsnicmp(value, L"COM", 3) != 0 || value[3] < L'1' || value[3] > L'9')
    return false;
  size_t end = 3;
  for (; value[end] != L'\0'; ++end) {
    if (value[end] < L'0' || value[end] > L'9')
      return false;
    name[end] = (char)value[end];
  }
  memcpy(name, "COM", 3);
  name[end] = '\0';
  return true;
}

bool jb_serial_win_port_name(bool modem, jb_serial_win_read_name_fn read_name, void *context,
                             char name[JB_SERIAL_COM_CAPACITY]) {
  wchar_t value[JB_SERIAL_COM_CAPACITY];
  return (read_name(context, false, value) && win_com_name(value, name)) ||
         (modem && read_name(context, true, value) && win_com_name(value, name));
}

static hal_status_t visit_class(const GUID *class_id, jb_serial_usb_port_fn visit, void *context) {
  HDEVINFO set = SetupDiGetClassDevsW(class_id, NULL, NULL, DIGCF_PRESENT);
  if (set == INVALID_HANDLE_VALUE)
    return jb_fs_native_status(GetLastError());
  const bool modem = IsEqualGUID(class_id, &GUID_DEVCLASS_MODEM);
  hal_status_t status = HAL_OK;
  for (DWORD i = 0; status == HAL_OK; ++i) {
    SP_DEVINFO_DATA device = {0};
    device.cbSize = sizeof device;
    if (!SetupDiEnumDeviceInfo(set, i, &device)) {
      const DWORD error = GetLastError();
      status = error == ERROR_NO_MORE_ITEMS ? HAL_OK : jb_fs_native_status(error);
      break;
    }
    wchar_t id[MAX_DEVICE_ID_LEN];
    jb_serial_pnp_id_t identity;
    char name[JB_SERIAL_COM_CAPACITY];
    char serial[SERIAL_CAPACITY];
    win_port_device_t port_device = {set, &device};
    if (CM_Get_Device_IDW(device.DevInst, id, COUNTOF(id), 0) != CR_SUCCESS ||
        !jb_serial_pnp_id(id, &identity) ||
        !jb_serial_win_port_name(modem, win_read_port_name, &port_device, name))
      continue;
    const jb_serial_usb_port_t port = {name, win_serial(device.DevInst, identity, serial),
                                       identity.vid, identity.pid};
    status = visit(context, &port);
  }
  SetupDiDestroyDeviceInfoList(set);
  return status;
}

hal_status_t jb_serial_usb_visit(jb_serial_usb_port_fn visit, void *context) {
  if (visit == NULL)
    return HAL_EINVAL;
  const hal_status_t status = visit_class(&GUID_DEVCLASS_PORTS, visit, context);
  return status == HAL_OK ? visit_class(&GUID_DEVCLASS_MODEM, visit, context) : status;
}

#else
#include "jb/utf8.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static hal_status_t usb_errno(int error) {
  if (error == ENODEV || error == ENXIO)
    return HAL_ENOENT;
  return jb_fs_native_status((uint32_t)error);
}

static hal_status_t read_attribute(int dir, const char *name, char *text, size_t capacity) {
  const int file = openat(dir, name, O_RDONLY | O_CLOEXEC);
  if (file < 0)
    return usb_errno(errno);
  size_t length = 0;
  hal_status_t status = HAL_OK;
  while (length < capacity) {
    const ssize_t count = read(file, text + length, capacity - length);
    if (count < 0) {
      if (errno == EINTR)
        continue;
      status = usb_errno(errno);
      break;
    }
    if (count == 0)
      break;
    length += (size_t)count;
  }
  close(file);
  if (status != HAL_OK)
    return status;
  if (length == capacity || memchr(text, '\0', length) != NULL)
    return HAL_EPROTO;
  if (length > 0 && text[length - 1] == '\n')
    --length;
  text[length] = '\0';
  return HAL_OK;
}

static hal_status_t linux_hex_id(int dir, const char *name, uint16_t *value) {
  char text[16];
  const hal_status_t status = read_attribute(dir, name, text, sizeof text);
  if (status != HAL_OK)
    return status == HAL_EPROTO ? HAL_ENOENT : status;
  if (strlen(text) != 4)
    return HAL_ENOENT;
  unsigned number = 0;
  for (size_t i = 0; i < 4; ++i) {
    const int digit = hex_digit((unsigned char)text[i]);
    if (digit < 0)
      return HAL_ENOENT;
    number = number * 16u + (unsigned)digit;
  }
  *value = (uint16_t)number;
  return HAL_OK;
}

static hal_status_t linux_check_device_number(int tty_dir, dev_t node) {
  char number[32];
  const hal_status_t status = read_attribute(tty_dir, "dev", number, sizeof number);
  if (status != HAL_OK)
    return status == HAL_EPROTO ? HAL_ENOENT : status;
  char expected[sizeof number];
  (void)snprintf(expected, sizeof expected, "%u:%u", major(node), minor(node));
  return strcmp(number, expected) == 0 ? HAL_OK : HAL_ENOENT;
}

hal_status_t jb_serial_usb_linux_metadata(int tty_dir, jb_serial_usb_port_t *port,
                                          char serial[JB_USB_SERIAL_CAPACITY]) {
  const int device = openat(tty_dir, "device", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (device < 0)
    return usb_errno(errno);
  char subsystem[128];
  const ssize_t count = readlinkat(device, "subsystem", subsystem, sizeof subsystem - 1);
  if (count < 0 || (size_t)count == sizeof subsystem - 1) {
    const hal_status_t status = count < 0 ? usb_errno(errno) : HAL_ENOENT;
    close(device);
    return status;
  }
  subsystem[count] = '\0';
  const char *slash = strrchr(subsystem, '/');
  const char *bus = slash != NULL ? slash + 1 : subsystem;
  const char *parent = NULL;
  if (strcmp(bus, "usb") == 0)
    parent = "..";
  else if (strcmp(bus, "usb-serial") == 0)
    parent = "../..";
  const int usb = parent != NULL ? openat(device, parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
  hal_status_t status = usb < 0 ? (parent != NULL ? usb_errno(errno) : HAL_ENOENT) : HAL_OK;
  close(device);
  if (status != HAL_OK)
    return status;

  status = linux_hex_id(usb, "idVendor", &port->vid);
  if (status == HAL_OK)
    status = linux_hex_id(usb, "idProduct", &port->pid);
  if (status == HAL_OK) {
    port->serial_number = NULL;
    const hal_status_t serial_status =
        read_attribute(usb, "serial", serial, JB_USB_SERIAL_CAPACITY);
    if (serial_status == HAL_OK && serial[0] != '\0' &&
        jb_utf8_validate(serial, strlen(serial), NULL) == HAL_OK)
      port->serial_number = serial;
    else if (serial_status != HAL_OK && serial_status != HAL_ENOENT && serial_status != HAL_EPERM &&
             serial_status != HAL_EPROTO)
      status = serial_status;
  }
  close(usb);
  return status;
}

static hal_status_t linux_port(int tty, int dev, const char *name, jb_serial_usb_port_fn visit,
                               void *context) {
  if (name[0] == '.')
    return HAL_OK;
  struct stat info;
  if (fstatat(dev, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
    const hal_status_t status = usb_errno(errno);
    return status == HAL_ENOENT ? HAL_OK : status;
  }
  if (!S_ISCHR(info.st_mode))
    return HAL_OK;
  const int entry = openat(tty, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (entry < 0) {
    const hal_status_t status = usb_errno(errno);
    return status == HAL_ENOENT ? HAL_OK : status;
  }
  const hal_status_t device_status = linux_check_device_number(entry, info.st_rdev);
  if (device_status != HAL_OK) {
    close(entry);
    return device_status == HAL_ENOENT ? HAL_OK : device_status;
  }
  char path[sizeof "/dev/" + NAME_MAX] = "/dev/";
  char serial[JB_USB_SERIAL_CAPACITY];
  jb_serial_usb_port_t port = {path, NULL, 0, 0};
  const hal_status_t status = jb_serial_usb_linux_metadata(entry, &port, serial);
  close(entry);
  if (status != HAL_OK)
    return status == HAL_ENOENT ? HAL_OK : status;
  const size_t size = strlen(name) + 1;
  if (size > sizeof path - (sizeof "/dev/" - 1))
    return HAL_EOVERFLOW;
  memcpy(path + sizeof "/dev/" - 1, name, size);
  return visit(context, &port);
}

hal_status_t jb_serial_usb_linux_visit(const char *tty_path, jb_serial_usb_port_fn visit,
                                       void *context) {
  DIR *tty = opendir(tty_path);
  if (tty == NULL)
    return usb_errno(errno);
  const int dev = open("/dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  hal_status_t status = dev < 0 ? usb_errno(errno) : HAL_OK;
  while (status == HAL_OK) {
    errno = 0;
    const struct dirent *entry = readdir(tty);
    if (entry == NULL) {
      if (errno != 0)
        status = usb_errno(errno);
      break;
    }
    status = linux_port(dirfd(tty), dev, entry->d_name, visit, context);
  }
  if (dev >= 0)
    close(dev);
  closedir(tty);
  return status;
}

hal_status_t jb_serial_usb_visit(jb_serial_usb_port_fn visit, void *context) {
  if (visit == NULL)
    return HAL_EINVAL;
  return jb_serial_usb_linux_visit("/sys/class/tty", visit, context);
}
#endif
