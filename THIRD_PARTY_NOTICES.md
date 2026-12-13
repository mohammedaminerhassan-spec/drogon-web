# Third-Party Notices & License Summary

This project (`web-drogon`) is built on permissive open-source foundations and integrates the following components and optional system libraries:

## Bundled / Core Components

1. **Drogon & Trantor**
   - **License:** MIT License
   - **Copyright:** Copyright (c) 2018 An Tao
   - **Notes:** See [LICENSE](LICENSE) and [orm_lib/COPYING](orm_lib/COPYING).

2. **libpqxx (portions in `orm_lib`)**
   - **License:** BSD 3-Clause License
   - **Copyright:** Copyright (c) 2001-2017 Jeroen T. Vermeulen
   - **Notes:** Full notice preserved in [orm_lib/COPYING](orm_lib/COPYING).

3. **simdjson (`simdjson/`)**
   - **License:** Apache License 2.0 (dual-licensed Apache-2.0 / MIT)
   - **Copyright:** The simdjson authors

## Optional External System Dependencies (Linked via CMake)

Depending on enabled CMake build options (`BUILD_POSTGRESQL`, `BUILD_MYSQL`, `BUILD_SQLITE`, `BUILD_REDIS`, `BUILD_MONGO`, `BUILD_KAFKA`, `BUILD_RABBITMQ`, `USE_HTTP2`, `USE_GRPC`, etc.), the build may link against system libraries:

- **OpenSSL 3.x** — Apache License 2.0
- **Botan** — BSD 2-Clause
- **c-ares** — MIT License
- **zlib / zstd / brotli** — Zlib / BSD 3-Clause / MIT
- **libnghttp2** — MIT License
- **PostgreSQL (`libpq`)** — PostgreSQL License (permissive)
- **SQLite3** — Public Domain
- **hiredis** — BSD 3-Clause
- **libmongoc** — Apache License 2.0
- **librdkafka** — BSD 2-Clause
- **librabbitmq** — MIT License
- **gRPC / Protobuf** — Apache License 2.0 / BSD 3-Clause
- **Argon2** — CC0 / Apache License 2.0
- **MariaDB Connector/C (`libmariadb`)** — LGPL 2.1 (recommended over `libmysqlclient` for proprietary/commercial distributions)
- **MySQL Client (`libmysqlclient`)** — **GPLv2** (if linked, GPLv2 obligations apply to distributed binaries; disable `BUILD_MYSQL` or use `libmariadb` dynamically for commercial closed-source distribution)
