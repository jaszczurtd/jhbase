#ifndef _WIN32
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 600
#endif

#include "../src/host/serial_ports_internal.h"
#include "jb/array.h"
#include "jb/serial.h"
#include "unity.h"

#ifndef _WIN32
#include "jb/file.h"
#include <asm/termios.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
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
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_serial_usb_visit(NULL, NULL));
  jb_serial_close(NULL);
}

#ifdef _WIN32
static void usb_pnp_identity(void) {
  jb_serial_pnp_id_t id;
  TEST_ASSERT_TRUE(jb_serial_pnp_id(L"USB\\VID_303a&PID_1001\\A1:B2:C3:D4:E5:F6", &id));
  TEST_ASSERT_EQUAL_HEX16(0x303a, id.vid);
  TEST_ASSERT_EQUAL_HEX16(0x1001, id.pid);
  TEST_ASSERT_TRUE(id.usb_device);
  TEST_ASSERT_EQUAL_INT(0, wcscmp(L"A1:B2:C3:D4:E5:F6", id.instance));

  TEST_ASSERT_TRUE(jb_serial_pnp_id(L"USB\\VID_0483&PID_374E&REV_0100&MI_0A\\7&123&0", &id));
  TEST_ASSERT_FALSE(id.usb_device);
  TEST_ASSERT_NULL(id.instance);

  TEST_ASSERT_TRUE(jb_serial_pnp_id(L"FTDIBUS\\VID_0403+PID_6001+ABCD\\0000", &id));
  TEST_ASSERT_EQUAL_HEX16(0x0403, id.vid);
  TEST_ASSERT_EQUAL_HEX16(0x6001, id.pid);
  TEST_ASSERT_FALSE(id.usb_device);
  TEST_ASSERT_NULL(id.instance);

  TEST_ASSERT_FALSE(jb_serial_pnp_id(L"BTHENUM\\VID_0483&PID_374E\\7&123&0", &id));
  TEST_ASSERT_FALSE(jb_serial_pnp_id(L"USB\\VID_0483&PID_374E0\\123", &id));
  TEST_ASSERT_FALSE(jb_serial_pnp_id(L"USB\\VID_0483&PID_3", &id));
}

typedef struct modem_names {
  const wchar_t *port_name;
  unsigned attached_reads;
} modem_names_t;

static bool read_modem_name(void *context, bool attached, wchar_t value[JB_SERIAL_COM_CAPACITY]) {
  modem_names_t *names = context;
  const wchar_t *name = names->port_name;
  if (attached) {
    ++names->attached_reads;
    name = L"com31";
  }
  if (name == NULL)
    return false;
  wmemcpy(value, name, wcslen(name) + 1);
  return true;
}

static void usb_modem_port_name(void) {
  modem_names_t names = {0};
  char name[JB_SERIAL_COM_CAPACITY];
  TEST_ASSERT_FALSE(jb_serial_win_port_name(false, read_modem_name, &names, name));
  TEST_ASSERT_EQUAL_UINT(0, names.attached_reads);
  TEST_ASSERT_TRUE(jb_serial_win_port_name(true, read_modem_name, &names, name));
  TEST_ASSERT_EQUAL_STRING("COM31", name);
  TEST_ASSERT_EQUAL_UINT(1, names.attached_reads);

  names.port_name = L"COM12";
  TEST_ASSERT_TRUE(jb_serial_win_port_name(true, read_modem_name, &names, name));
  TEST_ASSERT_EQUAL_STRING("COM12", name);
  TEST_ASSERT_EQUAL_UINT(1, names.attached_reads);

  names.port_name = L"";
  TEST_ASSERT_TRUE(jb_serial_win_port_name(true, read_modem_name, &names, name));
  TEST_ASSERT_EQUAL_STRING("COM31", name);
  TEST_ASSERT_EQUAL_UINT(2, names.attached_reads);
}
#endif

#ifndef _WIN32
static void write_attribute(const char *path, const char *text) {
  const int file = openat(usb_root, path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, file);
  const size_t size = strlen(text);
  const ssize_t count = write(file, text, size);
  close(file);
  TEST_ASSERT_EQUAL_INT((int)size, count);
}

static hal_status_t usb_identity(const char *path, jb_serial_usb_port_t *port, char *serial) {
  const int tty = openat(usb_root, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, tty);
  const hal_status_t status = jb_serial_usb_linux_metadata(tty, port, serial);
  close(tty);
  return status;
}

static hal_status_t expect_usb_port(void *context, const jb_serial_usb_port_t *port) {
  unsigned *visits = context;
  ++*visits;
  TEST_ASSERT_EQUAL_STRING("/dev/null", port->device);
  TEST_ASSERT_EQUAL_HEX16(0x2e8a, port->vid);
  TEST_ASSERT_EQUAL_HEX16(0x000a, port->pid);
  TEST_ASSERT_EQUAL_STRING(" A1:B2:C3:D4:E5:F6 ", port->serial_number);
  return HAL_ECANCELED;
}

