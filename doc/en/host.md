# Host files, processes, serial ports and JSON configuration

The `jb/file.h` API reads files, resolves UTF-8 paths and publishes complete
output files on Linux and Windows. Enable `JHBASE_HOST=ON` and link `jb::host`.
The implementation requires a C++17 compiler and runtime; its public functions
can be called from C11. Host allocations and system headers stay outside
`jb::base`. The option is OFF by default and requires a Linux or Windows target.
The separate [filesystem target](filesystem.md), `jb::filesystem`, implements
directory and path operations in C11 without the C++ runtime. It also owns
`jb_path_resolve` and the heap allocator for [C containers](containers.md).

```sh
cmake -S . -B .build/host -G Ninja -DCMAKE_BUILD_TYPE=Release -DJHBASE_HOST=ON
cmake --build .build/host
ctest --test-dir .build/host --output-on-failure
```

Install normally with `cmake --install`. The exported package provides
`jb::host` when built with this option; a C application also needs the C++ linker
and runtime. The status-only package carries no host code.

## Serial ports

`jb_serial_visit` in `jb/serial.h` lists the serial ports that pyserial 3.5
`serial.tools.list_ports.comports()` lists, with the same values. A record
holds the device name, description, hardware ID, USB VID and PID, serial
number, location, manufacturer, product and interface string. A field that
pyserial reports as `None` is `NULL`. The device name is a `/dev` path on
Linux and the PortName of the device on Windows. Windows reports no product
or interface string; `bus_description` holds the description the USB bus
reports for the device, which is its product string.

The callback receives borrowed UTF-8 strings. Copy any values you need after
it returns. The callback can stop enumeration by returning a status other
than `HAL_OK`.

Enumeration reads Linux sysfs or the Windows Plug and Play device tree
without opening a port. Where pyserial raises an exception for the whole
list, `jb_serial_visit` skips the affected port or treats the invalid text as
missing; `jb/serial.h` lists these cases. A device can expose several ports
that share the same USB identity. The result can change when devices are
connected or removed.

Use `jb/serial.h` to open an 8N1 port with flow control disabled. Pass an
absolute device path on Linux or a COM name such as `COM12` on Windows.
Linux takes an advisory lock compatible with pyserial. Windows opens the
port without sharing. The device and driver determine which baud rates and
modem controls are available. Call `jb_serial_set_lines` if you need specific
DTR and RTS states. On Linux the last close of a port usually lowers both
lines (the HUPCL flag); `jb_serial_set_hangup(port, false)` keeps them as set
after `jb_serial_close`. Windows has no such setting and returns
`HAL_EUNSUPPORTED`.

`jb_serial_set_format` changes the speed, data bits, parity and stop bits of
an open port without closing it. DTR, RTS, flow control and the hangup
setting keep their state. A byte with a parity error still reaches
`jb_serial_read`, as in pyserial. A format the driver refuses, such as 5 data
bits with 2 stop bits on Windows, gives `HAL_EINVAL`.

`jb_serial_read` and `jb_serial_write` return a status and place the number of
bytes transferred in `count`. A successful call can transfer fewer bytes than
requested. A read with a zero timeout returns `HAL_EAGAIN` when no data is
ready. A nonempty write requires a positive timeout. An empty write succeeds
with a zero count, including with a zero timeout. Serialize calls on each
handle and release it with `jb_serial_close`.

## Reading and paths

`jb_file_read(path, max_bytes, out)` reads a regular file as exact bytes,
including NUL and CRLF. Initialize `jb_file_data_t` to zero and release it with
`jb_file_release` before reuse. Errors preserve an empty output; an occupied
output gives `HAL_ESTATE`. The size limit is checked before allocation and
during reading, including a growing file. A read follows existing links;
nonregular files give `HAL_ETYPE`. `jb_file_release(NULL)` is allowed.

`jb_path_resolve(base, path, buffer, capacity, required)` requires an explicit
absolute base. It joins and normalizes path components without looking up
links or changing cwd. Paths use host filesystem rules and stay in UTF-8;
this lexical operation does not call the Windows UTF-16 API. Drive-relative Windows paths
are rejected. `(NULL,0)` measures the result including its NUL terminator. A short buffer
gives `HAL_EOVERFLOW`, reports the full size and leaves every byte untouched.

## Comparing and publishing

