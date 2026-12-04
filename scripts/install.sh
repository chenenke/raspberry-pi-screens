#!/usr/bin/env bash
#
# JD9366 10.1" 800x1280 MIPI-DSI 屏（两块屏通用）—— 树莓派一键安装脚本
#
# 用法：
#   sudo bash scripts/install.sh --screen wlk                 # 泺乐康 WX101CH021I-40Z
#   sudo bash scripts/install.sh --screen osptek              # 鱼鹰 YDP1010BT006-V1
#   sudo bash scripts/install.sh --screen wlk --touch-bus dsi # 触摸走 DSI 排线上的 I2C
#   sudo bash scripts/install.sh --screen wlk --bl-gpio 23     # 背光 EN 接 GPIO23
#   sudo bash scripts/install.sh --screen wlk --no-touch        # 只做显示
#   sudo bash scripts/install.sh --screen wlk --dry-run        # 只打印不执行
#
# 脚本做的事：
#   1. 按当前内核版本编译两个模块（源码自带两套 API 兼容层，不用选目录）
#   2. 装 .ko 到 /lib/modules/$(uname -r)/... 并 depmod
#   3. 写 /etc/modules-load.d/jd9366-panel.conf
#   4. 编译 dtbo 并按本机启动布局装到正确的 overlays 目录
#      （自动识别 A/B：/boot/firmware/current/overlays 优先）
#   5. 用标记块维护 /boot/firmware/config.txt（可重复执行，自动去重）
#
# 安全约定：
#   - 绝不改动 config.txt 标记块以外的内容
#   - 修改前自动备份 config.txt
#   - 发现 /boot/firmware/overlays 是「一个文件」这种异常时会停下报错，不会硬装

set -uo pipefail

SCREEN=""
BOARD="auto"
TOUCH_BUS=""
BL_GPIO="18"
WITH_TOUCH=1
DRY_RUN=0
REBOOT=0

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DRV_DIR="$ROOT/driver"
OVL_DIR_SRC="$ROOT/overlays"
MARK_BEGIN="# >>> jd9366-10.1-panel begin >>>"
MARK_END="# <<< jd9366-10.1-panel end <<<"

log()  { printf '%s\n' "$*"; }
info() { printf '\033[32m[ OK ]\033[0m %s\n' "$*"; }
warn() { printf '\033[33m[WARN]\033[0m %s\n' "$*"; }
die()  { printf '\033[31m[FAIL]\033[0m %s\n' "$*" >&2; exit 1; }

usage() {
	sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'
	exit 0
}

# ---------------- 参数 ----------------
while [ $# -gt 0 ]; do
	case "$1" in
	--screen)     SCREEN="${2:-}"; shift 2 ;;
	--board)      BOARD="${2:-}"; shift 2 ;;
	--touch-bus)  TOUCH_BUS="${2:-}"; shift 2 ;;
	--bl-gpio)    BL_GPIO="${2:-}"; shift 2 ;;
	--no-touch)   WITH_TOUCH=0; shift ;;
	--dry-run)    DRY_RUN=1; shift ;;
	--reboot)     REBOOT=1; shift ;;
	-h|--help)    usage ;;
	*) die "未知参数: $1（用 --help 看用法）" ;;
	esac
done

[ -n "$SCREEN" ] || die "必须指定 --screen wlk|osptek（用 --help 看用法）"
case "$SCREEN" in
wlk|osptek) ;;
*) die "--screen 只能是 wlk 或 osptek" ;;
esac
case "$BOARD" in
auto|pi4|pi5) ;;
*) die "--board 只能是 auto|pi4|pi5" ;;
esac

[ "$(id -u)" -eq 0 ] || die "请用 sudo 运行"

# ---------------- 板型检测 ----------------
detect_board() {
	local c
	c="$(tr -d '\0' < /proc/device-tree/compatible 2>/dev/null)"
	case "$c" in
	*raspberrypi,5-*) echo pi5 ;;
	*raspberrypi,4-*|*raspberrypi,400*|*raspberrypi,4-compute*) echo pi4 ;;
	*) echo unknown ;;
	esac
}

if [ "$BOARD" = "auto" ]; then
	BOARD="$(detect_board)"
	[ "$BOARD" != "unknown" ] || die "无法识别板型（/proc/device-tree/compatible 不认识），请显式指定 --board pi4|pi5"
	info "自动识别板型: $BOARD"
