// SPDX-License-Identifier: GPL-2.0+
/*
 * DRM panel driver for Jadard JD9366 / JD9366TC 10.1" 800x1280 2-Lane MIPI-DSI
 *
 * 一个模块，两支屏（靠 compatible 区分）：
 *   - "wlk,wx101ch021i-40z"       泺乐康 WX101CH021I-40Z（TDDI）
 *   - "osptek,ydp1010bt006"       鱼鹰光电 YDP1010BT006-V1
 *   - "jadard,jd9366-800x1280"    兼容鱼鹰原厂 overlay（= osptek 参数）
 *
 * 两款屏硬件同族（JD9366 系列、800x1280、2 lane、时序完全相同），实质差异只有
 * Page B 伽马表：泺乐康《初始化代码 20250421》用的是另一套伽马值。因此伽马段分成
 * 两支，由 desc->gamma 选择，也可用模块参数临时覆盖：
 *     modprobe panel-jd9366-800x1280 gamma_variant=0|1
 *       0 = 鱼鹰表   1 = 泺乐康表   -1 = 跟随 compatible（默认）
 *
 * 内核兼容：本文件同时支持
 *   - 内核 >= 6.11：mipi_dsi_*_multi() 新 API（Pi 5 / Ubuntu 24.04+ / 26.04）
 *   - 内核 <  6.11：mipi_dsi_dcs_write_seq() + msleep() 老 API（Pi OS Bookworm）
 * 编译时按 LINUX_VERSION_CODE 自动选择，不需要两份源码。
 *
 * 基线来自鱼鹰光电开源分享（Github.com/osptek），已做三处安全改造：
 *   1. 不注册固定名字的 DCS 背光：背光只走 drm_panel_of_backlight()，
 *      避免与 overlay 的 gpio-backlight 抢 /sys/class/backlight/<name> 导致
 *      probe 返回 -EEXIST、面板不注册、DSI 不出图（社区驱动里出现过）。
 *   2. 伽马表按屏区分。
 *   3. 保留 0x5D=0x0D / 0x5F=0x01（2 lane）。泺乐康原厂 initcode 里这两条被
 *      注释掉了，但 Pi 的 DSI 就是 2 lane，必须保留。
 */

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_print.h>

#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/version.h>

#define GAMMA_OSPTEK	0	/* 鱼鹰 YDP1010BT006 */
#define GAMMA_WLK	1	/* 泺乐康 WX101CH021I-40Z */

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
#define JD9366_MULTI_API	1
#else
#define JD9366_MULTI_API	0
#endif

struct jadard;

struct jadard_panel_desc {
	const struct drm_display_mode mode;
	unsigned int lanes;
	enum mipi_dsi_pixel_format format;
	int (*init)(struct jadard *jadard);
	unsigned long flags;
	unsigned int gamma;
	const char *name;
};

struct jadard {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	const struct jadard_panel_desc *desc;
	enum drm_panel_orientation orientation;
	struct gpio_desc *reset;
	struct drm_display_mode mode;
};

static inline struct jadard *panel_to_jadard(struct drm_panel *panel)
{
	return container_of(panel, struct jadard, panel);
}

static int gamma_variant = -1;
module_param(gamma_variant, int, 0644);
MODULE_PARM_DESC(gamma_variant,
		 "Gamma table: -1=auto(follow compatible), 0=osptek, 1=luolekang");

/*
 * DSI 视频包格式（面板不亮时优先试这个）：
 *   0 = burst（ESP-IDF / 部分屏用）
 *   1 = non-burst, sync pulse（多数 JD936x 默认）
 *   2 = non-burst, sync event
 */
static int video_mode = 1;
module_param(video_mode, int, 0644);
MODULE_PARM_DESC(video_mode, "DSI video mode: 0=burst, 1=sync-pulse, 2=sync-event");

/* 时序常量：H = 800+40+8+28 = 876，V = 1280+140+8+20 = 1448 */
#define JD9366_HTOTAL	(800 + 40 + 8 + 28)
#define JD9366_VTOTAL	(1280 + 140 + 8 + 20)