`jb_file_write_atomic(path, data, length, check_only, changed)` first compares
the entire contents byte for byte. Identical files retain their mtime. Check mode sets `changed` for
a missing or different output and creates no directories or temporary files.
The caller decides whether that difference should cause a failing check.

A write creates missing parents, then an exclusive temporary sibling, writes
all bytes, flushes and closes it before replacement. POSIX also flushes the
parent directory; Windows uses `FlushFileBuffers` and
`MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)`. Failures remove the temporary
file. New POSIX files request mode `0666` subject to umask. Replacing a regular
file preserves its rwx permission bits. Final symlinks, reparse points and
nonregular destinations are rejected. Parent directories follow existing
links, so this API does not confine untrusted paths to a directory.

`jb_file_write_atomic_mode(path, data, length, check_only, mode, changed)`
publishes the same way and also sets the POSIX permission bits of the result
to `mode` (at most `0777`). A written file gets exactly `mode`, whatever the
umask. If the contents are identical but the permission bits differ,
including setuid, setgid and sticky bits, the call changes only the mode,
keeps the mtime and reports `changed=true`; check mode reports it without
touching the file. The mode change goes through the descriptor of the
compared file, opened without following a final link, so a path replaced in
the meantime never passes it to another file, and the call then fsyncs that
descriptor. If this fsync or the close after it fails, the error comes back
with `changed=true`: the new bits are visible but may not survive a crash.
Windows ignores `mode`, so identical contents stay unchanged there.

Calls do not lock external editors. With concurrent writers, the last
successful replacement wins. Errors preserve `changed`, except a POSIX
directory flush failure after replacement: `changed=true` then means the new
bytes are visible but their durability was not confirmed. An error does not
roll back newly created parent directories. Filesystem and sharing limits
still apply.

Functions that can fail return the shared `hal_status_t`. Invalid UTF-8 gives
`HAL_EPROTO`, allocation failure `HAL_ENOMEM`, file limits `HAL_EOVERFLOW`,
missing input `HAL_ENOENT` and access denial `HAL_EPERM`; other I/O failures
give `HAL_EIO` or `HAL_EBUSY`. A held Windows replacement target can also
report `HAL_EPERM` when the OS returns access denied. C++ exceptions are caught
at each C API boundary.

## Child processes

`jb/process.h` provides synchronous `jb_process_run(options, result)` through
`jb::host`. Set an absolute executable path and working directory. Arguments
are a NULL-terminated list excluding `argv[0]`; NULL means no arguments.
The API never invokes a shell or searches PATH. Windows converts UTF-8 to
UTF-16 and quotes arguments for the Microsoft C runtime. Programs using a
custom command-line parser may interpret those arguments differently.

An environment pointer of NULL inherits the parent's environment. A non-NULL
list replaces it completely; `{NULL}` supplies an empty environment. Entries
use `NAME=VALUE` and names must be unique, ignoring case on Windows. The call
does not change parent cwd or environment. Do not mutate the parent environment
concurrently with launch. Child stdin reads EOF.

Both output pipes are drained fairly with bounded buffers. An optional output
callback receives binary chunks on the calling thread, with stream identity.
Bytes remain ordered within each stream; the API promises no ordering between
stdout and stderr. A NULL callback discards output while still draining it.
Return a status other than `HAL_OK` to stop the call with that status.
Callbacks borrow their buffers, must return promptly and must not throw.

`timeout_ms` uses monotonic elapsed time from before launch; zero waits
indefinitely. An optional cancellation callback is polled before launch and
while waiting. Returning true gives `HAL_ECANCELED`. Another thread may request
cancellation through caller-owned atomic state. OS startup, cleanup and callback
execution are outside any hard real-time guarantee. Independent calls can run
concurrently; contexts and callback synchronization belong to the caller.

The result is initialized even on failure. `HAL_OK` means the process was
collected and output drained, regardless of its exit code. Inspect `exit_code`
and, on Linux, `term_signal`. Windows also places OS-forced termination in
`exit_code`; its numeric value is not an application result on a stopped call. `started` can be true for a Linux exec failure,
which remains an API error with `native_error` rather than an exit-code 127
success. The fork-side reporter finishes with 127 before cleanup signals are
sent, preserving the native error and collected exit fields. Invalid input
and callback errors have no native OS error code.
A timeout or cancellation chosen before exit is observed remains the API status
if the child exits naturally during cleanup. Thus `HAL_ETIMEOUT` with `exited=true`
and Linux `term_signal=0` is valid; the exit fields describe the collected child,
not whether it met the budget. A group cleanup error also retains the collected
main-process result.

