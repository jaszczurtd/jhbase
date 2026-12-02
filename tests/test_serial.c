#ifndef _WIN32
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 600
#endif

#include "jb/array.h"
#include "jb/serial.h"
#include "unity.h"

#ifndef _WIN32
#include <asm/termios.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

void setUp(void) {}
void tearDown(void) {}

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
  jb_serial_close(NULL);
}

#ifndef _WIN32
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
#ifndef _WIN32
  RUN_TEST(pseudo_terminal);
  RUN_TEST(baud_rates);
#endif
  return UNITY_END();
}
