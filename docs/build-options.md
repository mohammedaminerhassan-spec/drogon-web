# Build options: extension opt-outs and sanitizers

All options below are declared in the top-level `CMakeLists.txt`.
Every extension option defaults to `ON`: a default configure produces
exactly the same targets and sources as before these options existed.
Turning an option `OFF` removes that extension's sources from the
`drogon` target (and skips installing its public headers); the rest of
the library is unaffected. Two opt-in tool options default to `OFF`
because they add targets rather than remove them:
`DROGON_BUILD_FUZZ` (libFuzzer drivers) and `DROGON_BUILD_EXAMPLES`
(example programs); see the sections below.

## Extension options

| Option | Default | Sources excluded when OFF |
| --- | --- | --- |
| `DROGON_BUILD_MCP` | ON | `lib/src/mcp/McpClient.cc`, `lib/src/mcp/McpServer.cc` |
| `DROGON_BUILD_AI` | ON | `lib/src/ai/LlmGateway.cc` |
| `DROGON_BUILD_GRAPHQL` | ON | `lib/src/graphql/GraphQL.cc` |
| `DROGON_BUILD_MEDIA` | ON | `lib/src/media/LiveStreamEngine.cc`, `HlsSegmenter.cc`, `DashManifest.cc`, `MediaIngest.cc`, `MediaHttpHandler.cc` |
| `DROGON_BUILD_S3` | ON | `lib/src/s3/S3Client.cc`, `GcsClient.cc`, `AzureBlobClient.cc` |
| `DROGON_BUILD_GRPC` | ON | `grpc_lib/src/GrpcClientImpl.cc`, `GrpcServer.cc` (the skipped shim is used instead, same as when libgrpc++ is absent) |
| `DROGON_BUILD_HTTP_NOSQL` | ON | `nosql_lib/clickhouse|elasticsearch|meilisearch|qdrant|milvus/src/*ClientImpl.cc` |

Dependencies and caveats:

- `DROGON_BUILD_AI` is a dependent option on `DROGON_BUILD_MCP`:
  `lib/inc/drogon/ai/LlmGateway.h` includes
  `<drogon/mcp/McpClient.h>`, so disabling MCP forces AI off. Setting
  `-DDROGON_BUILD_AI=ON -DDROGON_BUILD_MCP=OFF` therefore still builds
  without the gateway; turn MCP back on to get AI.
- `DROGON_BUILD_MEDIA=OFF` also disables the `DROGON_USE_FFMPEG` and
  `DROGON_USE_SRT` hook definitions, which only the media engine
  consumes.
- The HTTP NoSQL clients and the AI/MCP/GraphQL/media/S3 extensions
  have no skipped-shim sources (unlike Redis, Mongo, Kafka, RabbitMQ
  and gRPC). With an extension off, including its public headers in
  your own code will fail at link time. The headers of the five HTTP
  NoSQL clients are still installed (they share the `NOSQL_HEADERS`
  install list with Redis/Mongo/Kafka/RabbitMQ); the AI, MCP, GraphQL,
  media and S3 header installs are gated by their options.
- `phase3_tests` uses the GraphQL, media and MCP APIs directly
  (`phase3_tests/phase3_tests.cc`), so the test executable is only
  built when all three options are ON. An opt-out configure skips it
  with the rest of its registration instead of failing to link.
- Pre-existing gates are unchanged: `BUILD_ORM` and its dependent
  `BUILD_POSTGRESQL` / `BUILD_MYSQL` / `BUILD_SQLITE` / `BUILD_REDIS` /
  `BUILD_MONGO` / `BUILD_KAFKA` / `BUILD_RABBITMQ` options,
  `DROGON_USE_HTTP3`, `DROGON_USE_IO_URING`, `DROGON_USE_FFMPEG`,
  `DROGON_USE_SRT`, `DROGON_USE_WASMTIME`, `BUILD_BROTLI`,
  `BUILD_ZSTD`, `BUILD_YAML_CONFIG`, `BUILD_CTL` and
  `DROGON_BUILD_BENCHMARKS` (default OFF, opt-in) keep their names and
  defaults.

