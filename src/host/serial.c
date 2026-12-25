#if !defined(_WIN32)
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "serial_ports_internal.h"
#include <stdlib.h>

jb_serial_win_frame_t jb_serial_win_frame(const jb_serial_format_t *format) {
  /* NOPARITY, EVENPARITY and ODDPARITY of windows.h. */
  static const uint8_t parities[] = {0, 2, 1};
  const jb_serial_win_frame_t frame = {format->data_bits, parities[format->parity],
                                       format->stop_bits == 2 ? 2 : 0,
                                       format->parity != JB_SERIAL_PARITY_NONE};
  return frame;
}

#ifdef _WIN32
#include "jb/abi.h"
#include <wchar.h>
#include <windows.h>

JB_STATIC_ASSERT(NOPARITY == 0 && ODDPARITY == 1 && EVENPARITY == 2, "parity values");
JB_STATIC_ASSERT(ONESTOPBIT == 0 && TWOSTOPBITS == 2, "stop bit values");

struct jb_serial {
  HANDLE handle;
};

static hal_status_t serial_error(DWORD error) {
  switch (error) {
  case ERROR_FILE_NOT_FOUND:
  case ERROR_PATH_NOT_FOUND:
    return HAL_ENOENT;
  case ERROR_ACCESS_DENIED:
  case ERROR_SHARING_VIOLATION:
    return HAL_EBUSY;
  case ERROR_INVALID_PARAMETER:
    return HAL_EINVAL;
  case ERROR_NOT_SUPPORTED:
  case ERROR_INVALID_FUNCTION:
    return HAL_EUNSUPPORTED;
  case ERROR_SEM_TIMEOUT:
    return HAL_ETIMEOUT;
  default:
    return HAL_EIO;
  }
}

static void apply_format(DCB *config, const jb_serial_format_t *format) {
  const jb_serial_win_frame_t frame = jb_serial_win_frame(format);
  config->BaudRate = format->baud;
  config->ByteSize = frame.byte_size;
  config->Parity = frame.parity;
  config->fParity = frame.check_parity;
  config->StopBits = frame.stop_bits;
}

static hal_status_t open_port(jb_serial_t *port, const char *device, uint32_t baud) {
  wchar_t name[16] = L"\\\\.\\COM";
  size_t end = wcslen(name);
  port->handle = INVALID_HANDLE_VALUE;
  if ((device[0] != 'C' && device[0] != 'c') || (device[1] != 'O' && device[1] != 'o') ||
      (device[2] != 'M' && device[2] != 'm') || device[3] < '1' || device[3] > '9')
    return HAL_EINVAL;
  for (const char *digit = device + 3; *digit; ++digit) {
    if (*digit < '0' || *digit > '9' || end + 1 >= sizeof name / sizeof name[0])
      return HAL_EINVAL;
    name[end++] = (wchar_t)*digit;
  }
  name[end] = L'\0';
  port->handle = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, NULL);
  if (port->handle == INVALID_HANDLE_VALUE)
    return serial_error(GetLastError());

  DCB config = {0};
  config.DCBlength = sizeof config;
  if (!GetCommState(port->handle, &config))
    return serial_error(GetLastError());
  apply_format(&config, &(jb_serial_format_t){baud, 8, JB_SERIAL_PARITY_NONE, 1});
  config.fBinary = TRUE;
  config.fOutxCtsFlow = FALSE;
  config.fOutxDsrFlow = FALSE;
  config.fDtrControl = DTR_CONTROL_DISABLE;
  config.fDsrSensitivity = FALSE;
  config.fTXContinueOnXoff = TRUE;
  config.fOutX = FALSE;
  config.fInX = FALSE;
  config.fErrorChar = FALSE;
  config.fNull = FALSE;
  config.fRtsControl = RTS_CONTROL_DISABLE;
  config.fAbortOnError = FALSE;
  return SetCommState(port->handle, &config) ? HAL_OK : serial_error(GetLastError());
}

static hal_status_t set_format(jb_serial_t *port, const jb_serial_format_t *format) {
  DCB config = {0};
  config.DCBlength = sizeof config;
  if (!GetCommState(port->handle, &config))
    return serial_error(GetLastError());
  apply_format(&config, format);
  return SetCommState(port->handle, &config) ? HAL_OK : serial_error(GetLastError());
}

static hal_status_t set_lines(jb_serial_t *port, bool dtr, bool rts) {
  DCB config = {0};
  config.DCBlength = sizeof config;
  if (!GetCommState(port->handle, &config))
    return serial_error(GetLastError());
  config.fDtrControl = dtr ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;
  config.fRtsControl = rts ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
  return SetCommState(port->handle, &config) ? HAL_OK : serial_error(GetLastError());
}

static hal_status_t set_hangup(jb_serial_t *port, bool hangup) {
  (void)port;
  (void)hangup;
  return HAL_EUNSUPPORTED;
}

