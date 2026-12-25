#ifndef _WIN32
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 600
#endif

#include "../src/host/serial_ports_internal.h"
#include "jb/array.h"
#include "jb/serial.h"
#include "unity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef _WIN32
#include "jb/file.h"
#include <asm/termios.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static jb_temp_dir_t *usb_tree;
static int usb_root = -1;
#endif

void setUp(void) {}
void tearDown(void) {
#ifndef _WIN32
  if (usb_root >= 0) {
    close(usb_root);
    usb_root = -1;
  }
  if (usb_tree != NULL)
    TEST_ASSERT_EQUAL_INT(HAL_OK, jb_temp_dir_remove(&usb_tree));
#endif
}

static void invalid_parameters(void) {
  jb_serial_t *port = NULL;
  size_t count = 42;
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_open(NULL, 115200, &port));
  TEST_ASSERT_NULL(port);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_open("invalid", 115200, &port));
  TEST_ASSERT_NULL(port);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_open("COM1", 0, &port));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_open("COM1", 115200, NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_read(NULL, NULL, 0, 0, &count));
  TEST_ASSERT_EQUAL_UINT(0, count);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_lines(NULL, false, false));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_hangup(NULL, false));
  const jb_serial_format_t format = {115200, 8, JB_SERIAL_PARITY_NONE, 1};
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_format(NULL, &format));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_format(NULL, NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_visit(NULL, NULL));
  jb_serial_close(NULL);
}

static hal_status_t count_port(void *context, const jb_serial_port_info_t *port) {
  TEST_ASSERT_NOT_NULL(port->device);
  TEST_ASSERT_NOT_NULL(port->description);
  ++*(unsigned *)context;
  return HAL_OK;
}

static void host_enumeration(void) {
  /* The ports of the host differ; the enumeration must complete. */
  unsigned visits = 0;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_visit(count_port, &visits));
}

static void expect_strip(const char *text, const char *expected) {
  size_t start = 99;
  size_t length = 99;
  TEST_ASSERT_TRUE(jb_serial_python_strip(text, strlen(text), &start, &length));
  TEST_ASSERT_EQUAL_UINT(strlen(expected), length);
  if (length > 0)
    TEST_ASSERT_EQUAL_MEMORY(expected, text + start, length);
}

static void python_strip(void) {
  /* The characters of Python's str.isspace() at both ends. */
  expect_strip(" \t\n\v\f\r\x1c\x1d\x1e\x1f"
               "A B"
               " ",
               "A B");
  expect_strip("\xc2\x85\xc2\xa0\xe1\x9a\x80"
               "x"
               "\xe2\x80\x80\xe2\x80\x8a",
               "x");
  expect_strip("\xe2\x80\xa8\xe2\x80\xa9\xe2\x80\xaf\xe2\x81\x9f\xe3\x80\x80"
               "y"
               "\xe3\x80\x80",
               "y");
  /* U+180E, U+200B and U+FEFF are not whitespace in Python 3. */
  expect_strip("\xe1\xa0\x8e"
               "z",
               "\xe1\xa0\x8e"
               "z");
  expect_strip("\xe2\x80\x8b"
               "z"
               "\xef\xbb\xbf",
               "\xe2\x80\x8b"
               "z"
               "\xef\xbb\xbf");
  expect_strip("   ", "");
  expect_strip("", "");
  size_t start = 0;
  size_t length = 0;
  TEST_ASSERT_FALSE(jb_serial_python_strip(" \xff ", 3, &start, &length));
  TEST_ASSERT_FALSE(jb_serial_python_strip("a\xe2\x80", 3, &start, &length));
}

static void expect_text(hal_status_t status, char **text, const char *expected) {
  TEST_ASSERT_EQUAL_INT(HAL_OK, status);
  TEST_ASSERT_EQUAL_STRING(expected, *text);
  free(*text);
  *text = NULL;
}

static void usb_strings(void) {
  jb_serial_port_info_t port = {0};
  char *text = NULL;
  expect_text(jb_serial_usb_info(&port, &text), &text, "USB VID:PID=0000:0000");
  port.has_vid = true;
  port.vid = 0x2e8a;
  port.has_pid = true;
  port.pid = 0x000a;
  port.serial_number = "";
  expect_text(jb_serial_usb_info(&port, &text), &text, "USB VID:PID=2E8A:000A SER=");
  port.serial_number = "E661";
  port.location = "1-2:1.0";
  expect_text(jb_serial_usb_info(&port, &text), &text,
              "USB VID:PID=2E8A:000A SER=E661 LOCATION=1-2:1.0");

  expect_text(jb_serial_usb_description(&port, "ttyACM0", &text), &text, "ttyACM0");
  port.product = "";
  expect_text(jb_serial_usb_description(&port, "ttyACM0", &text), &text, "");
  port.product = "Pico";
  expect_text(jb_serial_usb_description(&port, "ttyACM0", &text), &text, "Pico");
  port.interface = "Board CDC";
  expect_text(jb_serial_usb_description(&port, "ttyACM0", &text), &text, "Pico - Board CDC");
  port.product = NULL;
  expect_text(jb_serial_usb_description(&port, "ttyACM0", &text), &text, "None - Board CDC");
}

static void expect_wide(const wchar_t *expected, const wchar_t *text, size_t length) {
  TEST_ASSERT_EQUAL_UINT(wcslen(expected), length);
  TEST_ASSERT_TRUE(wcsncmp(expected, text, length) == 0);
}