static int refresh_hz = 60;
module_param(refresh_hz, int, 0644);
MODULE_PARM_DESC(refresh_hz, "Panel refresh rate in Hz (default 60; lower relaxes DSI lane rate)");

/*
 * 像素格式：面板 COLMOD 若不匹配，画面会全黑或错乱。
 *   0 = RGB888 (24bit, 默认)   1 = RGB666 (18bit)   2 = RGB565 (16bit)
 */
static int pixel_format = 0;
module_param(pixel_format, int, 0644);
MODULE_PARM_DESC(pixel_format, "DSI pixel format: 0=RGB888, 1=RGB666, 2=RGB565");

#if JD9366_MULTI_API
#define SEQ(ctx, ...)		mipi_dsi_dcs_write_seq_multi(ctx, __VA_ARGS__)
#define MSLEEP(ctx, ms)		mipi_dsi_msleep(ctx, ms)
#else
#define SEQ(ctx, ...)		mipi_dsi_dcs_write_seq(ctx, __VA_ARGS__)
#define MSLEEP(ctx, ms)		msleep(ms)
#endif

static int jd9366_800x1280_init(struct jadard *jadard)
{
#if JD9366_MULTI_API
	struct mipi_dsi_multi_context _mc = { .dsi = jadard->dsi };
	struct mipi_dsi_multi_context *ctx = &_mc;
#else
	struct mipi_dsi_device *ctx = jadard->dsi;
#endif
	int gamma = (gamma_variant < 0) ? (int)jadard->desc->gamma : gamma_variant;

	/* Page 1 */
	SEQ(ctx, 0x30, 0x01);
	SEQ(ctx, 0x78, 0x49, 0x61, 0x02, 0x00);

	/* Page 2 */
	SEQ(ctx, 0x30, 0x02);
	SEQ(ctx, 0x31, 0x12);
	SEQ(ctx, 0x32, 0x08);
	SEQ(ctx, 0x33, 0x3f);
	SEQ(ctx, 0x3c, 0x04);
	SEQ(ctx, 0x3d, 0x78);
	SEQ(ctx, 0x3e, 0x43);
	SEQ(ctx, 0x3f, 0x30);
	SEQ(ctx, 0x42, 0xa2);
	SEQ(ctx, 0x43, 0xf0);
	SEQ(ctx, 0x44, 0x01);
	SEQ(ctx, 0x46, 0x17);
	SEQ(ctx, 0x49, 0xc0);
	SEQ(ctx, 0x6d, 0x30);
	SEQ(ctx, 0x6e, 0x21);
	SEQ(ctx, 0x41,
	    0x5b, 0x5b, 0x03, 0x03, 0x5b, 0x5b, 0x02, 0x02,
	    0x03, 0x03, 0x03, 0x03);
	SEQ(ctx, 0x5a,
	    0x00, 0x00, 0x34, 0x34, 0x31, 0x31, 0x23, 0x23, 0x24, 0x24, 0x23);
	SEQ(ctx, 0x5b,
	    0x23, 0x0b, 0x0b, 0x09, 0x09, 0x0f, 0x0f, 0x0d, 0x0d, 0x06, 0x06);
	SEQ(ctx, 0x5c,
	    0x00, 0x00, 0x34, 0x34, 0x31, 0x31, 0x23, 0x23, 0x24, 0x24, 0x23);
	SEQ(ctx, 0x5d,
	    0x23, 0x0a, 0x0a, 0x08, 0x08, 0x0e, 0x0e, 0x0c, 0x0c, 0x05, 0x05);
	SEQ(ctx, 0x5e,
	    0x00, 0x00, 0x31, 0x31, 0x34, 0x34, 0x23, 0x23, 0x24, 0x24, 0x23);
	SEQ(ctx, 0x5f,
	    0x23, 0x0c, 0x0c, 0x0e, 0x0e, 0x08, 0x08, 0x0a, 0x0a, 0x05, 0x05);
	SEQ(ctx, 0x60,
	    0x00, 0x00, 0x31, 0x31, 0x34, 0x34, 0x23, 0x23, 0x24, 0x24, 0x23);
	SEQ(ctx, 0x61,
	    0x23, 0x0d, 0x0d, 0x0f, 0x0f, 0x09, 0x09, 0x0b, 0x0b, 0x06, 0x06);
	SEQ(ctx, 0x64, 0xff, 0xff, 0x3f);
	SEQ(ctx, 0x65, 0xff, 0xff, 0x3f);
	SEQ(ctx, 0x6f, 0x03, 0x00, 0x00);
	SEQ(ctx, 0x70, 0x03, 0x00, 0x00);
	SEQ(ctx, 0x71, 0x00, 0x00, 0x80);
	SEQ(ctx, 0x72, 0x00, 0x00, 0x00);
	SEQ(ctx, 0x4c, 0x22, 0x22);
	SEQ(ctx, 0x73, 0x2a);
	SEQ(ctx, 0x4e, 0x00, 0x00);
	SEQ(ctx, 0x50, 0x00, 0x00);
	SEQ(ctx, 0x55, 0xff, 0xff);
	SEQ(ctx, 0x56, 0xff, 0xff);
	SEQ(ctx, 0x57, 0x00, 0x00);
	SEQ(ctx, 0x58, 0xff, 0xff);
	SEQ(ctx, 0x66, 0xff, 0xff);
	SEQ(ctx, 0x67, 0xff, 0xff);
	SEQ(ctx, 0x4a, 0x3f);

	/* Page 8 */
	SEQ(ctx, 0x30, 0x08);
	SEQ(ctx, 0x31, 0x65);
	SEQ(ctx, 0x33, 0x05);
	SEQ(ctx, 0x40, 0x50);
	SEQ(ctx, 0x41, 0x80);
	SEQ(ctx, 0x42, 0x1a);
	SEQ(ctx, 0x47, 0x0a);
	SEQ(ctx, 0x48, 0x0d);
	SEQ(ctx, 0x50, 0x17);
	SEQ(ctx, 0x5a, 0x20);
	SEQ(ctx, 0x5b, 0x00);
	SEQ(ctx, 0x5c, 0x53);
	/* MIPI 2-Lane：两块屏都保留 */
	SEQ(ctx, 0x5D, 0x0D);
	SEQ(ctx, 0x5F, 0x01);
	SEQ(ctx, 0x62, 0x04);
	SEQ(ctx, 0x65, 0x5f);
	SEQ(ctx, 0x73, 0x01);

	/* Page A */
	SEQ(ctx, 0x30, 0x0a);
	SEQ(ctx, 0x32, 0xff);
	SEQ(ctx, 0x33, 0x28);
	SEQ(ctx, 0x3f, 0x53);
	SEQ(ctx, 0x40, 0x15);
	SEQ(ctx, 0x47, 0x20);
	SEQ(ctx, 0x48, 0x80);
	SEQ(ctx, 0x49, 0x03);

	/* Page B —— 伽马段，两款屏在此分叉 */
	SEQ(ctx, 0x30, 0x0b);
	SEQ(ctx, 0x3c, 0x00, 0xbf);
	SEQ(ctx, 0x43, 0xb1);
	SEQ(ctx, 0x44, 0x31);

	if (gamma == GAMMA_WLK) {
		/* 泺乐康 WX101CH021I-40Z，源：初始化代码 20250421 */
		SEQ(ctx, 0x33, 0x00, 0x35);
		SEQ(ctx, 0x3e, 0x00, 0x14, 0x21, 0x29, 0x31);
		SEQ(ctx, 0x3f,
		    0x5a, 0x72, 0x76, 0x7a, 0x74, 0x88, 0x8a, 0x8b,
		    0x96, 0x91, 0x97, 0x97, 0xa5, 0xa8);
		SEQ(ctx, 0x40,
		    0x52, 0x52, 0x53, 0x7f, 0x00, 0x14, 0x21, 0x29, 0x31);
		SEQ(ctx, 0x41,
		    0x5a, 0x72, 0x76, 0x7a, 0x74, 0x88, 0x8a, 0x8b,
		    0x96, 0x91, 0x97, 0x97, 0xa5, 0xa8);
	} else {
		/* 鱼鹰 YDP1010BT006-V1，源：原厂 panel 驱动 */
		SEQ(ctx, 0x33, 0x00, 0x3d);
		SEQ(ctx, 0x3e, 0x00, 0x10, 0x1e, 0x27, 0x2f);
		SEQ(ctx, 0x3f,
		    0x54, 0x6f, 0x73, 0x7c, 0x77, 0x91, 0x90, 0x99,
		    0xa8, 0xa5, 0xae, 0xb5, 0xc5, 0xb8);
		SEQ(ctx, 0x40,
		    0x52, 0x52, 0x53, 0x7f, 0x00, 0x10, 0x1e, 0x27, 0x2f);
		SEQ(ctx, 0x41,
		    0x54, 0x6f, 0x73, 0x7c, 0x77, 0x91, 0x98, 0x99,
		    0xa8, 0xa5, 0xae, 0xb5, 0xc5, 0xb8);
	}

	SEQ(ctx, 0x42, 0x52, 0x52, 0x53, 0x7f);
	SEQ(ctx, 0x45, 0x70);
	SEQ(ctx, 0x46, 0x3b);
	SEQ(ctx, 0x48, 0x7c);
	SEQ(ctx, 0x49, 0x1e);
	SEQ(ctx, 0x4a, 0x3a);

	/* Page C */
	SEQ(ctx, 0x30, 0x0c);
	SEQ(ctx, 0x32, 0x62);
	SEQ(ctx, 0x71, 0x77);

	/* Page D */
	SEQ(ctx, 0x30, 0x0d);
	SEQ(ctx, 0x4c, 0x74);

	/* Back to Page 0 */
	SEQ(ctx, 0x30, 0x00);

	/* TE on */
	SEQ(ctx, 0x35, 0x00);

	/* Sleep out */
#if JD9366_MULTI_API
	mipi_dsi_dcs_exit_sleep_mode_multi(ctx);
#else
	mipi_dsi_dcs_exit_sleep_mode(jadard->dsi);
#endif
	MSLEEP(ctx, 120);

	/* Display on */
#if JD9366_MULTI_API
	mipi_dsi_dcs_set_display_on_multi(ctx);
#else
	mipi_dsi_dcs_set_display_on(jadard->dsi);
#endif
	MSLEEP(ctx, 20);

#if JD9366_MULTI_API
	return ctx->accum_err;
#else
	return 0;
#endif
}