static hal_status_t transfer(jb_serial_t *port, void *input, const void *output, size_t size,
                             uint32_t timeout_ms, size_t *count) {
  const DWORD length = size > INT32_MAX ? INT32_MAX : (DWORD)size;
  DWORD transferred = 0;
  COMMTIMEOUTS timeouts = {0};
  timeouts.ReadIntervalTimeout = MAXDWORD;
  if (timeout_ms != 0) {
    timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
    timeouts.ReadTotalTimeoutConstant = timeout_ms;
    timeouts.WriteTotalTimeoutConstant = timeout_ms;
  }
  if (!SetCommTimeouts(port->handle, &timeouts))
    return serial_error(GetLastError());
  const BOOL ok = input != NULL ? ReadFile(port->handle, input, length, &transferred, NULL)
                                : WriteFile(port->handle, output, length, &transferred, NULL);
  /* Bytes moved before a failure count; the next call meets the error. */
  if (!ok && transferred == 0)
    return serial_error(GetLastError());
  *count = transferred;
  return HAL_OK;
}

static void close_port(jb_serial_t *port) {
  if (port->handle != INVALID_HANDLE_VALUE)
    CloseHandle(port->handle);
}
#else
#include <asm/termios.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

struct jb_serial {
  int fd;
};

static hal_status_t serial_error(int error) {
  switch (error) {
  case ENOENT:
  case ENODEV:
  case ENXIO:
    return HAL_ENOENT;
  case EACCES:
  case EPERM:
    return HAL_EPERM;
  case EBUSY:
  case EWOULDBLOCK:
    return HAL_EBUSY;
  case ENOTTY:
  case EOPNOTSUPP:
    return HAL_EUNSUPPORTED;
  case EINVAL:
    return HAL_EINVAL;
  default:
    return HAL_EIO;
  }
}

#ifdef TCGETS2
typedef struct termios2 line_config_t;
#define GET_CONFIG TCGETS2
#define SET_CONFIG TCSETS2
#else
/* The PowerPC termios ABI already carries numeric line speeds. */
typedef struct termios line_config_t;
#define GET_CONFIG TCGETS
#define SET_CONFIG TCSETS
#endif
#ifndef CMSPAR
#define CMSPAR 0
#endif

/* Use the kernel request ABI on both glibc and musl. */
static hal_status_t get_config(jb_serial_t *port, line_config_t *config) {
  return syscall(SYS_ioctl, port->fd, GET_CONFIG, config) == 0 ? HAL_OK : serial_error(errno);
}

static hal_status_t set_config(jb_serial_t *port, const line_config_t *config) {
  return syscall(SYS_ioctl, port->fd, SET_CONFIG, config) == 0 ? HAL_OK : serial_error(errno);
}

unsigned jb_serial_linux_frame(const jb_serial_format_t *format) {
  static const tcflag_t sizes[] = {CS5, CS6, CS7, CS8};
  tcflag_t frame = sizes[format->data_bits - 5u];
  if (format->parity != JB_SERIAL_PARITY_NONE)
    frame |= PARENB;
  if (format->parity == JB_SERIAL_PARITY_ODD)
    frame |= PARODD;
  if (format->stop_bits == 2)
    frame |= CSTOPB;
  return frame;
}

/* The speed and frame of format in config, as pyserial sets them: the input
 * keeps every bit and is not checked for parity. */
static void apply_format(line_config_t *config, const jb_serial_format_t *format) {
  config->c_iflag &= ~(tcflag_t)(INPCK | ISTRIP);
  config->c_cflag &= ~(tcflag_t)(CSIZE | PARENB | PARODD | CMSPAR | CSTOPB | CBAUD | CIBAUD);
  config->c_cflag |= jb_serial_linux_frame(format) | BOTHER;
  config->c_ispeed = format->baud;
  config->c_ospeed = format->baud;
}

static hal_status_t open_port(jb_serial_t *port, const char *device, uint32_t baud) {
  port->fd = -1;
  if (device[0] != '/')
    return HAL_EINVAL;
  port->fd = open(device, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  if (port->fd < 0 || flock(port->fd, LOCK_EX | LOCK_NB) < 0)
    return serial_error(errno);

  line_config_t config;
  hal_status_t status = get_config(port, &config);
  if (status != HAL_OK)
    return status;
  config.c_iflag &=
      ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON | IXOFF | IXANY);
  config.c_oflag &= ~(tcflag_t)OPOST;
  config.c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  config.c_cflag &= ~(tcflag_t)CRTSCTS;
  config.c_cflag |= CLOCAL | CREAD;
  config.c_cc[VMIN] = 1;
  config.c_cc[VTIME] = 0;
  apply_format(&config, &(jb_serial_format_t){baud, 8, JB_SERIAL_PARITY_NONE, 1});
  return set_config(port, &config);
}

static hal_status_t set_format(jb_serial_t *port, const jb_serial_format_t *format) {
  line_config_t config;
  const hal_status_t status = get_config(port, &config);
  if (status != HAL_OK)
    return status;
  apply_format(&config, format);
  return set_config(port, &config);
}

