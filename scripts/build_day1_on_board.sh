#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MPP_SRC="${ROOT_DIR}/third_party/mpp"
MPP_BUILD="${MPP_SRC}/build"
INSTALL_PREFIX="${ROOT_DIR}/third_party/install"
APP_BUILD="${ROOT_DIR}/build"

echo "[1/3] Building Rockchip MPP (Release, BUILD_TEST=OFF) ..."
mkdir -p "${MPP_BUILD}"
cmake -S "${MPP_SRC}" -B "${MPP_BUILD}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TEST=OFF \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}" \
    -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "${MPP_BUILD}" -j"$(nproc)"
cmake --install "${MPP_BUILD}"

echo "[2/3] Building rk3588-dual-pipeline Day 1 smoke encoder ..."
cmake -S "${ROOT_DIR}" -B "${APP_BUILD}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DMPP_ROOT="${INSTALL_PREFIX}"
cmake --build "${APP_BUILD}" -j"$(nproc)"

echo "[3/3] Running Day 1 MPP H.264 1080p smoke test (90 frames) ..."
"${APP_BUILD}/mpp_enc_smoke" 1920 1080 90 "${APP_BUILD}/smoke_1080p.h264"
ls -lh "${APP_BUILD}/smoke_1080p.h264"