Each child owns a Linux process group or Windows Job Object. Timeout,
cancellation, callback errors and I/O failures force termination and collect
the main process. Remaining owned descendants are also terminated when the
main process exits normally, so inherited output pipes cannot stall completion.
Once exit is observed, the API snapshots and drains the queued output before
considering a timeout or cancellation. Later writes from other processes are
excluded. This drain may finish after the deadline; output callback errors still
stop immediately. Output remaining on a stopped call may be discarded. This API therefore does
not launch persistent background services.

On Linux, cancellation of a child that has already executed starts with the
SIGINT a terminal Ctrl+C would deliver: the API signals the child's process
group, discards its output and waits until the main process has exited and
every writer has closed the pipes, before it kills the group. The wait lasts at
most 5 seconds and ends earlier when the timeout runs out. A program such as
ninja, whose jobs run in their own process groups, stops those jobs itself on
SIGINT; the group kill alone would leave them running. Timeouts and callback
errors kill the group at once.

Linux descendants that deliberately change their group/session escape ownership;
the API does not provide sandboxing. Windows assigns the suspended child to
its job before allowing it to run and disallows breakaway. Other inherited
handles/descriptors are excluded. Grandchildren are reaped by their OS parent.
On Linux, do not ignore SIGCHLD, set `SA_NOCLDWAIT`, or reap this child elsewhere.

## Threads

`jb/thread.h` starts threads and gives them locks, conditions and a clock
through `jb::host`. `jb_thread_start(&thread, entry, context)` runs
`entry(context)` on a new thread. Finish every started thread with exactly one
`jb_thread_join`, which waits for its end, or `jb_thread_detach`, which lets it
end on its own. `jb_thread_try_join` never waits: it releases a thread that has
ended and returns `false` for one that still runs. A detached thread still
running at process exit ends with the process.

`jb_mutex_t` is a lock for one thread at a time and is not recursive.
`jb_cond_t` lets threads wait for a state change under such a lock:
`jb_cond_wait` waits for `jb_cond_notify_all`, and `jb_cond_wait_for` also
returns after its limit in milliseconds. Both can return without a
notification, so test the awaited state in a loop and keep an own deadline
from `jb_monotonic_ms()` where the total time matters. `jb_sleep_ms` suspends
the calling thread.

The three types hold the native object of the platform and need no
allocation. A static lock or condition starts from `JB_MUTEX_INIT` or
`JB_COND_INIT`; other objects use `jb_mutex_init` and `jb_cond_init` with the
matching destroy call. On Linux a condition from `jb_cond_init` measures its
limit on the monotonic clock, and one from `JB_COND_INIT` on the wall clock.

## Streaming atomic output

`jb_file_writer_begin(path, max_bytes, out)` creates a temporary sibling for an
absolute destination path, creating missing parents. Initialize the opaque owner
to NULL. `jb_file_writer_write` appends exact bytes with bounded memory; the
limit covers their total length and zero permits only an empty file. A failed
append poisons the writer, so a later commit cannot publish incomplete output.
`jb_file_writer_size` reports the bytes appended so far, including those a
failed append stored before its error; the limit check refuses an append
before any of its bytes are written.

`jb_file_writer_commit` flushes the file, compares both files in chunks and
preserves destination mtime when their contents match. Otherwise it uses the
same publication and durability helpers as `jb_file_write_atomic`, including
POSIX permission preservation. Existing rwx bits are sampled and applied at
`begin`. For a new destination, the sibling requests mode `0600` subject to
umask. `jb_file_writer_abort` closes and deletes the
sibling without publishing. Commit and abort consume and null a valid owner even on an OS
error; invalid commit arguments leave ownership intact. An OS cleanup failure
can leave the sibling on disk. Process death can also leave it behind.

`jb_file_writer_prepare` does the flush and the comparison ahead of the commit
and leaves the destination intact. Use it when the decision to publish has to
come after the slow part, for example under a deadline. A failed preparation
and an append after it block the commit. The commit compares the contents only
once; an identical destination is published anew when it has disappeared or its
size or modification time has changed since.