static void windows_usb_id(void) {
  jb_serial_usb_id_t id;
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"USB\\VID_303a&PID_1001\\A1B2C3", &id));
  TEST_ASSERT_EQUAL_HEX16(0x303a, id.vid);
  TEST_ASSERT_TRUE(id.has_pid);
  TEST_ASSERT_EQUAL_HEX16(0x1001, id.pid);
  TEST_ASSERT_FALSE(id.has_interface);
  expect_wide(L"A1B2C3", id.instance, id.instance_length);

  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"usb\\vid_2E8A&pid_000a&mi_02\\6&1a2b&0&0002", &id));
  TEST_ASSERT_EQUAL_HEX16(0x2e8a, id.vid);
  TEST_ASSERT_EQUAL_HEX16(0x000a, id.pid);
  TEST_ASSERT_TRUE(id.has_interface);
  TEST_ASSERT_EQUAL_UINT(2, id.interface_number);
  expect_wide(L"6&1a2b&0&0002", id.instance, id.instance_length);

  /* re.search() takes the first VID_ with four hex digits; each optional
   * group must follow the previous one directly. */
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"X\\VID_12G4 VID_12345&PID_0001\\S", &id));
  TEST_ASSERT_EQUAL_HEX16(0x1234, id.vid);
  TEST_ASSERT_FALSE(id.has_pid);
  TEST_ASSERT_NULL(id.instance);
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"USB\\VID_0483&PID_37G4\\S", &id));
  TEST_ASSERT_FALSE(id.has_pid);
  TEST_ASSERT_NULL(id.instance);
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"USB\\VID_0483&PID_374B&MI_0x\\S", &id));
  TEST_ASSERT_TRUE(id.has_pid);
  TEST_ASSERT_FALSE(id.has_interface);
  TEST_ASSERT_NULL(id.instance);
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"USB\\VID_0483&PID_374B&MI_00\\", &id));
  TEST_ASSERT_TRUE(id.has_interface);
  TEST_ASSERT_EQUAL_UINT(0, id.interface_number);
  expect_wide(L"", id.instance, id.instance_length);
  TEST_ASSERT_TRUE(jb_serial_win_usb_id(L"USB\\VID_0483\\AB\nCD", &id));
  expect_wide(L"AB", id.instance, id.instance_length);
  TEST_ASSERT_FALSE(jb_serial_win_usb_id(L"ACPI\\PNP0501\\1", &id));
  TEST_ASSERT_FALSE(jb_serial_win_usb_id(L"USB\\VID_123", &id));

  uint16_t vid = 0;
  uint16_t pid = 0;
  const wchar_t *serial = NULL;
  size_t length = 0;
  TEST_ASSERT_TRUE(jb_serial_win_ftdi_id(L"FTDIBUS\\VID_0403+PID_6001+A50285BIA\\0000", &vid, &pid,
                                         &serial, &length));
  TEST_ASSERT_EQUAL_HEX16(0x0403, vid);
  TEST_ASSERT_EQUAL_HEX16(0x6001, pid);
  expect_wide(L"A50285BIA", serial, length);
  TEST_ASSERT_TRUE(jb_serial_win_ftdi_id(L"ftdibus\\vid_0403 vid_0403+pid_6015\\0000", &vid, &pid,
                                         &serial, &length));
  TEST_ASSERT_EQUAL_HEX16(0x6015, pid);
  TEST_ASSERT_NULL(serial);
  TEST_ASSERT_FALSE(
      jb_serial_win_ftdi_id(L"FTDIBUS\\VID_0403&PID_6001", &vid, &pid, &serial, &length));

  TEST_ASSERT_TRUE(jb_serial_win_word(L"Ab_09", 5));
  TEST_ASSERT_FALSE(jb_serial_win_word(L"6&1a2b", 6));
  TEST_ASSERT_FALSE(jb_serial_win_word(L"", 0));
}

static void expect_location(const wchar_t *paths, const unsigned *interface_number,
                            const char *expected) {
  char location[64];
  bool present = expected == NULL;
  TEST_ASSERT_EQUAL_INT(
      HAL_OK, jb_serial_win_location(paths, interface_number, location, sizeof location, &present));
  TEST_ASSERT_EQUAL(expected != NULL, present);
  if (expected != NULL)
    TEST_ASSERT_EQUAL_STRING(expected, location);
}

static void windows_location(void) {
  const unsigned two = 2;
  const unsigned zero = 0;
  expect_location(L"PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(3)#USB(1)#USBMI(0)", &two, "1-3.1:x.2");
  expect_location(L"PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(3)", NULL, "1-3");
  /* Without a root the second item is joined with '.' already. */
  expect_location(L"#USB(3)#USB(1)", NULL, "-3.1");
  expect_location(L"USBROOT(9)USBROOT(0_9)USBROOT(099)", NULL, "1010100");
  expect_location(L"#USBROOT(2)#USB(a_1)", NULL, "3-a_1");
  expect_location(L"USBROOT()#USB(1#USB()", NULL, NULL);
  expect_location(L"ACPI(_SB_)", &zero, ":x.0");
  char location[8];
  bool present = false;
  TEST_ASSERT_EQUAL_INT(
      HAL_EIO, jb_serial_win_location(L"USBROOT(a)", NULL, location, sizeof location, &present));
  TEST_ASSERT_EQUAL_INT(
      HAL_EIO, jb_serial_win_location(L"USBROOT(1__0)", NULL, location, sizeof location, &present));
  TEST_ASSERT_EQUAL_INT(
      HAL_EIO, jb_serial_win_location(L"USBROOT(1_)", NULL, location, sizeof location, &present));
  TEST_ASSERT_EQUAL_INT(HAL_EOVERFLOW,
                        jb_serial_win_location(L"USBROOT(0)#USB(1)#USB(2)#USB(3)", &two, location,
                                               sizeof location, &present));
}

typedef struct fake_device {
  const wchar_t *id;
  uintptr_t parent; /* 0 for none */
  bool error;       /* reading this device fails */
} fake_device_t;

static jb_serial_win_parent_t fake_parent(void *context, uintptr_t node, uintptr_t *parent,
                                          wchar_t id[JB_SERIAL_WIN_ID_CAPACITY]) {
  const fake_device_t *devices = context;
  const uintptr_t next = devices[node].parent;
  if (next == 0)
    return JB_SERIAL_WIN_PARENT_NONE;
  if (devices[next].error)
    return JB_SERIAL_WIN_PARENT_ERROR;
  size_t i = 0;
  for (; devices[next].id[i] != L'\0' && i + 1 < JB_SERIAL_WIN_ID_CAPACITY; ++i)
    id[i] = devices[next].id[i];
  id[i] = L'\0';
  *parent = next;
  return JB_SERIAL_WIN_PARENT_OK;
}

