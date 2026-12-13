<p align="center">
  <img src="https://raw.githubusercontent.com/mohammedaminerhassan-spec/drogon-web/main/.github/assets/drogon-web-banner.png" alt="drogon-web — Native C++20/23 High-Performance Backend Framework" width="100%" />
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-20%20%2F%2023%20Native-00599C?style=flat-square&logo=cplusplus&logoColor=white" alt="C++20/23" />
  <img src="https://img.shields.io/badge/Linux-Server%20Only-FCC624?style=flat-square&logo=linux&logoColor=black" alt="Linux Server Only" />
  <img src="https://img.shields.io/badge/Core-Drogon%20%2B%20Trantor-6E40C9?style=flat-square" alt="Drogon + Trantor" />
  <img src="https://img.shields.io/badge/I%2FO-io__uring%20%2B%20epoll-10B981?style=flat-square" alt="io_uring + epoll" />
  <img src="https://img.shields.io/badge/Resilience-userver--inspired-FF6B00?style=flat-square" alt="userver-inspired" />
  <img src="https://img.shields.io/badge/JSON-simdjson%20%2B%20Zero--DOM-00B4D8?style=flat-square" alt="simdjson" />
  <img src="https://img.shields.io/badge/HTTP-1.1%20%7C%202%20%7C%203-2563EB?style=flat-square" alt="HTTP/1.1 HTTP/2 HTTP/3" />
  <img src="https://img.shields.io/badge/WebSocket-AVX2%20SIMD-7C3AED?style=flat-square" alt="WebSocket AVX2" />
  <img src="https://img.shields.io/badge/gRPC-Native-244C5A?style=flat-square" alt="gRPC" />
  <br />
  <img src="https://img.shields.io/badge/PostgreSQL-336791?style=flat-square&logo=postgresql&logoColor=white" alt="PostgreSQL" />
  <img src="https://img.shields.io/badge/Redis-RESP3-DC382D?style=flat-square&logo=redis&logoColor=white" alt="Redis" />
  <img src="https://img.shields.io/badge/MongoDB-47A248?style=flat-square&logo=mongodb&logoColor=white" alt="MongoDB" />
  <img src="https://img.shields.io/badge/ClickHouse-FFCC01?style=flat-square&logo=clickhouse&logoColor=black" alt="ClickHouse" />
  <img src="https://img.shields.io/badge/Kafka-231F20?style=flat-square&logo=apachekafka&logoColor=white" alt="Kafka" />
  <img src="https://img.shields.io/badge/RabbitMQ-FF6600?style=flat-square&logo=rabbitmq&logoColor=white" alt="RabbitMQ" />
  <img src="https://img.shields.io/badge/S3-SigV4-569A31?style=flat-square&logo=amazons3&logoColor=white" alt="S3 SigV4" />
  <img src="https://img.shields.io/badge/OpenSSL%203-JWT%20%7C%20mTLS-721412?style=flat-square&logo=openssl&logoColor=white" alt="OpenSSL 3" />
  <img src="https://img.shields.io/badge/CMake-064F8C?style=flat-square&logo=cmake&logoColor=white" alt="CMake" />
  <img src="https://img.shields.io/badge/Docker-2496ED?style=flat-square&logo=docker&logoColor=white" alt="Docker" />
  <img src="https://img.shields.io/badge/License-Apache--2.0%20%2F%20MIT-1E293B?style=flat-square" alt="License" />
</p>

<p align="center">
  <em>Engineered for extreme concurrency, minimal RAM/CPU footprint, sub-millisecond tail latency, and bank-grade security on Linux.</em>
</p>

<p align="center">
  <a href="#introduction">Introduction</a> •
  <a href="#architecture--core-engine">Architecture & Core</a> •
  <a href="#supported-protocols--databases">Protocols & Databases</a> •
  <a href="#usage-examples-by-domain">Usage Examples</a> •
  <a href="#security--resilience-suite">Security & Resilience</a> •
  <a href="#license">License</a>
</p>

---

## Introduction

**drogon-web** is a native **C++20/23 Linux-only backend framework** engineered by **Ghassan** and the **Ghassan AI Team**. Built by unifying and deeply hardening **Drogon**, **Trantor**, **simdjson**, and **`userver`-inspired** distributed systems primitives, it is designed from the ground up to replace garbage-collected runtimes and heavy microservice stacks with a single, deterministic, ultra-low-latency native engine.

