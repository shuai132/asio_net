# AGENTS.md

Guidance for coding agents working on `asio_net`.

## Repository layout

- `include/asio_net.hpp` & `include/asio_net/`: header-only C++14 library (TCP/UDP/Unix domain/SSL/serial/RPC/DDS/UDP multicast discovery); `detail/` holds template implementations.
- `include/asio_net/rpc_core/`: git submodule for RPC protocol and serialization. Do not edit or advance the submodule unless explicitly requested.
- `test/`: unit tests and examples (C++14 baseline; C++20 only for `rpc_*_coroutine`; `nlohmann/json` only for JSON RPC tests).

## Design principles & non-goals

- **Tiny header-only wrapper**: Stay thin over standalone Asio (+ optional OpenSSL under `ASIO_NET_ENABLE_SSL`) and `rpc_core`. Do not add extra dependencies, background threads, mutexes, or speculative abstractions.
- **Caller-driven `io_context` concurrency**: Components are not thread-safe and assume calls run on the `asio::io_context` thread.
- **Explicit async lifetime & reentrant safety**:
  - Guard async handlers with weak liveness tokens (`is_alive_` for object lifetime; `io_alive_` / `open_generation_` to ignore stale I/O or connect attempts after close/reopen).
  - Keep async buffers and `asio::ssl::stream` objects alive until cancellation/completion; recreate `asio::ssl::stream` before reconnecting an SSL client.
  - Wrap user callbacks with `detail::hold_callback` where callbacks may destroy or replace their owner, and check liveness before re-arming async loops.
  - Copy `tcp_config` / `rpc_config` into sessions so active sessions can outlive their server; snapshot subscriber lists before dispatching (`dds_client_t` / `dds_server_t`).
- **Single in-flight write & bounded waits**:
  - Never overlap `asio::async_write` on the same stream; short-circuit empty writes (`auto_pack` rejects empty frames with `false`; raw TCP / serial treat them as no-ops).
  - Keep hot-path writes allocation-light (fixed `std::array` buffers, avoid per-drain `shrink_to_fit()`).
  - Any `io_context::run_one()` wait loop (`do_write`, `wait_open`) must exit when `run_one()` returns `0`, the object expires, or the channel closes.
- **Wire format discipline**: Do not silently change TCP `auto_pack` framing (`uint32_t` length prefix), DDS internal commands (`detail/dds_inner_cmd.hpp`), or `server_discovery` message format.

## Build & test requirements

Run relevant checks before finishing (CI enforces `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON` across Linux GCC, macOS Clang, Windows MSVC/MinGW):

```sh
ASIO_PATH=<asio>/asio/include NLOHMANN_JSON_PATH=<nlohmann-include-dir> \
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_COMPILE_WARNING_AS_ERROR=ON -DASIO_NET_ENABLE_SSL=ON
cmake --build build -j && ctest --test-dir build --output-on-failure
```

- Test both `ASIO_NET_ENABLE_SSL=ON` and `OFF` when touching TCP/SSL/RPC/DDS headers.
- Run with `-DASIO_NET_ENABLE_SANITIZE_ADDRESS=ON` when changing async lifetimes, callbacks, or buffers.

## Change hygiene

- Keep diffs minimal and scoped to the task; avoid unrelated refactors.
- Follow `.clang-format` (Google style, 150-column limit).
- Update `README.md`, `include/asio_net/version.hpp`, or `library.json` only when user-facing contracts or release versions actually change.