static void expect_parent_serial(const fake_device_t *devices, uint16_t vid, bool has_pid,
                                 uint16_t pid, const wchar_t *expected) {
  wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY];
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_win_parent_serial(1, vid, has_pid, pid, fake_parent,
                                                            (void *)devices, serial));
  TEST_ASSERT_TRUE(wcscmp(expected, serial) == 0);
}

static void windows_parent_serial(void) {
  const fake_device_t composite[] = {{L"", 0, false},
                                     {L"USB\\VID_2E8A&PID_000A&MI_00\\6&1&0&0000", 2, false},
                                     {L"USB\\VID_2E8A&PID_000A\\E6614C311B8F5D2A", 3, false},
                                     {L"USB\\ROOT_HUB30\\4&1&0&0", 0, false}};
  expect_parent_serial(composite, 0x2e8a, true, 0x000a, L"E6614C311B8F5D2A");
  /* Another VID or PID ends the search with the last instance seen. */
  expect_parent_serial(composite, 0x2e8a, true, 0x000b, L"");
  expect_parent_serial(composite, 0x2e8a, false, 0, L"");

  const fake_device_t ephemeral[] = {{L"", 0, false},
                                     {L"USB\\VID_1234&PID_5678&MI_01\\7&2&0&0001", 2, false},
                                     {L"USB\\VID_1234&PID_5678\\8&3&0&1", 3, false},
                                     {L"USB\\VID_1234\\NOPID", 4, false},
                                     {L"USB\\VID_0000&PID_5678\\ZERO", 5, false},
                                     {L"USB\\VID_9999&PID_5678\\OTHER", 0, false}};
  /* Non-word instances, a missing PID and VID 0 continue to the parent; the
   * last found instance is the result. */
  expect_parent_serial(ephemeral, 0x1234, true, 0x5678, L"ZERO");

  const fake_device_t root[] = {
      {L"", 0, false}, {L"x", 2, false}, {L"USB\\VID_1234&PID_5678\\9&4&0", 0, false}};
  expect_parent_serial(root, 0x1234, true, 0x5678, L"9&4&0");
  const fake_device_t unmatched[] = {
      {L"", 0, false}, {L"x", 2, false}, {L"HTREE\\ROOT\\0", 0, false}};
  expect_parent_serial(unmatched, 0x1234, true, 0x5678, L"");

  /* Six parents at most: the seventh would hold the serial number. */
  const fake_device_t deep[] = {{L"", 0, false},
                                {L"x", 2, false},
                                {L"USB\\VID_1234&PID_5678\\d&1", 3, false},
                                {L"USB\\VID_1234&PID_5678\\d&2", 4, false},
                                {L"USB\\VID_1234&PID_5678\\d&3", 5, false},
                                {L"USB\\VID_1234&PID_5678\\d&4", 6, false},
                                {L"USB\\VID_1234&PID_5678\\d&5", 7, false},
                                {L"USB\\VID_1234&PID_5678\\d&6", 8, false},
                                {L"USB\\VID_1234&PID_5678\\SERIAL", 0, false}};
  expect_parent_serial(deep, 0x1234, true, 0x5678, L"d&6");

  const fake_device_t failure[] = {{L"", 0, false}, {L"x", 2, false}, {L"y", 0, true}};
  wchar_t serial[JB_SERIAL_WIN_ID_CAPACITY];
  TEST_ASSERT_EQUAL_INT(HAL_EIO, jb_serial_win_parent_serial(1, 0x1234, true, 0x5678, fake_parent,
                                                             (void *)failure, serial));
}

static void windows_frames(void) {
  static const struct {
    jb_serial_format_t format;
    jb_serial_win_frame_t frame;
  } cases[] = {
      {{9600, 7, JB_SERIAL_PARITY_EVEN, 1}, {7, 2, 0, true}},
      {{9600, 8, JB_SERIAL_PARITY_ODD, 2}, {8, 1, 2, true}},
      {{9600, 5, JB_SERIAL_PARITY_NONE, 2}, {5, 0, 2, false}},
      {{9600, 8, JB_SERIAL_PARITY_NONE, 1}, {8, 0, 0, false}},
  };
  for (size_t i = 0; i < COUNTOF(cases); ++i) {
    const jb_serial_win_frame_t frame = jb_serial_win_frame(&cases[i].format);
    TEST_ASSERT_EQUAL_UINT8(cases[i].frame.byte_size, frame.byte_size);
    TEST_ASSERT_EQUAL_UINT8(cases[i].frame.parity, frame.parity);
    TEST_ASSERT_EQUAL_UINT8(cases[i].frame.stop_bits, frame.stop_bits);
    TEST_ASSERT_EQUAL(cases[i].frame.check_parity, frame.check_parity);
  }
}

#ifndef _WIN32
static void write_bytes(const char *path, const char *data, size_t size) {
  const int file = openat(usb_root, path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, file);
  const ssize_t count = write(file, data, size);
  close(file);
  TEST_ASSERT_EQUAL_INT((int)size, count);
}

static void write_attribute(const char *path, const char *text) {
  write_bytes(path, text, strlen(text));
}

static void make_tree(const char *const *dirs, size_t dir_count, const char *const (*links)[2],
                      size_t link_count) {
  char *parent = getcwd(NULL, 0);
  TEST_ASSERT_NOT_NULL(parent);
  const hal_status_t created = jb_temp_dir_create(parent, &usb_tree);
  free(parent);
  TEST_ASSERT_EQUAL_INT(HAL_OK, created);
  usb_root = open(jb_temp_dir_path(usb_tree), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, usb_root);
  for (size_t i = 0; i < dir_count; ++i)
    TEST_ASSERT_EQUAL_INT(0, mkdirat(usb_root, dirs[i], 0700));
  for (size_t i = 0; i < link_count; ++i)
    TEST_ASSERT_EQUAL_INT(0, symlinkat(links[i][0], usb_root, links[i][1]));
}

