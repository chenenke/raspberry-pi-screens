#!/usr/bin/env bash
#
# JD9366 10.1" 屏安装自检
#   用法： sudo bash scripts/verify.sh
#
# 只读检查，不改任何配置；把输出整段贴出来就能定位问题在哪一层：
#   模块加载 → 背光 → DSI 链路 → DRM 连接器 → framebuffer → 触摸设备

set -uo pipefail

PASS=0
FAIL=0
WARNC=0

ok()   { printf '\033[32m[ OK ]\033[0m %s\n' "$*"; PASS=$((PASS+1)); }
bad()  { printf '\033[31m[FAIL]\033[0m %s\n' "$*"; FAIL=$((FAIL+1)); }
warn() { printf '\033[33m[WARN]\033[0m %s\n' "$*"; WARNC=$((WARNC+1)); }
sec()  { printf '\n\033[36m== %s ==\033[0m\n' "$*"; }

KVER="$(uname -r)"

sec "系统"
echo "内核      : $KVER"
echo "板型      : $(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
echo "发行版    : $(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME")"
echo "头文件    : $([ -d /lib/modules/$KVER/build ] && echo 有 || echo 缺失)"

sec "1. 内核模块"
for m in panel_jd9366_800x1280 jd9366_touch; do
	if lsmod | awk '{print $1}' | grep -qx "$m"; then
		ok "已加载 $m"
	else
		if modinfo "$m" >/dev/null 2>&1; then
			bad "$m 已安装但没加载（modprobe $m 看报错）"
		else
			bad "$m 根本没装上（先跑 install.sh）"
		fi
	fi
done

sec "2. 背光"
if [ -d /sys/class/backlight ] && [ -n "$(ls -A /sys/class/backlight 2>/dev/null)" ]; then
	for b in /sys/class/backlight/*; do
		ok "backlight $(basename "$b") brightness=$(cat "$b/brightness" 2>/dev/null)/$(cat "$b/max_brightness" 2>/dev/null)"
	done
else
	warn "没有 /sys/class/backlight 设备：overlay 里的 gpio-backlight 没生效，或 EN 脚不是 overlay 里那个 GPIO"
fi

sec "3. DSI 链路 / DRM"
found_dsi=0
for c in /sys/class/drm/card*-DSI-*; do
	[ -e "$c" ] || continue
	found_dsi=1
	st="$(cat "$c/status" 2>/dev/null)"
	en="$(cat "$c/enabled" 2>/dev/null)"
	modes="$(tr '\n' ' ' < "$c/modes" 2>/dev/null)"
	echo "  $(basename "$c"): status=$st enabled=$en modes=${modes:-无}"
	if [ "$st" = "connected" ]; then
		ok "DSI 连接器 connected"
	else
		bad "DSI 连接器状态 $st（不是 connected，说明面板驱动没绑定成功）"
	fi
done
[ $found_dsi -eq 1 ] || bad "系统里没有 card*-DSI-* 连接器：vc4 没绑定，或 display_auto_detect 没关"

if [ -e /dev/fb0 ]; then
	ok "framebuffer: $(cat /sys/class/graphics/fb0/virtual_size 2>/dev/null) / $(cat /sys/class/graphics/fb0/name 2>/dev/null)"
else
	bad "没有 /dev/fb0"
fi

sec "4. 触摸"
if grep -qi "jd9366" /proc/bus/input/devices 2>/dev/null; then
	ok "输入设备已注册："
	grep -i -A4 "jd9366" /proc/bus/input/devices | sed 's/^/    /'
else
	warn "没有 jd9366 触摸输入设备（只接显示时属正常）"
fi

# 触摸 I2C 探测
BUSES=""
for d in /dev/i2c-*; do
	[ -e "$d" ] || continue
	BUSES="$BUSES ${d#/dev/i2c-}"
done
if command -v i2cdetect >/dev/null 2>&1; then
	for b in $BUSES; do
		if i2cdetect -y "$b" 2>/dev/null | grep -q "68:"; then
			ok "i2c-$b 上看到 0x68"
		fi
	done
else
	warn "没装 i2c-tools，跳过 I2C 探测（sudo apt install i2c-tools）"
fi

sec "5. config.txt 生效项"
for f in /boot/firmware/config.txt /boot/config.txt; do
	[ -f "$f" ] || continue
	echo "  --- $f ---"
	grep -nE 'jd9366|wx101|ydp1010|vc4-kms|display_auto_detect|ignore_lcd|i2c_arm' "$f" 2>/dev/null | sed 's/^/    /'
done

sec "6. 内核日志里的相关报错"
dmesg 2>/dev/null | grep -iE 'jadard|jd9366|vc4|dsi' | grep -iE 'error|fail|EEXIST|timeout|cannot' | tail -n 20 | sed 's/^/    /' || true
if dmesg 2>/dev/null | grep -q "duplicate filename.*backlight"; then
	bad "出现 backlight 重名（-EEXIST）：overlay 的背光节点名和驱动抢了同一个名字"
fi

sec "结论"
echo "通过 $PASS 项 / 失败 $FAIL 项 / 提醒 $WARNC 项"
if [ $FAIL -eq 0 ]; then
	printf '\033[32m链路看起来是通的。\033[0m若屏还是不亮，重点查硬件：24V 背光升压、LED PWM 拉高、2 lane 接线。\n'
else
	printf '\033[31m有 %d 项失败。\033[0m先看 docs/故障排查.md 按顺序排。\n' "$FAIL"
fi
echo
echo "更细的显示信息可以跑： modetest -M vc4 -c   （没装就 sudo apt install libdrm-tests）"