fi

# ---------------- 触摸总线默认值 ----------------
# 泺乐康是 40P FPC，触摸 I2C 一般走 40pin 排针（i2c1）；
# 鱼鹰是 45P FPC，TP-SCL/SDA 与显示同一条排线，一般走 DSI 座上的 I2C。
if [ -z "$TOUCH_BUS" ]; then
	if [ "$SCREEN" = "wlk" ]; then TOUCH_BUS="gpio"; else TOUCH_BUS="dsi"; fi
fi
case "$TOUCH_BUS" in
gpio) TOUCH_LABEL="i2c1" ;;
dsi)  if [ "$BOARD" = "pi4" ]; then TOUCH_LABEL="i2c_csi_dsi"; else TOUCH_LABEL="i2c_csi_dsi1"; fi ;;
*) die "--touch-bus 只能是 gpio 或 dsi" ;;
esac

case "$SCREEN" in
wlk)    OVL_BASE="wlk-wx101ch021i" ;;
osptek) OVL_BASE="osptek-ydp1010bt006" ;;
esac
OVL_NAME="${OVL_BASE}-${BOARD}"
OVL_SRC="${OVL_DIR_SRC}/${OVL_NAME}.dts"

[ -f "$OVL_SRC" ] || die "找不到 overlay 源文件: $OVL_SRC"

KVER="$(uname -r)"
KDIR="/lib/modules/$KVER/build"

log "============================================================"
log " 屏      : $SCREEN ($OVL_BASE)"
log " 板型    : $BOARD"
log " 内核    : $KVER"
log " 触摸    : $([ $WITH_TOUCH -eq 1 ] && echo "$TOUCH_LABEL (0x68)" || echo "不启用")"
log " 背光 EN : GPIO$BL_GPIO"
log " 源码    : $ROOT"
log "============================================================"

if [ $DRY_RUN -eq 1 ]; then
	warn "dry-run：以下步骤只打印不执行"
fi

run() {
	if [ $DRY_RUN -eq 1 ]; then
		log "  + $*"
	else
		eval "$@"
	fi
}

# ---------------- 依赖检查 ----------------
for cmd in make gcc dtc depmod; do
	command -v "$cmd" >/dev/null 2>&1 || die "缺少命令 $cmd，请先：sudo apt install -y build-essential device-tree-compiler kmod"
done
[ -d "$KDIR" ] || die "找不到内核头文件目录 $KDIR，请先：sudo apt install -y linux-headers-$KVER"

# ---------------- 1. 编译模块 ----------------
info "[1/6] 编译内核模块"
if [ $DRY_RUN -eq 0 ]; then
	( cd "$DRV_DIR" && make clean >/dev/null 2>&1; make ) || die "模块编译失败，看上面的报错；常见原因是内核头文件版本和 uname -r 不一致"
	[ -f "$DRV_DIR/panel-jd9366-800x1280.ko" ] || die "没有生成 panel-jd9366-800x1280.ko"
	[ -f "$DRV_DIR/jd9366_touch.ko" ] || die "没有生成 jd9366_touch.ko"
else
	log "  + make -C $DRV_DIR"
fi

# ---------------- 2. 安装模块 ----------------
info "[2/6] 安装 .ko"
PANEL_DST="/lib/modules/$KVER/kernel/drivers/gpu/drm/panel"
TOUCH_DST="/lib/modules/$KVER/kernel/drivers/input/touchscreen"
run "mkdir -p '$PANEL_DST' '$TOUCH_DST'"
run "install -m 644 '$DRV_DIR/panel-jd9366-800x1280.ko' '$PANEL_DST/'"
run "install -m 644 '$DRV_DIR/jd9366_touch.ko' '$TOUCH_DST/'"
run "depmod -a '$KVER'"

# ---------------- 3. 开机加载 ----------------
info "[3/6] 配置开机自动加载"
CONF=/etc/modules-load.d/jd9366-panel.conf
if [ $DRY_RUN -eq 1 ]; then
	log "  + 写 $CONF"
