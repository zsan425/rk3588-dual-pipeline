#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL_PREFIX="${ROOT_DIR}/third_party/install"
APP_BUILD="${ROOT_DIR}/build"

echo "[1/2] Building day2_dual_bench (reusing installed rockchip_mpp) ..."
cmake -S "${ROOT_DIR}" -B "${APP_BUILD}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DMPP_ROOT="${INSTALL_PREFIX}"
cmake --build "${APP_BUILD}" --target day2_dual_bench -j"$(nproc)"

echo "[2/2] Running 3-way A/B experiment on RK3588S (30fps x 5s = 150 frames, slow infer = 80ms) ..."

echo ""
echo ">>> Experiment A: Serial naive coupling (slow 80ms infer blocks 30fps capture & record)"
"${APP_BUILD}/day2_dual_bench" --mode serial --fps 30 --sec 5 --infer-ms 80 --out "${APP_BUILD}/expA_serial.h264"

echo ""
echo ">>> Experiment B: BAD dual config (pool=6, inf_q=5 -> slow infer starves FramePool!)"
"${APP_BUILD}/day2_dual_bench" --mode dual --fps 30 --sec 5 --pool 6 --rec-q 3 --inf-q 5 --infer-ms 80 --out "${APP_BUILD}/expB_starved.h264"

echo ""
echo ">>> Experiment C: GOOD dual isolation (pool=6, rec_q=3, inf_q=1 DropOldest -> 0 record drops!)"
"${APP_BUILD}/day2_dual_bench" --mode dual --fps 30 --sec 5 --pool 6 --rec-q 3 --inf-q 1 --infer-ms 80 --out "${APP_BUILD}/expC_isolated.h264"
