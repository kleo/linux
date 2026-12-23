// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * tsc/touch.c
 *
 * Copyright (C) 2016 Sergi Granell
 * Copyright (C) 2017 Paul LaMendola
 * Copyright (C) 2020-2021 Santiago Herrera
 * based on ad7879-spi.c
 */

#define DRIVER_NAME	"3dstsc-touch"
#define pr_fmt(fmt)	DRIVER_NAME ": " fmt

#include <linux/of.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/jiffies.h>
#include <linux/platform_device.h>

#include <linux/font.h>
#include <asm/io.h>

#include "vkb_font.h"

void nintendo3ds_bottom_lcd_clear_screen(unsigned int color);
void nintendo3ds_bottom_lcd_draw_fillrect(int x, int y, int w, int h, unsigned int color);
int nintendo3ds_bottom_lcd_draw_text(const struct font_desc *font, int x, int y, unsigned int fgcolor, unsigned int bgcolor, const char *text);

#define POLL_INTERVAL_DEFAULT		33 /* ~30fps */
#define MAX_12BIT			((1 << 12) - 1)
#define CIRCLE_PAD_THRESHOLD		150
#define CIRCLE_PAD_FACTOR		150

#define SCREEN_WIDTH			320
#define SCREEN_HEIGHT			240

#define TOUCH_REG(reg)	((0x67 << 7) | (reg)) /* bank 67h, register xxh */
#define TOUCH_FIFO_REG	((0xFB << 7) | 0x01) /* bank FBh, register 01h */

/*
 * Virtual keyboard
 *
 * The full-size key grid without dead zones and the one-tap modifiers
 * follow the design of the on-screen keyboard in Angband's Nintendo port.
 *
 * Key widths are in units of VKB_UNIT pixels, and each row is
 * VKB_ROW_UNITS wide. A touch in the margin selects the nearest key.
 *
 * The size key switches the row height between the small and the large
 * keyboard. It does not send a key code, and it does not release the
 * one-shot modifiers.
 */
#define VKB_UNIT		10
#define VKB_ROWS		7
#define VKB_ROW_UNITS		30
#define VKB_ROW_HEIGHT_SMALL	20
#define VKB_ROW_HEIGHT_LARGE	32
#define VKB_MARGIN_X		((SCREEN_WIDTH - VKB_ROW_UNITS * VKB_UNIT) / 2)
#define VKB_MARGIN_Y(vkb)	((SCREEN_HEIGHT - VKB_ROWS * (vkb)->row_height) / 2)

#define VKB_KEY_SIZE		KEY_RESERVED /* the size key, see above */

#define VKB_LABEL_PADDING	5 /* outer keys only, other labels are centered */

#define VKB_REPEAT_DELAY	500 /* ms */
#define VKB_REPEAT_PERIOD	66 /* ms */

#define VKB_COLOR_BLACK		0x000000
#define VKB_COLOR_WHITE		0xFFFFFF

struct vkb_key {
	u8 row;
	u8 width;
	u8 code;
	const char *label;
	const char *shifted; /* NULL if shift does not change the label */
};

