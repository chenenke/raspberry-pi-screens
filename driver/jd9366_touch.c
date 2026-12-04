// SPDX-License-Identifier: GPL-2.0+
/*
 * JD9366 / JD9366TC (Jadard) TDDI 电容触摸驱动，I2C 轮询方式
 *
 * 适用：
 *   - 泺乐康 WX101CH021I-40Z
 *   - 鱼鹰光电 YDP1010BT006-V1
 * 两款屏触摸都是 JD9366 TDDI，7bit 地址 0x68，芯片 ID 0x9032，最多 10 点。
 *
 * 与鱼鹰原版驱动的差别（都是为了「不把 I2C 总线挂死」和可诊断）：
 *   1. 支持两种读法，用 DT 属性 jadard,read-mode 选择：
 *        "direct"   —— 直接写 4 字节寄存器地址再读（鱼鹰屏可用）
 *        "backdoor" —— 先发 backdoor 潜入命令 F2 AA 55 0F F0 68，
 *                      再用 F3 + 地址 + (len-1) 读（泺乐康原厂文档要求的读法）
 *      泺乐康屏默认用 backdoor：该屏在纯地址探测下可能把总线拉死。
 *   2. backdoor 模式下 ID 读不到只告警不失败（jadard,skip-id-check 可显式跳过）。
 *   3. 支持 reset-gpios，按原厂时序上电复位。
 *   4. 读失败用 ratelimited 打印，避免 15ms 轮询把 dmesg 刷爆。
 *   5. 坐标钳位修正（上界 size-1）。
 *
 * 基线来自鱼鹰光电开源分享（Github.com/osptek）。
 */

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/interrupt.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <linux/of_device.h>

#define JD9366_TOUCH_NAME		"jd9366_touch"
#define CHIP_ID				0x9032
#define POLL_INTERVAL_MS		15
#define MAX_TOUCH_POINTS		10
#define POINT_REPORT_LEN		60

/* 报点寄存器 0x20021120；芯片 ID 寄存器 0x40008076 */
#define REG_TOUCH_STATUS		0x20021120
#define REG_CHIP_ID			0x40008076

enum jd9366_read_mode {
	READ_MODE_DIRECT = 0,
	READ_MODE_BACKDOOR = 1,
};

struct jd9366_touch_data {
	struct i2c_client *client;
	struct input_dev *input_dev;
	struct touchscreen_properties absinfo;
	struct gpio_desc *reset;
	u32 touch_size_x;
	u32 touch_size_y;
	u32 poll_interval_ms;
	bool report_as_mouse;
	bool skip_id_check;
	enum jd9366_read_mode read_mode;
	struct delayed_work work;
	struct workqueue_struct *wq;
};

struct TouchPoint_Format {
	s8 x_area_id;
	s8 x;
	s8 y_area_id;
	s8 y;
	s8 fix_unknown;
};

struct TouchStatus {
	bool pressed;
	int x;
	int y;
};

/* ---------------- I2C 低层 ---------------- */