static void tree_path(char *path, size_t capacity, const char *relative) {
  const int written = snprintf(path, capacity, "%s/%s", jb_temp_dir_path(usb_tree), relative);
  TEST_ASSERT_TRUE(written > 0 && (size_t)written < capacity);
}

static void expect_realpath(const char *input, const char *expected) {
  char path[JB_SERIAL_PATH_CAPACITY];
  char wanted[JB_SERIAL_PATH_CAPACITY];
  char resolved[JB_SERIAL_PATH_CAPACITY];
  tree_path(path, sizeof path, input);
  tree_path(wanted, sizeof wanted, expected);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_python_realpath(path, resolved));
  TEST_ASSERT_EQUAL_STRING(wanted, resolved);
}

static void python_realpath(void) {
  static const char *const dirs[] = {"real", "real/dir"};
  static const char *const links[][2] = {{"real", "l1"},
                                         {"missing/child", "dangling"},
                                         {"loopb", "loopa"},
                                         {"loopa", "loopb"},
                                         {"real/dir/..", "up"},
                                         {"l1/dir", "chain"},
                                         {"l1/dir/../../l1/dir", "twice"},
                                         {"../dangling", "real/back"}};
  make_tree(dirs, COUNTOF(dirs), links, COUNTOF(links));
  expect_realpath("l1/dir", "real/dir");
  expect_realpath("chain/./", "real/dir");
  expect_realpath("real/./dir//", "real/dir");
  expect_realpath("up", "real");
  expect_realpath("twice", "real/dir");
  expect_realpath("dangling/x", "missing/child/x");
  expect_realpath("real/back/y", "missing/child/y");
  /* A loop leaves the remaining path unresolved. */
  expect_realpath("loopa/x", "loopa/x");

  char target[JB_SERIAL_PATH_CAPACITY + 8];
  tree_path(target, sizeof target, "real");
  TEST_ASSERT_EQUAL_INT(0, symlinkat(target, usb_root, "absolute"));
  expect_realpath("absolute/dir", "real/dir");
  char resolved[JB_SERIAL_PATH_CAPACITY];
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_python_realpath("/..", resolved));
  TEST_ASSERT_EQUAL_STRING("/", resolved);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_python_realpath("//a/./b/..", resolved));
  TEST_ASSERT_EQUAL_STRING("/a", resolved);
  /* After a loop, posixpath.join() keeps an absolute rest and normpath()
   * keeps two leading slashes. */
  char path[JB_SERIAL_PATH_CAPACITY];
  tree_path(path, sizeof path, "loopa//x");
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_python_realpath(path, resolved));
  TEST_ASSERT_EQUAL_STRING("/x", resolved);
  tree_path(path, sizeof path, "loopa///x/../y");
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_python_realpath(path, resolved));
  TEST_ASSERT_EQUAL_STRING("//y", resolved);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_python_realpath("relative", resolved));
}

typedef struct port_record {
  char *
      fields[8]; /* device, description, hwid, serial, location, manufacturer, product, interface */
  uint16_t vid;
  uint16_t pid;
  bool has_vid;
  bool has_pid;
} port_record_t;

typedef struct port_records {
  port_record_t records[16];
  size_t count;
  hal_status_t result;
} port_records_t;

static char *copy_field(const char *text) {
  if (text == NULL)
    return NULL;
  char *copy = malloc(strlen(text) + 1);
  TEST_ASSERT_NOT_NULL(copy);
  strcpy(copy, text);
  return copy;
}

static hal_status_t record_port(void *context, const jb_serial_port_info_t *port) {
  port_records_t *records = context;
  TEST_ASSERT_TRUE(records->count < COUNTOF(records->records));
  TEST_ASSERT_NULL(port->bus_description);
  port_record_t *record = &records->records[records->count++];
  const char *const fields[] = {port->device,        port->description, port->hwid,
                                port->serial_number, port->location,    port->manufacturer,
                                port->product,       port->interface};
  for (size_t i = 0; i < COUNTOF(fields); ++i)
    record->fields[i] = copy_field(fields[i]);
  record->vid = port->vid;
  record->pid = port->pid;
  record->has_vid = port->has_vid;
  record->has_pid = port->has_pid;
  return records->result;
}

static void free_records(port_records_t *records) {
  for (size_t i = 0; i < records->count; ++i)
    for (size_t j = 0; j < COUNTOF(records->records[i].fields); ++j)
      free(records->records[i].fields[j]);
  records->count = 0;
}

static const port_record_t *find_port(const port_records_t *records, const char *name) {
  char device[JB_SERIAL_PATH_CAPACITY];
  tree_path(device, sizeof device, name);
  for (size_t i = 0; i < records->count; ++i)
    if (strcmp(records->records[i].fields[0], device) == 0)
      return &records->records[i];
  TEST_FAIL_MESSAGE(name);
  return NULL;
}

static void expect_field(const char *expected, const char *actual) {
  if (expected == NULL)
    TEST_ASSERT_NULL(actual);
  else
    TEST_ASSERT_EQUAL_STRING(expected, actual);
}

/* description, hwid, serial, location, manufacturer, product, interface */
static void expect_port(const port_records_t *records, const char *name,
                        const char *const expected[7]) {
  const port_record_t *record = find_port(records, name);
  for (size_t i = 0; i < 7; ++i)
    expect_field(expected[i], record->fields[i + 1]);
}

static void expect_usb_ids(const port_records_t *records, const char *name, uint16_t vid,
                           uint16_t pid) {
  const port_record_t *record = find_port(records, name);
  TEST_ASSERT_TRUE(record->has_vid && record->has_pid);
  TEST_ASSERT_EQUAL_HEX16(vid, record->vid);
  TEST_ASSERT_EQUAL_HEX16(pid, record->pid);
}