Rather than relying on per-request heap allocations or global locks, `drogon-web` runs on a **thread-per-core** architecture (`SO_REUSEPORT` + CPU affinity pinning) powered by **`io_uring`** (with automatic `epoll` fallback), **lazy zero-waste connection buffers**, **`MSG_ZEROCOPY`**, **AVX2-accelerated WebSockets & BLAKE3**, and **100% `simdjson` + zero-DOM `JsonSerialize`** (with `jsoncpp` completely eradicated).

Whether you are building **infinite-scroll social feeds (Reels / Shorts)**, **high-bitrate live media streaming (LL-HLS / DASH / 8K)**, **real-time AI agent & LLM SSE pipelines**, or **mission-critical banking & fintech APIs**, `drogon-web` provides the complete ecosystem out of the box.

---

## Architecture & Core Engine

| Subsystem | Key Capabilities |
| :--- | :--- |
| **Trantor Networking (`trantor/`)** | Native C++20 event-loop engine with `IoUringPoller` (`IORING_SETUP_COOP_TASKRUN`, 16×4 KiB registered buffers) and `EpollPoller`, `ThreadAffinity` CPU pinning, `SO_REUSEPORT`, `alignas(64)` lock-free queues, lazy `MsgBuffer` (zero idle RAM), `sendfile`, and opt-in `MSG_ZEROCOPY` with `SO_EE_ORIGIN_ZEROCOPY` completion tracking. |
| **HTTP & `HttpClient` Core** | Zero-copy `std::string_view` request parsing, precomputed static HTTP status lines, `iovec` scatter-gather writes, `206 Partial Content` byte-range streaming, per-loop `HttpClient` connection pooling, HTTP/1.1 pipelining, HTTP/2 multiplexing (`libnghttp2`), and `c-ares` async DNS caching. |
| **JSON Engine (`simdjson`)** | `jsoncpp` completely removed. Unified `drogon::JsonValue` backed by `simdjson` (with configurable depth/element anti-DoS caps) paired with `JsonSerialize.h` for zero-DOM, direct-to-`MsgBuffer`/`Arena` compile-time struct serialization using SWAR escaping and `std::to_chars`. |
| **Memory & Concurrency** | Thread-local `Arena` allocator (with Linux `MADV_HUGEPAGE` hints), `ObjectPool<T>`, `IOThreadStorage`, `RcuVariable<T>` lock-free read-mostly state, `SpinLock`, and optional `mimalloc` / `jemalloc` allocator support. |

---

## Supported Protocols & Databases

### Web, RPC & Streaming Protocols
- **HTTP/1.1** — Zero-copy parser, keep-alive pooling, pipelining, `206 Partial Content` range serving.
- **HTTP/2** — Full server & client multiplexing (`libnghttp2`), including non-blocking async **SSE** streaming (`NGHTTP2_ERR_DEFERRED`).
- **HTTP/3 (QUIC)** — Modular `Transport.h` seam and `Http3Server` integration (`ngtcp2` / `nghttp3`).
- **WebSockets** — Server & client with runtime-dispatched **AVX2** frame masking and `simdjson` UTF-8 validation.
- **Server-Sent Events (SSE)** — Incremental zero-copy `SseParser` & backpressure-aware `SseEmitter` over HTTP/1.1 and HTTP/2.
- **gRPC** — Native async `GrpcClient` with deadline propagation and W3C `traceparent` metadata injection.
- **Live Media & Object Storage** — Lock-free SPMC `MediaRingBuffer`, `LiveStreamEngine` (LL-HLS / chunked streaming), optional FFmpeg/SRT hooks, and native async **S3 Client** (`SigV4Signer` + 8 MiB multipart uploads).

### Databases, Caches & Message Brokers
| Technology | Capabilities in `drogon-web` |
| :--- | :--- |
| **PostgreSQL** (`orm_lib`) | Async `libpq` batch/pipeline mode, statement caching, zero-copy `valueView()`, and deadline cancellation via `PQcancel`. |
| **MariaDB / MySQL** (`orm_lib`) | Async connection pooling, prepared statements, pre-dispatch deadline checks (LGPL `libmariadb` recommended). |
| **SQLite3** (`orm_lib`) | Bounded statement cache (256 entries), zero-copy `valueView()`, and real-time cancellation via `sqlite3_progress_handler`. |
| **Redis** (`nosql_lib`) | Lock-free client manager, **RESP3** support, Pub/Sub, transactions, zero-copy `asStringView()`, and deadline enforcement. |
| **MongoDB** (`nosql_lib`) | Async document client (`libmongoc-1.0`) integrated with `drogon::JsonValue`. |
| **ClickHouse** (`nosql_lib`) | High-throughput analytical query client for real-time telemetry and event pipelines. |
| **Apache Kafka** (`nosql_lib`) | Async `KafkaProducer` and `KafkaConsumer` (`librdkafka`) with deadline wrappers. |
| **RabbitMQ** (`nosql_lib`) | Async `RabbitProducer` and `RabbitConsumer` (`librabbitmq`) for reliable job queues. |