static const struct vkb_key vkb_keys[] = {
	{0, 4, KEY_INSERT, "Ins"}, {0, 4, KEY_HOME, "Home"},
	{0, 4, KEY_END, "End"}, {0, 3, KEY_PAGEUP, "PgUp"},
	{0, 3, KEY_PAGEDOWN, "PgDn"}, {0, 3, KEY_LEFT, "\x1b"},
	{0, 3, KEY_DOWN, "\x19"}, {0, 3, KEY_UP, "\x18"},
	{0, 3, KEY_RIGHT, "\x1a"},

	{1, 3, KEY_ESC, "Esc"}, {1, 2, KEY_F1, "F1"},
	{1, 2, KEY_F2, "F2"}, {1, 2, KEY_F3, "F3"},
	{1, 2, KEY_F4, "F4"}, {1, 2, KEY_F5, "F5"},
	{1, 2, KEY_F6, "F6"}, {1, 2, KEY_F7, "F7"},
	{1, 2, KEY_F8, "F8"}, {1, 2, KEY_F9, "F9"},
	{1, 2, KEY_F10, "F10"}, {1, 2, KEY_F11, "F11"},
	{1, 2, KEY_F12, "F12"}, {1, 3, KEY_DELETE, "Del"},

	{2, 2, KEY_GRAVE, "`", "~"}, {2, 2, KEY_1, "1", "!"},
	{2, 2, KEY_2, "2", "@"}, {2, 2, KEY_3, "3", "#"},
	{2, 2, KEY_4, "4", "$"}, {2, 2, KEY_5, "5", "%"},
	{2, 2, KEY_6, "6", "^"}, {2, 2, KEY_7, "7", "&"},
	{2, 2, KEY_8, "8", "*"}, {2, 2, KEY_9, "9", "("},
	{2, 2, KEY_0, "0", ")"}, {2, 2, KEY_MINUS, "-", "_"},
	{2, 2, KEY_EQUAL, "=", "+"}, {2, 4, KEY_BACKSPACE, "Bksp"},

	{3, 3, KEY_TAB, "Tab"}, {3, 2, KEY_Q, "q", "Q"},
	{3, 2, KEY_W, "w", "W"}, {3, 2, KEY_E, "e", "E"},
	{3, 2, KEY_R, "r", "R"}, {3, 2, KEY_T, "t", "T"},
	{3, 2, KEY_Y, "y", "Y"}, {3, 2, KEY_U, "u", "U"},
	{3, 2, KEY_I, "i", "I"}, {3, 2, KEY_O, "o", "O"},
	{3, 2, KEY_P, "p", "P"}, {3, 2, KEY_LEFTBRACE, "[", "{"},
	{3, 2, KEY_RIGHTBRACE, "]", "}"}, {3, 3, KEY_BACKSLASH, "\\", "|"},

	{4, 4, KEY_CAPSLOCK, "Caps"}, {4, 2, KEY_A, "a", "A"},
	{4, 2, KEY_S, "s", "S"}, {4, 2, KEY_D, "d", "D"},
	{4, 2, KEY_F, "f", "F"}, {4, 2, KEY_G, "g", "G"},
	{4, 2, KEY_H, "h", "H"}, {4, 2, KEY_J, "j", "J"},
	{4, 2, KEY_K, "k", "K"}, {4, 2, KEY_L, "l", "L"},
	{4, 2, KEY_SEMICOLON, ";", ":"}, {4, 2, KEY_APOSTROPHE, "'", "\""},
	{4, 4, KEY_ENTER, "Enter"},

	{5, 5, KEY_LEFTSHIFT, "Shift"}, {5, 2, KEY_Z, "z", "Z"},
	{5, 2, KEY_X, "x", "X"}, {5, 2, KEY_C, "c", "C"},
	{5, 2, KEY_V, "v", "V"}, {5, 2, KEY_B, "b", "B"},
	{5, 2, KEY_N, "n", "N"}, {5, 2, KEY_M, "m", "M"},
	{5, 2, KEY_COMMA, ",", "<"}, {5, 2, KEY_DOT, ".", ">"},
	{5, 2, KEY_SLASH, "/", "?"}, {5, 5, KEY_RIGHTSHIFT, "Shift"},

	{6, 4, KEY_LEFTCTRL, "Ctrl"}, {6, 3, KEY_LEFTMETA, "Meta"},
	{6, 3, KEY_LEFTALT, "Alt"}, {6, 7, KEY_SPACE, ""},
	{6, 3, VKB_KEY_SIZE, "Size"}, {6, 3, KEY_RIGHTALT, "Alt"},
	{6, 3, KEY_RIGHTMETA, "Meta"}, {6, 4, KEY_RIGHTCTRL, "Ctrl"},
};

#define VKB_NUM_KEYS	ARRAY_SIZE(vkb_keys)
#define VKB_NO_KEY	(-1)

/* Each tap on a modifier selects the next state */
enum vkb_mod_state {
	VKB_MOD_OFF,
	VKB_MOD_ONESHOT, /* released together with the next key */
	VKB_MOD_LOCKED, /* released by the next tap on the modifier */
	VKB_MOD_NUM_STATES,
};

struct vkb_ctx {
	u16 x[VKB_NUM_KEYS];
	u8 mods[VKB_NUM_KEYS]; /* enum vkb_mod_state, modifiers only */
	bool shifted;
	bool caps;
	int row_height; /* VKB_ROW_HEIGHT_SMALL or VKB_ROW_HEIGHT_LARGE */
	int held; /* index of the pressed key, or VKB_NO_KEY */
	unsigned long next_repeat;
};

