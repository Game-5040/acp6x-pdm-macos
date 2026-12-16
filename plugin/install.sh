#!/bin/bash
#
# 安装 / 状态查询 / 回滚 / 卸载 ACPMicPlugin.driver（带自动备份、签名校验与失败回滚）
#
# 用法：
#   bash ./install.sh status        查看已安装与待安装构建状态（无需 sudo）
#   sudo ./install.sh [install]     备份旧版、安装、校验并重启 coreaudiod
#   sudo ./install.sh rollback      回滚到最近一次安装前的备份并重启 coreaudiod
#   sudo ./install.sh uninstall     卸载并重启 coreaudiod
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${SCRIPT_DIR}/build/ACPMicPlugin.driver"
BACKUP_ROOT="${SCRIPT_DIR}/backup"

HAL_DIR="/Library/Audio/Plug-Ins/HAL"
DEST="${HAL_DIR}/ACPMicPlugin.driver"
CMD="${1:-install}"

usage() {
    cat <<EOF
用法：
  bash $0 status       查看已安装与构建产物状态（无需 sudo）
  sudo $0 [install]    备份旧版、安装插件到 ${HAL_DIR}、校验并重启 coreaudiod
  sudo $0 rollback     恢复最近一次备份并重启 coreaudiod
  sudo $0 uninstall    从 ${HAL_DIR} 删除插件并重启 coreaudiod
EOF
}

# 只允许操作这一个固定路径，避免误删系统目录
assert_dest_sane() {
    case "$DEST" in
        "/Library/Audio/Plug-Ins/HAL/ACPMicPlugin.driver") ;;
        *)
            echo "内部错误：目标路径异常（${DEST}），已中止" >&2
            exit 1
            ;;
    esac
}

need_root() {
    if [ "$(id -u)" -ne 0 ]; then
        echo "需要 root 权限。请这样运行："
        echo "    sudo $0 ${CMD}"
        exit 1
    fi
}

restart_coreaudio() {
    echo "==> 重启 coreaudiod 让 HAL 重新扫描插件"
    launchctl kickstart -k system/com.apple.audio.coreaudiod
    sleep 1
}

do_status() {
    echo "=== ACPMicPlugin 状态 ==="
    if [ -f "${SRC}/Contents/MacOS/ACPMicPlugin" ]; then
        echo "待装构建 : 存在 ($(stat -f %z "${SRC}/Contents/MacOS/ACPMicPlugin") B, md5=$(md5 -q "${SRC}/Contents/MacOS/ACPMicPlugin"))"
    else
        echo "待装构建 : 不存在（先运行 bash ${SCRIPT_DIR}/build.sh）"
    fi

    if [ -f "${DEST}/Contents/MacOS/ACPMicPlugin" ]; then
        local sig="有效"
        /usr/bin/codesign --verify --strict "${DEST}" >/dev/null 2>&1 || sig="无效"
        echo "系统已装 : 存在 ($(stat -f %z "${DEST}/Contents/MacOS/ACPMicPlugin") B, md5=$(md5 -q "${DEST}/Contents/MacOS/ACPMicPlugin"), 签名=${sig})"
    else
        echo "系统已装 : 未安装"
    fi

    local last_bk
    last_bk="$(ls -dt "${BACKUP_ROOT}"/*/ACPMicPlugin.driver 2>/dev/null | head -1 || true)"
    echo "最近备份 : ${last_bk:-无}"
}

restore_backup() {
    local bk="$1"
    assert_dest_sane
    rm -rf "${DEST}"
    /usr/bin/ditto "${bk}" "${DEST}"
    chown -R root:wheel "${DEST}"
    chmod -R u+rwX,go+rX "${DEST}"
    xattr -cr "${DEST}" 2>/dev/null || true
    /usr/bin/codesign --force --sign - "${DEST}" >/dev/null 2>&1
    /usr/bin/codesign --verify --strict "${DEST}" >/dev/null 2>&1
}