A commit reports `changed` with the same rules as the one-shot API, including
publication followed by a failed POSIX directory fsync. Both APIs reject final
links/reparse points and nonregular destinations, follow parent links and do
not lock external writers. Handles have one owner and require caller-side
serialization. These APIs do not confine hostile filesystem activity.

## File locks

`jb_file_lock_acquire(path, timeout_ms, canceled, context, out)` opens a
persistent regular file without truncation and acquires an exclusive OS lock.
The UTF-8 path must be absolute and its parent must exist. Final links/reparse
points are rejected. Initialize the owner to NULL; an occupied output gives
`HAL_ESTATE`. Linux uses `flock`, Windows locks the first byte with `LockFileEx`.
Independent acquisitions contend even within the same process. A new POSIX lock
file requests mode 0600 subject to umask; opening an existing file keeps its mode.

Zero timeout tries once and returns `HAL_EBUSY` on contention; `UINT32_MAX`
waits indefinitely. Other values use a monotonic timeout and give `HAL_ETIMEOUT`.
The first lock attempt runs before checking elapsed time; cancellation still
takes precedence over an attempt. Later attempts respect the deadline.
The optional cancellation callback runs on the waiting thread before opening
and while waiting; true gives `HAL_ECANCELED`. It must return promptly without
throwing. The context may be NULL; cross-thread requests require atomic state.

`jb_file_lock_release` consumes and nulls the owner, including on a close error.
NULL pointer/owner is allowed. OS process termination also releases the lock.
Lock handles are excluded from exec/CreateProcess inheritance; a raw POSIX
fork can retain one. Never unlink or replace the lock file, including after
release: existing waiters may still refer to the old identity. Locks require
cooperating callers and retain the semantics of the underlying filesystem.

## Owned temporary directories

`jb_temp_dir_create(parent, out)` creates a unique directory beneath an existing
absolute UTF-8 parent. Initialize the owner to NULL. POSIX mode is 0700;
Windows uses a protected DACL granting inheritable full access only to the
current user. Privileged OS access remains possible.

`jb_temp_dir_path` borrows the absolute UTF-8 path until removal; NULL returns
NULL. Stop users of the directory before `jb_temp_dir_remove`, which removes
contents and root recursively without following child symlinks. Success consumes
and nulls the owner; failure retains it for retry and can leave partial cleanup.
NULL pointer/owner is allowed. Do not rename/replace the owned root or modify
entries concurrently with cleanup. This API does not defend against hostile
filesystem changes, and process death does not remove the directory.

## JSON configuration trees

[jb/json_tree.h](../../include/jb/json_tree.h) provides an owned, mutable host
tree over the same immutable JSON parser. `jb_json_tree_create` copies a parsed
subtree, so its input bytes and tokens may be released afterwards.
`jb_json_tree_copy` copies a host subtree under explicit limits. Initialize the
output owner to NULL and release it with `jb_json_tree_destroy`; an occupied
output gives `HAL_ESTATE`. The representation uses a flat arena and iterative
traversal, including for deeply nested configuration.

Keys and strings retain their decoded UTF-8 bytes, including NUL, without NFC.
Numbers retain their original tokens, including integers beyond uint64,
exponent spelling and negative zero.

`jb_json_tree_parse` reads a whole file into a new tree in one call: it sizes
the parser's tokens and scratch itself under `jb_json_limits_t`, then builds
the tree under `jb_json_tree_limits_t`. With no flags it reads strict JSON like
`jb_json_parse`. The flags read files the way the Python HAL tools did:

- `JB_JSON_TREE_COMMENTS` removes `//` and `/* */` comments outside strings
  before parsing. Nothing replaces a comment, so `1/**/2` reads as `12`, and
  an unterminated block comment ends the input.
- `JB_JSON_TREE_LAST_DUPLICATE` accepts a repeated member name. The member
  stays where the name first appeared and takes the value of the last one,
  as in a dictionary from `json.loads`. Names are compared at the same cost
  as the strict duplicate check, under `max_key_compare_bytes` of
  `jb_json_limits_t`. The tree limits count only the members that remain.
- `JB_JSON_TREE_NONFINITE` accepts `NaN`, `Infinity` and `-Infinity` as number
  values. Their token stays in the tree and the formatter writes it back
  unchanged.

The whole input must be UTF-8, comments included, and must not start with a
BOM; Python rejects both. Unlike Python, a `\u` escape of an unpaired
surrogate is rejected, and nesting is limited by `max_depth`. Parse errors
report offsets in the original input, comments included. A failure of the tree
limits gives `HAL_EOVERFLOW` and leaves the error code `JB_JSON_ERROR_NONE`.

