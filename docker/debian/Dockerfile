FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive \
    TZ=UTC

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    bash \
    g++ \
    cmake \
    ninja-build \
    git \
    pkg-config \
    uuid-dev \
    zlib1g-dev \
    libssl-dev \
    libc-ares-dev \
    liburing-dev \
    libpq-dev \
    libmariadb-dev \
    libsqlite3-dev \
    libhiredis-dev \
    libargon2-dev \
    libnghttp2-dev \
    libmongoc-dev \
    librdkafka-dev \
    librabbitmq-dev \
    libgrpc++-dev \
    libprotobuf-dev \
    && rm -rf /var/lib/apt/lists/*

ENV DROGON_ROOT=/opt/drogon-web

COPY . $DROGON_ROOT/
WORKDIR $DROGON_ROOT

RUN cmake -B build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_USE_IO_URING=ON \
    && cmake --build build -j"$(nproc)" \
    && cmake --install build