static int jadard_prepare(struct drm_panel *panel)
{
	struct jadard *jadard = panel_to_jadard(panel);
	int ret;

	if (jadard->reset) {
		gpiod_set_value_cansleep(jadard->reset, 0);
		msleep(10);
		gpiod_set_value_cansleep(jadard->reset, 1);
		msleep(20);
		gpiod_set_value_cansleep(jadard->reset, 0);
		msleep(120);
	}

	/*
	 * 诊断：读 DCS 0x04（显示 ID）。能读到合理值说明 DSI 数据线物理连通；
	 * 读失败/全 0 说明面板在 DSI 线上没有应答（排线、供电、lane 接线问题）。
	 */
	{
		u8 id[3] = {};
		int r = mipi_dsi_dcs_read(jadard->dsi, 0x04, id, sizeof(id));

		dev_info(jadard->panel.dev,
			 "diag: DCS read 0x04 ret=%d id=%*ph\n", r, (int)sizeof(id), id);
	}

	/*
	 * 无 reset-gpios 时走软件复位（对齐 ESP-IDF 参考）：
	 * SWRESET(0x01) -> 120ms，再发厂商初始化序列。
	 */
	if (!jadard->reset) {
#if JD9366_MULTI_API
		struct mipi_dsi_multi_context ctx = { .dsi = jadard->dsi };

		mipi_dsi_dcs_soft_reset_multi(&ctx);
		mipi_dsi_msleep(&ctx, 120);
#else
		mipi_dsi_dcs_soft_reset(jadard->dsi);
		msleep(120);
#endif
	}

	ret = jadard->desc->init(jadard);
	dev_info(jadard->panel.dev, "diag: init sequence ret=%d\n", ret);
	if (ret)
		return ret;

	return 0;
}

