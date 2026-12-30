#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include "jb/file.h"
#include "file_internal.h"
#include "jb/utf8.h"
#include "jb/vector.h"
#include "support.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <windows.h>

#include <bcrypt.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
using namespace jb_host;
struct native_file {
#ifdef _WIN32
  HANDLE value = INVALID_HANDLE_VALUE;
  bool close() {
    const HANDLE old = value;
    value = INVALID_HANDLE_VALUE;
    return old == INVALID_HANDLE_VALUE || CloseHandle(old) != 0;
  }
#else
  int value = -1;
  bool close() {
    const int old = value;
    value = -1;
    // Do not retry close after EINTR: the descriptor may already be reused.
    return old == -1 || ::close(old) == 0;
  }
#endif
  ~native_file() { (void)close(); }
  native_file() = default;
  native_file(const native_file &) = delete;
  native_file &operator=(const native_file &) = delete;
};

uint64_t open_read(const fs::path &path, native_file &file) {
#ifdef _WIN32
  file.value = CreateFileW(
      path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (file.value == INVALID_HANDLE_VALUE)
    io_error();
  if (GetFileType(file.value) != FILE_TYPE_DISK)
    throw failure{HAL_ETYPE};
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(file.value, &info))
    io_error();
  if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
    throw failure{HAL_ETYPE};
  const uint64_t size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
#else
  file.value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (file.value == -1)
    io_error();
  struct stat info;
  if (::fstat(file.value, &info) != 0)
    io_error();
  if (!S_ISREG(info.st_mode))
    throw failure{HAL_ETYPE};
  if (info.st_size < 0)
    throw failure{HAL_EIO};
  const uint64_t size = static_cast<uint64_t>(info.st_size);
#endif
  return size;
}

size_t read_chunk(native_file &file, unsigned char *data, size_t length) {
#ifdef _WIN32
  DWORD count = 0;
  if (!ReadFile(file.value, data, static_cast<DWORD>(length), &count, nullptr))
    io_error();
  return count;
#else
  ssize_t count;
  do {
    count = ::read(file.value, data, length);
  } while (count == -1 && errno == EINTR);
  if (count == -1)
    io_error();
  return static_cast<size_t>(count);
#endif
}

struct temporary_file {
  fs::path path;
  native_file file;
  ~temporary_file() {
    (void)file.close();
    if (!path.empty()) {
#ifdef _WIN32
      (void)DeleteFileW(path.c_str());
#else
      (void)::unlink(path.c_str());
#endif
    }
  }
};

fs::path::string_type temporary_suffix() {
  unsigned char random[16];
#ifdef _WIN32
  if (BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
    throw failure{HAL_EIO};
  constexpr wchar_t hex[] = L"0123456789abcdef";
#else
  for (size_t used = 0; used < sizeof(random);) {
    const ssize_t count = ::getrandom(random + used, sizeof(random) - used, 0);
    if (count < 0 && errno == EINTR)
      continue;
    if (count < 0)
      io_error();
    if (count == 0)
      throw failure{HAL_EIO};
    used += static_cast<size_t>(count);
  }
  constexpr char hex[] = "0123456789abcdef";
#endif
  fs::path::string_type result;
  result.reserve(2 * sizeof(random));
  for (unsigned char byte : random) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 15]);
  }
  return result;
}
void create_temporary(const fs::path &destination, temporary_file &temp, uint32_t creation_mode) {
  for (unsigned attempt = 0; attempt < 64; ++attempt) {
    auto candidate = destination;
    candidate += ".tmp-";
    candidate += temporary_suffix();
    temp.path = std::move(candidate);
#ifdef _WIN32
    (void)creation_mode;
    temp.file.value = CreateFileW(temp.path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (temp.file.value != INVALID_HANDLE_VALUE) {
      return;
    }
    const DWORD error = GetLastError();
    temp.path.clear();
    if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
      SetLastError(error);
      io_error();
    }
#else
    temp.file.value = ::open(temp.path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC,
                             static_cast<mode_t>(creation_mode));
    if (temp.file.value != -1)
      return;
    const int error = errno;
    temp.path.clear();
    if (error != EEXIST) {
      errno = error;
      io_error();
    }
#endif
  }
  throw failure{HAL_EEXIST};
}