case "${CMD}" in
    status)
        do_status
        ;;

    install)
        need_root
        if [ ! -d "${SRC}" ] || [ ! -f "${SRC}/Contents/MacOS/ACPMicPlugin" ]; then
            echo "错误：找不到 ${SRC}"
            echo "请先在 ${SCRIPT_DIR} 里运行 ./build.sh"
            exit 1
        fi

        assert_dest_sane
        TS="$(date +%Y%m%d-%H%M%S)"
        BK_PATH=""
        if [ -e "${DEST}" ]; then
            mkdir -p "${BACKUP_ROOT}/${TS}"
            BK_PATH="${BACKUP_ROOT}/${TS}/ACPMicPlugin.driver"
            echo "==> 备份现有插件至 ${BK_PATH}"
            /usr/bin/ditto "${DEST}" "${BK_PATH}"
            rm -rf "${DEST}"
        fi

        echo "==> 复制到 ${DEST}"
        /usr/bin/ditto "${SRC}" "${DEST}"
        chown -R root:wheel "${DEST}"
        chmod -R u+rwX,go+rX "${DEST}"
        xattr -cr "${DEST}" 2>/dev/null || true

        echo "==> 重新 ad-hoc 签名并严格校验"
        if ! /usr/bin/plutil -lint "${DEST}/Contents/Info.plist" >/dev/null || \
           ! /usr/bin/codesign --force --sign - "${DEST}" || \
           ! /usr/bin/codesign --verify --strict --verbose=2 "${DEST}" || \
           [ "$(stat -f %z "${SRC}/Contents/MacOS/ACPMicPlugin")" != "$(stat -f %z "${DEST}/Contents/MacOS/ACPMicPlugin")" ]; then
            echo "错误：安装校验失败，自动回滚！" >&2
            rm -rf "${DEST}"
            if [ -n "${BK_PATH}" ] && [ -d "${BK_PATH}" ]; then
                restore_backup "${BK_PATH}"
                restart_coreaudio
                echo "已自动恢复旧版插件。"
            fi
            exit 1
        fi

        restart_coreaudio
        echo ""
        echo "==> 安装并校验完成（零重启，已生效）"
        echo "  二进制大小 : $(stat -f %z "${DEST}/Contents/MacOS/ACPMicPlugin") B"
        echo "  一键回滚   : sudo $0 rollback"
        echo "  排查日志   : /usr/bin/log show --last 2m --predicate 'eventMessage CONTAINS \"ACPMic\"' --style compact | tail -20"
        ;;

    rollback)
        need_root
        assert_dest_sane
        LAST_BK="$(ls -dt "${BACKUP_ROOT}"/*/ACPMicPlugin.driver 2>/dev/null | head -1 || true)"
        if [ -z "${LAST_BK}" ] || [ ! -d "${LAST_BK}" ]; then
            echo "错误：在 ${BACKUP_ROOT} 下找不到可恢复的备份" >&2
            exit 1
        fi
        echo "==> 恢复备份：${LAST_BK}"
        restore_backup "${LAST_BK}"
        restart_coreaudio
        echo "==> 已回滚并重启 coreaudiod"
        ;;

    uninstall)
        need_root
        assert_dest_sane
        if [ -e "${DEST}" ]; then
            TS="$(date +%Y%m%d-%H%M%S)"
            mkdir -p "${BACKUP_ROOT}/${TS}-uninstall"
            /usr/bin/ditto "${DEST}" "${BACKUP_ROOT}/${TS}-uninstall/ACPMicPlugin.driver"
            echo "==> 已备份并删除 ${DEST}"
            rm -rf "${DEST}"
        else
            echo "==> 未安装，无需删除"
        fi
        restart_coreaudio
        echo "==> 已卸载。"
        ;;

    -h|--help|help)
        usage
        ;;

    *)
        usage
        exit 1
        ;;
esac
