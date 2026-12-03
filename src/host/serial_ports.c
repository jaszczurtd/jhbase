#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

/* Serial port enumeration with the results of pyserial 3.5
 * serial.tools.list_ports (list_ports_linux.py, list_ports_windows.py and
 * list_ports_common.py). Comments name the Python expression each step
 * reproduces. */

#include "filesystem_internal.h"
#include "jb/array.h"
#include "jb/utf8.h"
#include "serial_ports_internal.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* str.isspace() of Python 3.12 (Unicode 15.0): the characters of category Zs
 * or of bidirectional class WS, B or S. */
static bool python_space(uint32_t scalar) {
  static const uint32_t ranges[][2] = {
      {0x09, 0x0D},     {0x1C, 0x20},     {0x85, 0x85},     {0xA0, 0xA0},     {0x1680, 0x1680},
      {0x2000, 0x200A}, {0x2028, 0x2029}, {0x202F, 0x202F}, {0x205F, 0x205F}, {0x3000, 0x3000}};
  for (size_t i = 0; i < COUNTOF(ranges); ++i)
    if (scalar >= ranges[i][0] && scalar <= ranges[i][1])
      return true;
  return false;
}

bool jb_serial_python_strip(const char *text, size_t length, size_t *start, size_t *stripped) {
  if (jb_utf8_validate(text, length, NULL) != HAL_OK)
    return false;
  size_t begin = 0;
  while (begin < length) {
    uint32_t scalar = 0;
    size_t used = 0;
    (void)jb_utf8_decode(text + begin, length - begin, &scalar, &used);
    if (!python_space(scalar))
      break;
    begin += used;
  }
  size_t end = length;
  while (end > begin) {
    size_t lead = end - 1;
    while (lead > begin && ((unsigned char)text[lead] & 0xC0u) == 0x80u)
      --lead;
    uint32_t scalar = 0;
    size_t used = 0;
    (void)jb_utf8_decode(text + lead, end - lead, &scalar, &used);
    if (!python_space(scalar))
      break;
    end = lead;
  }
  *start = begin;
  *stripped = end - begin;
  return true;
}

static hal_status_t format_text(char **text, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  va_list copy;
  va_copy(copy, arguments);
  const int size = vsnprintf(NULL, 0, format, arguments);
  va_end(arguments);
  char *buffer = size < 0 ? NULL : malloc((size_t)size + 1);
  if (buffer != NULL)
    (void)vsnprintf(buffer, (size_t)size + 1, format, copy);
  va_end(copy);
  if (buffer == NULL)
    return size < 0 ? HAL_EIO : HAL_ENOMEM;
  *text = buffer;
  return HAL_OK;
}

hal_status_t jb_serial_usb_info(const jb_serial_port_info_t *port, char **text) {
  /* 'USB VID:PID={:04X}:{:04X}{}{}'.format(self.vid or 0, self.pid or 0, ...) */
  return format_text(
      text, "USB VID:PID=%04X:%04X%s%s%s%s", port->has_vid ? (unsigned)port->vid : 0u,
      port->has_pid ? (unsigned)port->pid : 0u, port->serial_number != NULL ? " SER=" : "",
      port->serial_number != NULL ? port->serial_number : "",
      port->location != NULL ? " LOCATION=" : "", port->location != NULL ? port->location : "");
}

hal_status_t jb_serial_usb_description(const jb_serial_port_info_t *port, const char *name,
                                       char **text) {
  if (port->interface != NULL)
    return format_text(text, "%s - %s", port->product != NULL ? port->product : "None",
                       port->interface);
  return format_text(text, "%s", port->product != NULL ? port->product : name);
}

/* The Windows patterns run on device instance IDs and location paths, whose
 * characters are ASCII. Python's re.I and \w also match some non-ASCII
 * characters, which these strings cannot contain. */

static int hex_digit(uint32_t digit) {
  if (digit >= '0' && digit <= '9')
    return (int)(digit - '0');
  if (digit >= 'A' && digit <= 'F')
    return (int)(digit - 'A') + 10;
  if (digit >= 'a' && digit <= 'f')
    return (int)(digit - 'a') + 10;
  return -1;
}

static uint32_t wide_code(wchar_t character) { return (uint32_t)character; }

static bool wide_digit(wchar_t character) { return character >= L'0' && character <= L'9'; }

static bool wide_word(wchar_t character) {
  return wide_digit(character) || (character >= L'A' && character <= L'Z') ||
         (character >= L'a' && character <= L'z') || character == L'_';
}

/* Compare with an ASCII literal; with fold, as re.I does for letters. */
static bool wide_literal(const wchar_t *text, const char *literal, bool fold) {
  for (; *literal != '\0'; ++literal, ++text) {
    uint32_t code = wide_code(*text);
    if (fold && code >= 'a' && code <= 'z')
      code -= 'a' - 'A';
    if (code != (uint32_t)(unsigned char)*literal)
      return false;
  }
  return true;
}

static bool wide_hex4(const wchar_t *text, uint16_t *value) {
  unsigned number = 0;
  for (size_t i = 0; i < 4; ++i) {
    const int digit = hex_digit(wide_code(text[i]));
    if (digit < 0)
      return false;
    number = number * 16u + (unsigned)digit;
  }
  *value = (uint16_t)number;
  return true;
}

