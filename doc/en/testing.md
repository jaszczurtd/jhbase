# Test the library

`./runalltests.sh` runs the Linux stages below. A failed command stops the
suite. `--stage NAME` runs the same stage independently. Builds and generated
corpora stay below `.build/gate`; the `clean` stage replaces only its own copy.

| Stage | Checks |
| --- | --- |
| `host` | GCC Release/LTO, UTF-8/JSON/numeric/writer/literal, byte-order/SHA-256, container, HTTP server, WebSocket and socket tests, filesystem operations, C++17, independent shortest-format checks, compiled C/C++ literals and examples, ABI rejection probes, C and C++ consumers of the installed package. |
| `sanitizers` | Clang ASan, UBSan and LeakSanitizer over library and executables. |
| `memcheck` | Valgrind over the actual test executables, literal probes and examples. |
| `fuzz` | Separate seeded libFuzzer runs for parser/UTF-8, exact numbers/literals, writer operations, HTTP requests, file uploads and WebSocket frames; each has a bounded run count. |
| `freestanding` | Compile and archive each profile from `scripts/freestanding.sh`, then link an analysis probe. Collect sizes/stack usage and reject heap symbols in owned objects and the complete linked probe. Run the ABI rejection probes with the compilers and flags of each profile, because some packing faults change only 32-bit layouts. |
| `comparison` | Run the pinned coreJSON/yyjson comparison with instrumented upstream sources and the production parser. |
| `clean` | First configure/build/test from a source copy with spaces and no build state, then an incremental build, all with the oldest supported CMake (`third_party/cmake_minimum_version.conf`); every `cmake_minimum_required` must declare that version. |
| `analysis` | The cppcheck build pinned by `third_party/cppcheck_version.conf`, checking portable C and host C11/C++17 modules. |
| `complexity` | Cognitive complexity from clang-tidy (`readability-function-cognitive-complexity`, threshold 25 in `.clang-tidy`) and cyclomatic complexity from the Metrix++ pinned by `third_party/metrixpp_version.conf` (limit 15 in `tests/complexity.json`), over `include`, `src` and `tools`. The stage fails when a function is newly above a limit or more complex than `tests/complexity_baseline.tsv` records. |
| `quality` | Shell syntax, clang-format, source whitespace, PMD CPD over owned production/test/example code, and the git hooks exercised in a scratch repository (`tests/check_hooks.sh`). |

The complexity baseline lists the functions that were above a limit when the
stage was added. After an intended change, replace it with
`.build/gate/complexity/report/complexity_baseline.tsv`; `report.txt` beside
it names the differences. clang-tidy measures the sources as the Linux build
compiles them, so code inside `#ifdef _WIN32` counts for Metrix++ alone.

Freestanding profiles cover Cortex-M0+ (RP2040), M33 (RP2350 ARM, softfp),
M4 (STM32G474, hard-float), RP2350 RISC-V and ESP32-S3 (Xtensa). Each uses
the machine flags of its firmware.

The host stage tests builds with Unicode disabled and enabled. Sanitizers,
Valgrind, the JSON/UTF-8 fuzzer and the clean build include the NFC wrapper
and actual utf8proc source. The UTF-8 suite checks the independent pinned
`NormalizationTest.txt` corpus and the NULL-workspace query regression.
Freestanding links every profile with and without NFC, checking both for
allocation symbols. Windows also tests both module settings per architecture.

Required system tools are CMake, Ninja, GCC/G++, Clang/Clang++ 18 with
libFuzzer, Valgrind, arm-none-eabi GCC/G++ with newlib and libstdc++, binutils, Java, clang-format, clang-tidy with run-clang-tidy, Python 3, ripgrep,
curl, tar, Git, the OpenSSL development package and the system CA certificates.
Unity, cppcheck, PMD, Metrix++, the RISC-V and Xtensa
toolchains and the oldest supported CMake are pinned in `third_party/*_version.conf` and installed below `.build/tools` by
`./scripts/ensure_tools.sh`, which verifies revisions and SHA-256 sums.
The gate only checks that they are present; `--tools-root` or
`JHBASE_TOOLS_ROOT` selects another location. Tests read the existing HAL
`tests/fixtures/device_tree/cases.json` numeric expectations. They do not read device-test firmware.
LeakSanitizer requires an environment without ptrace restrictions.
CTest writes JUnit XML in each host build directory. The `vscode_workspace`
suite (label `tooling`) checks the VS Code task documents and runs the
workspace driver on a scratch copy of the tree; see [VS Code](vscode.md).
`-DJHBASE_VSCODE_CHECK=OFF` leaves it out of a build.

