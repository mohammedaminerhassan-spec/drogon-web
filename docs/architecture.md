# drogon-web architecture & layering

Status: wire-protocol consolidation in progress (Phase 1 complete; the
HTTP/2 + HTTP/3 engine move to ultrantor — AG4 — is pending). This document
records the architecture decision and must stay accurate to the CURRENT code
state; update it when the remaining phases land.

## Decision

**drogon-web** is the product and framework: the public API (controllers,
filters, plugins), the HTTP/WS application layer, the DB/ORM ecosystem,
tooling (`drogon_ctl`) and the benchmark infrastructure.

**`ultrantor/`** is drogon-web's **private internal networking engine** and
the target **sole networking engine**: event loops and transport (epoll /
opt-in io_uring / poll), the HTTP/1.1 wire layer, the WebSocket wire codec,
and — once AG4 lands — the HTTP/2 and HTTP/3 wire engines. It is linked
directly into the Drogon library and installed as part of the drogon-web
package. It is **not a standalone product** that users combine separately;
application code builds on the drogon-web API. The `drogon_bench`
`ultrantor_server`/`ultrantor_client` modes exercise the engine directly as an
internal performance reference only.

End state of the consolidation: drogon's own HTTP/WebSocket **wire code is
deleted**; drogon keeps the framework/API bindings, the DB/ORM ecosystem and
tooling, and the wire protocols live only in `ultrantor/`. Until AG4 lands
(see Consolidation status below), drogon still builds its HTTP/2 + HTTP/3
bindings from `lib/src/http2|http3`.

## Layering

```text
drogon-web        framework + DB/ORM + plugins + ecosystem (public API)
   |  linked PUBLIC (drogon public headers expose ultrantor types)
   v
ultrantor         internal networking engine (sole wire engine)
   |              transport: epoll / io_uring (opt-in) / poll
   |              HTTP/1.1 wire - WebSocket wire - HTTP/2 - HTTP/3 - TLS
   v
OS                pollers, sockets, TLS provider
```

## Build & export topology

- `ultrantor` is built as an internal library and linked into `Drogon` with
  `PUBLIC` visibility (root `CMakeLists.txt:696`) — required because drogon's
  public headers use ultrantor types (`InetAddress`, `EventLoop`, HttpClient
  callbacks). Downgrading it to PRIVATE would be a public-API/ABI change, not
  a packaging tweak.
- One install tree provides two CMake packages: `Drogon` (config under
  `lib/cmake/Drogon`) and `Ultrantor` (config under `lib/cmake/Ultrantor`).
- Consumers only need `find_package(Drogon CONFIG REQUIRED)`:
  `DrogonConfig.cmake` runs `find_dependency(Ultrantor REQUIRED)`, which
  resolves the sibling `UltrantorConfig.cmake` and its exported
  `Ultrantor::Ultrantor` target before `DrogonTargets.cmake` loads. No
  separate `find_package(Ultrantor)` step is required, and no consumer-facing
  target outside `Drogon::Drogon` is needed for normal framework use.

## Consolidation status (verified against tree)

AG2/AG3/AG4 are making `ultrantor` the single source of truth for wire
protocols; drogon deletes its HTTP/WS wire code and keeps framework bindings
only. Current state (checked in-tree):

- `ultrantor/ultrantor/http/` (HTTP/1.1 parser/server/client) and
  `ultrantor/ultrantor/websocket/` (WebSocket codec) exist and are built into
  the ultrantor target.
- **No `ultrantor/ultrantor/http2/` or `ultrantor/ultrantor/http3/`
  directories exist yet** (AG4 pending). Drogon still builds its HTTP/2
  bindings from `lib/src/http2/` and its HTTP/3 bindings from `lib/src/http3/`.
- Root `CMakeLists.txt` carries EXISTS-guarded blocks (mirroring the io_uring
  pattern) that compile `ultrantor/http2/*.cc` and `ultrantor/http3/*.cc` into
  the ultrantor target — zero behavior change while those directories are
  absent. Nothing has been deleted yet, so the tree builds exactly as before.

Pending exactly, when AG2/AG3/AG4 land (build side):

1. AG4 lands `ultrantor/ultrantor/http2/` + `ultrantor/ultrantor/http3/`
   sources → the guarded blocks activate automatically (file(GLOB) picks up
   any file split). Verify the header install lists match the landed names.
2. AG3/AG4 remove drogon's HTTP/2 + HTTP/3 engine sources from
   `DROGON_SOURCES` and re-point the framework bindings at the ultrantor
   engines (duplicate-symbol window: until this happens both sides would
   define the same engine symbols — coordinate the landing).
3. Update this section and the Decision end-state note once the deletions
   are grep-provable in-tree.

## Experimental drogonx

`experimental/drogonx/` is an **experimental** standalone runtime foundation —
not part of the shipped drogon-web product and not part of the layering
above. It has its own CI workflow (`drogonx-runtime.yml`) and its port plan in
[drogonx-port-plan.md](drogonx-port-plan.md).