static void sysfs_ports(void) {
  static const char *const dirs[] = {"bus",
                                     "bus/usb",
                                     "bus/usb-serial",
                                     "bus/platform",
                                     "bus/pnp",
                                     "bus/amba",
                                     "dev",
                                     "class",
                                     "class/tty",
                                     "devices",
                                     "devices/platform",
                                     "devices/platform/serial8250",
                                     "devices/pnp0",
                                     "devices/pnp0/00:05",
                                     "devices/pnp0/00:06",
                                     "class/tty/ttyS4",
                                     "class/tty/ttyS5",
                                     "class/tty/ttyACM5",
                                     "devices/amba",
                                     "devices/amba/fe201000.serial",
                                     "devices/nosub",
                                     "devices/usb1",
                                     "devices/usb1/1-2",
                                     "devices/usb1/1-2/1-2:1.0",
                                     "devices/usb1/1-3",
                                     "devices/usb1/1-3/1-3:1.0",
                                     "devices/usb1/1-3/1-3:1.0/ttyUSB0",
                                     "devices/usb1/1-4",
                                     "devices/usb1/1-4/1-4:1.2",
                                     "devices/usb1/1-5",
                                     "devices/usb1/1-5/1-5:1.0",
                                     "devices/usb1/1-6",
                                     "devices/usb1/1-6/1-6:1.0",
                                     "devices/usb1/1-7",
                                     "devices/usb1/1-7/1-7:1.1",
                                     "class/tty/ttyS0",
                                     "class/tty/ttyS1",
                                     "class/tty/ttyS3",
                                     "class/tty/ttyAMA0",
                                     "class/tty/ttyACM0",
                                     "class/tty/ttyUSB0",
                                     "class/tty/ttyACM1",
                                     "class/tty/ttyACM2",
                                     "class/tty/ttyACM3",
                                     "class/tty/ttyACM4",
                                     "class/tty/ttyUSB9",
                                     "devices/usb1/1-8",
                                     "devices/usb1/1-8/1-8:1.0"};
  static const char *const links[][2] = {
      {"../../../devices/platform/serial8250", "class/tty/ttyS0/device"},
      {"../../../bus/platform", "devices/platform/serial8250/subsystem"},
      {"../../../devices/pnp0/00:05", "class/tty/ttyS1/device"},
      {"../../../bus/pnp", "devices/pnp0/00:05/subsystem"},
      {"../../../devices/nosub", "class/tty/ttyS3/device"},
      {"../../../devices/amba/fe201000.serial", "class/tty/ttyAMA0/device"},
      {"../../../bus/amba", "devices/amba/fe201000.serial/subsystem"},
      {"../../../devices/usb1/1-2/1-2:1.0", "class/tty/ttyACM0/device"},
      {"../../../../bus/usb", "devices/usb1/1-2/1-2:1.0/subsystem"},
      {"../../../devices/usb1/1-3/1-3:1.0/ttyUSB0", "class/tty/ttyUSB0/device"},
      {"../../../../../bus/usb-serial", "devices/usb1/1-3/1-3:1.0/ttyUSB0/subsystem"},
      {"../../../devices/usb1/1-4/1-4:1.2", "class/tty/ttyACM1/device"},
      {"../../../../bus/usb", "devices/usb1/1-4/1-4:1.2/subsystem"},
      {"../../../devices/usb1/1-5/1-5:1.0", "class/tty/ttyACM2/device"},
      {"../../../../bus/usb", "devices/usb1/1-5/1-5:1.0/subsystem"},
      {"../../../devices/usb1/1-6/1-6:1.0", "class/tty/ttyACM3/device"},
      {"../../../../bus/usb", "devices/usb1/1-6/1-6:1.0/subsystem"},
      {"../../../devices/usb1/1-7/1-7:1.1", "class/tty/ttyACM4/device"},
      {"../../../../bus/usb", "devices/usb1/1-7/1-7:1.1/subsystem"},
      {"../../../devices/missing", "class/tty/ttyUSB9/device"},
      {"../../../bus/pnp", "devices/pnp0/00:06/subsystem"},
      {"../../../devices/pnp0/00:06", "class/tty/ttyS4/device"},
      {"../../../devices/pnp0/00:06", "class/tty/ttyS5/device"},
      {"../../../devices/usb1/1-8/1-8:1.0", "class/tty/ttyACM5/device"},
      {"../../../../bus/usb", "devices/usb1/1-8/1-8:1.0/subsystem"},
      {"ttyS4", "dev/ttyS5"},
      {"ttyACM0", "dev/ttyACM7"}};
  make_tree(dirs, COUNTOF(dirs), links, COUNTOF(links));
  static const char *const devices[] = {"ttyS0",   "ttyS1",   "ttyS2",   "ttyS3",   "ttyAMA0",
                                        "ttyACM0", "ttyACM1", "ttyACM2", "ttyACM3", "ttyACM4",
                                        "ttyUSB0", "ttyUSB9", "rfcomm0", "ttyX0",   "console",
                                        "ttyS4",   "ttyACM5"};
  for (size_t i = 0; i < COUNTOF(devices); ++i) {
    char path[64];
    (void)snprintf(path, sizeof path, "dev/%s", devices[i]);
    write_attribute(path, "");
  }
  write_attribute("devices/pnp0/00:05/id", "PNP0501\n");
  write_attribute("devices/usb1/1-2/bNumInterfaces", " 2\n");
  write_attribute("devices/usb1/1-2/idVendor", "2e8a\n");
  write_attribute("devices/usb1/1-2/idProduct", "000a\n");
  write_attribute("devices/usb1/1-2/serial", "E6614C311B8F5D2A\n");
  write_attribute("devices/usb1/1-2/manufacturer", "Raspberry Pi\n");
  write_attribute("devices/usb1/1-2/product", "Pico\n");
  write_attribute("devices/usb1/1-2/1-2:1.0/interface", "Board CDC\n");
  write_attribute("devices/usb1/1-2/1-2:1.0/serial", "interface serial\n");
  write_attribute("devices/usb1/1-3/bNumInterfaces", " 1\n");
  write_attribute("devices/usb1/1-3/idVendor", "1a86\n");
  write_attribute("devices/usb1/1-3/idProduct", "7523\n");
  write_attribute("devices/usb1/1-3/product", "USB Serial\r\nsecond line\n");
  write_attribute("devices/usb1/1-4/bNumInterfaces", "abc\n");
  write_attribute("devices/usb1/1-4/idVendor", "0x2E8A\n");
  write_attribute("devices/usb1/1-4/idProduct", "+000B");
  write_attribute("devices/usb1/1-4/serial", "");
  /* A C string cannot hold the NUL that Python keeps: the product is missing. */
  write_bytes("devices/usb1/1-4/product", "Pro\0duct\n", 9);
  write_attribute("devices/usb1/1-4/manufacturer", " \xe3\x80\x80Maker\xc2\xa0\n");
  write_attribute("devices/usb1/1-4/1-4:1.2/interface", "\x1f"
                                                        "CDC\x1c\n");
  write_attribute("devices/usb1/1-5/bNumInterfaces", "1\n");
  write_attribute("devices/usb1/1-5/idVendor", "zz\n");
  write_attribute("devices/usb1/1-5/idProduct", "0001\n");
  write_attribute("devices/usb1/1-6/idVendor", "1234\n");
  write_attribute("devices/usb1/1-6/idProduct", "0001\n");
  write_attribute("devices/usb1/1-7/bNumInterfaces", "1\n");
  write_attribute("devices/usb1/1-7/idVendor", "0483\n");
  write_attribute("devices/usb1/1-7/idProduct", "374b\n");
  write_attribute("devices/usb1/1-7/serial", "\xff\xfe\n");
  write_attribute("devices/usb1/1-7/manufacturer", "STMicroelectronics\nignored \xff\n");
  write_attribute("devices/usb1/1-7/product", "STM32 STLink\rV3\n");
  /* Python accepts 0x12345; the C record holds 16-bit IDs. */
  write_attribute("devices/usb1/1-8/bNumInterfaces", "1\n");
  write_attribute("devices/usb1/1-8/idVendor", "12345\n");
  write_attribute("devices/usb1/1-8/idProduct", "0001\n");

  char dev[JB_SERIAL_PATH_CAPACITY];
  char tty[JB_SERIAL_PATH_CAPACITY];
  tree_path(dev, sizeof dev, "dev");
  tree_path(tty, sizeof tty, "class/tty");
  static port_records_t records;
  records.result = HAL_OK;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_linux_visit(dev, tty, record_port, &records));
  /* ttyS0 is a platform device. ttyACM2, ttyACM3 and ttyS5 make pyserial
   * raise; ttyACM5 has a vendor ID above 0xFFFF. */
  TEST_ASSERT_EQUAL_UINT(12, records.count);

  const char *const pico[] = {
      "Pico - Board CDC", "USB VID:PID=2E8A:000A SER=E6614C311B8F5D2A LOCATION=1-2:1.0",
      "E6614C311B8F5D2A", "1-2:1.0",
      "Raspberry Pi",     "Pico",
      "Board CDC"};
  expect_port(&records, "dev/ttyACM0", pico);
  expect_usb_ids(&records, "dev/ttyACM0", 0x2e8a, 0x000a);
  const char *const bridge[] = {
      "USB Serial", "USB VID:PID=1A86:7523 LOCATION=1-3", NULL, "1-3", NULL, "USB Serial", NULL};
  expect_port(&records, "dev/ttyUSB0", bridge);
  expect_usb_ids(&records, "dev/ttyUSB0", 0x1a86, 0x7523);
  const char *const odd[] = {
      "None - CDC", "USB VID:PID=2E8A:000B SER= LOCATION=1-4", "", "1-4", "Maker", NULL, "CDC"};
  expect_port(&records, "dev/ttyACM1", odd);
  expect_usb_ids(&records, "dev/ttyACM1", 0x2e8a, 0x000b);
  const char *const invalid_text[] = {"STM32 STLink",
                                      "USB VID:PID=0483:374B LOCATION=1-7",
                                      NULL,
                                      "1-7",
                                      NULL,
                                      "STM32 STLink",
                                      NULL};
  expect_port(&records, "dev/ttyACM4", invalid_text);

  const char *const pnp[] = {"ttyS1", "PNP0501", NULL, NULL, NULL, NULL, NULL};
  expect_port(&records, "dev/ttyS1", pnp);
  const char *const pnp_without_id[] = {"ttyS4", NULL, NULL, NULL, NULL, NULL, NULL};
  expect_port(&records, "dev/ttyS4", pnp_without_id);
  const char *const amba[] = {"ttyAMA0", "fe201000.serial", NULL, NULL, NULL, NULL, NULL};
  expect_port(&records, "dev/ttyAMA0", amba);
  const char *const unknown[] = {"n/a", "n/a", NULL, NULL, NULL, NULL, NULL};
  expect_port(&records, "dev/ttyS2", unknown);
  expect_port(&records, "dev/ttyS3", unknown);
  expect_port(&records, "dev/ttyUSB9", unknown);
  expect_port(&records, "dev/rfcomm0", unknown);
  TEST_ASSERT_FALSE(find_port(&records, "dev/rfcomm0")->has_vid);
  char target[JB_SERIAL_PATH_CAPACITY];
  tree_path(target, sizeof target, "dev/ttyACM0");
  char hwid[2 * JB_SERIAL_PATH_CAPACITY + 16];
  (void)snprintf(hwid, sizeof hwid, "LINK=%s LINK=%s", target, target);
  const char *const link[] = {"n/a", hwid, NULL, NULL, NULL, NULL, NULL};
  expect_port(&records, "dev/ttyACM7", link);
  free_records(&records);

  records.result = HAL_ECANCELED;
  TEST_ASSERT_EQUAL_INT(HAL_ECANCELED, jb_serial_linux_visit(dev, tty, record_port, &records));
  TEST_ASSERT_EQUAL_UINT(1, records.count);
  free_records(&records);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_linux_visit(dev, tty, NULL, NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_linux_visit(NULL, tty, record_port, &records));

  /* A missing /dev directory lists nothing, as glob does. */
  tree_path(dev, sizeof dev, "missing");
  records.result = HAL_OK;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_linux_visit(dev, tty, record_port, &records));
  TEST_ASSERT_EQUAL_UINT(0, records.count);
}

