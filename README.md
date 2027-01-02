# jhbase

*Also available in [Polish](README.pl.md).*

jhbase provides a portable C11 UTF-8 decoder/encoder and an immutable JSON
parser, exact numeric reads, C literals and a sequential JSON writer. Callers
supply token storage and scratch; the parser preserves original number tokens.
Owned [strings, vectors and ordered maps](doc/en/containers.md) use explicit
allocators. [Filesystem operations](doc/en/filesystem.md) provide a C11
implementation for Linux and Windows.

jhbase defines the status codes (`jb/status.h`) and `COUNTOF` (`jb/array.h`)
used by JaszczurHAL. Its [byte-order helpers and SHA-256 core](doc/en/bytes.md)
are also used by HAL, which builds the core into its firmware libraries.
The library does not configure or link HAL.
The [HTTP server and file service](doc/en/http_server.md) and the
[WebSocket server](doc/en/websocket.md) share a transport interface
in firmware and in host programs. [TCP and UDP sockets](doc/en/sockets.md) have
one API for Linux, Windows and lwIP.

Build with CMake 3.22 or later and a C11/C++17 compiler. Prepare Unity with
`./scripts/ensure_tools.sh unity` on Linux or
`powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\ensure_tools.ps1 unity`
on Windows.

```sh
cmake -S . -B .build/host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .build/host
ctest --test-dir .build/host --output-on-failure
```

The tests read a numeric fixture from the HAL checkout at `../JaszczurHAL`. Pass
`-DJHBASE_HAL_ROOT=/path/to/JaszczurHAL` and, if needed,
`-DJHBASE_TOOLS_ROOT=/path/to/tools` to select explicit locations.
Configure downloads nothing and writes nothing to those directories.
`cmake --install` installs the library, its headers and a CMake package
(`find_package(jhbase)`); see [the installed package](doc/en/dependencies.md#installed-package).

On Linux, run `./scripts/ensure_tools.sh` and `./scripts/prepare_comparison.sh`
once, then the complete local suite with `./runalltests.sh`.
Use `--list-stages` or `--stage host` to select a stage. The
[test guide](doc/en/testing.md) lists tools and platform limits.
It also describes [commit checks](doc/en/testing.md#commit-checks).
To work in VS Code, open the repository root and follow
[the VS Code guide](doc/en/vscode.md).

See [the API guide](doc/en/api.md) for memory, limits and error handling.
Optional Unicode normalization and character properties use
`JHBASE_UNICODE=ON` and `jb::unicode`; see [Unicode](doc/en/api.md#unicode).
JSON Pointer locates values and writes node paths through
[json_pointer.h](include/jb/json_pointer.h).
Host files, processes, threads and owned JSON configuration trees use `JHBASE_HOST=ON`
and `jb::host`; see [host operations](doc/en/host.md). ZIP and tar.gz
extraction adds `JHBASE_ARCHIVE=ON` and `jb::archive`; see
[archive extraction](doc/en/archive.md). HTTPS downloads add
`JHBASE_DOWNLOAD=ON` and `jb::download`; see [HTTPS downloads](doc/en/download.md).
Mail and HTTPS POST add `JHBASE_SEND=ON` and `jb::send`; see
[sending messages](doc/en/send.md).
JSON Schema remains outside this prototype.
The public ABI may still change; integrations should use a reviewed commit pin.
The [dependencies guide](doc/en/dependencies.md) covers preparation, tool pins,
Ryu, utf8proc, libarchive, zlib, curl and their licenses.

License: [JaszczurHAL Attribution License (MIT-based)](LICENSE).