bool jb_serial_win_usb_id(const wchar_t *id, jb_serial_usb_id_t *match) {
  for (const wchar_t *start = id; *start != L'\0'; ++start) {
    jb_serial_usb_id_t result = {0};
    if (!wide_literal(start, "VID_", true) || !wide_hex4(start + 4, &result.vid))
      continue;
    const wchar_t *rest = start + 8;
    if (wide_literal(rest, "&PID_", true) && wide_hex4(rest + 5, &result.pid)) {
      result.has_pid = true;
      rest += 9;
    }
    if (wide_literal(rest, "&MI_", true) && wide_digit(rest[4]) && wide_digit(rest[5])) {
      result.has_interface = true;
      result.interface_number = (unsigned)(rest[4] - L'0') * 10u + (unsigned)(rest[5] - L'0');
      rest += 6;
    }
    if (*rest == L'\\') {
      result.instance = rest + 1;
      result.instance_length = wcscspn(rest + 1, L"\n");
    }
    *match = result;
    return true;
  }
  return false;
}

bool jb_serial_win_ftdi_id(const wchar_t *id, uint16_t *vid, uint16_t *pid, const wchar_t **serial,
                           size_t *serial_length) {
  for (const wchar_t *start = id; *start != L'\0'; ++start) {
    uint16_t vendor = 0;
    uint16_t product = 0;
    if (!wide_literal(start, "VID_", true) || !wide_hex4(start + 4, &vendor) ||
        !wide_literal(start + 8, "+PID_", true) || !wide_hex4(start + 13, &product))
      continue;
    const wchar_t *rest = start + 17;
    size_t length = 0;
    if (*rest == L'+')
      while (wide_word(rest[1 + length]))
        ++length;
    *vid = vendor;
    *pid = product;
    *serial = length > 0 ? rest + 1 : NULL;
    *serial_length = length;
    return true;
  }
  return false;
}

bool jb_serial_win_word(const wchar_t *text, size_t length) {
  if (length == 0)
    return false;
  for (size_t i = 0; i < length; ++i)
    if (!wide_word(text[i]))
      return false;
  return true;
}

typedef struct location_text {
  char *text;
  size_t capacity;
  size_t used;
} location_text_t;

static hal_status_t location_put(location_text_t *location, char character) {
  if (location->used + 1 >= location->capacity)
    return HAL_EOVERFLOW;
  location->text[location->used++] = character;
  location->text[location->used] = '\0';
  return HAL_OK;
}

/* '{:d}'.format(int(group) + 1) for a \w+ group. int() accepts digits with
 * single underscores between them; any other group raises ValueError. */
static hal_status_t location_root(location_text_t *location, const wchar_t *group, size_t length) {
  if (!wide_digit(group[0]) || !wide_digit(group[length - 1]))
    return HAL_EIO;
  char digits[JB_SERIAL_WIN_ID_CAPACITY + 1];
  size_t count = 0;
  for (size_t i = 0; i < length; ++i) {
    if (group[i] == L'_') {
      if (group[i + 1] == L'_')
        return HAL_EIO;
      continue;
    }
    if (!wide_digit(group[i]))
      return HAL_EIO;
    if (count + 1 >= sizeof digits)
      return HAL_EOVERFLOW;
    digits[count++] = (char)wide_code(group[i]);
  }
  size_t first = 0;
  while (first + 1 < count && digits[first] == '0')
    ++first;
  size_t index = count;
  while (index > first && digits[index - 1] == '9')
    digits[--index] = '0';
  bool carry = index == first;
  if (!carry)
    ++digits[index - 1];
  hal_status_t status = carry ? location_put(location, '1') : HAL_OK;
  for (size_t i = first; status == HAL_OK && i < count; ++i)
    status = location_put(location, digits[i]);
  return status;
}

/* Length of a \w+ group closed by ')', or zero when the pattern fails. */
static size_t location_group(const wchar_t *group) {
  size_t length = 0;
  while (wide_word(group[length]))
    ++length;
  return group[length] == L')' ? length : 0;
}

hal_status_t jb_serial_win_location(const wchar_t *paths, const unsigned *interface_number,
                                    char *location, size_t capacity, bool *present) {
  if (capacity == 0)
    return HAL_EOVERFLOW;
  location_text_t text = {location, capacity, 0};
  location[0] = '\0';
  /* re.finditer(r'USBROOT\((\w+)\)|#USB\((\w+)\)', ...). The length of the
   * Python list decides the separator: '-' after at most one item. */
  size_t items = 0;
  hal_status_t status = HAL_OK;
  for (const wchar_t *at = paths; status == HAL_OK && *at != L'\0';) {
    size_t length = 0;
    if (wide_literal(at, "USBROOT(", false) && (length = location_group(at + 8)) > 0) {
      status = location_root(&text, at + 8, length);
      ++items;
      at += 9 + length;
    } else if (wide_literal(at, "#USB(", false) && (length = location_group(at + 5)) > 0) {
      status = location_put(&text, items > 1 ? '.' : '-');
      for (size_t i = 0; status == HAL_OK && i < length; ++i)
        status = location_put(&text, (char)wide_code(at[5 + i]));
      items += 2;
      at += 6 + length;
    } else {
      ++at;
    }
  }
  if (status == HAL_OK && interface_number != NULL) {
    char suffix[16];
    (void)snprintf(suffix, sizeof suffix, ":x.%u", *interface_number);
    for (size_t i = 0; status == HAL_OK && suffix[i] != '\0'; ++i)
      status = location_put(&text, suffix[i]);
    ++items;
  }
  if (status != HAL_OK)
    return status;
  *present = items > 0;
  return HAL_OK;
}