else
	{
		echo "# JD9366 10.1\" 800x1280 MIPI-DSI 面板（install.sh 生成）"
		echo "panel-jd9366-800x1280"
		[ $WITH_TOUCH -eq 1 ] && echo "jd9366_touch"
		# DSI 座 aux I2C：父控制器 + pinctrl mux 驱动，开机即加载
		if [ $WITH_TOUCH -eq 1 ] && [ "$TOUCH_BUS" = "dsi" ]; then
			echo "i2c-bcm2835"
			echo "i2c-mux-pinctrl"
		fi
	} > "$CONF"
	info "已写 $CONF"
fi

# ---------------- 4. 找 overlay 目录（A/B 关键） ----------------
info "[4/6] 定位 overlay 目录"
BOOT=/boot/firmware
[ -d "$BOOT" ] || BOOT=/boot

OVL_DST=""
if [ -d "$BOOT/current/overlays" ]; then
	OVL_DST="$BOOT/current/overlays"          # Ubuntu A/B 启动布局
elif [ -d "$BOOT/overlays" ]; then
	OVL_DST="$BOOT/overlays"
elif [ -f "$BOOT/overlays" ]; then
	die "$BOOT/overlays 是一个普通文件（之前 install -D 误创建过），请先：sudo mv $BOOT/overlays $BOOT/overlays.stray.bak"
else
	OVL_DST="$BOOT/overlays"
	warn "没找到任何 overlays 目录，将创建 $OVL_DST"
	run "mkdir -p '$OVL_DST'"
fi

if [ -d "$BOOT/current" ] && [ "$OVL_DST" != "$BOOT/current/overlays" ]; then
	warn "检测到 A/B 启动布局（$BOOT/current 存在），但主目录也有效；按 $OVL_DST 安装"
fi
info "overlay 目录: $OVL_DST"

# ---------------- 5. 编译并安装 dtbo ----------------
info "[5/6] 编译 overlay: $OVL_NAME"
TMPD="$(mktemp -d)"
TMP_DTS="$TMPD/$OVL_NAME.dts"

if [ $DRY_RUN -eq 0 ]; then
	cp "$OVL_SRC" "$TMP_DTS"
	# 触摸总线不是文件默认值时，替换 fragment@0 的 target。
	# 注意锚定行首空白：文件头部注释里也有 "target = <&...>" 的示例，不能误改注释。
	TGT_RE='^([[:space:]]*)target = <&[a-zA-Z0-9_]+>;'
	DEF_LABEL="$(grep -m1 -oE "$TGT_RE" "$OVL_SRC" | grep -oE '&[a-zA-Z0-9_]+' | tr -d '&')"
	if [ -z "$DEF_LABEL" ]; then
		warn "没在 $OVL_NAME.dts 里找到 target 行，跳过触摸总线替换"
	elif [ "$DEF_LABEL" != "$TOUCH_LABEL" ]; then
		sed -i -E "0,/$TGT_RE/s//\1target = <\&${TOUCH_LABEL}>;/" "$TMP_DTS"
		if grep -qE "^[[:space:]]*target = <&${TOUCH_LABEL}>;" "$TMP_DTS"; then
			info "触摸总线: $DEF_LABEL → $TOUCH_LABEL"
		else
			die "触摸总线替换失败（$DEF_LABEL → $TOUCH_LABEL），请检查 $OVL_SRC 的 fragment@0"
		fi
	fi
	# 背光 GPIO
	if [ "$BL_GPIO" != "18" ]; then
		sed -i -E "s/gpios = <&gpio 18 0>;/gpios = <\&gpio ${BL_GPIO} 0>;/" "$TMP_DTS"
	fi
	# 不要触摸时，去掉 fragment@0
	if [ $WITH_TOUCH -eq 0 ]; then
		sed -i '/---------- 触摸 ----------/,/^	};$/d' "$TMP_DTS" 2>/dev/null || true
		warn "--no-touch：已尝试移除触摸片段，若启动报 overlay 语法错，请改用不含触摸的 dts"
	fi

	dtc -@ -I dts -O dtb -o "$TMPD/$OVL_NAME.dtbo" "$TMP_DTS" || die "dtc 编译失败: $TMP_DTS"
	install -m 644 "$TMPD/$OVL_NAME.dtbo" "$OVL_DST/"
	info "已安装 $OVL_DST/$OVL_NAME.dtbo"
else
	log "  + dtc -@ -o $OVL_DST/$OVL_NAME.dtbo"