/* stored, when given, counts every byte the OS accepted, also before a failure. */
void write_bytes(native_file &file, const void *data, size_t length, uint64_t *stored = nullptr) {
  const auto *bytes = static_cast<const unsigned char *>(data);
  size_t at = 0;
  while (at < length) {
    const size_t chunk = std::min(length - at, size_t{65536});
#ifdef _WIN32
    DWORD count;
    if (!WriteFile(file.value, bytes + at, static_cast<DWORD>(chunk), &count, nullptr))
      io_error();
#else
    ssize_t count;
    do {
      count = ::write(file.value, bytes + at, chunk);
    } while (count == -1 && errno == EINTR);
    if (count == -1)
      io_error();
#endif
    if (count == 0)
      throw failure{HAL_EIO};
    at += static_cast<size_t>(count);
    if (stored != nullptr)
      *stored += static_cast<uint64_t>(count);
  }
}

void flush_and_close(temporary_file &temp) {
#ifdef _WIN32
  if (!FlushFileBuffers(temp.file.value))
    io_error();
#else
  if (::fsync(temp.file.value) != 0)
    io_error();
#endif
  if (!temp.file.close())
    io_error();
}

/* Preserve an existing file's rwx bits or use the requested mode. When
 * neither applies, open creates the sibling with new_mode subject to umask. */
void create_replacement(const fs::path &destination, temporary_file &temp,
                        const uint32_t *mode = nullptr, uint32_t new_mode = 0600) {
  const fs::path parent = destination.has_parent_path() ? destination.parent_path() : fs::path(".");
  fs::create_directories(parent);
#ifndef _WIN32
  struct stat info {};
  const bool exists = ::lstat(destination.c_str(), &info) == 0;
  if (!exists && errno != ENOENT)
    io_error();
  if (exists && !S_ISREG(info.st_mode))
    throw failure{HAL_ETYPE};
  create_temporary(destination, temp, mode || exists ? 0600u : new_mode);
  if (mode != nullptr) {
    if (::fchmod(temp.file.value, static_cast<mode_t>(*mode)) != 0)
      io_error();
  } else if (exists) {
    if (::fchmod(temp.file.value, info.st_mode & 0777) != 0)
      io_error();
  }
#else
  (void)mode;
  create_temporary(destination, temp, new_mode);
#endif
}