static void copy_serial(wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY], const wchar_t *text,
                        size_t length) {
  if (length >= JB_SERIAL_WIN_ID_CAPACITY)
    length = JB_SERIAL_WIN_ID_CAPACITY - 1;
  if (length > 0)
    memcpy(serial, text, length * sizeof *serial);
  serial[length] = L'\0';
}

hal_status_t jb_serial_win_parent_serial(uintptr_t node, uint16_t vid, bool has_pid, uint16_t pid,
                                         jb_serial_win_parent_fn parent, void *context,
                                         wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY]) {
  /* get_parent_serial_number() with its recursion as a loop. last holds
   * last_serial_number, which is returned when the search ends. */
  wchar_t last[JB_SERIAL_WIN_ID_CAPACITY] = {0};
  for (unsigned depth = 0; depth <= 5; ++depth) {
    uintptr_t next = 0;
    wchar_t id[JB_SERIAL_WIN_ID_CAPACITY] = {0};
    const jb_serial_win_parent_t result = parent(context, node, &next, id);
    if (result == JB_SERIAL_WIN_PARENT_NONE)
      break;
    if (result != JB_SERIAL_WIN_PARENT_OK)
      return HAL_EIO;
    id[JB_SERIAL_WIN_ID_CAPACITY - 1] = L'\0';
    jb_serial_usb_id_t match;
    if (!jb_serial_win_usb_id(id, &match))
      break;
    const bool word = jb_serial_win_word(match.instance, match.instance_length);
    if (match.vid == 0 || !match.has_pid || match.pid == 0) {
      /* "if not vid or not pid": continue with the parent. */
      copy_serial(last, match.instance, match.instance_length);
      node = next;
      continue;
    }
    if (!has_pid || match.pid != pid || match.vid != vid)
      break;
    if (!word) {
      copy_serial(last, match.instance, match.instance_length);
      node = next;
      continue;
    }
    copy_serial(serial, match.instance, match.instance_length);
    return HAL_OK;
  }
  copy_serial(serial, last, wcslen(last));
  return HAL_OK;
}

#ifdef _WIN32
#include <windows.h>

#include <cfgmgr32.h>
#include <devpropdef.h>
#include <setupapi.h>

enum {
  WIN_TEXT_CAPACITY = 250, /* create_unicode_buffer(250) */
  WIN_BUS_CAPACITY = 512,  /* the bus description buffer of the adapter */
  WIN_LOCATION_CAPACITY = 2 * WIN_TEXT_CAPACITY + 16
};

typedef struct win_owned {
  char *device;
  char *description;
  char *hwid;
  char *serial;
  char *manufacturer;
  char *bus;
  char location[WIN_LOCATION_CAPACITY];
} win_owned_t;

static void win_owned_free(win_owned_t *owned) {
  free(owned->device);
  free(owned->description);
  free(owned->hwid);
  free(owned->serial);
  free(owned->manufacturer);
  free(owned->bus);
}

/* UTF-8 copy of a NUL-terminated string. Text that is not valid UTF-16
 * leaves *text NULL. */
static hal_status_t win_utf8(const wchar_t *wide, char **text) {
  *text = NULL;
  const int size =
      WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, NULL, 0, NULL, NULL);
  if (size <= 0)
    return HAL_OK;
  char *buffer = malloc((size_t)size);
  if (buffer == NULL)
    return HAL_ENOMEM;
  if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, buffer, size, NULL, NULL) !=
      size) {
    free(buffer);
    return HAL_OK;
  }
  *text = buffer;
  return HAL_OK;
}

static bool win_property(HDEVINFO set, SP_DEVINFO_DATA *device, DWORD property,
                         wchar_t value[WIN_TEXT_CAPACITY]) {
  /* ctypes.sizeof(buffer) - 1 bytes; the value ends at the first NUL. */
  memset(value, 0, WIN_TEXT_CAPACITY * sizeof *value);
  return SetupDiGetDeviceRegistryPropertyW(set, device, property, NULL, (PBYTE)value,
                                           (DWORD)(WIN_TEXT_CAPACITY * sizeof *value - 1),
                                           NULL) != FALSE;
}

static jb_serial_win_parent_t win_parent(void *context, uintptr_t node, uintptr_t *parent,
                                         wchar_t id[JB_SERIAL_WIN_ID_CAPACITY]) {
  (void)context;
  DEVINST devinst = 0;
  const CONFIGRET result = CM_Get_Parent(&devinst, (DEVINST)node, 0);
  if (result != CR_SUCCESS)
    return CM_MapCrToWin32Err(result, 0) == ERROR_NOT_FOUND ? JB_SERIAL_WIN_PARENT_NONE
                                                            : JB_SERIAL_WIN_PARENT_ERROR;
  if (CM_Get_Device_IDW(devinst, id, JB_SERIAL_WIN_ID_CAPACITY - 1, 0) != CR_SUCCESS)
    return JB_SERIAL_WIN_PARENT_ERROR;
  *parent = (uintptr_t)devinst;
  return JB_SERIAL_WIN_PARENT_OK;
}

static void win_strip(const wchar_t *text, size_t *start, size_t *length) {
  /* str.strip(): every whitespace character is in the BMP, and a surrogate
   * code unit is not whitespace. */
  size_t end = wcslen(text);
  size_t begin = 0;
  while (begin < end && python_space(wide_code(text[begin])))
    ++begin;
  while (end > begin && python_space(wide_code(text[end - 1])))
    --end;
  *start = begin;
  *length = end - begin;
}