static int jd9366_write(struct i2c_client *client, const u8 *buf, int len)
{
	int ret = i2c_master_send(client, (const char *)buf, len);

	if (ret != len) {
		dev_err_ratelimited(&client->dev,
				    "i2c write failed: %d (want %d)\n", ret, len);
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static int jd9366_backdoor_enter(struct i2c_client *client)
{
	/* 原厂《TDDI touch 触摸部分说明》：Back mode step1 */
	static const u8 cmd[] = { 0xF2, 0xAA, 0x55, 0x0F, 0xF0, 0x68 };
	int ret;

	ret = jd9366_write(client, cmd, sizeof(cmd));
	if (ret)
		return ret;

	/* 进 backdoor 需要一点建立时间，紧接着发 F3 读会拿到空闲/脏帧 */
	msleep(2);
	return 0;
}

/* backdoor 写单字节寄存器：潜入后发 F2 + 4 字节大端地址 + 值 */
static int jd9366_backdoor_write_reg(struct jd9366_touch_data *data,
				    u32 reg, u8 val)
{
	u8 w[6];
	int ret;

	ret = jd9366_backdoor_enter(data->client);
	if (ret)
		return ret;

	w[0] = 0xF2;
	w[1] = (reg >> 24) & 0xFF;
	w[2] = (reg >> 16) & 0xFF;
	w[3] = (reg >> 8) & 0xFF;
	w[4] = reg & 0xFF;
	w[5] = val;

	return jd9366_write(data->client, w, sizeof(w));
}

/*
 * 原厂 TDDI 上电软复位（《TDDI touch 触摸部分说明》）：
 *   0x40008004 = 0xA5  System Soft Reset
 *   0x40008081 = 0x00  刷新 TP 固件参数（Por Init）
 * 两条必须一起发，之后等待固件就绪。实测不做这一步，ID 能读到，
 * 但进入报点轮询后总线会被卡住（-110）。
 */
static int jd9366_touch_soft_reset(struct jd9366_touch_data *data)
{
	int ret;

	ret = jd9366_backdoor_write_reg(data, 0x40008004, 0xA5);
	if (ret)
		return ret;
	msleep(5);

	ret = jd9366_backdoor_write_reg(data, 0x40008081, 0x00);
	if (ret)
		return ret;
	msleep(100);

	return 0;
}

/*
 * 读寄存器。注意：地址写和数据读必须在一次 i2c_transfer 里用两条 message
 * 完成（中间是 repeated start，不停总线）。JD9366 TDDI 在 STOP 之后再来读会
 * 返回全 0；分两次 master_send/recv 实测读回 00 00，合并传输才是 32 90。
 *
 * direct  : 写 4 字节大端地址，随即读（鱼鹰屏可用）。
 * backdoor: 先独立发 F2.. 潜入命令，再 F3 + 地址 + (len-1) 与读合并传输。
 */
static int jd9366_read_reg(struct jd9366_touch_data *data, u32 reg,
			   u8 *buf, int len)
{
	struct i2c_client *client = data->client;
	u8 wr[6];
	int wlen, ret;
	struct i2c_msg msgs[2];

	if (data->read_mode == READ_MODE_BACKDOOR) {
		ret = jd9366_backdoor_enter(client);
		if (ret)
			return ret;

		wr[0] = 0xF3;
		wr[1] = (reg >> 24) & 0xFF;
		wr[2] = (reg >> 16) & 0xFF;
		wr[3] = (reg >> 8) & 0xFF;
		wr[4] = reg & 0xFF;
		wr[5] = (u8)(len - 1);
		wlen = 6;
	} else {
		wr[0] = (reg >> 24) & 0xFF;
		wr[1] = (reg >> 16) & 0xFF;
		wr[2] = (reg >> 8) & 0xFF;
		wr[3] = reg & 0xFF;
		wlen = 4;
	}

	msgs[0].addr = client->addr;
	msgs[0].flags = 0;
	msgs[0].len = wlen;
	msgs[0].buf = wr;

	msgs[1].addr = client->addr;
	msgs[1].flags = I2C_M_RD;
	msgs[1].len = len;
	msgs[1].buf = buf;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret < 0) {
		dev_err_ratelimited(&client->dev,
				    "i2c transfer failed: %d\n", ret);
		return ret;
	}

	return 0;
}

/* ---------------- 报文解析 ---------------- */

static void report_touch_event(struct jd9366_touch_data *data,
			       struct TouchStatus *points)
{
	int i;

	if (data->report_as_mouse) {
		for (i = 0; i < MAX_TOUCH_POINTS; i++) {
			if (points[i].pressed) {
				input_report_key(data->input_dev, BTN_TOUCH, 1);
				input_report_abs(data->input_dev, ABS_X, points[i].x);
				input_report_abs(data->input_dev, ABS_Y, points[i].y);
				input_report_abs(data->input_dev, ABS_PRESSURE, 1);
				break;
			}
		}
		if (!points[0].pressed) {
			input_report_key(data->input_dev, BTN_TOUCH, 0);
			input_report_abs(data->input_dev, ABS_PRESSURE, 0);
		}
		input_sync(data->input_dev);
	} else {
		for (i = 0; i < MAX_TOUCH_POINTS; i++) {
			input_mt_slot(data->input_dev, i);
			if (points[i].pressed) {
				input_mt_report_slot_state(data->input_dev,
							   MT_TOOL_FINGER, true);
				input_report_abs(data->input_dev,
						 ABS_MT_POSITION_X, points[i].x);
				input_report_abs(data->input_dev,
						 ABS_MT_POSITION_Y, points[i].y);
			} else {
				input_mt_report_slot_state(data->input_dev,
							   MT_TOOL_FINGER, false);
			}
		}
		input_sync(data->input_dev);
	}
}

static void touch_work_func(struct jd9366_touch_data *data)
{
	u8 read_data[POINT_REPORT_LEN];
	int i, ret;
	int actual_x, actual_y;
	struct TouchStatus touch_points[MAX_TOUCH_POINTS];

	memset(touch_points, 0, sizeof(touch_points));

	ret = jd9366_read_reg(data, REG_TOUCH_STATUS, read_data, sizeof(read_data));
	if (ret)
		return;

	/* read_data[0] == 0 表示当前无触点 */
	if (read_data[0] == 0)
		goto report;

	for (i = 0; i < MAX_TOUCH_POINTS; i++) {
		struct TouchPoint_Format *point =
			(struct TouchPoint_Format *)&read_data[3 + i * 5];

		if (point->x_area_id > 100 || point->y_area_id > 100) {
			touch_points[i].pressed = false;
			continue;
		}

		actual_x = point->x_area_id * 255 + point->x;
		actual_y = point->y_area_id * 255 + point->y;

		if (actual_x > data->touch_size_x - 1)
			actual_x = data->touch_size_x - 1;
		if (actual_y > data->touch_size_y - 1)
			actual_y = data->touch_size_y - 1;

		touch_points[i].pressed = true;
		touch_points[i].x = actual_x;
		touch_points[i].y = actual_y;
	}

report:
	report_touch_event(data, touch_points);
}

static void jd9366_touch_work_handler(struct work_struct *work)
{
	struct jd9366_touch_data *data =
		container_of(to_delayed_work(work),
			     struct jd9366_touch_data, work);

	touch_work_func(data);
	queue_delayed_work(data->wq, &data->work,
			   msecs_to_jiffies(data->poll_interval_ms));
}

/* ---------------- 上电复位 / 探测 ---------------- */

/*
 * 原厂时序：RST 高 5ms → 低 50ms → 高 100~200ms
 * DT 里 reset-gpios 用 GPIO_ACTIVE_LOW，所以 gpiod 逻辑 1 = 物理低。
 */
static void jd9366_touch_hw_reset(struct jd9366_touch_data *data)
{
	if (!data->reset)
		return;

	gpiod_set_value_cansleep(data->reset, 0);	/* 物理高 */
	msleep(5);
	gpiod_set_value_cansleep(data->reset, 1);	/* 物理低 */
	msleep(50);
	gpiod_set_value_cansleep(data->reset, 0);	/* 物理高 */
	msleep(120);
}

static int jd9366_touch_read_chip_id(struct jd9366_touch_data *data, u16 *chip_id)
{
	u8 val[2];
	int ret;

	ret = jd9366_read_reg(data, REG_CHIP_ID, val, sizeof(val));
	if (ret)
		return ret;

	*chip_id = (val[1] << 8) | val[0];
	return 0;
}

static int jd9366_touch_parse_dt(struct jd9366_touch_data *data)
{
	struct device *dev = &data->client->dev;
	struct device_node *np = dev->of_node;
	const char *mode = NULL;
	int ret;

	data->touch_size_x = 800;
	data->touch_size_y = 1280;
	data->poll_interval_ms = POLL_INTERVAL_MS;
	data->read_mode = READ_MODE_DIRECT;

	if (!np)
		return 0;

	ret = of_property_read_u32(np, "touchscreen-size-x", &data->touch_size_x);
	if (ret)
		dev_warn(dev, "touchscreen-size-x not specified, use 800\n");

	ret = of_property_read_u32(np, "touchscreen-size-y", &data->touch_size_y);
	if (ret)
		dev_warn(dev, "touchscreen-size-y not specified, use 1280\n");

	of_property_read_u32(np, "jadard,poll-interval-ms", &data->poll_interval_ms);
	if (data->poll_interval_ms < 5)
		data->poll_interval_ms = POLL_INTERVAL_MS;

	data->report_as_mouse = of_property_read_bool(np, "report-as-mouse");
	data->skip_id_check = of_property_read_bool(np, "jadard,skip-id-check");

	if (!of_property_read_string(np, "jadard,read-mode", &mode)) {
		if (!strcmp(mode, "backdoor"))
			data->read_mode = READ_MODE_BACKDOOR;
		else if (!strcmp(mode, "direct"))
			data->read_mode = READ_MODE_DIRECT;
		else
			dev_warn(dev, "unknown jadard,read-mode \"%s\", use direct\n", mode);
	}

	dev_info(dev, "cfg: size=%ux%u %s, read-mode=%s, poll=%ums, skip-id=%d\n",
		 data->touch_size_x, data->touch_size_y,
		 data->report_as_mouse ? "mouse" : "mt",
		 data->read_mode == READ_MODE_BACKDOOR ? "backdoor" : "direct",
		 data->poll_interval_ms, data->skip_id_check);

	return 0;
}

static int jd9366_touch_probe(struct i2c_client *client)
{
	struct jd9366_touch_data *data;
	u16 chip_id = 0;
	int ret;

	dev_info(&client->dev, "probing JD9366 touch\n");

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev, "adapter does not support plain I2C\n");
		return -EOPNOTSUPP;
	}

	data = devm_kzalloc(&client->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	i2c_set_clientdata(client, data);

	ret = jd9366_touch_parse_dt(data);
	if (ret)
		return ret;

	data->reset = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(data->reset)) {
		ret = PTR_ERR(data->reset);
		dev_err(&client->dev, "failed to get reset gpio: %d\n", ret);
		return ret;
	}

	jd9366_touch_hw_reset(data);

	{
		int try;

		/* 上电早期 TDDI 可能还没就绪，ID 读不到就退避重试几次 */
		for (try = 0; try < 6; try++) {
			ret = jd9366_touch_read_chip_id(data, &chip_id);
			if (!ret && chip_id == CHIP_ID)
				break;
			if (ret)
				dev_warn(&client->dev, "chip id read failed (%d, try %d)\n",
					 ret, try + 1);
			else
				dev_warn(&client->dev, "chip id = 0x%04X (expect 0x%04X, try %d)\n",
					 chip_id, CHIP_ID, try + 1);
			msleep(100);
		}

		if (chip_id != CHIP_ID) {
			if (data->read_mode == READ_MODE_BACKDOOR || data->skip_id_check) {
				dev_warn(&client->dev,
					 "chip id 0x%04X != 0x%04X, continue anyway (backdoor/skip-id)\n",
					 chip_id, CHIP_ID);
			} else {
				dev_err(&client->dev, "invalid chip id 0x%04X, expect 0x%04X\n",
					chip_id, CHIP_ID);
				return -ENODEV;
			}
		} else {
			dev_info(&client->dev, "chip id = 0x%04X\n", chip_id);
		}
	}

	/* 上电软复位，把 TDDI 触摸扫描/报点状态初始化好，避免轮询后总线卡死 */
	ret = jd9366_touch_soft_reset(data);
	if (ret)
		dev_warn(&client->dev, "touch soft reset failed: %d\n", ret);

	data->input_dev = devm_input_allocate_device(&client->dev);
	if (!data->input_dev)
		return -ENOMEM;

	data->input_dev->name = JD9366_TOUCH_NAME;
	data->input_dev->phys = "i2c/jd9366_touch";
	data->input_dev->id.bustype = BUS_I2C;
	data->input_dev->dev.parent = &client->dev;

	if (data->report_as_mouse) {
		__set_bit(EV_KEY, data->input_dev->evbit);
		__set_bit(EV_ABS, data->input_dev->evbit);
		__set_bit(BTN_TOUCH, data->input_dev->keybit);

		input_set_abs_params(data->input_dev, ABS_X, 0,
				     data->touch_size_x - 1, 0, 0);
		input_set_abs_params(data->input_dev, ABS_Y, 0,
				     data->touch_size_y - 1, 0, 0);
		input_set_abs_params(data->input_dev, ABS_PRESSURE, 0, 255, 0, 0);

		touchscreen_parse_properties(data->input_dev, false, &data->absinfo);
	} else {
		__set_bit(EV_ABS, data->input_dev->evbit);
		__set_bit(INPUT_PROP_DIRECT, data->input_dev->propbit);

		input_mt_init_slots(data->input_dev, MAX_TOUCH_POINTS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);

		input_set_abs_params(data->input_dev, ABS_MT_POSITION_X, 0,
				     data->touch_size_x - 1, 0, 0);
		input_set_abs_params(data->input_dev, ABS_MT_POSITION_Y, 0,
				     data->touch_size_y - 1, 0, 0);
		input_set_abs_params(data->input_dev, ABS_MT_TOOL_TYPE, 0,
				     MT_TOOL_MAX, 0, 0);
		input_set_abs_params(data->input_dev, ABS_MT_SLOT, 0,
				     MAX_TOUCH_POINTS - 1, 0, 0);

		touchscreen_parse_properties(data->input_dev, true, &data->absinfo);
	}

	ret = input_register_device(data->input_dev);
	if (ret) {
		dev_err(&client->dev, "failed to register input device: %d\n", ret);
		return ret;
	}

	data->wq = alloc_workqueue("jd9366_touch_wq", WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!data->wq)
		return -ENOMEM;

	INIT_DELAYED_WORK(&data->work, jd9366_touch_work_handler);
	queue_delayed_work(data->wq, &data->work,
			   msecs_to_jiffies(data->poll_interval_ms));

	dev_info(&client->dev, "JD9366 touch probed successfully\n");

	return 0;
}