static hal_status_t set_lines(jb_serial_t *port, bool dtr, bool rts) {
  int lines;
  if (syscall(SYS_ioctl, port->fd, TIOCMGET, &lines) < 0)
    return serial_error(errno);
  lines &= ~(TIOCM_DTR | TIOCM_RTS);
  if (dtr)
    lines |= TIOCM_DTR;
  if (rts)
    lines |= TIOCM_RTS;
  return syscall(SYS_ioctl, port->fd, TIOCMSET, &lines) == 0 ? HAL_OK : serial_error(errno);
}

static hal_status_t set_hangup(jb_serial_t *port, bool hangup) {
  line_config_t config;
  const hal_status_t status = get_config(port, &config);
  if (status != HAL_OK)
    return status;
  if (hangup)
    config.c_cflag |= HUPCL;
  else
    config.c_cflag &= ~(tcflag_t)HUPCL;
  return set_config(port, &config);
}

static uint64_t monotonic_ms(void) {
  struct timespec time;
  clock_gettime(CLOCK_MONOTONIC, &time);
  return (uint64_t)time.tv_sec * 1000u + (uint64_t)time.tv_nsec / 1000000u;
}

static hal_status_t transfer(jb_serial_t *port, void *input, const void *output, size_t size,
                             uint32_t timeout_ms, size_t *count) {
  const size_t length = size > INT32_MAX ? INT32_MAX : size;
  struct pollfd descriptor = {port->fd, input != NULL ? POLLIN : POLLOUT, 0};
  const uint64_t start = monotonic_ms();
  int remaining = (int)timeout_ms;
  for (;;) {
    const int ready = poll(&descriptor, 1, remaining);
    if (ready == 0)
      return HAL_OK;
    if (ready < 0) {
      if (errno != EINTR)
        return serial_error(errno);
    } else {
      if ((descriptor.revents & descriptor.events) == 0)
        return HAL_EIO;
      const ssize_t transferred =
          input != NULL ? read(port->fd, input, length) : write(port->fd, output, length);
      if (transferred > 0) {
        *count = (size_t)transferred;
        return HAL_OK;
      }
      if (transferred == 0)
        return HAL_EIO;
      if (errno != EINTR && errno != EAGAIN)
        return serial_error(errno);
    }
    const uint64_t elapsed = monotonic_ms() - start;
    if (elapsed >= timeout_ms)
      return HAL_OK;
    remaining = (int)(timeout_ms - elapsed);
  }
}

static void close_port(jb_serial_t *port) {
  if (port->fd >= 0)
    close(port->fd);
}
#endif

hal_status_t jb_serial_open(const char *device, uint32_t baud, jb_serial_t **port) {
  if (port == NULL)
    return HAL_EINVAL;
  *port = NULL;
  if (device == NULL || *device == '\0' || baud == 0)
    return HAL_EINVAL;
  jb_serial_t *opened = malloc(sizeof *opened);
  if (opened == NULL)
    return HAL_ENOMEM;
  const hal_status_t status = open_port(opened, device, baud);
  if (status != HAL_OK) {
    jb_serial_close(opened);
    return status;
  }
  *port = opened;
  return HAL_OK;
}

hal_status_t jb_serial_set_format(jb_serial_t *port, const jb_serial_format_t *format) {
  if (port == NULL || format == NULL || format->baud == 0 || format->data_bits < 5 ||
      format->data_bits > 8 || format->stop_bits < 1 || format->stop_bits > 2 ||
      (unsigned)format->parity > (unsigned)JB_SERIAL_PARITY_ODD)
    return HAL_EINVAL;
  return set_format(port, format);
}

hal_status_t jb_serial_set_lines(jb_serial_t *port, bool dtr, bool rts) {
  return port != NULL ? set_lines(port, dtr, rts) : HAL_EINVAL;
}

hal_status_t jb_serial_set_hangup(jb_serial_t *port, bool hangup) {
  return port != NULL ? set_hangup(port, hangup) : HAL_EINVAL;
}

static hal_status_t serial_transfer(jb_serial_t *port, void *input, const void *output, size_t size,
                                    uint32_t timeout_ms, size_t *count) {
  if (count == NULL)
    return HAL_EINVAL;
  *count = 0;
  if (port == NULL || timeout_ms > INT32_MAX ||
      (size != 0 && input == NULL && (output == NULL || timeout_ms == 0)))
    return HAL_EINVAL;
  if (size == 0)
    return HAL_OK;
  const hal_status_t status = transfer(port, input, output, size, timeout_ms, count);
  if (status != HAL_OK || *count != 0)
    return status;
  return timeout_ms == 0 ? HAL_EAGAIN : HAL_ETIMEOUT;
}

hal_status_t jb_serial_read(jb_serial_t *port, void *data, size_t size, uint32_t timeout_ms,
                            size_t *count) {
  return serial_transfer(port, data, NULL, size, timeout_ms, count);
}

hal_status_t jb_serial_write(jb_serial_t *port, const void *data, size_t size, uint32_t timeout_ms,
                             size_t *count) {
  return serial_transfer(port, NULL, data, size, timeout_ms, count);
}

void jb_serial_close(jb_serial_t *port) {
  if (port != NULL) {
    close_port(port);
    free(port);
  }
}