static int jadard_enable(struct drm_panel *panel)
{
#if JD9366_MULTI_API
	struct mipi_dsi_multi_context ctx = { .dsi = to_mipi_dsi_device(panel->dev) };

	mipi_dsi_dcs_set_display_on_multi(&ctx);
	return ctx.accum_err;
#else
	return mipi_dsi_dcs_set_display_on(to_mipi_dsi_device(panel->dev));
#endif
}

static int jadard_disable(struct drm_panel *panel)
{
#if JD9366_MULTI_API
	struct mipi_dsi_multi_context ctx = { .dsi = to_mipi_dsi_device(panel->dev) };

	mipi_dsi_dcs_set_display_off_multi(&ctx);
	return ctx.accum_err;
#else
	return mipi_dsi_dcs_set_display_off(to_mipi_dsi_device(panel->dev));
#endif
}

static int jadard_unprepare(struct drm_panel *panel)
{
	struct jadard *jadard = panel_to_jadard(panel);

#if JD9366_MULTI_API
	struct mipi_dsi_multi_context ctx = { .dsi = jadard->dsi };

	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	msleep(120);
	if (jadard->reset)
		gpiod_set_value_cansleep(jadard->reset, 1);

	return ctx.accum_err;
#else
	int ret = mipi_dsi_dcs_enter_sleep_mode(jadard->dsi);

	msleep(120);
	if (jadard->reset)
		gpiod_set_value_cansleep(jadard->reset, 1);

	return ret;
#endif
}