fi
rm -rf "$TMPD"

# ---------------- 6. 写 config.txt ----------------
info "[6/6] 更新 config.txt"
CFG="$BOOT/config.txt"
[ -f "$CFG" ] || die "找不到 $CFG"

if [ $DRY_RUN -eq 0 ]; then
	BAK="$CFG.bak-$(date +%Y%m%d-%H%M%S)"
	cp "$CFG" "$BAK"
	info "已备份: $BAK"

	# 删掉旧的标记块（幂等）
	if grep -qF "$MARK_BEGIN" "$CFG"; then
		sed -i "\|^${MARK_BEGIN}$|,\|^${MARK_END}$|d" "$CFG"
		info "已移除旧的标记块"
	fi
	# display_auto_detect / ignore_lcd 由本脚本接管，避免多份冲突
	sed -i -E '/^[[:space:]]*display_auto_detect=/d; /^[[:space:]]*ignore_lcd=/d' "$CFG"

	{
		echo ""
		echo "$MARK_BEGIN"
		echo "# 屏: $OVL_BASE  板: $BOARD  触摸: $([ $WITH_TOUCH -eq 1 ] && echo "$TOUCH_LABEL" || echo off)"
		echo "# 重跑 install.sh 会自动替换本块；手改请只改本块内部"
		# vc4-kms 必须在前；已有就不要再加一份
		if ! grep -qE '^[[:space:]]*dtoverlay=vc4-kms-v3d(,|$)' "$CFG"; then
			echo "dtoverlay=vc4-kms-v3d"
		fi
		echo "display_auto_detect=0"
		echo "ignore_lcd=1"
		if [ "$WITH_TOUCH" -eq 1 ] && [ "$TOUCH_BUS" = "gpio" ]; then
			if ! grep -qE '^[[:space:]]*dtparam=i2c_arm=on' "$CFG"; then
				echo "dtparam=i2c_arm=on"
			fi
		fi
		if [ "$BL_GPIO" = "18" ]; then
			echo "dtoverlay=${OVL_NAME}"
		else
			echo "dtoverlay=${OVL_NAME},bl_gpio=${BL_GPIO}"
		fi
		echo "$MARK_END"
	} >> "$CFG"
	info "已写入标记块"
else
	log "  + 更新 $CFG 中的标记块"
fi

# ---------------- 冲突/环境提示 ----------------
if [ $DRY_RUN -eq 0 ]; then
	OTHER="$(grep -nE '^[[:space:]]*dtoverlay=.*(jd9366|wx101|ydp1010|rpidisp)' "$CFG" | grep -v "$OVL_NAME" || true)"
	if [ -n "$OTHER" ]; then
		warn "config.txt 里还有别的同类 overlay，同一时刻只能启用一个屏（后加载的抢不到 dsi1）："
		printf '%s\n' "$OTHER" | sed 's/^/       /'
		warn "要临时停用它们（只是加注释，随时能恢复）："
		printf '       sudo sed -i -E "/^[[:space:]]*dtoverlay=.*(jd9366|wx101|ydp1010|rpidisp)/ s/^/#/" %s\n' "$CFG"
		warn "注意：如果另一块屏现在还用着，别乱关；两块屏同时接要各走不同的 DSI 口和不同的 I2C 地址。"
	fi
	if [ -e /proc/device-tree/__symbols__ ]; then
		if ! ls /proc/device-tree/__symbols__ | grep -qx "$TOUCH_LABEL"; then
			[ $WITH_TOUCH -eq 1 ] && warn "设备树里没有标签 $TOUCH_LABEL，触摸 overlay 可能在启动时加载失败；运行 scripts/check-dt-labels.sh 看看有哪些标签"
		fi
	fi
fi

log ""
log "============================================================"
info "安装完成"
log ""
log "下一步："
log "  1) 先别急着远程重启！确认本地能看到机器再执行：sudo reboot"
log "     （远程重启后整机失联是有先例的，建议接本地显示器或串口）"
log "  2) 起来后运行自检： sudo bash $ROOT/scripts/verify.sh"
log "  3) 屏幕没亮先看： docs/故障排查.md"
log "============================================================"

if [ $REBOOT -eq 1 ]; then
	warn "按 --reboot 立即重启"
	run "reboot"
fi