#ifdef TCGETS2
typedef struct termios2 line_config_t;
#define GET_CONFIG TCGETS2
#define SET_CONFIG TCSETS2
#else
typedef struct termios line_config_t;
#define GET_CONFIG TCGETS
#define SET_CONFIG TCSETS
#endif

/* A pseudo terminal: its master in *master and, unless slave is NULL, a
 * second descriptor of its slave in *slave to read the line settings. */
static const char *open_terminal(int *master, int *slave) {
  *master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, *master);
  TEST_ASSERT_EQUAL_INT(0, grantpt(*master));
  TEST_ASSERT_EQUAL_INT(0, unlockpt(*master));
  const char *path = ptsname(*master);
  TEST_ASSERT_NOT_NULL(path);
  if (slave != NULL) {
    *slave = open(path, O_RDONLY | O_NOCTTY | O_NONBLOCK);
    TEST_ASSERT_GREATER_OR_EQUAL_INT(0, *slave);
  }
  return path;
}

static long line_config(int descriptor, line_config_t *config) {
  return syscall(SYS_ioctl, descriptor, GET_CONFIG, config);
}

static void pseudo_terminal(void) {
  int master = -1;
  const char *path = open_terminal(&master, NULL);

  jb_serial_t *port = NULL;
  jb_serial_t *other = NULL;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_open(path, 115200, &port));
  TEST_ASSERT_EQUAL_INT(HAL_EBUSY, jb_serial_open(path, 115200, &other));
  TEST_ASSERT_NULL(other);

  unsigned char buffer[8];
  static const unsigned char message[] = {0, 0x11, '\r', '\n', 0x7f, 0xff};
  size_t count = 0;
  TEST_ASSERT_EQUAL_INT(HAL_EAGAIN, jb_serial_read(port, buffer, sizeof buffer, 0, &count));
  TEST_ASSERT_EQUAL_UINT(0, count);
  TEST_ASSERT_EQUAL_INT(HAL_ETIMEOUT, jb_serial_read(port, buffer, sizeof buffer, 20, &count));
  TEST_ASSERT_EQUAL_UINT(0, count);
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_read(port, NULL, 1, 0, &count));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_write(port, message, sizeof message, 0, &count));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL,
                        jb_serial_read(port, buffer, sizeof buffer, UINT32_MAX, &count));

  TEST_ASSERT_EQUAL_INT((int)sizeof message, write(master, message, sizeof message));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_read(port, buffer, sizeof buffer, 1000, &count));
  TEST_ASSERT_EQUAL_UINT(sizeof message, count);
  TEST_ASSERT_EQUAL_MEMORY(message, buffer, sizeof message);

  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_write(port, message, sizeof message, 1000, &count));
  TEST_ASSERT_EQUAL_UINT(sizeof message, count);
  struct pollfd descriptor = {master, POLLIN, 0};
  TEST_ASSERT_EQUAL_INT(1, poll(&descriptor, 1, 1000));
  TEST_ASSERT_EQUAL_INT((int)sizeof message, read(master, buffer, sizeof buffer));
  TEST_ASSERT_EQUAL_MEMORY(message, buffer, sizeof message);

  jb_serial_close(port);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_open(path, 921600, &other));
  TEST_ASSERT_EQUAL_INT(0, close(master));
  TEST_ASSERT_EQUAL_INT(HAL_EIO, jb_serial_read(other, buffer, sizeof buffer, 100, &count));
  TEST_ASSERT_EQUAL_UINT(0, count);
  jb_serial_close(other);
}

