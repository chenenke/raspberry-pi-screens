#!/usr/bin/env bash
#
# 在树莓派上列出设备树里的全部 overlay 标签，用来确认 overlay 该把
# target 写成 &i2c1 / &i2c_csi_dsi / &i2c_csi_dsi1 里的哪一个。
#
# 用法： bash scripts/check-dt-labels.sh
#
# 背景：Pi 4 时代 DSI/CAM 排线上的 I2C 只有一个标签 i2c_csi_dsi；
#       Pi 5 拆成了 i2c_csi_dsi0 / i2c_csi_dsi1。写错了 overlay 不会生效，
#       启动日志里会出现 "Failed to apply overlay ... symbol not found"。

set -uo pipefail

SYM=/proc/device-tree/__symbols__
if [ ! -e "$SYM" ]; then
	echo "找不到 $SYM —— 这台机器的 dtb 没带符号表，overlay 无法按标签定位。"
	echo "请用 target-path 方式改写 overlay，或换用官方内核。"
	exit 1
fi

echo "== 板型 =="
tr -d '\0' < /proc/device-tree/model 2>/dev/null; echo

echo
echo "== I2C 相关标签 =="
strings "$SYM" | grep -i '^i2c' | sort | sed 's/^/  /'

echo
echo "== DSI 相关标签 =="
strings "$SYM" | grep -iE '^dsi' | sort | sed 's/^/  /'

echo
echo "== GPIO 控制器标签 =="
strings "$SYM" | grep -iE '^gpio' | sort | sed 's/^/  /'

echo
echo "== 建议 =="
if strings "$SYM" | grep -qx 'i2c_csi_dsi1'; then
	echo "  这台是 Pi 5：DSI1 排线上的 I2C 用 &i2c_csi_dsi1，40pin 排针用 &i2c1"
elif strings "$SYM" | grep -qx 'i2c_csi_dsi'; then
	echo "  这台是 Pi 4：DSI1 排线上的 I2C 用 &i2c_csi_dsi，40pin 排针用 &i2c1"
else
	echo "  没找到 i2c_csi_dsi* 标签：触摸请走 40pin 排针的 &i2c1"
fi