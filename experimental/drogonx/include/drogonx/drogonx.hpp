#pragma once

// DrogonX public umbrella header.
// Optional integrations are enabled by the imported DrogonX CMake targets:
// DrogonX::TLS, DrogonX::SQLite, DrogonX::Postgres and DrogonX::Json.

#include <drogonx/runtime/bounded_spsc_queue.hpp>
#include <drogonx/runtime/bounded_mpmc_queue.hpp>
#include <drogonx/runtime/bounded_worker_pool.hpp>
#include <drogonx/runtime/cpu_topology.hpp>
#include <drogonx/runtime/fixed_buffer_resource.hpp>
#include <drogonx/runtime/pinned_worker.hpp>
#include <drogonx/runtime/pinned_scheduler.hpp>
#include <drogonx/runtime/timer_queue.hpp>

#include <drogonx/http/request_parser.hpp>
#include <drogonx/http/response_parser.hpp>
#include <drogonx/http/request_writer.hpp>
#include <drogonx/http/response_writer.hpp>
#include <drogonx/http/chunked_decoder.hpp>
#include <drogonx/http/connection_state.hpp>
#include <drogonx/http/http1_server.hpp>
#include <drogonx/http/http1_client.hpp>

#include <drogonx/net/radix_router.hpp>
#include <drogonx/net/tls.hpp>

#include <drogonx/ws/frame_parser.hpp>
#include <drogonx/ws/websocket_session.hpp>
#include <drogonx/ws/websocket_handshake.hpp>

#include <drogonx/db/connection_pool.hpp>
#include <drogonx/db/sqlite_connection.hpp>
#include <drogonx/db/postgres_connection.hpp>
#include <drogonx/json/simdjson_adapter.hpp>

#if defined(__linux__)
#include <drogonx/runtime/numa_topology.hpp>
#include <drogonx/net/epoll_reactor.hpp>
#include <drogonx/net/io_uring.hpp>
#endif