void publish_temporary(temporary_file &temp, const fs::path &destination, bool *changed) {
#ifdef _WIN32
  if (!MoveFileExW(temp.path.c_str(), destination.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    io_error();
#else
  const auto parent = destination.has_parent_path() ? destination.parent_path() : fs::path(".");
  native_file directory;
  directory.value = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
  if (directory.value == -1)
    io_error();
  if (::rename(temp.path.c_str(), destination.c_str()) != 0)
    io_error();
#endif
  temp.path.clear();
  *changed = true;
#ifndef _WIN32
  if (::fsync(directory.value) != 0)
    io_error();
#endif
}

bool regular_destination(const fs::path &path) {
  const auto kind = fs::symlink_status(path);
  if (!fs::exists(kind))
    return false;
#ifdef _WIN32
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES)
    io_error();
  if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
    throw failure{HAL_ETYPE};
#endif
  if (!fs::is_regular_file(kind))
    throw failure{HAL_ETYPE};
  return true;
}

/* Tells an edited file from the one compared before without reading it again. */
struct file_stamp {
  uintmax_t size = 0;
  fs::file_time_type time{};
  bool operator==(const file_stamp &other) const {
    return size == other.size && time == other.time;
  }
};

file_stamp stamp_of(const fs::path &path) {
  file_stamp stamp;
  stamp.size = fs::file_size(path);
  stamp.time = fs::last_write_time(path);
  return stamp;
}

/* Whether path is a regular file holding exactly data. file keeps the
 * descriptor or handle of the compared file (POSIX opens it without following
 * a final link), so a later change reaches that file even if the path names
 * another one by then. A reported size above length settles a difference, as
 * the limit of jb_file_read did; a smaller one, such as the 0 of a /proc
 * file, does not, so the bytes up to end of file decide. */
bool same_file(const fs::path &path, const void *data, size_t length, native_file &file) {
  if (!regular_destination(path))
    return false;
#ifdef _WIN32
  const uint64_t size = open_read(path, file);
#else
  file.value = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (file.value == -1) {
    // Gone since the check counts as missing; a link put there is rejected.
    if (errno == ENOENT || errno == ENOTDIR)
      return false;
    if (errno == ELOOP)
      throw failure{HAL_ETYPE};
    io_error();
  }
  struct stat info;
  if (::fstat(file.value, &info) != 0)
    io_error();
  if (!S_ISREG(info.st_mode))
    throw failure{HAL_ETYPE};
  if (info.st_size < 0)
    throw failure{HAL_EIO};
  const uint64_t size = static_cast<uint64_t>(info.st_size);
#endif
  if (size > length)
    return false;
  const auto *bytes = static_cast<const unsigned char *>(data);
  unsigned char chunk[4096];
  size_t at = 0;
  for (;;) {
    const size_t count = read_chunk(file, chunk, sizeof(chunk));
    if (count == 0)
      return at == length;
    if (count > length - at || std::memcmp(chunk, bytes + at, count) != 0)
      return false;
    at += count;
  }
}
fs::path absolute_path(const char *path) {
  auto result = path_from(path);
  if (!result.is_absolute())
    throw failure{HAL_EINVAL};
  return result;
}

void remove_temporary(temporary_file &temp) {
  if (!temp.file.close())
    io_error();
  if (!temp.path.empty()) {
    fs::remove(temp.path);
    temp.path.clear();
  }
}

bool same_paths(const fs::path &destination, const fs::path &temporary) {
  if (!regular_destination(destination))
    return false;
  native_file left, right;
  if (open_read(destination, left) != open_read(temporary, right))
    return false;
  unsigned char a[4096], b[4096];
  for (;;) {
    const auto n = read_chunk(left, a, sizeof(a));
    size_t offset = 0;
    while (offset < n) {
      const auto m = read_chunk(right, b + offset, n - offset);
      if (m == 0)
        return false;
      offset += m;
    }
    if (n == 0)
      return read_chunk(right, b, 1) == 0;
    if (std::memcmp(a, b, n) != 0)
      return false;
  }
}

#ifdef _WIN32
using local_memory = std::unique_ptr<void, decltype(&LocalFree)>;
local_memory private_directory_security() {
  native_file token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value))
    io_error();
  DWORD bytes = 0;
  GetTokenInformation(token.value, TokenUser, nullptr, 0, &bytes);
  if (bytes == 0)
    io_error();
  std::vector<unsigned char> buffer(bytes);
  if (!GetTokenInformation(token.value, TokenUser, buffer.data(), bytes, &bytes))
    io_error();
  LPWSTR sid_text = nullptr;
  if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER *>(buffer.data())->User.Sid, &sid_text))
    io_error();
  local_memory sid(sid_text, LocalFree);
  const std::wstring sddl = L"D:P(A;OICI;FA;;;" + std::wstring(sid_text) + L")";
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                            &descriptor, nullptr))
    io_error();
  return local_memory(descriptor, LocalFree);
}
#endif
} // namespace

