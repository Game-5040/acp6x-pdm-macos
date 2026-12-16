#!/bin/bash
# Phase 0 双麦原始音频采集与声学标定（绕过 HAL DSP，直采 ACPCapture.kext 原始 S32_LE）
# 零 sudo、零重启。
#
# 用法：
#   bash tools/calib/record-calib.sh status            # 查看驱动、工具与已录样本状态
#   bash tools/calib/record-calib.sh record [all|fan|front|sides|mix]
#   bash tools/calib/record-calib.sh analyze           # 分析样本并打印标定报告
#   bash tools/calib/record-calib.sh clean             # 备份并清理旧样本
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ACPCAP="${HERE}/../acpcap/acpcap"
ANALYZER="${HERE}/calib_analyze"
OUT_DIR="${HERE}/samples"
CMD="${1:-status}"
SUB="${2:-all}"

say() { printf '%s\n' "$*"; }

ensure_bins() {
    if [ ! -x "${ACPCAP}" ] || [ ! -x "${ANALYZER}" ]; then
        say "==> 首次运行，先编译 acpcap 与 calib_analyze"
        bash "${HERE}/build.sh"
    fi
}

countdown() {
    local n="$1"
    while [ "${n}" -gt 0 ]; do
        printf '  %d...' "${n}"
        sleep 1
        n=$((n - 1))
    done
    printf ' 开始！\n'
}

rec_one() {
    local file="$1" secs="$2" title="$3" guide="$4"
    local dst="${OUT_DIR}/${file}"
    mkdir -p "${OUT_DIR}"
    say ""
    say "── [${title}] (${secs} 秒) ──"
    say "  要求：${guide}"
    if [ -t 0 ]; then
        printf '  准备好后按回车开始倒数（输入 s 回车跳过）: '
        local ans=""
        IFS= read -r ans || true
        if [ "${ans}" = "s" ] || [ "${ans}" = "S" ]; then
            say "  已跳过 ${file}"
            return 0
        fi
    fi
    countdown 3
    if [ -f "${dst}" ]; then
        cp -p "${dst}" "${dst}.bak-$(date +%Y%m%d-%H%M%S)"
    fi
    "${ACPCAP}" "${secs}" "${dst}"
    local sz
    sz="$(stat -f %z "${dst}" 2>/dev/null || echo 0)"
    if [ "${sz}" -lt 384000 ]; then
        say "  ✘ 录得文件过小（${sz} B），请检查 ACPCapture 状态"
        return 1
    fi
    say "  ✔ 已保存 ${dst} (${sz} B)"
}

do_status() {
    say "=== Phase 0 标定环境状态 ==="
    say "acpcap        : $([ -x "${ACPCAP}" ] && echo "就绪 (${ACPCAP})" || echo "未编译")"
    say "calib_analyze : $([ -x "${ANALYZER}" ] && echo "就绪 (${ANALYZER})" || echo "未编译")"
    if [ -x "${ACPCAP}" ]; then
        local st
        st="$("${ACPCAP}" --status 2>&1 | head -3 || true)"
        printf '%s\n' "${st}" | sed 's/^/  /'
    fi
    say "样本目录      : ${OUT_DIR}"
    local f
    for f in 01_fan_step.wav 02_front_speech.wav 03_offaxis.wav 04_mix_speech_noise.wav; do
        if [ -f "${OUT_DIR}/${f}" ]; then
            local sz dur
            sz="$(stat -f %z "${OUT_DIR}/${f}")"
            dur="$(awk -v s="${sz}" 'BEGIN{printf "%.1fs", (s>44?(s-44)/384000.0:0)}')"
            say "  ✔ ${f}  ${dur}  (${sz} B)"
        else
            say "  · ${f}  未录"
        fi
    done
    if [ -f "${OUT_DIR}/calibration_report.json" ]; then
        say "  ✔ calibration_report.json 已生成"
    fi
}

do_record() {
    ensure_bins
    say "注意：采集前请确保没有其他 App 正在占用麦克风（语音备忘录/会议/Siri 均未录音）。"
    case "${SUB}" in
        all)
            rec_one "01_fan_step.wav" 10 "1/4 底噪与风扇" \
                "不要说话。前 4 秒保持当前安静/低风速；若方便，第 4 秒切高风扇或制造稳态背景声（不方便则全程保持安静即可）。"
            rec_one "02_front_speech.wav" 12 "2/4 正前方连续说话" \
                "正常坐姿正对屏幕（~50 cm），匀速连续数数 1 到 25 或念一段话，中间尽量不要长停顿。"
            rec_one "03_offaxis.wav" 10 "3/4 左右侧向发声（测双麦间距）" \
                "前 5 秒在屏幕左侧 60°–90° 说话/拍手，听到中途停顿后，后 5 秒在屏幕右侧 60°–90° 说话/拍手。"
            rec_one "04_mix_speech_noise.wav" 10 "4/4 噪声+说话混合（A/B 黄金测试集）" \
                "开风扇或用手机在屏幕侧边外放新闻/音乐，同时你正对屏幕正常说话 10 秒。"
            ;;
        fan)
            rec_one "01_fan_step.wav" 10 "底噪与风扇" "不要说话，安静或中途切高风扇。"
            ;;
        front)
            rec_one "02_front_speech.wav" 12 "正前方连续说话" "正对屏幕 ~50 cm 连续说话 12 秒。"
            ;;
        sides)
            rec_one "03_offaxis.wav" 10 "左右侧向发声" "前 5 秒左侧 60°–90°，后 5 秒右侧 60°–90°。"
            ;;
        mix)
            rec_one "04_mix_speech_noise.wav" 10 "噪声+说话混合" "侧向放干扰声或开风扇，同时正前说话 10 秒。"
            ;;
        *)
            say "未知录制项：${SUB}（可选 all|fan|front|sides|mix）"
            exit 2
            ;;
    esac
    say ""
    say "==> 自动运行声学标定分析"
    "${ANALYZER}" "${OUT_DIR}"
}

do_analyze() {
    ensure_bins
    "${ANALYZER}" "${OUT_DIR}"
}

do_clean() {
    if [ ! -d "${OUT_DIR}" ]; then
        say "样本目录不存在，无需清理。"
        exit 0
    fi
    local bak="${HERE}/samples.bak-$(date +%Y%m%d-%H%M%S)"
    mv "${OUT_DIR}" "${bak}"
    say "已归档旧样本至 ${bak}"
}

case "${CMD}" in
    status)  do_status ;;
    record)  do_record ;;
    analyze) do_analyze ;;
    clean|rollback) do_clean ;;
    -h|--help|help) sed -n '2,11p' "$0" ;;
    *) say "用法：bash $0 [status|record [all|fan|front|sides|mix]|analyze|clean]"; exit 2 ;;
esac