static int jadard_get_modes(struct drm_panel *panel,
			    struct drm_connector *connector)
{
	struct jadard *jadard = panel_to_jadard(panel);
	struct drm_display_mode *mode;

	jadard->mode = jadard->desc->mode;
	if (refresh_hz > 0 && refresh_hz != 60) {
		jadard->mode.clock = JD9366_HTOTAL * JD9366_VTOTAL * refresh_hz / 1000;
		pr_info("jd9366: refresh override %d Hz, clock %d kHz\n",
			refresh_hz, jadard->mode.clock);
	}

	mode = drm_mode_duplicate(connector->dev, &jadard->mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;

	return 1;
}

static enum drm_panel_orientation jadard_get_orientation(struct drm_panel *panel)
{
	return panel_to_jadard(panel)->orientation;
}

static const struct drm_panel_funcs jadard_funcs = {
	.prepare = jadard_prepare,
	.enable = jadard_enable,
	.disable = jadard_disable,
	.unprepare = jadard_unprepare,
	.get_modes = jadard_get_modes,
	.get_orientation = jadard_get_orientation,
};

/*
 * 时序（两块屏一致）：
 *   H = 800 + HFP40 + HS8 + HBP28 = 876
 *   V = 1280 + VFP140 + VS8 + VBP20 = 1448
 * 76MHz → 约 59.6Hz（P4 侧曾用 78MHz，属可接受微差）。
 * refresh_hz 模块参数已在上方定义，可下调以放宽 DSI lane 速率。
 */

#define JD9366_MODE_DEF \
	.clock = 76000, \
	.hdisplay = 800, \
	.hsync_start = 800 + 40, \
	.hsync_end = 800 + 40 + 8, \
	.htotal = 800 + 40 + 8 + 28, \
	.vdisplay = 1280, \
	.vsync_start = 1280 + 140, \
	.vsync_end = 1280 + 140 + 8, \
	.vtotal = 1280 + 140 + 8 + 20, \
	.width_mm = 135, \
	.height_mm = 216, \
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED

static const struct jadard_panel_desc jd9366_osptek_desc = {
	.name = "YDP1010BT006-V1(osptek)",
	.mode = { JD9366_MODE_DEF },
	.lanes = 2,
	.format = MIPI_DSI_FMT_RGB888,
	.flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_LPM,
	.init = jd9366_800x1280_init,
	.gamma = GAMMA_OSPTEK,
};

static const struct jadard_panel_desc jd9366_wlk_desc = {
	.name = "WX101CH021I-40Z(luolekang)",
	.mode = { JD9366_MODE_DEF },
	.lanes = 2,
	.format = MIPI_DSI_FMT_RGB888,
	.flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_LPM,
	.init = jd9366_800x1280_init,
	.gamma = GAMMA_WLK,
};

static int jadard_dsi_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct jadard_panel_desc *desc;
	struct jadard *jadard;
	int ret;