Borrow the root through `jb_json_tree_root`. `type`, `count`, `find`, `at`,
`key`, `text` and `get_bool` read values without coercion. `at` visits an object
in insertion order or selects an array item; `key` reads an object member name.
`text` borrows a decoded string or an original number token. Views and spans
require an alive, unchanged owner. A successful mutation invalidates all of
that owner's views and spans, including views of untouched members.

`jb_json_tree_merge(tree, overlay)` merges objects recursively. Arrays and all
other values replace the base value completely. Existing object keys keep
their positions and new keys append in overlay order. `set` replaces a whole
root object member, `erase` removes one, and `append` adds a root array item.
Every operation copies its incoming value, including a value from the tree
being changed. Mutations publish only a complete new arena: an error preserves
the previous contents and its views. To change a nested object separately,
copy its view, modify that owner, then set it back on its parent owner.

`jb_json_tree_limits_t` bounds result nodes, container depth, total decoded
key/string and number bytes, and key-comparison work. A scalar has depth zero;
zero never means unlimited. Limits give `HAL_EOVERFLOW`, allocation failures
`HAL_ENOMEM`, absent members `HAL_ENOENT` and wrong value kinds `HAL_ETYPE`.
Ordinary read outputs remain unchanged on failure. Independent trees can run
concurrently; mutation of a shared owner requires caller serialization.

`jb_json_tree_format` writes a subtree to `jb_json_sink_fn`. `indent` accepts
0 for compact output, or 2/4 spaces for repository JSON files. `sort_keys`
orders decoded keys by Unicode scalar order; `ensure_ascii` emits lowercase
Unicode escapes, including surrogate pairs for supplementary scalars. Pretty
output uses Python-style whitespace and short control escapes while retaining
the original number tokens. Empty containers remain `{}` and `[]`. Output has
no trailing LF or NUL; the caller adds either when its file format requires it.

The formatter reuses the core writer for string escaping. Its byte limit
includes whitespace and escapes. A sink must accept each complete chunk, may
not retain buffers or mutate/reenter the formatted tree, and must not throw.
`written` counts accepted bytes even when output later fails. Earlier chunks
may already have escaped; use the streaming atomic file writer when a failed
format must not publish a partial file. Actual sink errors are propagated,
while undefined status values become `HAL_EINTERNAL`.

## Platform details

Both host APIs share `jb_cancel_fn` from `jb/cancel.h`. Linux process launch
inherits the calling thread's signal mask and ignored dispositions; caught signal
handlers reset according to exec rules. The library does not install a parent
SIGINT handler. A CLI wanting orderly Ctrl+C cleanup must translate it into a
cancellation request and let run finish before exiting.

Linux sets `PR_SET_PDEATHSIG(SIGKILL)` before exec and checks the parent PID
after setting it, covering parent process death during setup. This kills only
the direct child when the launching thread dies. The setting is cleared on a
child fork, privileged exec or relevant credential changes; it can also be
changed by the launched program. It does not provide the Windows Job Object's
whole-job cleanup after abrupt caller death. See the
[Linux parent-death signal rules](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html).

Windows launch temporarily suppresses loader error dialogs with
`SetThreadErrorMode` around `CreateProcessW`, then restores the calling thread's
previous mode on success or failure. Invalid executables therefore return an
API error instead of waiting for a dialog in an unattended caller.

Windows converts paths to UTF-16 but does not automatically add `\\?\`.
OS limits and the calling executable's long-path manifest/policy apply;
UTF-8 support alone does not promise long-path support. Explicit extended paths
must follow the rules of each underlying Win32 API. See
[Windows path limits](https://learn.microsoft.com/en-us/windows/win32/fileio/maximum-file-path-limitation).
Temporary siblings and directories use 128 random bits from the system CNG
provider in their Windows names; exclusive creation still decides ownership.

OS errors are mapped consistently: oversized argument/environment input gives
`HAL_EOVERFLOW`, a nondirectory path component `HAL_ENOENT`, invalid executable
format `HAL_ETYPE`, transient resource exhaustion `HAL_EAGAIN`, and descriptor
exhaustion `HAL_ENOMEM`. A busy executable or a Windows sharing violation gives
`HAL_EBUSY`. The process result retains the original OS error code.
