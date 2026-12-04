# Raspberry Pi JD9366 10.1″ 800×1280 MIPI-DSI Panel Driver

Linux DRM panel + touchscreen drivers for **10.1″, 800×1280, 2-lane MIPI-DSI panels built on the
Jadard JD9366 / JD9366TC TDDI controller** on Raspberry Pi 4 / 5.

One kernel module covers two different panels. They share timing and almost the whole init
sequence, and differ only in the Page-B gamma table — so the driver selects the right gamma via
the device-tree `compatible` string instead of shipping two forks.

| Panel | Driver IC | Touch | `compatible` | Gamma |
|---|---|---|---|---|
| WX101CH021I-40Z (40-pin FPC) | JD9366TC (TDDI) | same die, I²C `0x68` | `wlk,wx101ch021i-40z` | vendor `20250421` table |
| YDP1010BT006-V1 (45-pin FPC) | JD9366 | same die, I²C `0x68` | `osptek,ydp1010bt006` | osptek table |
| any of the above, legacy overlay | — | — | `jadard,jd9366-800x1280` | osptek table |

Both panels: 800×1280, 2 data lanes, RGB888, 76 MHz pixel clock,
H = 800+40+8+28 = 876, V = 1280+140+8+20 = 1448 (≈59.6 Hz), active area ≈135×216 mm,
10-point capacitive touch on I²C address `0x68` with chip ID `0x9032`.

> 中文说明在下面的「中文」一节，包含完整安装步骤与踩坑记录。

---

## Features

- **One module, two panels.** Gamma table is picked by `compatible`; can also be forced at runtime
  with `gamma_variant=0|1`.
- **Two kernel APIs in one source.** Automatically uses `mipi_dsi_*_multi()` on kernel ≥ 6.11 and
  `mipi_dsi_dcs_write_seq()` + `msleep()` on older kernels (Bookworm 6.1/6.6).
- **No hard-coded backlight.** The panel only consumes the DT `backlight` phandle via
  `drm_panel_of_backlight()`; it never registers a fixed-name DCS backlight, so it cannot collide
  with a `gpio-backlight` node (`-EEXIST` → silent black screen).
- **Touch with two access modes.** `direct` (write 4-byte register address, then read) and
  `backdoor` (send `F2 AA 55 0F F0 68` first, then `F3`+address+len-1). Some TDDI panels hang the
  I²C bus on plain address probing — pick the mode that your panel tolerates. The address write and
  data read go out as one `i2c_transfer` pair with a repeated start; splitting them into separate
  send/recv makes this TDDI return all-zero bytes.
- **Aux I²C brought up for you.** On Pi 4 the DSI-cable touch bus sits behind `i2c0mux`; the overlay
  enables the parent `i2c0if` controller and the mux, and loads `i2c-bcm2835` / `i2c-mux-pinctrl`, so
  the mux child adapter actually appears.
- **Install script that survives real systems.** Detects Pi 4 vs Pi 5, detects Ubuntu's A/B boot
  layout (`/boot/firmware/current/overlays`), maintains a single marked block in `config.txt`,
  backs it up, and is idempotent.
- **Read-only self-check** (`scripts/verify.sh`) that walks module → backlight → DSI connector →
  framebuffer → touch → dmesg, so a failure points at one layer instead of "black screen".

## Install

```bash
git clone https://github.com/chenenke/raspberry-pi-screens.git
cd raspberry-pi-screens

sudo apt install -y build-essential device-tree-compiler kmod i2c-tools
sudo apt install -y linux-headers-$(uname -r)

# pick ONE panel
sudo bash scripts/install.sh --screen wlk        # WX101CH021I-40Z
sudo bash scripts/install.sh --screen osptek     # YDP1010BT006-V1

sudo reboot
sudo bash scripts/verify.sh                      # after reboot
```

Useful flags: `--touch-bus dsi|gpio`, `--bl-gpio N` (backlight enable pin, default GPIO18),
`--no-touch`, `--dry-run`, `--board pi4|pi5` (auto-detected by default).

## Hardware is the hard part

The Pi's DSI connector carries MIPI signals and a little I²C — **it does not power the panel**.
An adapter board must supply:

| Rail | Value |
|---|---|
| AVDD | +5.5 V |
| AVEE | −5.5 V (charge pump / inverting regulator) |
| VDD1.8 | 1.8 V |
| Backlight LEDA+ | 24 V @ 80 mA (typ.) |
| LED PWM / EN | 3.3 V, can come from a Pi GPIO |

Never wire the panel rails to the Pi's 5 V / 3.3 V pins. Measure all rails with a multimeter
before connecting the panel.

### Pinout is not interchangeable between same-pin-count FPC panels

Two 40-pin panels can carry **different DSI pin assignments and even swapped CLK P/N polarity**
(WX101CH021I vs WX101BH020I: all data pairs shifted by one pin, clock pair polarity inverted).
On a wrong adapter board you still get: backlight on, touch working, DCS reads OK — but high-speed
video never locks and the panel stays black. See `docs/脚位定义与排线兼容性.md` for the pin table,
the failure signature and the reasoning chain.

## Kernel / OS tested against

| Target | Kernel | State |
|---|---|---|
| Pi 4 + Ubuntu 24.04/26.04 (A/B boot) | 6.8 / 7.0 | driver + overlay designed for this; A/B path handling implemented |
| Pi 4/5 + Raspberry Pi OS Bookworm | 6.1 / 6.6 | legacy API path compiled-in by version check |
| Pi 5 | 6.6+ | overlay variant provided (`i2c_csi_dsi1`) |

The source is written against the mainline DRM panel/MIPI-DSI API and builds for both the `multi`
and the legacy helper set, but **this repository has not yet been validated on every
panel × board × kernel combination**. If something does not come up, `docs/故障排查.md` orders the
checks by layer, and issues with `dmesg` output are welcome.

## Repository layout

```
driver/       panel-jd9366-800x1280.c   display driver (2 panels, 2 gamma tables, 2 APIs)
              jd9366_touch.c            touch driver (direct / backdoor)
              Makefile
overlays/     wlk-wx101ch021i-pi4.dts   panel + touch + gpio-backlight, Pi 4
              wlk-wx101ch021i-pi5.dts
              osptek-ydp1010bt006-pi4.dts
              osptek-ydp1010bt006-pi5.dts
scripts/      install.sh                build, install .ko + .dtbo, edit config.txt
              verify.sh                 read-only layered self-check
              check-dt-labels.sh        list real DT labels (i2c_csi_dsi vs i2c_csi_dsi1 ...)
docs/         安装指南.md / 两款屏对照.md / 故障排查.md
```

## Credits & license

- The baseline panel and touch drivers come from the open-source sharing by
  **osptek (鱼鹰光电)** — <https://github.com/osptek>. Thanks for publishing them.
- Panel datasheets, init sequences and the `JD9366TC` register conventions belong to their
  respective vendors; this repository only contains driver code derived from those public
  descriptions.
- Not affiliated with or endorsed by Raspberry Pi Ltd., Jadard, or any panel vendor.
- License: **GPL-2.0-only** (see `LICENSE`). Kernel modules link against the Linux kernel, so the
  driver sources stay GPL-2.0-only. Scripts and docs are under the same license for simplicity.

---

# 中文

## 这是什么

树莓派 4 / 5 上驱动 **10.1 寸 800×1280、2 lane MIPI-DSI、JD9366 系列（JD9366 / JD9366TC TDDI）**
屏的内核模块 + overlay + 一键安装脚本。一个模块同时支持两块屏，靠设备树 `compatible` 分流：

- `wlk,wx101ch021i-40z` —— WX101CH021I-40Z（40P FPC，触摸 I²C 走线以实测转接板为准，可走 40pin 排针或 DSI 排线）
- `osptek,ydp1010bt006` —— YDP1010BT006-V1（45P FPC，触摸与显示同排线）
- `jadard,jd9366-800x1280` —— 兼容鱼鹰原厂 overlay，等同于 osptek 参数

两块屏的时序、绝大部分初始化命令完全一致，**唯一实质差异是 Page B 伽马表**，所以没有分成两份
源码：`desc->gamma` 决定写哪一套，也能用模块参数临时覆盖。

## 快速开始

```bash
git clone https://github.com/chenenke/raspberry-pi-screens.git
cd raspberry-pi-screens
sudo apt install -y build-essential device-tree-compiler kmod i2c-tools linux-headers-$(uname -r)

sudo bash scripts/install.sh --screen wlk      # 或 --screen osptek
sudo reboot
sudo bash scripts/verify.sh
```

