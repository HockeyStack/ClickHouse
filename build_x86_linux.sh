#!/bin/bash
set -e

# HockeyStack custom release-build entry point; keep this with custom build branches.

# Dynamic paths
REPO_ROOT="$(git rev-parse --show-toplevel)"
HOME_DIR="$HOME"
CACHE_DIR="${HOME_DIR}/.cache/sccache"

# Build configuration
BUILD_DIR="${BUILD_DIR:-build_amd_release}"
BUILD_JOBS="${BUILD_JOBS:-}"
CLEAN_BUILD="${CLEAN_BUILD:-1}"
COMPILER_CACHE="${COMPILER_CACHE:-sccache}"

# Image configuration
IMAGE="clickhouse/binary-builder:local"

# Check if local image exists, if not offer to build it
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "Image '$IMAGE' not found locally."
    echo "The Docker Hub 'latest' image has clang 19, but ClickHouse requires clang 23."
    echo ""
    echo "Options:"
    echo "  1) Build images locally (takes ~10-20 min)"
    echo "  2) Abort"
    echo ""
    read -p "Build locally? [y/N] " -n 1 -r
    echo
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        echo "Building clickhouse/fasttest:local..."
        docker build --network=host -t clickhouse/fasttest:local "${REPO_ROOT}/ci/docker/fasttest/"

        echo "Building clickhouse/binary-builder:local..."
        docker build --network=host --build-arg FROM_TAG=local -t clickhouse/binary-builder:local "${REPO_ROOT}/ci/docker/binary-builder/"
    else
        echo "Aborted. You can also manually build the images with:"
        echo "  docker build --network=host -t clickhouse/fasttest:local ${REPO_ROOT}/ci/docker/fasttest/"
        echo "  docker build --network=host --build-arg FROM_TAG=local -t clickhouse/binary-builder:local ${REPO_ROOT}/ci/docker/binary-builder/"
        exit 1
    fi
fi

if [[ "${CLEAN_BUILD}" == "1" ]]; then
    rm -rf "${REPO_ROOT}/${BUILD_DIR}" 2>/dev/null || \
        docker run --rm \
            -v "${REPO_ROOT}:/ClickHouse" \
            "$IMAGE" \
            rm -rf "/ClickHouse/${BUILD_DIR}"
fi
mkdir -p "$CACHE_DIR" "${REPO_ROOT}/${BUILD_DIR}"

LOG_FILE="${REPO_ROOT}/${BUILD_DIR}/build_amd_release_$(date +%Y%m%d_%H%M%S).log"

echo "Building ClickHouse (amd_release) in ${REPO_ROOT}..."
echo "Build log: ${LOG_FILE}"

JOB_EXPORTS=""
CARGO_JOBS="${CARGO_BUILD_JOBS:-${BUILD_JOBS:-$(nproc)}}"
CMAKE_JOB_FLAGS="-UPARALLEL_COMPILE_JOBS -DPARALLEL_LINK_JOBS=2"
if [[ -n "${BUILD_JOBS}" ]]; then
    JOB_EXPORTS="export CMAKE_BUILD_PARALLEL_LEVEL=${BUILD_JOBS}; "
    CMAKE_JOB_FLAGS="-DPARALLEL_COMPILE_JOBS=${BUILD_JOBS} -DPARALLEL_LINK_JOBS=2"
fi
JOB_EXPORTS="${JOB_EXPORTS}export CARGO_BUILD_JOBS=${CARGO_JOBS}; export CARGO_BUILD_RUSTC_WRAPPER=; "

docker run --rm \
  -v "${REPO_ROOT}:/ClickHouse" \
  -v "${CACHE_DIR}:/root/.cache/sccache" \
  -w /ClickHouse \
  "$IMAGE" \
  bash -c "${JOB_EXPORTS}cmake --debug-trycompile -DCMAKE_VERBOSE_MAKEFILE=1 -LA -S /ClickHouse -B /ClickHouse/${BUILD_DIR} -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_THINLTO=1 -DSANITIZE= -DENABLE_CHECK_HEAVY_BUILDS=1 -DBUILD_STRIPPED_BINARY=1 -DENABLE_CLICKHOUSE_SELF_EXTRACTING=1 -DCMAKE_C_COMPILER=clang-23 -DCMAKE_CXX_COMPILER=clang++-23 -DCOMPILER_CACHE=${COMPILER_CACHE} -DCMAKE_TOOLCHAIN_FILE=/ClickHouse/cmake/linux/toolchain-x86_64.cmake -DENABLE_BUILD_PROFILING=1 -DENABLE_TESTS=0 -DENABLE_LEXER_TEST=0 -DENABLE_UTILS=0 -DCMAKE_FIND_PACKAGE_NO_PACKAGE_REGISTRY=ON -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/etc -DCMAKE_INSTALL_LOCALSTATEDIR=/var -DCMAKE_SKIP_INSTALL_ALL_DEPENDENCY=ON -DSPLIT_DEBUG_SYMBOLS=ON -DBUILD_STANDALONE_KEEPER=1 -DCLICKHOUSE_OFFICIAL_BUILD=1 -DCLICKHOUSE_DISABLE_RUSTC_WRAPPER=1 ${CMAKE_JOB_FLAGS}" \
  > "${LOG_FILE}" 2>&1

docker run --rm \
  --ulimit nofile=1048576:1048576 \
  -v "${REPO_ROOT}:/ClickHouse" \
  -v "${CACHE_DIR}:/root/.cache/sccache" \
  -w /ClickHouse \
  "$IMAGE" \
  bash -c "${JOB_EXPORTS}cmake --build /ClickHouse/${BUILD_DIR} --target clickhouse-bundle" \
  >> "${LOG_FILE}" 2>&1

echo "Build finished."
echo "Binary: ${REPO_ROOT}/${BUILD_DIR}/programs/clickhouse"