The tests contain independent byte and grammar vectors, decoded duplicate
names, exact raw numeric spellings, capacity boundaries, unchanged outputs,
deep nesting and scratch reuse. They are independent of Python and SDKs.
Fuzzing also checks token ranges, parent/sibling relations and decoded UTF-8.
The HTTP fuzzers deliver every request whole and in pieces and expect the same
answer, made of one complete message. For uploads they also check the path and
the bytes passed to the storage.
The WebSocket fuzzer uses each input twice. It feeds the bytes to an open
connection as frames and to a new connection as an Upgrade request.
This bounded run is a smoke check, not proof of exhaustive fuzz coverage.

Prepare the pinned dependencies, then run the complete Linux gate:

```sh
./runalltests.sh --prepare -j4
./runalltests.sh -j4
./runalltests.sh --list-stages
./runalltests.sh --stage host -j4
```

`--prepare --stage NAME` builds the native installer with its pinned libarchive,
zlib and curl dependencies and prepares the tools needed by the stage.
The test runner builds an offline verifier from the checkout being tested,
checks the selected tools without modifying them and gives a repair command
when a tool is missing or modified. Tools and comparison sources go below
`.build`. The managed libraries and Unicode corpus use their ignored source and
fixture directories. `JHBASE_COMPARISON_ROOT` selects the comparison cache for
preparation and tests. See [dependencies](dependencies.md) and
[parser selection](parser-choice.md).

`--commit [REF]` runs that commit's own runner from a detached clean worktree,
then removes the worktree. It defaults to HEAD and reads the numeric fixture
from the explicitly selected HAL checkout. Local uncommitted changes are
excluded, including changes to the runner itself:

```sh
./runalltests.sh --commit HEAD --hal-root /path/to/matching/HAL -j4
```

Each fuzzer currently runs with `-runs=100000 -seed=8259 -max_len=4096 -timeout=3`.
Corpora and crash artifacts have separate directories for each executable.
Sanitizers and leak checking stay enabled. CPD rejects duplicate blocks of at
least 100 tokens in both owned scopes; upstream comparison code is outside
these scopes. Device-test code is excluded from default checks.

The literal probe uses independent expected bits from the existing HAL fixture,
then compiles and runs actual generated literals as C11 and C++17. Numeric reads
also use fixed IEEE vectors and direct native decimal reads; shortest output is
checked against C++17 `to_chars`/`from_chars`.
Complete examples are extracted from each API Markdown file and exercised as
C11 and C++17. Changes to their code trigger regeneration; translated examples
must stay identical. The standalone numeric/writer examples run in both languages too.

For native x64 and Win32 MSVC, use [the Windows checklist](windows.md) and
`runalltests.ps1`. It runs the same CTest suites, including layout/packing probes.
The short-enum compiler-flag probes apply only to GCC/Clang: the public
status type must stay 32 bits with `-fshort-enums`, without a selector.
The GNU linker allocation-guard test is Linux-specific.

