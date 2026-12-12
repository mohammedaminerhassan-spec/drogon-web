FROM gcc:latest

ENV TZ=UTC
RUN ln -snf /usr/share/zoneinfo/$TZ /etc/localtime && echo $TZ > /etc/timezone
RUN set -eu; export DEBIAN_FRONTEND=noninteractive; \
    APT_OPTS="-o Acquire::http::Timeout=30 -o Acquire::https::Timeout=30 -o Acquire::Retries=3"; \
    PKGS="curl wget cmake locales libjsoncpp-dev uuid-dev zlib1g-dev libc-ares-dev \
    libpq-dev libmariadb-dev libsqlite3-dev libhiredis-dev \
    libargon2-dev libmongoc-dev libnghttp2-dev libgrpc++-dev libprotobuf-dev librdkafka-dev librabbitmq-dev"; \
    ok=0; \
    for i in 1 2 3; do \
      if timeout 600 apt-get update -yqq $APT_OPTS \
         && timeout 1200 apt-get install -yqq --no-install-recommends $APT_OPTS $PKGS; then ok=1; break; fi; \
      echo "apt attempt $i failed or timed out — repairing dpkg and retrying"; \
      dpkg --configure -a || true; sleep 5; \
    done; \
    test "$ok" = "1"; \
    command -v cmake >/dev/null && command -v g++ >/dev/null && command -v git >/dev/null; \
    rm -rf /var/lib/apt/lists/*; \
    locale-gen en_US.UTF-8 2>/dev/null || true

ENV LANG=en_US.UTF-8 \
    LANGUAGE=en_US:en \
    LC_ALL=en_US.UTF-8 \
    CC=gcc \
    CXX=g++ \
    AR=gcc-ar \
    RANLIB=gcc-ranlib \
    IROOT=/install

ENV DROGON_ROOT="$IROOT/drogon"
COPY . $DROGON_ROOT/

WORKDIR $DROGON_ROOT

RUN sed -i 's/\r$//' build.sh && bash build.sh