Example: smallest server build without the scripting-adjacent
extensions:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_BUILD_AI=OFF -DDROGON_BUILD_MCP=OFF \
      -DDROGON_BUILD_GRAPHQL=OFF -DDROGON_BUILD_S3=OFF \
      -DDROGON_BUILD_GRPC=OFF -DDROGON_BUILD_HTTP_NOSQL=OFF \
      -DDROGON_BUILD_MEDIA=OFF
cmake --build build --parallel
```

## Sanitizers in CI

`.github/workflows/drogon-web-ci.yml` runs a permanent (not
marker-gated) `sanitizer-tests` job on every push/PR that touches the
path-filtered areas: Release configure with
`-DDROGON_SANITIZE_ASAN=ON -DDROGON_SANITIZE_UBSAN=ON`, full build,
then `ctest --test-dir build --output-on-failure` with
`ASAN_OPTIONS=detect_leaks=0:abort_on_error=1` (the same setting as the
marker-gated ASan bench job) and
`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0` (UBSan findings are
printed with stack traces but do not abort the test run; flip
`halt_on_error` to `1` deliberately, never by accident, after triaging
the first findings). TSan remains mutually exclusive with ASan/UBSan
in `CMakeLists.txt` and is not part of this job.

The marker-gated jobs are unchanged: `full-benchmark` and `bench-asan`
still run only on pushes whose head commit message starts with
`[full-benchmark]` and that touch a path-filtered file
(`CMakeLists.txt` and `.github/workflows/drogon-web-ci.yml` both
qualify).

A second permanent job, `fuzz-smoke`, builds the libFuzzer drivers in
`benchmarks/fuzz/` with Clang (`-DDROGON_BUILD_FUZZ=ON
-DCMAKE_CXX_COMPILER=clang++`, plus `-DDROGON_SANITIZE_ASAN=ON`) and
runs each driver against its seed corpus
(`benchmarks/fuzz/corpus/{json,http}/`) for 30 seconds
(`-max_total_time=30 -timeout=10`). On failure the seed corpus and any
`crash-*` inputs are uploaded as the `fuzz-crashes` artifact. The
drivers need libFuzzer, so with a non-Clang compiler the CMake targets
are skipped with a STATUS message instead of failing configure.

## Testing additions (DX notes)

- Per-agent B4-2 suites named `phase3_tests/phase_b42_m*_tests.cc` are
  registered as separate CTest executables when present; they are
  excluded from the `phase3_tests` binary glob so each keeps its own
  `main()`. Existing `phase3_tests`/`phase4_tests` registration is
  unchanged.
- The in-process test client already ships as
  `lib/inc/drogon/drogon_test.h` (installed public header). A
  friendlier test-client facade would be a `lib/` change and is out of
  scope for this docs-only DX subset.
- OpenAPI generation already ships as
  `lib/inc/drogon/utils/OpenApiGenerator.h`; no dedicated OpenAPI
  example exists yet (flagged, needs its own first build proof).
- Examples now live in `examples/` (one subdirectory per example,
  executable linking `Drogon::Drogon`), built only with
  `-DDROGON_BUILD_EXAMPLES=ON` (default OFF, opt-in; same `EXISTS`
  pattern as `benchmarks/` and `phase3_tests/`). First entry:
  `examples/crud_smoke/` — JSON CRUD over an in-memory store; see
  `examples/README.md` for the curl walkthrough. There is deliberately
  no CI job for examples (documented cost choice).
- Fuzz drivers live in `benchmarks/fuzz/` (`fuzz_json_parse` over the
  public `JsonValue::tryParse`/`tryParseOnDemand` entries, and
  `fuzz_http_request_parse` over the socket-free
  `MultiPartParser::parse` entry; the wire-level `HttpRequestParser`
  needs a live connection, see the driver comment). Build with
  `-DDROGON_BUILD_FUZZ=ON` and a Clang compiler; the permanent
  `fuzz-smoke` CI job above runs them.