/* windows_bus_reported_product() of the JaszczurHAL Windows adapter. */
static hal_status_t win_bus_description(const jb_serial_port_info_t *port, const wchar_t *serial,
                                        char **text) {
  *text = NULL;
  size_t start = 0;
  size_t length = 0;
  win_strip(serial, &start, &length);
  if (!port->has_vid || !port->has_pid || length == 0)
    return HAL_OK;
  /* f"USB\\VID_{vid:04X}&PID_{pid:04X}\\{serial_number}" */
  wchar_t instance[32 + JB_SERIAL_WIN_ID_CAPACITY];
  static const char digits[] = "0123456789ABCDEF";
  static const wchar_t format[] = L"USB\\VID_....&PID_....\\";
  memcpy(instance, format, sizeof format - sizeof *format);
  for (unsigned i = 0; i < 4; ++i) {
    instance[8 + i] = (wchar_t)digits[(port->vid >> (12 - 4 * i)) & 0xFu];
    instance[17 + i] = (wchar_t)digits[(port->pid >> (12 - 4 * i)) & 0xFu];
  }
  const size_t prefix = COUNTOF(format) - 1;
  memcpy(instance + prefix, serial + start, length * sizeof *instance);
  instance[prefix + length] = L'\0';
  DEVINST devinst = 0;
  if (CM_Locate_DevNodeW(&devinst, instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
    return HAL_OK;
  static const DEVPROPKEY bus_reported_device_desc = {
      {0x540B947E, 0x8B40, 0x45BC, {0xA8, 0xA2, 0x6A, 0x0B, 0x89, 0x4C, 0xBD, 0xA2}}, 4};
  wchar_t value[WIN_BUS_CAPACITY + 1] = {0};
  DEVPROPTYPE type = 0;
  ULONG size = (ULONG)(WIN_BUS_CAPACITY * sizeof *value);
  if (CM_Get_DevNode_PropertyW(devinst, &bus_reported_device_desc, &type, (PBYTE)value, &size, 0) !=
      CR_SUCCESS)
    return HAL_OK;
  win_strip(value, &start, &length);
  if (length == 0)
    return HAL_OK;
  value[start + length] = L'\0';
  return win_utf8(value + start, text);
}

typedef struct win_class_state {
  bool has_interface; /* bInterfaceNumber is not None */
  unsigned interface_number;
} win_class_state_t;

static hal_status_t win_serial(const wchar_t *serial, jb_serial_port_info_t *port,
                               win_owned_t *owned) {
  const hal_status_t status = win_utf8(serial, &owned->serial);
  port->serial_number = owned->serial;
  return status;
}

static hal_status_t win_usb(HDEVINFO set, SP_DEVINFO_DATA *device, const wchar_t *id,
                            win_class_state_t *state, jb_serial_port_info_t *port,
                            win_owned_t *owned, wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY]) {
  jb_serial_usb_id_t match;
  hal_status_t status = HAL_OK;
  if (jb_serial_win_usb_id(id, &match)) {
    port->has_vid = true;
    port->vid = match.vid;
    port->has_pid = match.has_pid;
    port->pid = match.pid;
    if (match.has_interface) {
      /* Python keeps the value for the later ports of the device class. */
      state->has_interface = true;
      state->interface_number = match.interface_number;
    }
    if (jb_serial_win_word(match.instance, match.instance_length))
      copy_serial(serial, match.instance, match.instance_length);
    else
      status = jb_serial_win_parent_serial((uintptr_t)device->DevInst, match.vid, match.has_pid,
                                           match.pid, win_parent, NULL, serial);
    if (status == HAL_OK)
      status = win_serial(serial, port, owned);
  }
  wchar_t paths[WIN_TEXT_CAPACITY];
  if (status == HAL_OK && win_property(set, device, SPDRP_LOCATION_PATHS, paths)) {
    bool present = false;
    status = jb_serial_win_location(paths, state->has_interface ? &state->interface_number : NULL,
                                    owned->location, WIN_LOCATION_CAPACITY, &present);
    if (status == HAL_OK && present)
      port->location = owned->location;
  }
  return status == HAL_OK ? jb_serial_usb_info(port, &owned->hwid) : status;
}

static hal_status_t win_ftdi(const wchar_t *id, jb_serial_port_info_t *port, win_owned_t *owned,
                             wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY]) {
  const wchar_t *text = NULL;
  size_t length = 0;
  hal_status_t status = HAL_OK;
  if (jb_serial_win_ftdi_id(id, &port->vid, &port->pid, &text, &length)) {
    port->has_vid = true;
    port->has_pid = true;
    if (text != NULL) {
      copy_serial(serial, text, length);
      status = win_serial(serial, port, owned);
    }
  }
  return status == HAL_OK ? jb_serial_usb_info(port, &owned->hwid) : status;
}

