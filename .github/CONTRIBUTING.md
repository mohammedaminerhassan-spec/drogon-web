# Contributing to drogon-web

Thank you for your interest in contributing to **drogon-web**, developed by **Ghassan & the Ghassan AI Team**.

## Core Engineering Standards

`drogon-web` is a Linux-only, native C++20/23 high-performance backend framework engineered for extreme concurrency, predictable low memory usage, and bank-grade security. All contributions must uphold the following standards:

1. **Zero Unnecessary Allocations on Hot Paths**
   - Prefer `std::string_view`, `std::span`, `Arena` allocators, and scatter-gather `iovec` writes over heap-allocating `std::string` or `std::function` copies in request/response/networking hot paths.
   - Avoid `jsoncpp` completely; all JSON parsing and serialization must go through `drogon::JsonValue` (`simdjson`) and `drogon::JsonSerialize`.

2. **Thread-per-Core & Lock-Free Discipline**
   - Never introduce blocking syscalls or global mutexes on `trantor::EventLoop` I/O threads.
   - Pad per-core hot atomics and counters with `alignas(64)` to prevent false sharing.

3. **Security-First Code**
   - All parsers (HTTP, WebSocket, SSE, Multipart, JSON) must enforce strict bounds, reject ambiguous framing, and remain clean under `-fsanitize=address,undefined` and `-Wall -Wextra -Werror`.
   - Use constant-time comparisons (`drogon::security::constantTimeEqual`) for secrets, tokens, and MACs.

4. **Licensing**
   - Contributions must be compatible with our dual **Apache-2.0 / MIT** licensing model. Do not introduce GPL-licensed dependencies into the core.

## Pull Request Process

1. Fork the repository and create a focused feature/fix branch from `main`.
2. Keep changes modular, well-documented, and strictly scoped.
3. Ensure all existing and new interfaces compile cleanly under C++20 on Linux (GCC 13+ or Clang 17+).
4. Submit a Pull Request describing the architectural motivation, memory/latency impact, and verification performed.
