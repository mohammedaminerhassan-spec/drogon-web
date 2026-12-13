FROM alpine:latest

RUN apk add --no-cache \
    bash \
    build-base \
    cmake \
    ninja \
    git \
    pkgconf \
    linux-headers \
    openssl-dev \
    zlib-dev \
    c-ares-dev \
    util-linux-dev \
    liburing-dev \
    libpq-dev \
    mariadb-connector-c-dev \
    sqlite-dev \
    hiredis-dev \
    argon2-dev \
    nghttp2-dev \
    librdkafka-dev \
    rabbitmq-c-dev

ENV CC=gcc \
    CXX=g++ \
    DROGON_ROOT=/opt/drogon-web

COPY . $DROGON_ROOT/
WORKDIR $DROGON_ROOT

RUN cmake -B build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_USE_IO_URING=ON \
    && cmake --build build -j"$(nproc)" \
    && cmake --install build