static hal_status_t win_port(HDEVINFO set, SP_DEVINFO_DATA *device, win_class_state_t *state,
                             jb_serial_port_fn visit, void *context) {
  wchar_t name[WIN_TEXT_CAPACITY + 1] = {0};
  HKEY key = SetupDiOpenDevRegKey(set, device, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
  if (key != INVALID_HANDLE_VALUE) {
    DWORD bytes = (DWORD)(WIN_TEXT_CAPACITY * sizeof *name);
    if (RegQueryValueExW(key, L"PortName", NULL, NULL, (LPBYTE)name, &bytes) != ERROR_SUCCESS)
      memset(name, 0, sizeof name);
    RegCloseKey(key);
  }
  if (wcsncmp(name, L"LPT", 3) == 0)
    return HAL_OK;

  wchar_t id[WIN_TEXT_CAPACITY] = {0};
  if (!SetupDiGetDeviceInstanceIdW(set, device, id, WIN_TEXT_CAPACITY - 1, NULL) &&
      !SetupDiGetDeviceRegistryPropertyW(set, device, SPDRP_HARDWAREID, NULL, (PBYTE)id,
                                         (DWORD)(sizeof id - 1), NULL)) {
    const DWORD error = GetLastError();
    if (error != ERROR_INSUFFICIENT_BUFFER)
      return jb_fs_native_status(error);
  }
  id[WIN_TEXT_CAPACITY - 1] = L'\0';

  win_owned_t owned = {0};
  jb_serial_port_info_t port = {0};
  wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY] = {0};
  port.description = "n/a";
  port.hwid = "n/a";
  hal_status_t status = win_utf8(name, &owned.device);
  if (status == HAL_OK && owned.device == NULL)
    return HAL_OK; /* The C API reports UTF-8 names only. */
  port.device = owned.device;
  if (status == HAL_OK && wcsncmp(id, L"USB", 3) == 0)
    status = win_usb(set, device, id, state, &port, &owned, serial);
  else if (status == HAL_OK && wcsncmp(id, L"FTDIBUS", 7) == 0)
    status = win_ftdi(id, &port, &owned, serial);
  else if (status == HAL_OK)
    status = win_utf8(id, &owned.hwid);
  if (owned.hwid != NULL)
    port.hwid = owned.hwid;

  wchar_t text[WIN_TEXT_CAPACITY];
  if (status == HAL_OK && win_property(set, device, SPDRP_FRIENDLYNAME, text)) {
    status = win_utf8(text, &owned.description);
    if (owned.description != NULL)
      port.description = owned.description;
  }
  if (status == HAL_OK && win_property(set, device, SPDRP_MFG, text)) {
    status = win_utf8(text, &owned.manufacturer);
    port.manufacturer = owned.manufacturer;
  }
  /* The adapter reads it for every port with a VID, PID and serial number. */
  if (status == HAL_OK && port.serial_number != NULL)
    status = win_bus_description(&port, serial, &owned.bus);
  port.bus_description = owned.bus;
  if (status == HAL_OK)
    status = visit(context, &port);
  win_owned_free(&owned);
  return status;
}

static hal_status_t win_visit_class(const GUID *class_id, jb_serial_port_fn visit, void *context) {
  /* pyserial does not check the handle; enumeration of an invalid one fails. */
  HDEVINFO set = SetupDiGetClassDevsW(class_id, NULL, NULL, DIGCF_PRESENT);
  if (set == INVALID_HANDLE_VALUE)
    return HAL_OK;
  win_class_state_t state = {false, 0};
  hal_status_t status = HAL_OK;
  for (DWORD index = 0; status == HAL_OK; ++index) {
    SP_DEVINFO_DATA device = {0};
    device.cbSize = sizeof device;
    if (!SetupDiEnumDeviceInfo(set, index, &device))
      break;
    status = win_port(set, &device, &state, visit, context);
  }
  SetupDiDestroyDeviceInfoList(set);
  return status;
}

hal_status_t jb_serial_visit(jb_serial_port_fn visit, void *context) {
  if (visit == NULL)
    return HAL_EINVAL;
  /* SetupDiClassGuidsFromName() with the ctypes.sizeof() of an 8-entry GUID
   * array as its capacity in GUIDs, then the first 8 entries. */
  static const wchar_t *const class_names[] = {L"Ports", L"Modem"};
  GUID classes[2 * 8];
  size_t count = 0;
  for (size_t i = 0; i < COUNTOF(class_names); ++i) {
    GUID found[8 * sizeof(GUID)];
    DWORD size = 0;
    if (!SetupDiClassGuidsFromNameW(class_names[i], found, (DWORD)COUNTOF(found), &size))
      return jb_fs_native_status(GetLastError());
    for (DWORD j = 0; j < size && j < 8; ++j)
      classes[count++] = found[j];
  }
  hal_status_t status = HAL_OK;
  for (size_t i = 0; status == HAL_OK && i < count; ++i)
    status = win_visit_class(&classes[i], visit, context);
  return status;
}

#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
  PATH_CAPACITY = JB_SERIAL_PATH_CAPACITY,
  LINK_LIMIT = 40,
  /* Larger than any sysfs attribute, which is at most one page. */
  LINE_FILE_LIMIT = 64 * 1024
};

/* posixpath.join(path, name) for a name that is not absolute. */
static hal_status_t path_append(char *path, const char *name, size_t length) {
  size_t used = strlen(path);
  const bool slash = used > 0 && path[used - 1] != '/';
  if (used + (slash ? 1u : 0u) + length >= PATH_CAPACITY)
    return HAL_EOVERFLOW;
  if (slash)
    path[used++] = '/';
  memcpy(path + used, name, length);
  path[used + length] = '\0';
  return HAL_OK;
}

static hal_status_t path_join(char *path, const char *rest) {
  if (rest[0] != '/')
    return path_append(path, rest, strlen(rest));
  const size_t length = strlen(rest);
  if (length >= PATH_CAPACITY)
    return HAL_EOVERFLOW;
  memmove(path, rest, length + 1);
  return HAL_OK;
}

static hal_status_t path_copy(char *path, const char *text) {
  path[0] = '\0';
  return path_join(path, text);
}

/* Offset of posixpath.basename(path). */
static size_t path_base(const char *path) {
  const char *slash = strrchr(path, '/');
  return slash != NULL ? (size_t)(slash - path) + 1 : 0;
}