脚本会自动判断板型（Pi4/Pi5）、自动找 overlay 目录（含 Ubuntu 的 A/B 布局
`/boot/firmware/current/overlays`），并且可以重复执行：`config.txt` 里只维护一段带标记的配置块，
改之前自动备份。

## 必须先解决的事：屏的电不是 Pi 给的

Pi 的 DSI 座只有 MIPI 信号和少量 I²C。转接板必须提供 AVDD +5.5V、AVEE −5.5V、VDD1.8 1.8V、
背光 24V/80mA。**上电前用万用表把这四路量一遍**，再把屏接上去。

## 同为 40P，脚位并不能互换

WX101CH021I 与 WX101BH020I 同为 40P FPC，但 DSI 信号脚位整体错位一位、时钟对 P/N 极性相反。
接在按另一块屏布线的转接板上，会得到"背光亮、触摸通、DCS 读 ID 正常、永远黑屏"的死局——
低速命令能通，高速视频锁不住。完整脚位对照表、故障特征与排查过程见
**`docs/脚位定义与排线兼容性.md`**，换屏前务必先核对。

## 三个设计取舍（都是踩过坑换来的）

1. **驱动不注册自己的背光。** 面板只通过设备树的 `backlight` 属性拿背光设备
   （`drm_panel_of_backlight()`）。如果驱动在 probe 里注册一个固定名字的 DCS 背光，而 overlay
   里已经有同名 `gpio-backlight`，就会 `-EEXIST` → probe 失败 → 面板不注册 → vc4 不绑定 →
   没有 DRM 设备 → 全黑，日志里只有一行 `duplicate filename`。
2. **overlay 目录要按启动布局找。** 用 A/B 启动的系统（`config.txt` 里 `os_prefix=current/`）
   真实目录是 `/boot/firmware/current/overlays/`；写死 `/boot/firmware/overlays` 的厂商脚本
   在某些系统上会把这个路径误创建成**一个文件**，后面所有 `install` 都装不进去。
3. **触摸给两种读法。** 一部分 JD9366 TDDI 在"纯地址访问"下会把 I²C 总线拉死（后面所有设备都
   读不到），必须先用 backdoor 命令 `F2 AA 55 0F F0 68` 潜入再 `F3`+地址+`len-1` 读；另一部分
   直接按地址读就行。用 DT 属性 `jadard,read-mode = "backdoor" | "direct"` 选，不用改代码。

## 出问题看哪

```bash
sudo bash scripts/verify.sh
```

按 **模块 → 背光 → DSI 连接器 → framebuffer → 触摸 → dmesg** 分层打印，哪一层红就从哪一层查。
`docs/故障排查.md` 里有完整的分层对照表：全黑 / 背光亮但白屏 / 花屏 / 触摸无反应 / 改完配置
整机不通。

两个最容易浪费时间的地方先写在这儿：

- `dtoverlay=vc4-kms-dsi-*` 这类 overlay **同一时刻只能启用一个**（`dsi1` 只有一个）。如果机器上
  还留着别的屏的 overlay，新屏会"驱动都在、就是不出图"。
- 换过内核之后模块必须重编，否则 `modprobe` 报 `Unknown symbol`。

## 已验证范围

源码按 mainline DRM panel / MIPI-DSI API 编写，按内核版本自动切 multi / legacy 两套调用；
overlay 提供 Pi4/Pi5 两种变体。但**本仓库还没有在"每块屏 × 每种板 × 每个内核"的组合上全部
实测**。点亮失败请附 `dmesg | grep -iE 'dsi|jadard|panel|vc4'` 和 `verify.sh` 输出开 issue。

## 来源与许可

- 基线驱动来自 **鱼鹰光电（osptek）** 的开源分享：<https://github.com/osptek>。
- 屏的规格书、初始化表、寄存器约定归各原厂所有，本仓库只包含据此整理出的驱动代码。
- 与 Raspberry Pi Ltd.、Jadard 及各屏厂无隶属或背书关系。
- 许可：**GPL-2.0-only**（见 `LICENSE`）。内核模块与内核链接，驱动源码保持 GPL-2.0-only；
  脚本与文档为统一起见同样采用该许可。