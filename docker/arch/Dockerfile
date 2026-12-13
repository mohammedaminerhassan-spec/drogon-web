FROM archlinux:latest

RUN pacman -Syu --noconfirm --needed \
    base-devel \
    cmake \
    ninja \
    git \
    pkgconf \
    openssl \
    zlib \
    c-ares \
    util-linux-libs \
    liburing \
    postgresql-libs \
    mariadb-libs \
    sqlite \
    hiredis \
    argon2 \
    libnghttp2 \
    librdkafka \
    librabbitmq-c \
    && pacman -Scc --noconfirm

ENV DROGON_ROOT=/opt/drogon-web

COPY . $DROGON_ROOT/
WORKDIR $DROGON_ROOT

RUN cmake -B build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_USE_IO_URING=ON \
    && cmake --build build -j"$(nproc)" \
    && cmake --install build