/* posixpath.dirname(path), in place. */
static void path_parent(char *path) {
  const size_t head = path_base(path);
  size_t end = head;
  while (end > 0 && path[end - 1] == '/')
    --end;
  path[end > 0 ? end : head] = '\0';
}

typedef struct seen_link {
  char *path;
  char *resolved; /* NULL while the link is being resolved */
} seen_link_t;

typedef struct realpath_state {
  seen_link_t links[LINK_LIMIT];
  size_t count;
  char next[PATH_CAPACITY]; /* scratch, unused across the recursion */
} realpath_state_t;

/* posixpath._joinrealpath(path, rest, strict=False, seen). */
static hal_status_t join_real(char *path, const char *rest, realpath_state_t *state, bool *ok) {
  *ok = true;
  hal_status_t status = HAL_OK;
  if (rest[0] == '/') {
    ++rest;
    strcpy(path, "/");
  }
  while (status == HAL_OK && *rest != '\0') {
    const char *name = rest;
    const char *slash = strchr(rest, '/');
    const size_t length = slash != NULL ? (size_t)(slash - rest) : strlen(rest);
    rest = slash != NULL ? slash + 1 : rest + length;
    if (length == 0 || (length == 1 && name[0] == '.'))
      continue;
    if (length == 2 && name[0] == '.' && name[1] == '.') {
      if (path[0] == '\0') {
        strcpy(path, "..");
        continue;
      }
      const bool parent = strcmp(path + path_base(path), "..") == 0;
      path_parent(path);
      if (parent && (status = path_append(path, "..", 2)) == HAL_OK)
        status = path_append(path, "..", 2);
      continue;
    }
    char *const next = state->next;
    strcpy(next, path);
    status = path_append(next, name, length);
    if (status != HAL_OK)
      break;
    struct stat info;
    if (lstat(next, &info) != 0 || !S_ISLNK(info.st_mode)) {
      strcpy(path, next);
      continue;
    }
    seen_link_t *seen = NULL;
    for (size_t i = 0; seen == NULL && i < state->count; ++i)
      if (strcmp(state->links[i].path, next) == 0)
        seen = &state->links[i];
    if (seen != NULL && seen->resolved != NULL) {
      strcpy(path, seen->resolved);
      continue;
    }
    if (seen != NULL) {
      /* A symbolic link loop: the rest of the path stays as it is. */
      strcpy(path, next);
      *ok = false;
      return path_join(path, rest);
    }
    if (state->count == LINK_LIMIT)
      return HAL_EOVERFLOW;
    seen = &state->links[state->count];
    seen->resolved = NULL;
    seen->path = strdup(next);
    if (seen->path == NULL)
      return HAL_ENOMEM;
    ++state->count;
    char *target = malloc(PATH_CAPACITY);
    if (target == NULL)
      return HAL_ENOMEM;
    const ssize_t size = readlink(next, target, PATH_CAPACITY - 1);
    if (size < 0 || (size_t)size == PATH_CAPACITY - 1) {
      free(target);
      return size < 0 ? jb_fs_native_status((uint32_t)errno) : HAL_EOVERFLOW;
    }
    target[size] = '\0';
    bool resolved = true;
    status = join_real(path, target, state, &resolved);
    free(target);
    if (status == HAL_OK && !resolved) {
      *ok = false;
      return path_join(path, rest);
    }
    if (status == HAL_OK && (seen->resolved = strdup(path)) == NULL)
      status = HAL_ENOMEM;
  }
  return status;
}

/* posixpath.normpath() of an absolute path, in place. */
static void path_normalize(char *path) {
  size_t initial = 1;
  if (path[1] == '/' && path[2] != '/')
    initial = 2;
  char result[PATH_CAPACITY];
  memset(result, '/', initial);
  size_t used = initial;
  for (const char *at = path; *at != '\0';) {
    while (*at == '/')
      ++at;
    const size_t length = strcspn(at, "/");
    const char *name = at;
    at += length;
    if (length == 0 || (length == 1 && name[0] == '.'))
      continue;
    if (length == 2 && name[0] == '.' && name[1] == '.') {
      /* An absolute path drops ".." at its root. */
      size_t start = used;
      while (start > initial && result[start - 1] != '/')
        --start;
      if (used > initial)
        used = start > initial ? start - 1 : initial;
      continue;
    }
    if (used > initial)
      result[used++] = '/';
    memcpy(result + used, name, length);
    used += length;
  }
  result[used] = '\0';
  strcpy(path, result);
}

hal_status_t jb_serial_python_realpath(const char *path, char resolved[JB_SERIAL_PATH_CAPACITY]) {
  if (path[0] != '/')
    return HAL_EINVAL;
  realpath_state_t *state = malloc(sizeof *state);
  if (state == NULL)
    return HAL_ENOMEM;
  state->count = 0;
  resolved[0] = '\0';
  bool ok = true;
  const hal_status_t status = join_real(resolved, path, state, &ok);
  for (size_t i = 0; i < state->count; ++i) {
    free(state->links[i].path);
    free(state->links[i].resolved);
  }
  free(state);
  if (status == HAL_OK)
    path_normalize(resolved);
  return status;
}

/* SysFS.read_line(): the first line of a text file, stripped, or NULL where
 * Python returns None. Text that is not valid UTF-8 counts as missing, and
 * so does a line with a NUL character, which a C string cannot hold. */