extern "C" hal_status_t jb_file_read(const char *path, size_t max_bytes, jb_file_data_t *out) {
  if (out == nullptr)
    return HAL_EINVAL;
  if (out->data != nullptr || out->length != 0)
    return HAL_ESTATE;
  return boundary([&] {
    native_file file;
    const uint64_t initial = open_read(path_from(path), file);
    if (initial > max_bytes)
      throw failure{HAL_EOVERFLOW};
    struct read_buffer {
      jb_vector_t value{};
      ~read_buffer() { jb_vector_destroy(&value); }
    } bytes;
    const auto initialized = jb_vector_init(&bytes.value, 1, jb_heap_allocator());
    if (initialized != HAL_OK)
      throw failure{initialized};
    const auto reserved = jb_vector_reserve(&bytes.value, static_cast<size_t>(initial));
    if (reserved != HAL_OK)
      throw failure{reserved};
    unsigned char chunk[4096];
    for (;;) {
      const size_t count = read_chunk(file, chunk, sizeof(chunk));
      if (count == 0)
        break;
      if (count > max_bytes - jb_vector_size(&bytes.value))
        throw failure{HAL_EOVERFLOW};
      const size_t required = jb_vector_size(&bytes.value) + count;
      const size_t current = jb_vector_capacity(&bytes.value);
      if (required > current) {
        // Unknown or growing sizes need amortized growth within the caller's limit.
        const size_t grown = current + std::min(current, max_bytes - current);
        const auto reserved_more = jb_vector_reserve(&bytes.value, std::max(required, grown));
        if (reserved_more != HAL_OK)
          throw failure{reserved_more};
      }
      const auto appended = jb_vector_append(&bytes.value, chunk, count);
      if (appended != HAL_OK)
        throw failure{appended};
    }
    if (!file.close())
      io_error();
    const auto shrunk = jb_vector_shrink_to_fit(&bytes.value);
    if (shrunk != HAL_OK)
      throw failure{shrunk};
    void *data = nullptr;
    size_t length = 0, capacity = 0;
    const auto detached = jb_vector_detach(&bytes.value, &data, &length, &capacity);
    if (detached != HAL_OK)
      throw failure{detached};
    *out = {static_cast<unsigned char *>(data), length};
  });
}

extern "C" void jb_file_release(jb_file_data_t *data) {
  if (data != nullptr) {
    std::free(data->data);
    *data = {};
  }
}

namespace {
/* Compare, then publish data at path; mode, when given, is the requested
 * POSIX permission bits of the result (ignored on Windows). */
hal_status_t write_atomic(const char *path, const void *data, size_t length, bool check_only,
                          const uint32_t *mode, bool *changed) {
  if (changed == nullptr || (data == nullptr && length != 0))
    return HAL_EINVAL;
  return boundary([&] {
    const fs::path destination = path_from(path);
    native_file compared;
    const bool same = same_file(destination, data, length, compared);
#ifndef _WIN32
    if (same && mode != nullptr) {
      // Through the compared descriptor: the path may name another file now.
      struct stat info;
      if (::fstat(compared.value, &info) != 0)
        io_error();
      if ((info.st_mode & 07777) != *mode) {
        if (!check_only) {
          if (::fchmod(compared.value, static_cast<mode_t>(*mode)) != 0)
            io_error();
          // The new bits are visible: a later error keeps changed=true.
          *changed = true;
          if (::fsync(compared.value) != 0)
            io_error();
        }
        if (!compared.close())
          io_error();
        *changed = true;
        return;
      }
    }
#endif
    // A failed close comes before any result or replacement, and a read
    // handle must not hold the destination while it is replaced.
    if (!compared.close())
      io_error();
    if (same || check_only) {
      *changed = !same;
      return;
    }
    temporary_file temp;
    create_replacement(destination, temp, mode, 0666);
    write_bytes(temp.file, data, length);
    flush_and_close(temp);
    publish_temporary(temp, destination, changed);
  });
}
} // namespace

extern "C" hal_status_t jb_file_write_atomic(const char *path, const void *data, size_t length,
                                             bool check_only, bool *changed) {
  return write_atomic(path, data, length, check_only, nullptr, changed);
}

extern "C" hal_status_t jb_file_write_atomic_mode(const char *path, const void *data, size_t length,
                                                  bool check_only, uint32_t mode, bool *changed) {
  if (mode > 0777)
    return HAL_EINVAL;
  return write_atomic(path, data, length, check_only, &mode, changed);
}