static void usb_sysfs_identity(void) {
  char *parent = getcwd(NULL, 0);
  TEST_ASSERT_NOT_NULL(parent);
  const hal_status_t created = jb_temp_dir_create(parent, &usb_tree);
  free(parent);
  TEST_ASSERT_EQUAL_INT(HAL_OK, created);
  usb_root = open(jb_temp_dir_path(usb_tree), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, usb_root);
  static const char *const dirs[] = {
      "bus",    "bus/usb", "bus/usb-serial", "bus/platform",   "cdc",
      "bridge", "native",  "physical",       "physical/iface", "physical/iface/port"};
  for (size_t i = 0; i < COUNTOF(dirs); ++i)
    TEST_ASSERT_EQUAL_INT(0, mkdirat(usb_root, dirs[i], 0700));
  TEST_ASSERT_EQUAL_INT(0, symlinkat("../physical/iface", usb_root, "cdc/device"));
  TEST_ASSERT_EQUAL_INT(0, symlinkat("../physical/iface/port", usb_root, "bridge/device"));
  TEST_ASSERT_EQUAL_INT(0, symlinkat("../physical", usb_root, "native/device"));
  TEST_ASSERT_EQUAL_INT(0, symlinkat("../bus/platform", usb_root, "physical/subsystem"));
  TEST_ASSERT_EQUAL_INT(0, symlinkat("../../bus/usb", usb_root, "physical/iface/subsystem"));
  TEST_ASSERT_EQUAL_INT(
      0, symlinkat("../../../bus/usb-serial", usb_root, "physical/iface/port/subsystem"));

  write_attribute("physical/idVendor", "2e8a\n");
  write_attribute("physical/idProduct", "000A\n");
  write_attribute("physical/serial", "A1:B2:C3:D4:E5:F6\n");
  write_attribute("physical/iface/serial", "wrong interface serial\n");
  jb_serial_usb_port_t port = {0};
  char serial[JB_USB_SERIAL_CAPACITY];
  TEST_ASSERT_EQUAL_INT(HAL_OK, usb_identity("cdc", &port, serial));
  TEST_ASSERT_EQUAL_HEX16(0x2e8a, port.vid);
  TEST_ASSERT_EQUAL_HEX16(0x000a, port.pid);
  TEST_ASSERT_EQUAL_STRING("A1:B2:C3:D4:E5:F6", port.serial_number);

  TEST_ASSERT_EQUAL_INT(HAL_OK, usb_identity("bridge", &port, serial));
  TEST_ASSERT_EQUAL_STRING("A1:B2:C3:D4:E5:F6", port.serial_number);

  write_attribute("physical/serial", " A1:B2:C3:D4:E5:F6 \n");
  TEST_ASSERT_EQUAL_INT(HAL_OK, usb_identity("bridge", &port, serial));
  TEST_ASSERT_EQUAL_STRING(" A1:B2:C3:D4:E5:F6 ", port.serial_number);
  /* /dev/null always has device number 1:3. Simulate a tty class entry with that name. */
  TEST_ASSERT_EQUAL_INT(0, symlinkat("cdc", usb_root, "null"));
  const char *tty_path = jb_temp_dir_path(usb_tree);
  unsigned visits = 0;
  write_attribute("cdc/dev", "1:5\n");
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_serial_usb_linux_visit(tty_path, expect_usb_port, &visits));
  TEST_ASSERT_EQUAL_UINT(0, visits);
  write_attribute("cdc/dev", "1:3\n");
  TEST_ASSERT_EQUAL_INT(HAL_ECANCELED,
                        jb_serial_usb_linux_visit(tty_path, expect_usb_port, &visits));
  TEST_ASSERT_EQUAL_UINT(1, visits);

  TEST_ASSERT_EQUAL_INT(0, unlinkat(usb_root, "physical/serial", 0));
  TEST_ASSERT_EQUAL_INT(HAL_OK, usb_identity("bridge", &port, serial));
  TEST_ASSERT_NULL(port.serial_number);
  TEST_ASSERT_EQUAL_INT(HAL_ENOENT, usb_identity("native", &port, serial));
  write_attribute("physical/idVendor", "2e8ag\n");
  TEST_ASSERT_EQUAL_INT(HAL_ENOENT, usb_identity("cdc", &port, serial));
  TEST_ASSERT_EQUAL_INT(0, unlinkat(usb_root, "cdc/device", 0));
  TEST_ASSERT_EQUAL_INT(HAL_ENOENT, usb_identity("cdc", &port, serial));
}

static void pseudo_terminal(void) {
  const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, master);
  TEST_ASSERT_EQUAL_INT(0, grantpt(master));
  TEST_ASSERT_EQUAL_INT(0, unlockpt(master));
  const char *path = ptsname(master);
  TEST_ASSERT_NOT_NULL(path);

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
  const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, master);
  TEST_ASSERT_EQUAL_INT(0, grantpt(master));
  TEST_ASSERT_EQUAL_INT(0, unlockpt(master));
  const char *path = ptsname(master);
  TEST_ASSERT_NOT_NULL(path);
  const int slave = open(path, O_RDONLY | O_NOCTTY | O_NONBLOCK);
  TEST_ASSERT_GREATER_OR_EQUAL_INT(0, slave);

  static const uint32_t rates[] = {600, 250000, 3000000};
  for (size_t i = 0; i < COUNTOF(rates); ++i) {
    jb_serial_t *port = NULL;
    const hal_status_t status = jb_serial_open(path, rates[i], &port);
    if (status != HAL_OK) {
      close(slave);
      close(master);
      TEST_ASSERT_EQUAL_INT(HAL_OK, status);
    }
#ifdef TCGETS2
    struct termios2 config;
    const long result = syscall(SYS_ioctl, slave, TCGETS2, &config);
#else
    struct termios config;
    const long result = syscall(SYS_ioctl, slave, TCGETS, &config);
#endif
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
#endif

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(invalid_parameters);
#ifdef _WIN32
  RUN_TEST(usb_pnp_identity);
  RUN_TEST(usb_modem_port_name);
#else
  RUN_TEST(usb_sysfs_identity);
  RUN_TEST(pseudo_terminal);
  RUN_TEST(baud_rates);
#endif
  return UNITY_END();
}
