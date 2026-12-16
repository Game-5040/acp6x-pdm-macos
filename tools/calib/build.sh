#!/bin/bash
# 编译 Phase 0 双麦标定分析工具与 acpcap
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ACPCAP_DIR="$(cd "${HERE}/../acpcap" && pwd)"

bash "${ACPCAP_DIR}/build.sh"
clang -O2 -Wall -Wextra -o "${HERE}/calib_analyze" "${HERE}/calib_analyze.c" \
    -framework Accelerate -lm
echo "已生成 ${HERE}/calib_analyze"