struct jb_file_writer {
  fs::path destination;
  temporary_file temp;
  uint64_t limit = 0, written = 0;
  bool failed = false, prepared = false, unchanged = false;
  file_stamp compared;
};
struct jb_file_lock {
  native_file file;
};
struct jb_temp_dir {
  fs::path path;
  std::string text;
};

extern "C" hal_status_t jb_file_writer_begin(const char *path, uint64_t max_bytes,
                                             jb_file_writer_t **out) {
  if (out == nullptr)
    return HAL_EINVAL;
  if (*out != nullptr)
    return HAL_ESTATE;
  return boundary([&] {
    auto owner = std::make_unique<jb_file_writer>();
    owner->destination = absolute_path(path);
    (void)regular_destination(owner->destination);
    owner->limit = max_bytes;
    create_replacement(owner->destination, owner->temp);
    *out = owner.release();
  });
}

extern "C" hal_status_t jb_file_writer_write(jb_file_writer_t *writer, const void *data,
                                             size_t length) {
  if (writer == nullptr)
    return HAL_EINVAL;
  if (writer->failed)
    return HAL_ESTATE;
  const auto status = boundary([&] {
    if (data == nullptr && length != 0)
      throw failure{HAL_EINVAL};
    if (writer->prepared)
      throw failure{HAL_ESTATE};
    if (length > writer->limit - writer->written)
      throw failure{HAL_EOVERFLOW};
    write_bytes(writer->temp.file, data, length, &writer->written);
  });
  if (status != HAL_OK)
    writer->failed = true;
  return status;
}

extern "C" hal_status_t jb_file_writer_size(const jb_file_writer_t *writer, uint64_t *bytes) {
  if (writer == nullptr || bytes == nullptr)
    return HAL_EINVAL;
  *bytes = writer->written;
  return HAL_OK;
}

extern "C" hal_status_t jb_file_writer_prepare(jb_file_writer_t *writer) {
  if (writer == nullptr)
    return HAL_EINVAL;
  if (writer->failed)
    return HAL_ESTATE;
  if (writer->prepared)
    return HAL_OK;
  const auto status = boundary([&] {
    flush_and_close(writer->temp);
    if (regular_destination(writer->destination)) {
      writer->compared = stamp_of(writer->destination);
      writer->unchanged = same_paths(writer->destination, writer->temp.path);
    }
  });
  writer->prepared = status == HAL_OK;
  writer->failed = !writer->prepared;
  return status;
}

extern "C" hal_status_t jb_file_writer_commit(jb_file_writer_t **writer, bool *changed) {
  if (writer == nullptr || *writer == nullptr || changed == nullptr)
    return HAL_EINVAL;
  std::unique_ptr<jb_file_writer> owner(*writer);
  *writer = nullptr;
  auto status = jb_file_writer_prepare(owner.get());
  if (status == HAL_OK)
    status = boundary([&] {
      /* The destination can have changed since an earlier preparation. */
      if (regular_destination(owner->destination) && owner->unchanged &&
          stamp_of(owner->destination) == owner->compared) {
        remove_temporary(owner->temp);
        *changed = false;
      } else {
        publish_temporary(owner->temp, owner->destination, changed);
      }
    });
  // Report cleanup failures even when publication was refused before rename.
  const auto cleanup = boundary([&] { remove_temporary(owner->temp); });
  return status != HAL_OK ? status : cleanup;
}

extern "C" hal_status_t jb_file_writer_abort(jb_file_writer_t **writer) {
  if (writer == nullptr || *writer == nullptr)
    return HAL_OK;
  std::unique_ptr<jb_file_writer> owner(*writer);
  *writer = nullptr;
  return boundary([&] { remove_temporary(owner->temp); });
}