static void baud_rates(void) {
  int master = -1, slave = -1;
  const char *path = open_terminal(&master, &slave);

  static const uint32_t rates[] = {600, 250000, 3000000};
  for (size_t i = 0; i < COUNTOF(rates); ++i) {
    jb_serial_t *port = NULL;
    const hal_status_t status = jb_serial_open(path, rates[i], &port);
    if (status != HAL_OK) {
      close(slave);
      close(master);
      TEST_ASSERT_EQUAL_INT(HAL_OK, status);
    }
    line_config_t config;
    const long result = line_config(slave, &config);
    jb_serial_close(port);
    TEST_ASSERT_EQUAL_INT(0, result);
    TEST_ASSERT_EQUAL_UINT32(rates[i], config.c_ispeed);
    TEST_ASSERT_EQUAL_UINT32(rates[i], config.c_ospeed);
    TEST_ASSERT_EQUAL_HEX32(CS8 | CREAD | CLOCAL,
                            config.c_cflag & (CSIZE | CREAD | CLOCAL | PARENB | CSTOPB | CRTSCTS));
    TEST_ASSERT_EQUAL_HEX32(0, config.c_iflag & (IXON | IXOFF | IXANY));
    TEST_ASSERT_EQUAL_UINT8(1, config.c_cc[VMIN]);
    TEST_ASSERT_EQUAL_UINT8(0, config.c_cc[VTIME]);
  }
  TEST_ASSERT_EQUAL_INT(0, close(slave));
  TEST_ASSERT_EQUAL_INT(0, close(master));
}

static tcflag_t control_flags(int descriptor) {
  line_config_t config;
  TEST_ASSERT_EQUAL_INT(0, line_config(descriptor, &config));
  return config.c_cflag;
}