Cross compilation and static `.su` reports do not establish on-device timing,
peak runtime stack or linked firmware size. Use the
[device measurements](#device-measurements) for these. Linux results do not
establish MSVC/Win32 acceptance. These tests do not run production generators.

## GitHub Actions

The workflow tests each commit listed in a branch push, including pushes with
several commits. For pull requests it tests GitHub's merge commit. The workflow
can also be run manually. A push beyond GitHub's 256-entry matrix limit fails
with an explicit error.

Linux runs every stage reported by `runalltests.sh --list-stages` on Ubuntu
24.04. Windows Server 2022 runs `runalltests.ps1` for MSVC x64 and Win32, both
with and without Unicode. The jobs use a pinned HAL numeric fixture and require
no hardware. The **CI passed** check requires success from the whole matrix.
Test reports and any fuzzer crash inputs are available as workflow artifacts.
[Workflow](../../.github/workflows/ci.yml)

## Serial port enumeration tests

`test_serial` builds a temporary `/dev` directory and sysfs tree on Linux.
It checks CDC, USB UART, PNP and AMBA ports, the hidden platform ports, links
in `/dev`, the location rule for devices with several interfaces, the
first-line and whitespace rules of pyserial and the ports for which pyserial
raises an exception. A separate case compares the path resolution with
Python's `os.path.realpath`, including dangling links and loops. On every host
the test also checks the parsers of Windows device instance IDs and location
paths, the parent search for the USB serial number and the `usb_info` and
`usb_description` strings. The installed package test links the public
function from C and C++. For a hardware check, compare every field of each
port with `serial.tools.list_ports.comports()`.

## Host file tests

With `JHBASE_HOST=ON`, native, sanitizer and Windows builds also exercise the
host file API, including binary limits, UTF-8 paths, check mode, temporary-file
cleanup and allocation failures at the C API boundary. Native and sanitizer
tests share one failure counter between global `operator new` and a test
implementation of `jb_heap_allocator`. This keeps the failure checks active
when an operation moves from C++ storage to the C containers. The test executable
supplies the allocator symbol; production code has no fault-injection switch.
The Valgrind host executable uses the production allocator without these
overrides, as do the container examples. The filesystem test supplies its own
heap allocator to check allocation failures and outstanding allocations.

The runner collects a separate Valgrind report for each PID in the host
test. The main process retains the full leak check. A child that exits
before `exec` can retain references to the heap it inherited from the
parent. The runner omits a child report when its only findings are
`still reachable`. Other child findings are printed and fail the stage.

Filesystem regressions cover Windows junctions with trailing dots/spaces,
read-only files, case-only renames and hard links. Linux checks a directory
replaced with a symlink immediately before opening, native non-UTF-8 children
and traversal beyond PATH_MAX. Map tests bound lookup comparisons after sorted
insertion and deletion, so disabling AVL rebalancing is detected.

The installed-package checks compile and link C and C++ consumers of `jb::host`
and a separate C consumer linked only with `jb::filesystem`. The latter obtains
cwd through the C API and writes it into a resized string. Freestanding profiles
continue to compile only portable sources.

The same host test executable checks process argument quoting, empty arguments,
UTF-8 environment/cwd, simultaneous binary stdout/stderr, parallel calls,
startup failures, cancellation, timeout and output callback errors. A descendant
holds the output pipes and attempts a delayed write: termination must prevent
that write, including after normal main-process exit. Linux also checks signal
termination and launching with closed standard descriptors. Its cancellation
cases model `cmake --build` running ninja: the main process dies on SIGINT,
another process of its group stops a descendant in its own process group, and
a tree that ignores SIGINT is killed when its timeout ends the grace period
early. These cases run
through the existing host, sanitizer, memcheck and Windows configurations.

## Socket tests

`test_socket` and `test_http_loopback` use real sockets of the loopback
interface and contact no other computer. The IPv6 cases need `::1` and are
reported as ignored on a system without it. On Linux `test_socket` also holds
back connections and injects errors through `--wrap` of the system calls.

`test_http_loopback` runs the HTTP server on a port: a request that arrives byte
by byte, an answer read slowly, clients that leave during the request or the
answer, more clients than places, a port in use, a restart on the same port and
every timeout. The test moves the clock of the server, so it does not wait for
these timeouts.

## Archive tests

With `JHBASE_ARCHIVE=ON`, `test_archive` writes its fixtures with the libarchive
writer, including entries a regular archiver would not produce. It extracts a
tar.gz and a ZIP tree with UTF-8 names, both separators, execute bits, links,
link chains and hard links, and checks exclusions. Rejected input covers entry
names and link targets that leave the destination, writes through a link,
repeated names, every limit, a ZIP header that understates its size, damaged
data, wrong formats and compression, names that are not UTF-8, unsupported
entry types and invalid arguments. Cancellation stops at every poll, and
injected allocation failures must release all memory. Linux also checks a
failed write through `--wrap=write`; Windows checks device names, data
streams and names that differ only in case.

On Windows the test first probes whether symbolic links can be created. Without
Developer Mode or the privilege it checks the `HAL_EPERM` path instead and
prints which one ran. The host, sanitizer, memcheck and clean stages build the
module; `./scripts/ensure_tools.sh` prepares libarchive and zlib with the other
dependencies. The installed-package check links a C and a C++ consumer with
`jb::archive` and compares the installed licenses with the pinned checkouts.

## Download tests

With `JHBASE_DOWNLOAD=ON`, `test_download` starts local HTTPS servers and needs
no public network. The TLS servers are `openssl s_server -HTTP` processes, so
the server side does not share code with libcurl or its TLS backend. The
openssl tool also creates the test CAs, server certificates and CRLs for every
run. Configure finds it with `find_program`: the `openssl` package on Linux,
Git for Windows on Windows (`usr/bin` or `mingw64/bin` of the installation),
or the path in `JHBASE_OPENSSL_EXECUTABLE`. Threads inside the test stand
between client and server: one closes, stalls, cuts the TLS stream or holds it
after part of the body, one answers `CONNECT` as a proxy, and one serves the
CRLs that Schannel fetches.

A trusted download goes into a destination, with a CA bundle, whose paths
contain spaces and non-ASCII characters; every case also checks that no
temporary file remains. The refused cases are an untrusted CA, a wrong host
name, the system store, another CA bundle, a missing bundle, a redirect to
plain HTTP (the plain server must see no request), other URL and proxy
schemes, malformed URLs, 404, 403, 304, too many redirects and both size
limits. A 503, a truncated body and a cut TLS stream must succeed on the next
attempt, `Retry-After` must delay it, and a timeout must bound all attempts
together, also when a later attempt stalls in the body. Cancellation ends a
request before its first attempt, a TLS handshake that stalls, a held transfer
and a retry delay. The test also covers an explicit proxy, proxy environment
variables that must not apply without it, a proxy that demands Basic
credentials (407 without them), a proxy offering only Digest (407 on every
platform), a proxy answering 502, a proxy without a scheme whose host name
starts with `ftp.`, and two concurrent downloads. Cancellation that arrives
with the last fragment keeps the previous file, and a zero size limit refuses
an announced byte that never arrives. Linux adds a failed, a partial and a
blocked write through `--wrap=write` (the blocked one must not hold the call
past cancellation or the deadline), a failed and a slow flush through
`--wrap=fsync`, a transfer thread that starts late, and a DNS lookup slower than
the limits through `--wrap=getaddrinfo`, which must not hold the cleanup either.
A progress callback that outlives the deadline must leave the previous file. The
test also checks that no `SIGPIPE` reaches the process, also one raised on the
worker thread during a transfer. Windows adds a CRL server that never answers,
which must not hold the call past cancellation or the connection limit, and a
revoked server certificate, which Schannel must refuse after fetching the CRL.

The host, sanitizer, memcheck and clean stages build the module; the host stage
also builds it without `JHBASE_SEND`, which gives another libcurl. Memcheck runs
the test under Valgrind without tracing the openssl processes. The
installed-package check links a C and a C++ consumer with `jb::download` and
compares the installed curl license with the pinned checkout.

## Send tests

With `JHBASE_SEND=ON`, `test_send` runs a local server thread that speaks SMTP
or answers one HTTPS request, records every byte from the client and follows
rules such as "refuse this recipient" or "stay silent after the message". No
message leaves the machine. The test checks the exact headers, encoded texts,
attachments and envelope, both login methods, a login that the server refuses,
repeats in its answer or does not offer, a refusal of every step of the session,
unreadable server texts, time limits, cancellation while libcurl blocks and a
server that never answers `QUIT`. On Linux it also holds the start of a thread,
the connection, the TLS handshake and the reads of the greeting and the login
through `--wrap`. Malformed addresses, header injection, overlong fields and bad
arguments must fail before any connection.

On Linux the server also speaks TLS through the system OpenSSL. The test then
covers STARTTLS, implicit TLS, a server without STARTTLS, a wrong host name, an
untrusted CA and `jb_https_post`, also through a proxy that opens or refuses the
tunnel. On Windows it covers plaintext SMTP and the
argument checks; TLS there uses the same verified setup as the download test.
The same gate stages as for downloads build and run it.

## Commit checks

`./runalltests.sh --prepare` calls `./scripts/ensure_tools.sh` to install tools.
That script sets `core.hooksPath` to the versioned `.githooks` directory.
To configure it separately, run `git config core.hooksPath .githooks`.
The `commit-msg` hook requires a Conventional Commits subject
(`type(scope): subject`, at most 100 characters).

The `pre-commit` hook normalizes staged text, formats C/C++ with clang-format
and checks the staged tree for source whitespace, dependency pins, the Ryu
manifest and shell syntax. These checks apply to the staged content, which
may differ from the working tree. The `quality` stage also exercises the
hooks in a scratch repository.

## Device measurements

`scripts/measure_device.sh` measures the library on a board. It is a separate,
explicit run: the gate never builds, flashes or reads device code, and the
default checks skip `tests/device`.

The script builds the archive of the target's freestanding profile, links it
into the JaszczurHAL firmware in `tests/device` and flashes the board. The
firmware parses and writes the documents in `tests/device/inputs`, reads their
numbers and prints a report. The script adds the bytes the library takes in
the linked image, read from the linker map.

For ESP32-S3 the script runs `scripts/jh esp build` and `scripts/jh esp flash`
from the same HAL checkout. Both commands use the same project, assembly
and output directory. Flashing also takes the selected serial port.
Use `--no-flash` to stop before the script looks for a port.

| Target | Assemblies | Profile | Flashing and report port |
| --- | --- | --- | --- |
| `rp2040` | `pico`, `picow` | `cortex-m0plus` | picotool from the HAL `.build/tools`; the board's USB serial port |
| `rp2350-arm` | `pico2w` | `cortex-m33` | picotool from the HAL `.build/tools`; the board's USB serial port |
| `rp2350-riscv` | `pico2-riscv` | `rp2350-riscv` | picotool from the HAL `.build/tools`; the board's USB serial port |
| `stm32g474` | `nucleo`, `nucleo-canhat` | `cortex-m4` | OpenOCD through ST-LINK; the ST-LINK serial port |
| `esp32s3` | `esp32s3-zero` | `esp32s3` | ESP-IDF set up by HAL; the USB Serial/JTAG port |

```sh
./scripts/measure_device.sh --target rp2040 --assembly picow --serial <serial>
./scripts/measure_device.sh --target rp2350-arm --assembly pico2w --serial <serial>
./scripts/measure_device.sh --target rp2350-riscv --assembly pico2-riscv --serial <serial>
./scripts/measure_device.sh --target stm32g474 --assembly nucleo-canhat
./scripts/measure_device.sh --target esp32s3 --assembly esp32s3-zero
```

The script needs a JaszczurHAL checkout with its tools installed
(`--hal-root`, default `../JaszczurHAL`). RP boards also need
`--serial`, the number `picotool info -a` prints (`flash id` on RP2040,
`chipid` on RP2350): picotool flashes only that board, and the report port is
found by it. The board may wait in BOOTSEL or
run JaszczurHAL firmware, which enters BOOTSEL when the script closes its USB
port at 1200 bps. `--port` overrides
the detected serial port and `--no-flash` only builds and prints the size.
Builds and `report.txt` stay in `tests/device/.build/<assembly>`. For ESP32-S3
the script refuses an ESP-IDF build that does not use the Xtensa toolchain
pinned in `third_party/xtensa_toolchain_version.conf`.

The archive and the firmware must share one ABI. For the Pico SDK and STM32
builds the script compares the machine flags (the `-m` options) of `app.c`
with the profile and stops when they differ. RP2350 RISC-V firmware is
compiled by the same pinned GCC from `.build/tools` that compiles the archive.

The `pico2-riscv` assembly describes a Pico 2 with its LED on GPIO25. It also
runs on a Pico 2 W, but the LED stays dark there: that board's LED is wired to
the CYW43, which HAL does not drive in RISC-V builds. The serial report is then
the only sign of the result.

Each `JBM case=` line describes one case:

- `ns` is the time per call: the fastest of five batches of at least 40 ms,
  with interrupts enabled.
- `stack` counts the bytes written below the measuring frame, with interrupts
  masked. Values below 16 B cannot be told apart (`baseline_stack` is an empty
  call).
- `scratch_used` is the highest scratch byte the case wrote;
  `scratch_required` is what the `*_workspace_size` functions ask for.

`JBM size` gives the library code and constants (`flash`) and its static data
(`ram`) in the linked image. `JBM end` sums up eight independent checks:
correct rounding of binary32 and binary64 vectors, exact decimal comparison,
full uint64 and int64 ranges, measure against parse, UTF-8 validation and
written floats reading back to the same bits. `result=PASS` requires all of
them. The LED blinks during the measurement, then once per second for PASS or
five times per second for FAIL; an addressable LED shows blue, then green or
red.

## Streaming files, locks and temporary directories

The existing host test covers chunked publication, unchanged mtime, abort,
size limits and rejection after a failed append. A Linux child applies a real
file-size limit to force a partial write and verifies that it cannot be published.
Lock checks use independent handles and processes, timeout/cancellation, release
while waiting and OS cleanup after terminating the owner. Directory checks cover
private permissions/DACL, unique names, Unicode paths and child symlinks pointing
outside the owned tree. Allocation-failure sweeps require no temporary leftovers.

The process completion regression waits for a known OS exit inside an output
callback, then returns after the deadline; queued bytes and the normal exit code
must survive. Linux also tests parent death in an isolated subreaper helper,
exec/descriptor exhaustion errors and inherited signal masks. Descendant cleanup
uses a release gate and observed OS termination, rather than a delayed write
checked after a fixed sleep. Windows reports a missing symlink privilege as an
explicit unavailable subcase while continuing other directory/ACL checks.
