FROM rockylinux:9

RUN dnf install -y dnf-plugins-core epel-release \
    && dnf config-manager --set-enabled crb \
    && dnf install -y \
       bash \
       gcc-c++ \
       cmake \
       ninja-build \
       git \
       pkgconf-pkg-config \
       openssl-devel \
       zlib-devel \
       c-ares-devel \
       libuuid-devel \
       liburing-devel \
       libpq-devel \
       mariadb-connector-c-devel \
       sqlite-devel \
       hiredis-devel \
       libargon2-devel \
       libnghttp2-devel \
    && dnf clean all

ENV DROGON_ROOT=/opt/drogon-web

COPY . $DROGON_ROOT/
WORKDIR $DROGON_ROOT

RUN cmake -B build -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_USE_IO_URING=ON \
    && cmake --build build -j"$(nproc)" \
    && cmake --install build