---

## Usage Examples by Domain

Choose only the headers your service needs—every subsystem is cleanly modularized under `drogon/`:

### 1. Live Streaming, 8K / LL-HLS & Reels / Shorts Feeds
Use the lock-free SPMC media ring buffer, LL-HLS segmenter, and async S3 storage for ultra-low-latency video & feed delivery:

```cpp
#include <drogon/drogon.h>
#include <drogon/media/MediaRingBuffer.h>
#include <drogon/media/LiveStreamEngine.h>
#include <drogon/s3/S3Client.h>
```

### 2. AI Agents, LLM Streaming & High-Speed JSON APIs
Use incremental SSE streaming, pooled async `HttpClient`, `simdjson`-backed `JsonValue`, and zero-DOM `JsonSerialize`:

```cpp
#include <drogon/drogon.h>
#include <drogon/HttpClient.h>
#include <drogon/Sse.h>
#include <drogon/JsonValue.h>
#include <drogon/utils/JsonSerialize.h>
```

### 3. Bank-Grade APIs, Fintech & Zero-Trust Microservices
Combine idempotency keys, JWT/mTLS authentication, post-DNS SSRF protection, deadline propagation, and circuit breakers:

```cpp
#include <drogon/drogon.h>
#include <drogon/plugins/IdempotencyFilter.h>
#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/CsrfFilter.h>
#include <drogon/plugins/RbacFilter.h>
#include <drogon/security/SsrfGuard.h>
#include <drogon/security/Crypto.h>
#include <drogon/utils/Deadline.h>
#include <drogon/utils/CircuitBreaker.h>
```

### 4. `userver`-Inspired Observability, Async I/O & Resilience
Run non-blocking disk operations, lock-free RCU configs, hedged requests, OpenAPI 3.1 generation, and OTLP/Prometheus telemetry:

```cpp
#include <drogon/utils/AsyncFile.h>
#include <drogon/utils/PeriodicTask.h>
#include <drogon/utils/RcuVariable.h>
#include <drogon/utils/Resilience.h>
#include <drogon/utils/BlockingDetector.h>
#include <drogon/utils/OpenApiGenerator.h>
#include <drogon/plugins/OtlpExporter.h>
#include <drogon/plugins/PromExporter.h>
```

---

## Security & Resilience Suite

- **HTTP Smuggling & Traversal Defense:** Rejects `Content-Length` + `Transfer-Encoding` ambiguity, duplicate headers, bare-LF framing, malformed chunk sizes, embedded NUL bytes, and encoded path traversal (`openat2` `RESOLVE_BENEATH`).
- **Post-DNS SSRF Guard:** `SsrfGuard` validates resolved IP addresses right before `connect()` in `HttpClient` and `S3Client` to block loopback, private networks, link-local, and cloud metadata endpoints (`169.254.169.254`).
- **Cryptography & Auth:** OpenSSL 3 EVP **JWT** (`EdDSA`, `ES256`, `RS256`, `HS256` with `alg:none` and `crit` rejection), **OIDC**, **mTLS** peer pinning, **Argon2id** password hashing, **BLAKE3** (AVX2) / **BLAKE2b**, and constant-time comparisons.
- **Financial & Observability Primitives:** `IdempotencyFilter` (in-memory LRU + Redis `SET NX`), `AccessLogger` structured JSON audit mode, `Deadline` propagation (`x-drogon-deadline`), W3C `traceparent` propagation, `CircuitBreaker`, `AdaptiveConcurrencyLimiter`, and `HedgedAwaiter`.

---

## License

**drogon-web** is dual-licensed under the **[Apache License 2.0](LICENSE)** and the **[MIT License](LICENSE-MIT)**.
Third-party component notices and optional external library license details are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

---

<p align="center">
  Built with precision by <strong>Ghassan</strong> &amp; <strong>Ghassan AI Team</strong>
</p>