extern "C" hal_status_t jb_file_lock_acquire(const char *path, uint32_t timeout_ms,
                                             jb_cancel_fn canceled, void *context,
                                             jb_file_lock_t **out) {
  if (out == nullptr)
    return HAL_EINVAL;
  if (*out != nullptr)
    return HAL_ESTATE;
  return boundary([&] {
    const auto started = std::chrono::steady_clock::now();
    if (canceled != nullptr && canceled(context))
      throw failure{HAL_ECANCELED};
    const auto name = absolute_path(path);
    (void)regular_destination(name);
    auto owner = std::make_unique<jb_file_lock>();
#ifdef _WIN32
    owner->file.value =
        CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (owner->file.value == INVALID_HANDLE_VALUE)
      io_error();
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(owner->file.value, &info))
      io_error();
    if (GetFileType(owner->file.value) != FILE_TYPE_DISK ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
      throw failure{HAL_ETYPE};
#else
    owner->file.value =
        ::open(name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, 0600);
    if (owner->file.value < 0) {
      if (errno == ELOOP)
        throw failure{HAL_ETYPE};
      io_error();
    }
    struct stat info;
    if (::fstat(owner->file.value, &info) != 0)
      io_error();
    if (!S_ISREG(info.st_mode))
      throw failure{HAL_ETYPE};
#endif
    bool first_attempt = true;
    for (;;) {
      if (canceled != nullptr && canceled(context))
        throw failure{HAL_ECANCELED};
      if (!first_attempt && timeout_ms != 0 && timeout_ms != UINT32_MAX &&
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                started)
                  .count() >= timeout_ms)
        throw failure{HAL_ETIMEOUT};
      first_attempt = false;
#ifdef _WIN32
      OVERLAPPED position{};
      if (LockFileEx(owner->file.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1,
                     0, &position))
        break;
      if (GetLastError() != ERROR_LOCK_VIOLATION)
        io_error();
#else
      if (::flock(owner->file.value, LOCK_EX | LOCK_NB) == 0)
        break;
      if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        io_error();
#endif
      if (timeout_ms == 0)
        throw failure{HAL_EBUSY};
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    *out = owner.release();
  });
}

extern "C" hal_status_t jb_file_lock_release(jb_file_lock_t **lock) {
  if (lock == nullptr || *lock == nullptr)
    return HAL_OK;
  std::unique_ptr<jb_file_lock> owner(*lock);
  *lock = nullptr;
  return boundary([&] {
    if (!owner->file.close())
      io_error();
  });
}

extern "C" hal_status_t jb_temp_dir_create(const char *parent, jb_temp_dir_t **out) {
  if (out == nullptr)
    return HAL_EINVAL;
  if (*out != nullptr)
    return HAL_ESTATE;
  return boundary([&] {
    auto owner = std::make_unique<jb_temp_dir>();
    const auto base = absolute_path(parent);
#ifdef _WIN32
    auto descriptor = private_directory_security();
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor.get(), FALSE};
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
      owner->path = base / (L".jb-dir-" + temporary_suffix());
      owner->text = owner->path.u8string();
      if (CreateDirectoryW(owner->path.c_str(), &security)) {
        *out = owner.release();
        return;
      }
      if (GetLastError() != ERROR_ALREADY_EXISTS)
        io_error();
    }
    throw failure{HAL_EEXIST};
#else
    const std::string pattern = (base / ".jb-dir-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back(0);
    if (::mkdtemp(name.data()) == nullptr)
      io_error();
    try {
      if (::chmod(name.data(), 0700) != 0)
        io_error();
      owner->path = name.data();
      owner->text = owner->path.u8string();
    } catch (...) {
      ::rmdir(name.data());
      throw;
    }
    *out = owner.release();
#endif
  });
}

extern "C" const char *jb_temp_dir_path(const jb_temp_dir_t *directory) {
  return directory == nullptr ? nullptr : directory->text.c_str();
}

extern "C" void jb_temp_dir_forget(jb_temp_dir_t **directory) {
  delete *directory;
  *directory = nullptr;
}

extern "C" hal_status_t jb_temp_dir_remove(jb_temp_dir_t **directory) {
  if (directory == nullptr || *directory == nullptr)
    return HAL_OK;
  const auto status = boundary([&] { fs::remove_all((*directory)->path); });
  if (status == HAL_OK)
    jb_temp_dir_forget(directory);
  return status;
}