static void jd9366_touch_remove(struct i2c_client *client)
{
	struct jd9366_touch_data *data = i2c_get_clientdata(client);

	dev_info(&client->dev, "removing JD9366 touch\n");

	if (data->wq) {
		cancel_delayed_work_sync(&data->work);
		destroy_workqueue(data->wq);
	}
}

#ifdef CONFIG_OF
static const struct of_device_id jd9366_touch_of_match[] = {
	{ .compatible = "jadard,jd9366-touch", },
	{ .compatible = "jd9366_touch", },	/* 兼容鱼鹰原厂 overlay */
	{ }
};
MODULE_DEVICE_TABLE(of, jd9366_touch_of_match);
#endif

static const struct i2c_device_id jd9366_touch_id[] = {
	{ JD9366_TOUCH_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, jd9366_touch_id);

static struct i2c_driver jd9366_touch_driver = {
	.driver = {
		.name		= JD9366_TOUCH_NAME,
		.of_match_table	= of_match_ptr(jd9366_touch_of_match),
	},
	.id_table	= jd9366_touch_id,
	.probe		= jd9366_touch_probe,
	.remove		= jd9366_touch_remove,
};

module_i2c_driver(jd9366_touch_driver);

MODULE_AUTHOR("osptek (baseline) / adapted");
MODULE_DESCRIPTION("JD9366 / JD9366TC TDDI touchscreen driver (I2C polling)");
MODULE_LICENSE("GPL v2");