static void hangup_on_close(void) {
  int master = -1, slave = -1;
  const char *path = open_terminal(&master, &slave);

  jb_serial_t *port = NULL;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_open(path, 250000, &port));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_set_hangup(port, false));
  TEST_ASSERT_EQUAL_HEX32(0, control_flags(slave) & HUPCL);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_set_hangup(port, true));
  TEST_ASSERT_EQUAL_HEX32(HUPCL, control_flags(slave) & HUPCL);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_set_hangup(port, false));
  jb_serial_close(port);
  /* The flag outlives the handle; the line speed stays as opened. */
  TEST_ASSERT_EQUAL_HEX32(0, control_flags(slave) & HUPCL);
  line_config_t config;
  TEST_ASSERT_EQUAL_INT(0, line_config(slave, &config));
  TEST_ASSERT_EQUAL_UINT32(250000, config.c_ospeed);
  TEST_ASSERT_EQUAL_INT(0, close(slave));
  TEST_ASSERT_EQUAL_INT(0, close(master));
}

typedef struct {
  jb_serial_format_t format;
  tcflag_t frame; /* CSIZE, PARENB, PARODD and CSTOPB */
} frame_case_t;

static const frame_case_t frame_cases[] = {
    {{3000000, 7, JB_SERIAL_PARITY_EVEN, 1}, CS7 | PARENB},
    {{1200, 8, JB_SERIAL_PARITY_ODD, 2}, CS8 | PARENB | PARODD | CSTOPB},
    {{9600, 6, JB_SERIAL_PARITY_ODD, 1}, CS6 | PARENB | PARODD},
    {{250000, 5, JB_SERIAL_PARITY_NONE, 2}, CS5 | CSTOPB},
    {{921600, 8, JB_SERIAL_PARITY_EVEN, 2}, CS8 | PARENB | CSTOPB},
    {{3000000, 8, JB_SERIAL_PARITY_NONE, 1}, CS8},
};

static void linux_frames(void) {
  for (size_t i = 0; i < COUNTOF(frame_cases); ++i)
    TEST_ASSERT_EQUAL_HEX32(frame_cases[i].frame, jb_serial_linux_frame(&frame_cases[i].format));
}

static void frame_formats(void) {
  int master = -1, slave = -1;
  const char *path = open_terminal(&master, &slave);

  jb_serial_t *port = NULL;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_open(path, 115200, &port));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_set_hangup(port, false));
  line_config_t config;
  /* Input parity checks set by someone else end with the first format. */
  TEST_ASSERT_EQUAL_INT(0, line_config(slave, &config));
  config.c_iflag |= INPCK | ISTRIP;
  TEST_ASSERT_EQUAL_INT(0, syscall(SYS_ioctl, slave, SET_CONFIG, &config));

  /* A pseudo terminal forces CS8 without PARENB, so only PARODD and CSTOPB
   * reach it unchanged. */
  static const tcflag_t frame = PARODD | CSTOPB;
  for (size_t i = 0; i < COUNTOF(frame_cases); ++i) {
    const jb_serial_format_t *format = &frame_cases[i].format;
    TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_set_format(port, format));
    TEST_ASSERT_EQUAL_INT(0, line_config(slave, &config));
    TEST_ASSERT_EQUAL_HEX32(frame_cases[i].frame & frame, config.c_cflag & frame);
    TEST_ASSERT_EQUAL_HEX32(CREAD | CLOCAL, config.c_cflag & (CREAD | CLOCAL | CRTSCTS | HUPCL));
    TEST_ASSERT_EQUAL_HEX32(0, config.c_iflag & (INPCK | ISTRIP | IXON | IXOFF));
    TEST_ASSERT_EQUAL_UINT32(format->baud, config.c_ispeed);
    TEST_ASSERT_EQUAL_UINT32(format->baud, config.c_ospeed);
  }

  /* A rejected format leaves the last one in place. */
  static const jb_serial_format_t invalid[] = {
      {0, 8, JB_SERIAL_PARITY_NONE, 1},    {9600, 4, JB_SERIAL_PARITY_NONE, 1},
      {9600, 9, JB_SERIAL_PARITY_NONE, 1}, {9600, 8, JB_SERIAL_PARITY_NONE, 0},
      {9600, 8, JB_SERIAL_PARITY_NONE, 3}, {9600, 8, (jb_serial_parity_t)3, 1},
  };
  for (size_t i = 0; i < COUNTOF(invalid); ++i)
    TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_format(port, &invalid[i]));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_set_format(port, NULL));
  TEST_ASSERT_EQUAL_INT(0, line_config(slave, &config));
  TEST_ASSERT_EQUAL_HEX32(0, config.c_cflag & frame);
  TEST_ASSERT_EQUAL_UINT32(3000000, config.c_ospeed);

  /* Bytes keep all eight bits after the changes. */
  static const unsigned char message[] = {0x55, 0xaa, '\n'};
  unsigned char buffer[8];
  size_t count = 0;
  TEST_ASSERT_EQUAL_INT((int)sizeof message, write(master, message, sizeof message));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_read(port, buffer, sizeof buffer, 1000, &count));
  TEST_ASSERT_EQUAL_UINT(sizeof message, count);
  TEST_ASSERT_EQUAL_MEMORY(message, buffer, sizeof message);
  jb_serial_close(port);
  TEST_ASSERT_EQUAL_INT(0, close(slave));
  TEST_ASSERT_EQUAL_INT(0, close(master));
}
#endif

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(invalid_parameters);
  RUN_TEST(host_enumeration);
  RUN_TEST(python_strip);
  RUN_TEST(usb_strings);
  RUN_TEST(windows_usb_id);
  RUN_TEST(windows_location);
  RUN_TEST(windows_parent_serial);
  RUN_TEST(windows_frames);
#ifndef _WIN32
  RUN_TEST(python_realpath);
  RUN_TEST(sysfs_ports);
  RUN_TEST(pseudo_terminal);
  RUN_TEST(baud_rates);
  RUN_TEST(hangup_on_close);
  RUN_TEST(linux_frames);
  RUN_TEST(frame_formats);
#endif
  return UNITY_END();
}