	desc = of_device_get_match_data(dev);
	if (!desc)
		return dev_err_probe(dev, -ENODEV, "no panel description matched\n");

	jadard = devm_kzalloc(dev, sizeof(*jadard), GFP_KERNEL);
	if (!jadard)
		return -ENOMEM;

	dsi->mode_flags = desc->flags &
		~(MIPI_DSI_MODE_VIDEO_BURST | MIPI_DSI_MODE_VIDEO_SYNC_PULSE);
	if (video_mode == 0)
		dsi->mode_flags |= MIPI_DSI_MODE_VIDEO_BURST;
	else if (video_mode == 1)
		dsi->mode_flags |= MIPI_DSI_MODE_VIDEO_SYNC_PULSE;
	dsi->format = desc->format;
	if (pixel_format == 1)
		dsi->format = MIPI_DSI_FMT_RGB666;
	else if (pixel_format == 2)
		dsi->format = MIPI_DSI_FMT_RGB565;
	dsi->lanes = desc->lanes;

	jadard->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(jadard->reset))
		return dev_err_probe(dev, PTR_ERR(jadard->reset),
				     "failed to get reset gpio\n");

	ret = of_drm_get_panel_orientation(dev->of_node, &jadard->orientation);
	if (ret < 0)
		jadard->orientation = DRM_MODE_PANEL_ORIENTATION_NORMAL;

	drm_panel_init(&jadard->panel, dev, &jadard_funcs, DRM_MODE_CONNECTOR_DSI);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 5, 0)
	jadard->panel.prepare_prev_first = true;
#endif

	/* 背光只从 DT 的 backlight 属性取，绝不自己注册固定名 backlight */
	ret = drm_panel_of_backlight(&jadard->panel);
	if (ret)
		return ret;

	jadard->dsi = dsi;
	jadard->desc = desc;
	mipi_dsi_set_drvdata(dsi, jadard);

	drm_panel_add(&jadard->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		drm_panel_remove(&jadard->panel);
		return ret;
	}

	dev_info(dev, "panel %s attached: 800x1280, %u lanes, gamma=%s, video_mode=%d, api=%s\n",
		 desc->name, desc->lanes,
		 (gamma_variant < 0 ? (desc->gamma == GAMMA_WLK ? "wlk" : "osptek")
				    : (gamma_variant ? "wlk" : "osptek")),
		 video_mode,
		 JD9366_MULTI_API ? "multi" : "legacy");

	return 0;
}

static void jadard_dsi_remove(struct mipi_dsi_device *dsi)
{
	struct jadard *jadard = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&jadard->panel);
}

static const struct of_device_id jadard_of_match[] = {
	{ .compatible = "wlk,wx101ch021i-40z", .data = &jd9366_wlk_desc },
	{ .compatible = "osptek,ydp1010bt006", .data = &jd9366_osptek_desc },
	{ .compatible = "jadard,jd9366-800x1280", .data = &jd9366_osptek_desc },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, jadard_of_match);

static struct mipi_dsi_driver jadard_driver = {
	.probe = jadard_dsi_probe,
	.remove = jadard_dsi_remove,
	.driver = {
		.name = "panel-jadard-jd9366",
		.of_match_table = jadard_of_match,
	},
};
module_mipi_dsi_driver(jadard_driver);

MODULE_AUTHOR("osptek (baseline) / adapted for WX101CH021I-40Z");
MODULE_DESCRIPTION("Jadard JD9366 800x1280 2-Lane MIPI-DSI panel (osptek + luolekang)");
MODULE_LICENSE("GPL");