struct touch_hid {
	struct device *dev;
	struct regmap *map;
	struct input_dev *input_dev;

	struct vkb_ctx vkb;
	bool pendown;
};

struct touch_fifo_data {
	u16 touch[2][5];
	u16 cpad[2][8];
} __packed;

static bool vkb_is_modifier(int key)
{
	switch (vkb_keys[key].code) {
	case KEY_LEFTSHIFT:
	case KEY_RIGHTSHIFT:
	case KEY_LEFTCTRL:
	case KEY_RIGHTCTRL:
	case KEY_LEFTALT:
	case KEY_RIGHTALT:
	case KEY_LEFTMETA:
	case KEY_RIGHTMETA:
		return true;
	default:
		return false;
	}
}

static const char *vkb_label(const struct vkb_ctx *vkb, int key)
{
	const struct vkb_key *k = &vkb_keys[key];
	bool shifted = vkb->shifted;

	if (!k->shifted)
		return k->label;

	/* caps lock inverts shift, but only for letters */
	if (vkb->caps && isalpha(k->label[0]))
		shifted = !shifted;

	return shifted ? k->shifted : k->label;
}

static bool vkb_is_first_in_row(int key)
{
	return key == 0 || vkb_keys[key].row != vkb_keys[key - 1].row;
}

static bool vkb_is_last_in_row(int key)
{
	return key == VKB_NUM_KEYS - 1 ||
	       vkb_keys[key].row != vkb_keys[key + 1].row;
}

static void vkb_draw_label(const struct vkb_ctx *vkb, int key,
			   unsigned int fg, unsigned int bg)
{
	const struct vkb_key *k = &vkb_keys[key];
	const char *label = vkb_label(vkb, key);
	int space = k->width * VKB_UNIT - (int)(strlen(label) * vkb_font.width);
	int x = vkb->x[key];
	int y;

	/*
	 * Align the labels along the left and right edges of the keyboard,
	 * except for the right arrow, which has to match the other arrows.
	 */
	if (vkb_is_first_in_row(key))
		x += VKB_LABEL_PADDING;
	else if (vkb_is_last_in_row(key) && k->code != KEY_RIGHT)
		x += space - VKB_LABEL_PADDING;
	else
		x += space / 2;

	y = VKB_MARGIN_Y(vkb) + k->row * vkb->row_height +
	    (vkb->row_height - (int)vkb_font.height) / 2;

	nintendo3ds_bottom_lcd_draw_text(&vkb_font, x, y, fg, bg, label);
}

/*
 * Keys are white on black. Active keys (pressed, caps lock or one-shot) are
 * inverted, and locked modifiers also have a frame inside the key.
 */
static void vkb_draw_key(const struct vkb_ctx *vkb, int key)
{
	const struct vkb_key *k = &vkb_keys[key];
	bool active = vkb->mods[key] != VKB_MOD_OFF || vkb->held == key ||
		      (k->code == KEY_CAPSLOCK && vkb->caps);
	unsigned int fg = active ? VKB_COLOR_BLACK : VKB_COLOR_WHITE;
	unsigned int bg = active ? VKB_COLOR_WHITE : VKB_COLOR_BLACK;
	int x = vkb->x[key];
	int y = VKB_MARGIN_Y(vkb) + k->row * vkb->row_height;
	/* the last line and column belong to the outline, see vkb_init() */
	int w = k->width * VKB_UNIT - 1;
	int h = vkb->row_height - 1;

	nintendo3ds_bottom_lcd_draw_fillrect(x, y, w, h, bg);
	if (vkb->mods[key] == VKB_MOD_LOCKED) {
		nintendo3ds_bottom_lcd_draw_fillrect(x + 2, y + 2, w - 4, h - 4, fg);
		nintendo3ds_bottom_lcd_draw_fillrect(x + 3, y + 3, w - 6, h - 6, bg);
	}
	vkb_draw_label(vkb, key, fg, bg);
}

/* Redraw only the labels that shift or caps lock can change, drawing is slow */
static void vkb_update_labels(const struct vkb_ctx *vkb)
{
	int i;

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb_keys[i].shifted && i != vkb->held)
			vkb_draw_label(vkb, i, VKB_COLOR_WHITE, VKB_COLOR_BLACK);
	}
}