static hal_status_t read_line(const char *directory, const char *name, char **line) {
  *line = NULL;
  char path[PATH_CAPACITY];
  if (path_copy(path, directory) != HAL_OK || path_append(path, name, strlen(name)) != HAL_OK)
    return HAL_OK;
  const int file = open(path, O_RDONLY | O_CLOEXEC);
  if (file < 0)
    return HAL_OK;
  char *data = malloc(LINE_FILE_LIMIT + 1);
  if (data == NULL) {
    close(file);
    return HAL_ENOMEM;
  }
  size_t length = 0;
  bool failed = false;
  while (length <= LINE_FILE_LIMIT) {
    const ssize_t count = read(file, data + length, LINE_FILE_LIMIT + 1 - length);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0) {
      failed = count < 0;
      break;
    }
    length += (size_t)count;
  }
  close(file);
  size_t first = 0;
  while (first < length && data[first] != '\n' && data[first] != '\r')
    ++first;
  size_t start = 0;
  size_t stripped = 0;
  hal_status_t status = HAL_OK;
  if (!failed && length <= LINE_FILE_LIMIT && jb_utf8_validate(data, length, NULL) == HAL_OK &&
      memchr(data, '\0', first) == NULL && jb_serial_python_strip(data, first, &start, &stripped)) {
    *line = malloc(stripped + 1);
    if (*line == NULL) {
      status = HAL_ENOMEM;
    } else {
      memcpy(*line, data + start, stripped);
      (*line)[stripped] = '\0';
    }
  }
  free(data);
  return status;
}

/* int(text): ASCII digits with single underscores between them. */
static bool python_int_above_one(const char *text, bool *above_one) {
  bool negative = false;
  if (*text == '+' || *text == '-')
    negative = *text++ == '-';
  if (*text < '0' || *text > '9')
    return false;
  unsigned long value = 0;
  for (; *text != '\0'; ++text) {
    if (*text == '_' && text[1] >= '0' && text[1] <= '9')
      continue;
    if (*text < '0' || *text > '9')
      return false;
    if (value < 10)
      value = value * 10u + (unsigned long)(*text - '0');
  }
  *above_one = !negative && value > 1;
  return true;
}

/* int(text, 16) for a value from 0 through 0xFFFF. Python accepts larger
 * and negative values, which sysfs USB IDs do not have. */
static bool python_hex16(const char *text, uint16_t *value) {
  bool negative = false;
  if (*text == '+' || *text == '-')
    negative = *text++ == '-';
  if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    text += 2;
    if (*text == '_')
      ++text;
  }
  if (hex_digit((uint32_t)(unsigned char)*text) < 0)
    return false;
  unsigned long number = 0;
  for (; *text != '\0'; ++text) {
    if (*text == '_' && hex_digit((uint32_t)(unsigned char)text[1]) >= 0)
      continue;
    const int digit = hex_digit((uint32_t)(unsigned char)*text);
    if (digit < 0)
      return false;
    number = number * 16u + (unsigned long)digit;
    if (number > 0xFFFFu)
      return false;
  }
  if (negative && number != 0)
    return false;
  *value = (uint16_t)number;
  return true;
}

typedef struct linux_port {
  char device[PATH_CAPACITY];
  char link[PATH_CAPACITY];
  char device_path[PATH_CAPACITY];
  char subsystem[PATH_CAPACITY];
  char interface_path[PATH_CAPACITY];
  char usb_device_path[PATH_CAPACITY];
  char *lines[6]; /* serial, manufacturer, product, interface, pnp id, scratch */
  char *description;
  char *hwid;
} linux_port_t;

static void linux_port_clear(linux_port_t *work) {
  for (size_t i = 0; i < COUNTOF(work->lines); ++i) {
    free(work->lines[i]);
    work->lines[i] = NULL;
  }
  free(work->description);
  free(work->hwid);
  work->description = NULL;
  work->hwid = NULL;
}

static void linux_replace(char **text, char *replacement) {
  free(*text);
  *text = replacement;
}

/* The USB fields SysFS.__init__() reads. HAL_ENOENT where Python raises
 * because bNumInterfaces, idVendor or idProduct is missing or invalid. */
static hal_status_t linux_usb(linux_port_t *work, jb_serial_port_info_t *port) {
  strcpy(work->usb_device_path, work->interface_path);
  path_parent(work->usb_device_path);
  char **scratch = &work->lines[5];
  hal_status_t status = read_line(work->usb_device_path, "bNumInterfaces", scratch);
  bool many = false;
  if (status != HAL_OK)
    return status;
  if (*scratch == NULL)
    return HAL_ENOENT; /* int(None) raises TypeError */
  if (!python_int_above_one(*scratch, &many))
    many = false; /* ValueError: num_if = 1 */
  static const char *const ids[] = {"idVendor", "idProduct"};
  uint16_t *const values[] = {&port->vid, &port->pid};
  for (size_t i = 0; i < COUNTOF(ids); ++i) {
    linux_replace(scratch, NULL);
    status = read_line(work->usb_device_path, ids[i], scratch);
    if (status != HAL_OK)
      return status;
    if (*scratch == NULL || !python_hex16(*scratch, values[i]))
      return HAL_ENOENT;
  }
  port->has_vid = true;
  port->has_pid = true;
  static const char *const names[] = {"serial", "manufacturer", "product"};
  for (size_t i = 0; status == HAL_OK && i < COUNTOF(names); ++i)
    status = read_line(work->usb_device_path, names[i], &work->lines[i]);
  if (status == HAL_OK)
    status = read_line(work->interface_path, "interface", &work->lines[3]);
  if (status != HAL_OK)
    return status;
  port->serial_number = work->lines[0];
  port->manufacturer = work->lines[1];
  port->product = work->lines[2];
  port->interface = work->lines[3];
  const char *location = many ? work->interface_path : work->usb_device_path;
  port->location = location + path_base(location);
  return HAL_OK;
}

