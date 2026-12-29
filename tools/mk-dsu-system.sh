#!/usr/bin/env bash
# mk-dsu-system.sh — 把鸿蒙 rootfs 打成 DSU 能吃的 /system ext4 镜像
#
# 关键点：
#   1. DSU 把镜像挂到 /system，所以镜像根 = 鸿蒙 rootfs 里 system/ 的内容（扁平化）
#   2. 鸿蒙自带的 SELinux 是 system.cil 那套，Android init 认的是 plat_sepolicy.cil，
#      必须另外塞一份 Android 兼容策略（默认从 iGSI 镜像取，它在本机验证过能引导）
#   3. 所有文件属主统一 0:0
#
# 用法:
#   mk-dsu-system.sh <rootfs 目录> <iGSI 原始镜像> <输出 system.img> [容量如 900M]
set -euo pipefail

SRC=${1:?rootfs 目录}
IGSI=${2:?iGSI 镜像（提供 Android 兼容的 selinux 策略）}
OUT=${3:?输出 system.img}
SIZE=${4:-}

need() { command -v "$1" >/dev/null || { echo "缺少 $1" >&2; exit 1; }; }
need mke2fs; need debugfs; need du; need cp

STAGE=$(mktemp -d /tmp/dsu-stage.XXXXXX)
TMPP=$(mktemp -d /tmp/dsu-selinux.XXXXXX)
cleanup() { sudo -n rm -rf "$STAGE" "$TMPP" 2>/dev/null || { chmod -R u+w "$STAGE" "$TMPP" 2>/dev/null; rm -rf "$STAGE" "$TMPP" 2>/dev/null; } || true; }
trap cleanup EXIT

echo "== 1/4 扁平化 $SRC/system"
mkdir -p "$STAGE"
cp -a "$SRC/system/." "$STAGE/"

echo "== 2/4 取 Android 兼容策略 (iGSI)"
debugfs -R "rdump /system/etc/selinux $TMPP" "$IGSI" >/dev/null 2>&1 || {
  echo "rdump 失败" >&2; exit 1; }
mkdir -p "$STAGE/etc/selinux"
# iGSI 的 Android 策略（Android init 只认 plat_sepolicy.cil 这套）
cp -a "$TMPP/selinux/plat_sepolicy.cil" "$TMPP/selinux/plat_file_contexts" \
      "$TMPP/selinux/plat_property_contexts" "$TMPP/selinux/plat_seapp_contexts" \
      "$TMPP/selinux/plat_hwservice_contexts" "$TMPP/selinux/mapping" \
      "$STAGE/etc/selinux/" 2>/dev/null || true
# 鸿蒙自己的策略保留并列（system.cil 等），互不覆盖
echo "   策略文件: $(ls "$STAGE/etc/selinux" | wc -l) 个"

USED=$(du -sb "$STAGE" | cut -f1)

echo "== 2.5/4 属主统一 0:0（DSU/Android 要求系统文件 root 所有）"
SUDO=""; if sudo -n true 2>/dev/null; then SUDO=sudo; fi
if [ -n "$SUDO" ]; then $SUDO chown -R 0:0 "$STAGE"; else echo "   警告: 无免密 root，属主仍是当前用户" >&2; fi


if [ -z "$SIZE" ]; then
  # 内容 + 25% + 64M 余量，向上取整到 MiB
  NEED=$(( USED + USED / 4 + 64 * 1024 * 1024 ))
  SIZE="$(( (NEED / 1048576 + 1) ))M"
fi
HUMAN=$(numfmt --to=iec "$USED" 2>/dev/null || echo "${USED}B")
echo "== 3/4 打 ext4  内容 $HUMAN / 镜像 $SIZE"

mkdir -p "$(dirname "$OUT")"
rm -f "$OUT"
$SUDO mke2fs -q -t ext4 -b 4096 -L ohos_system -d "$STAGE" "$OUT" "$SIZE"

echo "== 4/4 校验"
e2fsck -fn "$OUT" >/dev/null 2>&1 && echo "   e2fsck: clean" || echo "   e2fsck: 有问题"
for p in /bin/init /etc/init.cfg /etc/selinux/plat_sepolicy.cil /lib64/libc.so; do
  printf '   %-34s ' "$p"
  debugfs -R "stat $p" "$OUT" 2>/dev/null | awk '/User:/{split($0,a,"Size: "); print a[2]" B  "  $2":"$4}' | head -1 || echo MISSING
done
ls -lh "$OUT" | awk '{print "   产物: "$9"  "$5}'