static void vkb_update_shift(struct vkb_ctx *vkb)
{
	bool shifted = false;
	int i;

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb->mods[i] != VKB_MOD_OFF &&
		    (vkb_keys[i].code == KEY_LEFTSHIFT ||
		     vkb_keys[i].code == KEY_RIGHTSHIFT))
			shifted = true;
	}

	if (shifted != vkb->shifted) {
		vkb->shifted = shifted;
		vkb_update_labels(vkb);
	}
}

static void vkb_draw_all(const struct vkb_ctx *vkb)
{
	int i;

	nintendo3ds_bottom_lcd_clear_screen(VKB_COLOR_BLACK);

	/* the keys leave one pixel lines of this visible, as their outlines */
	nintendo3ds_bottom_lcd_draw_fillrect(VKB_MARGIN_X - 1, VKB_MARGIN_Y(vkb) - 1,
					     VKB_ROW_UNITS * VKB_UNIT + 1,
					     VKB_ROWS * vkb->row_height + 1,
					     VKB_COLOR_WHITE);

	for (i = 0; i < VKB_NUM_KEYS; i++)
		vkb_draw_key(vkb, i);
}

static int vkb_find_key(const struct vkb_ctx *vkb, int x, int y)
{
	int i, row;

	x = clamp(x, VKB_MARGIN_X, SCREEN_WIDTH - VKB_MARGIN_X - 1);
	y = clamp(y, VKB_MARGIN_Y(vkb), SCREEN_HEIGHT - VKB_MARGIN_Y(vkb) - 1);
	row = (y - VKB_MARGIN_Y(vkb)) / vkb->row_height;

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb_keys[i].row == row && x >= vkb->x[i] &&
		    x < vkb->x[i] + vkb_keys[i].width * VKB_UNIT)
			return i;
	}

	return VKB_NO_KEY;
}

static void vkb_press(struct vkb_ctx *vkb, struct input_dev *input, int x, int y)
{
	int key = vkb_find_key(vkb, x, y);

	if (key == VKB_NO_KEY)
		return;

	if (vkb_keys[key].code == VKB_KEY_SIZE) {
		vkb->row_height = vkb->row_height == VKB_ROW_HEIGHT_SMALL ?
				  VKB_ROW_HEIGHT_LARGE : VKB_ROW_HEIGHT_SMALL;
		vkb_draw_all(vkb);
		return;
	}

	if (vkb_is_modifier(key)) {
		vkb->mods[key] = (vkb->mods[key] + 1) % VKB_MOD_NUM_STATES;
		input_report_key(input, vkb_keys[key].code,
				 vkb->mods[key] != VKB_MOD_OFF);
		input_sync(input);

		vkb_draw_key(vkb, key);
		vkb_update_shift(vkb);
		return;
	}

	input_report_key(input, vkb_keys[key].code, 1);
	input_sync(input);

	vkb->held = key;
	vkb->next_repeat = jiffies + msecs_to_jiffies(input->rep[REP_DELAY]);

	if (vkb_keys[key].code == KEY_CAPSLOCK) {
		vkb->caps = !vkb->caps;
		vkb_update_labels(vkb);
	}

	vkb_draw_key(vkb, key);
}

static void vkb_hold(struct vkb_ctx *vkb, struct input_dev *input)
{
	if (vkb->held == VKB_NO_KEY ||
	    vkb_keys[vkb->held].code == KEY_CAPSLOCK ||
	    !input->rep[REP_PERIOD] ||
	    time_before(jiffies, vkb->next_repeat))
		return;

	input_event(input, EV_KEY, vkb_keys[vkb->held].code, 2);
	input_sync(input);

	vkb->next_repeat += msecs_to_jiffies(input->rep[REP_PERIOD]);
	if (time_before(vkb->next_repeat, jiffies))
		vkb->next_repeat = jiffies;
}

static void vkb_release(struct vkb_ctx *vkb, struct input_dev *input)
{
	int i, key = vkb->held;

	if (key == VKB_NO_KEY)
		return;

	vkb->held = VKB_NO_KEY;
	input_report_key(input, vkb_keys[key].code, 0);
	input_sync(input);

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb->mods[i] != VKB_MOD_ONESHOT)
			continue;

		vkb->mods[i] = VKB_MOD_OFF;
		input_report_key(input, vkb_keys[i].code, 0);
		vkb_draw_key(vkb, i);
	}
	input_sync(input);

	vkb_draw_key(vkb, key);
	vkb_update_shift(vkb);
}