static hal_status_t linux_port(linux_port_t *work, const char *dev_path, const char *tty_class,
                               const char *name, jb_serial_port_fn visit, void *context) {
  linux_port_clear(work);
  if (path_copy(work->device, dev_path) != HAL_OK ||
      path_append(work->device, name, strlen(name)) != HAL_OK)
    return HAL_OK;
  struct stat info;
  const bool is_link = lstat(work->device, &info) == 0 && S_ISLNK(info.st_mode);
  hal_status_t status = is_link ? jb_serial_python_realpath(work->device, work->link) : HAL_OK;
  if (status != HAL_OK)
    return status == HAL_ENOMEM ? status : HAL_OK;

  /* '/sys/class/tty/{}/device'.format(self.name) */
  char sys_device[PATH_CAPACITY];
  const int written = snprintf(sys_device, sizeof sys_device, "%s/%s/device", tty_class, name);
  if (written < 0 || (size_t)written >= sizeof sys_device)
    return HAL_OK;
  const char *subsystem = NULL;
  if (stat(sys_device, &info) == 0) {
    char path[PATH_CAPACITY];
    status = jb_serial_python_realpath(sys_device, work->device_path);
    if (status == HAL_OK) {
      strcpy(path, work->device_path);
      status = path_append(path, "subsystem", 9);
    }
    if (status == HAL_OK)
      status = jb_serial_python_realpath(path, work->subsystem);
    if (status != HAL_OK)
      return status == HAL_ENOMEM ? status : HAL_OK;
    subsystem = work->subsystem + path_base(work->subsystem);
  }
  if (subsystem != NULL && strcmp(subsystem, "platform") == 0)
    return HAL_OK; /* hide non-present internal serial ports */

  jb_serial_port_info_t port = {0};
  port.device = work->device;
  port.description = "n/a";
  port.hwid = "n/a";
  if (is_link && (status = format_text(&work->hwid, "LINK=%s", work->link)) != HAL_OK)
    return status;
  if (work->hwid != NULL)
    port.hwid = work->hwid;

  const bool usb_serial = subsystem != NULL && strcmp(subsystem, "usb-serial") == 0;
  const bool usb = subsystem != NULL && strcmp(subsystem, "usb") == 0;
  if (usb_serial || usb) {
    strcpy(work->interface_path, work->device_path);
    if (usb_serial)
      path_parent(work->interface_path);
    status = linux_usb(work, &port);
    if (status == HAL_OK)
      status = jb_serial_usb_description(&port, name, &work->description);
    char *hwid = NULL;
    if (status == HAL_OK)
      status = jb_serial_usb_info(&port, &hwid);
    if (status == HAL_OK) {
      linux_replace(&work->hwid, hwid);
      port.description = work->description;
      port.hwid = work->hwid;
    }
  } else if (subsystem != NULL && strcmp(subsystem, "pnp") == 0) {
    port.description = name;
    status = read_line(work->device_path, "id", &work->lines[4]);
    port.hwid = work->lines[4];
  } else if (subsystem != NULL && strcmp(subsystem, "amba") == 0) {
    port.description = name;
    port.hwid = work->device_path + path_base(work->device_path);
  }
  if (status == HAL_OK && is_link) {
    if (port.hwid == NULL)
      return HAL_OK; /* None + str raises TypeError */
    char *hwid = NULL;
    status = format_text(&hwid, "%s LINK=%s", port.hwid, work->link);
    if (status == HAL_OK) {
      linux_replace(&work->hwid, hwid);
      port.hwid = work->hwid;
    }
  }
  if (status == HAL_ENOENT)
    return HAL_OK;
  return status == HAL_OK ? visit(context, &port) : status;
}

hal_status_t jb_serial_linux_visit(const char *dev_path, const char *tty_class,
                                   jb_serial_port_fn visit, void *context) {
  if (dev_path == NULL || tty_class == NULL || visit == NULL)
    return HAL_EINVAL;
  /* comports(): glob.glob() of each pattern, in this order. */
  static const char *const prefixes[] = {"ttyS",   "ttyUSB", "ttyXRUSB", "ttyACM",
                                         "ttyAMA", "rfcomm", "ttyAP"};
  linux_port_t *work = calloc(1, sizeof *work);
  if (work == NULL)
    return HAL_ENOMEM;
  hal_status_t status = HAL_OK;
  for (size_t i = 0; status == HAL_OK && i < COUNTOF(prefixes); ++i) {
    DIR *directory = opendir(dev_path);
    if (directory == NULL)
      continue; /* glob ignores OSError */
    const size_t prefix = strlen(prefixes[i]);
    while (status == HAL_OK) {
      const struct dirent *entry = readdir(directory);
      if (entry == NULL)
        break;
      const char *name = entry->d_name;
      /* The C API reports UTF-8 names only. */
      if (strncmp(name, prefixes[i], prefix) == 0 &&
          jb_utf8_validate(name, strlen(name), NULL) == HAL_OK)
        status = linux_port(work, dev_path, tty_class, name, visit, context);
    }
    closedir(directory);
  }
  linux_port_clear(work);
  free(work);
  return status;
}

hal_status_t jb_serial_visit(jb_serial_port_fn visit, void *context) {
  if (visit == NULL)
    return HAL_EINVAL;
  return jb_serial_linux_visit("/dev", "/sys/class/tty", visit, context);
}
#endif
