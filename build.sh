#!/usr/bin/env bash
set -euo pipefail
if [ "$(uname -s)" != "Linux" ]; then
    echo "Error: web-drogon targets Linux servers only (run inside Linux or WSL Ubuntu)." >&2
    exit 1
fi

build_drogon() {
    local mode="${1:-0}"

    if [ -f .gitmodules ]; then
        git submodule update --init
    fi

    rm -f lib/inc/drogon/config.h
    local current_dir="${PWD}"
    local build_dir="./build"

    if [ -d "$build_dir" ]; then
        echo "Deleted folder: ${build_dir}"
        rm -rf "$build_dir"
    fi

    echo "Created building folder: ${build_dir}"
    mkdir -p "$build_dir"
    cd "$build_dir"

    local cmake_args=(
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_CXX_STANDARD=20
    )
    if [ -z "${CC:-}" ] && [ -z "${CXX:-}" ] && command -v clang >/dev/null 2>&1 && command -v clang++ >/dev/null 2>&1; then
        cmake_args+=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)
    fi
    if [ "$mode" -eq 2 ]; then
        cmake_args+=(
            -DBUILD_SHARED_LIBS=ON
            -DCMAKE_CXX_VISIBILITY_PRESET=hidden
            -DCMAKE_VISIBILITY_INLINES_HIDDEN=1
        )
    fi

    if [ -n "${CMAKE_INSTALL_PREFIX:-}" ]; then
        cmake_args+=("-DCMAKE_INSTALL_PREFIX=${CMAKE_INSTALL_PREFIX}")
    fi

    # io_uring poller (Linux): opt in at build time with
    # DROGON_USE_IO_URING=1 ./build.sh. It is preferred over epoll at
    # runtime and can be disabled per-process with
    # TRANTOR_USE_IO_URING=0.
    if [ "${DROGON_USE_IO_URING:-0}" = "1" ]; then
        cmake_args+=(-DDROGON_USE_IO_URING=ON)
    fi

    echo "Start building web-drogon (Linux Release) ..."
    cmake .. "${cmake_gen[@]}" "${cmake_args[@]}"

    "$make_program" "${make_flags[@]}"

    if [ "${SKIP_INSTALL:-0}" != "1" ]; then
        echo "Installing ..."
        if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1 && [ -z "${CMAKE_INSTALL_PREFIX:-}" ]; then
            sudo "$make_program" install
        else
            "$make_program" install
        fi
    fi

    cd "$current_dir"
}

nproc_val=$(nproc)
case "$nproc_val" in
    1|2)
        parallel=$(( nproc_val + 1 ))
        ;;
    *)
        parallel=$(( nproc_val + 2 ))
        ;;
esac

cmake_gen=()
make_flags=()
if command -v ninja >/dev/null 2>&1; then
    make_program="ninja"
    cmake_gen=(-GNinja)
else
    make_program="make"
    make_flags=("-j${parallel}")
fi

case "${1:-}" in
    -shared|-tshared)
        build_drogon 2
        ;;
    *)
        build_drogon 0
        ;;
esac