static void vkb_init(struct vkb_ctx *vkb)
{
	int i, x = 0;

	vkb->held = VKB_NO_KEY;
	vkb->row_height = VKB_ROW_HEIGHT_LARGE;

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb_is_first_in_row(i))
			x = VKB_MARGIN_X;

		vkb->x[i] = x;
		x += vkb_keys[i].width * VKB_UNIT;
	}

	vkb_draw_all(vkb);
}

static int touch_initialize(struct regmap *map)
{
	/* magic init sequence */
	static const struct reg_sequence initseq[] = {
		REG_SEQ(TOUCH_REG(0x24), 0x98, 10),
		REG_SEQ(TOUCH_REG(0x26), 0x00, 10),
		REG_SEQ(TOUCH_REG(0x25), 0x43, 10),
		REG_SEQ(TOUCH_REG(0x24), 0x18, 10),
		REG_SEQ(TOUCH_REG(0x17), 0x43, 10),
		REG_SEQ(TOUCH_REG(0x19), 0x69, 10),
		REG_SEQ(TOUCH_REG(0x1B), 0x80, 10),
		REG_SEQ(TOUCH_REG(0x27), 0x11, 10),
		REG_SEQ(TOUCH_REG(0x26), 0xEC, 10),
		REG_SEQ(TOUCH_REG(0x24), 0x18, 10),
		REG_SEQ(TOUCH_REG(0x25), 0x53, 10)
	};

	return regmap_multi_reg_write(map, initseq, ARRAY_SIZE(initseq));
}

static int touch_enable(struct regmap *map)
{
	int err = regmap_update_bits(map, TOUCH_REG(0x26), 0x80, 0x80);
	if (err) return err;

	err = regmap_update_bits(map, TOUCH_REG(0x24), 0x80, 0x00);
	if (err) return err;

	return regmap_update_bits(map, TOUCH_REG(0x25), 0x3C, 0x10);
}

static int touch_disable(struct regmap *map)
{
	int err = regmap_update_bits(map, TOUCH_REG(0x26), 0x80, 0x00);
	if (err) return err;

	return regmap_update_bits(map, TOUCH_REG(0x24), 0x80, 0x80);
}

static int touch_request_data(struct regmap *map, u8 *buffer)
{
	int err;
	unsigned int reg;

	/* acknowledge touch? */
	err = regmap_read(map, TOUCH_REG(0x26), &reg);
	if (err) return err;

	/* no new data available */
	if (reg & BIT(1))
		return -ENODATA;

	return regmap_bulk_read(map, TOUCH_FIFO_REG, buffer, 0x34);
}

static void touch_input_poll(struct input_dev *input)
{
	struct touch_hid *touch_hid = input_get_drvdata(input);
	struct vkb_ctx *vkb = &touch_hid->vkb;

	u8 raw_data[0x40] __attribute__((aligned(sizeof(u32))));
	bool pendown;
	u16 raw_touch_x;
	u16 raw_touch_y;
	s16 raw_circlepad_x;
	s16 raw_circlepad_y;
	bool sync = false;
	int err;

	err = touch_request_data(touch_hid->map, raw_data);
	if (err == -ENODATA)
		return;

	if (err) {
		/*
			something bad happened
			TODO: reboot the controller or something?
		*/
		return;
	}

	raw_circlepad_x =
		(s16)le16_to_cpu(((raw_data[0x24] << 8) | raw_data[0x25]) & 0xFFF) - 2048;
	raw_circlepad_y =
		(s16)le16_to_cpu(((raw_data[0x14] << 8) | raw_data[0x15]) & 0xFFF) - 2048;

	if (abs(raw_circlepad_x) > CIRCLE_PAD_THRESHOLD) {
		input_report_rel(input, REL_X,
				 -raw_circlepad_x / CIRCLE_PAD_FACTOR);
		sync = true;
	}

	if (abs(raw_circlepad_y) > CIRCLE_PAD_THRESHOLD) {
		input_report_rel(input, REL_Y,
				 -raw_circlepad_y / CIRCLE_PAD_FACTOR);
		sync = true;
	}

	pendown = !(raw_data[0] & BIT(4));

	if (pendown && !touch_hid->pendown) {
		raw_touch_x = ((raw_data[0] << 8) | raw_data[1]) & MAX_12BIT;
		raw_touch_y = ((raw_data[10] << 8) | raw_data[11]) & MAX_12BIT;

		vkb_press(vkb, input,
			  raw_touch_x * SCREEN_WIDTH / (MAX_12BIT + 1),
			  raw_touch_y * SCREEN_HEIGHT / (MAX_12BIT + 1));
	} else if (pendown) {
		vkb_hold(vkb, input);
	} else {
		vkb_release(vkb, input);
	}

	touch_hid->pendown = pendown;

	if (sync)
		input_sync(input);
}

static int touch_hid_probe(struct platform_device *pdev)
{
	int err;
	int i;
	struct device *dev;
	struct input_dev *input;
	struct regmap *map;
	struct touch_hid *touch_hid;

	dev = &pdev->dev;

	map = dev_get_regmap(dev->parent, NULL);
	if (!map)
		return -ENODEV;

	touch_hid = devm_kzalloc(dev, sizeof(*touch_hid), GFP_KERNEL);
	if (!touch_hid) {
		pr_err("failed to allocate memory for driver");
		return -ENOMEM;
	}

	input = devm_input_allocate_device(dev);
	if (!input){
		pr_err("failed to allocate input device");
		return -ENOMEM;
	}

	input_set_drvdata(input, touch_hid);
	input->name = "Nintendo 3DS touch HID";
	input->phys = DRIVER_NAME "/input0";

	input->dev.parent = dev;
	input->id.bustype = BUS_HOST;

	/* circle pad/mouse stuff */
	set_bit(EV_REL, input->evbit);
	set_bit(REL_X, input->relbit);
	set_bit(REL_Y, input->relbit);
	set_bit(REL_WHEEL, input->relbit);

	/* Enable VKB keys */
	set_bit(EV_KEY, input->evbit);
	input_set_capability(input, EV_MSC, MSC_SCAN);

	for (i = 0; i < VKB_NUM_KEYS; i++) {
		if (vkb_keys[i].code != VKB_KEY_SIZE)
			set_bit(vkb_keys[i].code, input->keybit);
	}

	/*
	 * Setting the rates here disables the autorepeat of the input core,
	 * which would also repeat the active modifiers. See vkb_hold().
	 */
	set_bit(EV_REP, input->evbit);
	input->rep[REP_DELAY] = VKB_REPEAT_DELAY;
	input->rep[REP_PERIOD] = VKB_REPEAT_PERIOD;

	touch_hid->map = map;
	touch_hid->input_dev = input;
	platform_set_drvdata(pdev, touch_hid);

	err = touch_initialize(touch_hid->map);
	if (!err)
		err = touch_enable(touch_hid->map);

	if (err) {
		pr_err("failed to initialize hardware (%d)\n", err);
		return err;
	}

	err = input_setup_polling(input, touch_input_poll);
	if (err) {
		pr_err("failed to setup polling (%d)\n", err);
		return err;
	}

	input_set_poll_interval(input, POLL_INTERVAL_DEFAULT);

	/* polling can start as soon as the device is registered */
	vkb_init(&touch_hid->vkb);

	err = input_register_device(input);
	if (err) {
		pr_err("failed to register input device (%d)\n", err);
		return err;
	}

	return 0;
}

static const struct of_device_id touch_hid_dt_ids[] = {
	{ .compatible = "nintendo," DRIVER_NAME, },
	{ }
};
MODULE_DEVICE_TABLE(of, touch_hid_dt_ids);

static struct platform_driver touch_hid_driver = {
	.probe = touch_hid_probe,

	.driver = {
		.name	= DRIVER_NAME,
		.owner	= THIS_MODULE,
		.of_match_table	= of_match_ptr(touch_hid_dt_ids),
	},
};
module_platform_driver(touch_hid_driver);

MODULE_AUTHOR("Sergi Granell <xerpi.g.12@gmail.com>, Santiago Herrera");
MODULE_DESCRIPTION("Nintendo 3DS touchscreen/circlepad driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
