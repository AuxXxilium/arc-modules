// SPDX-License-Identifier: GPL-2.0-only
/*
 * it5571 - the fans on an ITE IT5571 embedded controller: the UGREEN
 * iDX6011's and iDX6011 Pro's, and the Minisforum N5's, N5 Pro's and
 * N5 Air's
 *
 * The IT5571 answers the Super I/O probe with chip ID 0x5571, but has
 * no environment controller window for it87 to read. It is an EC, a
 * microcontroller, and where its fans are is up to the vendor's
 * firmware, not the chip: the same chip is a laptop EC elsewhere, where
 * none of this is a fan. So this binds on two checks, chip ID 0x5571 at
 * 0x2e or 0x4e, and the vendor's model in DMI, which picks the
 * firmware's layout -- the model anywhere in the product or the board
 * name: some firmware and loaders put more before or after it. The
 * product name is read from the SMBIOS table itself, not the kernel's
 * copy of it: under DSM, redpill overwrites that copy with "Synoden".
 *
 * UGREEN keeps the fans in EC RAM. This goes through the kernel's EC
 * driver, ec_read() and ec_write(), which take the EC's own lock and so
 * never cut into a transaction of the firmware's -- when there is one.
 * UGREEN drives these fans from its own module, not from ACPI, and a
 * firmware that declares no EC leaves the kernel's EC driver unbound:
 * ec_read() is -ENODEV. Then this goes at the EC's standard ports, 0x62
 * and 0x66, itself, claiming them, with the EC's read (0x80) and write
 * (0x81) commands -- as UGREEN's own module and ug-fand do. Nothing in
 * ACPI then shares them, there being no EC in it.
 *
 * Per fan channel n in EC RAM, at a base each model's firmware has
 * its own:
 *
 *                    iDX6011 Pro   iDX6011
 *   fans             4             2
 *   tach + 2n        0x34          0x96   RPM, two bytes, high first
 *   mode + 2n        0xb0          0x9c   1 manual, 0 the EC's own curve
 *   duty + 2n        0xb1          0x9d   duty cycle, 0 to 0xc6
 *
 * the Pro's as the UGREEN-DXP-FAN-NAS-Driver project worked it out, the
 * iDX6011's from ug-fand.
 *
 * Minisforum keeps them behind the EC's second host interface, PMC2, at
 * ports 0x68 and 0x6c; the first, at 0x62 and 0x66, is ACPI's. Command
 * 0xd5, then a subcommand, which reads a byte back, takes one, or acts
 * alone:
 *
 *                tach hi/lo   duty to                then   EC's curve
 *   1 CPU        0x19/0x18    0x23 0x25 0x27 0x29    0x20   0x21
 *   2 SSD        0x17/0x16    0x2f                   0x2d   0x2e
 *   3 HDDs       0x15/0x14    0x2c                   0x2a   0x2b
 *   4 PCIe       none         0x33 0x35 0x37 0x39    0x30   0x31
 *
 * duty 0 to 255, every point of the CPU's and the PCIe fan's curve set to
 * it, as the minisforum-n5-it5571 project worked it out from the EC's
 * firmware. The PCIe fan has no tachometer, so it has no fan4_input. Duty
 * and mode do not read back: they are kept here, the EC's curve to begin
 * with. Handing a fan back is not always honoured: the N5 Air's CPU fans,
 * and the N5 Pro's HDD fans on BIOS 1.05, stay where they were last set
 * until a reboot.
 *
 * Neither EC has a full-speed mode or a curve the host can set:
 * pwmN_enable is 1 or 2, and a duty written while the EC has the fan is
 * kept for when it is handed over.
 */

#include <linux/acpi.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

#define DRVNAME "it5571"

#define IT5571_CHIPID		0x5571
#define IT5571_FANS		4	/* the most any model has */

struct it5571_data;

/* How one vendor's firmware has its fans reached. */
struct it5571_access {
	int (*probe)(struct device *dev, struct it5571_data *data);
	int (*fan_read)(struct it5571_data *data, int channel, long *val);
	int (*pwm_read)(struct it5571_data *data, u32 attr, int channel,
			long *val);
	/* val is 1 or 2 for pwm_enable, 0 to 255 for pwm. */
	int (*pwm_write)(struct it5571_data *data, u32 attr, int channel,
			 long val);
};

/* One model's fans; EC RAM's channel n is at each base + 2n. */
struct it5571_model {
	const struct it5571_access *access;
	int fans;		/* pwm channels */
	int tachs;		/* of them, the first with a tachometer */
	u8 tach;
	u8 mode;
	u8 duty;
};

/* The model's, from DMI at init. */
static const struct it5571_model *it5571_model;

struct it5571_data {
	struct mutex lock;	/* a tachometer is more than one EC read */
	const struct it5571_model *model;
	bool direct;		/* EC RAM, no ACPI EC: at the EC's ports */
	u8 duty[IT5571_FANS];	/* PMC2: what does not read back */
	u8 enable[IT5571_FANS];
};

/* The status bits of an EC host interface, either one. */
#define IT5571_EC_OBF		BIT(0)	/* a byte for the host */
#define IT5571_EC_IBF		BIT(1)	/* the EC has not taken ours yet */
#define IT5571_EC_TIMEOUT_US	100000

static int it5571_wait(u16 status, u8 mask, u8 want)
{
	ktime_t end = ktime_add_us(ktime_get(), IT5571_EC_TIMEOUT_US);

	for (;;) {
		if ((inb(status) & mask) == want)
			return 0;
		if (ktime_after(ktime_get(), end))
			return -ETIMEDOUT;
		usleep_range(50, 100);
	}
}

/* ---------------------------------------------------- UGREEN: EC RAM --- */

#define IT5571_REG_TACH(m, n)	((m)->tach + 2 * (n))
#define IT5571_REG_MODE(m, n)	((m)->mode + 2 * (n))
#define IT5571_REG_DUTY(m, n)	((m)->duty + 2 * (n))

#define IT5571_MODE_AUTO	0
#define IT5571_MODE_MANUAL	1
#define IT5571_DUTY_MAX		0xc6

/* The EC's own ports, for when ACPI has no EC to go through. */
#define IT5571_EC_DATA		0x62
#define IT5571_EC_CMD		0x66	/* the status, read */
#define IT5571_EC_READ		0x80
#define IT5571_EC_WRITE		0x81

static int it5571_ec_direct_read(u8 addr, u8 *val)
{
	int err;

	/* A byte left unread would be taken for the answer. */
	if (inb(IT5571_EC_CMD) & IT5571_EC_OBF)
		inb(IT5571_EC_DATA);

	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(IT5571_EC_READ, IT5571_EC_CMD);
	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(addr, IT5571_EC_DATA);
	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_OBF, IT5571_EC_OBF);
	if (err)
		return err;
	*val = inb(IT5571_EC_DATA);
	return 0;
}

static int it5571_ec_direct_write(u8 addr, u8 val)
{
	int err;

	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(IT5571_EC_WRITE, IT5571_EC_CMD);
	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(addr, IT5571_EC_DATA);
	err = it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(val, IT5571_EC_DATA);
	return it5571_wait(IT5571_EC_CMD, IT5571_EC_IBF, 0);
}

static int it5571_ec_read(struct it5571_data *data, u8 addr, u8 *val)
{
	return data->direct ? it5571_ec_direct_read(addr, val)
			    : ec_read(addr, val);
}

static int it5571_ec_write(struct it5571_data *data, u8 addr, u8 val)
{
	return data->direct ? it5571_ec_direct_write(addr, val)
			    : ec_write(addr, val);
}

static int it5571_ecram_probe(struct device *dev, struct it5571_data *data)
{
	const struct it5571_model *m = data->model;
	u8 mode;
	int err;

	/*
	 * The EC has to be there and answering. ec_read() is -ENODEV when
	 * the firmware declared no EC to ACPI, and then the EC's ports are
	 * taken here instead.
	 */
	err = ec_read(IT5571_REG_MODE(m, 0), &mode);
	if (err == -ENODEV) {
		if (!devm_request_region(dev, IT5571_EC_DATA, 1, DRVNAME) ||
		    !devm_request_region(dev, IT5571_EC_CMD, 1, DRVNAME))
			return -EBUSY;
		/* Nothing decodes the ports: every bit reads back set. */
		if (inb(IT5571_EC_CMD) == 0xff)
			return -ENODEV;
		data->direct = true;
		err = it5571_ec_direct_read(IT5571_REG_MODE(m, 0), &mode);
	}
	if (err)
		return err;
	dev_info(dev, "%d fans in EC RAM, through %s\n", m->fans,
		 data->direct ? "ports 0x62/0x66" : "the ACPI EC");
	return 0;
}

static int it5571_ecram_fan_read(struct it5571_data *data, int channel,
				 long *val)
{
	const struct it5571_model *m = data->model;
	u8 hi, lo;
	int err;

	err = it5571_ec_read(data, IT5571_REG_TACH(m, channel), &hi);
	if (!err)
		err = it5571_ec_read(data, IT5571_REG_TACH(m, channel) + 1, &lo);
	if (!err)
		*val = (hi << 8) | lo;
	return err;
}

static int it5571_ecram_pwm_read(struct it5571_data *data, u32 attr,
				 int channel, long *val)
{
	const struct it5571_model *m = data->model;
	u8 v;
	int err;

	if (attr == hwmon_pwm_enable) {
		err = it5571_ec_read(data, IT5571_REG_MODE(m, channel), &v);
		if (!err)
			*val = v == IT5571_MODE_MANUAL ? 1 : 2;
	} else {
		err = it5571_ec_read(data, IT5571_REG_DUTY(m, channel), &v);
		if (!err)
			*val = DIV_ROUND_CLOSEST(min_t(int, v, IT5571_DUTY_MAX) * 255,
						 IT5571_DUTY_MAX);
	}
	return err;
}

static int it5571_ecram_pwm_write(struct it5571_data *data, u32 attr,
				  int channel, long val)
{
	const struct it5571_model *m = data->model;

	if (attr == hwmon_pwm_enable)
		return it5571_ec_write(data, IT5571_REG_MODE(m, channel),
				       val == 1 ? IT5571_MODE_MANUAL
						: IT5571_MODE_AUTO);
	return it5571_ec_write(data, IT5571_REG_DUTY(m, channel),
			       DIV_ROUND_CLOSEST(val * IT5571_DUTY_MAX, 255));
}

static const struct it5571_access it5571_ecram = {
	.probe = it5571_ecram_probe,
	.fan_read = it5571_ecram_fan_read,
	.pwm_read = it5571_ecram_pwm_read,
	.pwm_write = it5571_ecram_pwm_write,
};

/* ------------------------------------------------- Minisforum: PMC2 --- */

#define IT5571_PMC_DATA		0x68
#define IT5571_PMC_CMD		0x6c	/* the status, read */
#define IT5571_PMC_FAN		0xd5

/* One fan's subcommands. */
struct it5571_pmc_fan {
	u8 tach;	/* the high byte's, the low byte's one below; 0 none */
	u8 duty[4];	/* where the duty goes; a 0 ends it */
	u8 set;		/* then this takes the fan */
	u8 curve;	/* and this hands it back to the EC */
};

static const struct it5571_pmc_fan it5571_n5_fans[IT5571_FANS] = {
	{ 0x19, { 0x23, 0x25, 0x27, 0x29 }, 0x20, 0x21 },	/* CPU */
	{ 0x17, { 0x2f }, 0x2d, 0x2e },				/* SSD */
	{ 0x15, { 0x2c }, 0x2a, 0x2b },				/* HDDs */
	{ 0, { 0x33, 0x35, 0x37, 0x39 }, 0x30, 0x31 },		/* PCIe */
};

static int it5571_pmc_begin(u8 sub)
{
	int err;

	/* A byte left unread would be taken for the answer. */
	if (inb(IT5571_PMC_CMD) & IT5571_EC_OBF)
		inb(IT5571_PMC_DATA);

	err = it5571_wait(IT5571_PMC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(IT5571_PMC_FAN, IT5571_PMC_CMD);
	err = it5571_wait(IT5571_PMC_CMD, IT5571_EC_IBF, 0);
	if (err)
		return err;
	outb(sub, IT5571_PMC_DATA);
	return it5571_wait(IT5571_PMC_CMD, IT5571_EC_IBF, 0);
}

static int it5571_pmc_read(u8 sub, u8 *val)
{
	int err;

	err = it5571_pmc_begin(sub);
	if (err)
		return err;
	err = it5571_wait(IT5571_PMC_CMD, IT5571_EC_OBF, IT5571_EC_OBF);
	if (err)
		return err;
	*val = inb(IT5571_PMC_DATA);
	return 0;
}

static int it5571_pmc_write(u8 sub, u8 val)
{
	int err;

	err = it5571_pmc_begin(sub);
	if (err)
		return err;
	outb(val, IT5571_PMC_DATA);
	return it5571_wait(IT5571_PMC_CMD, IT5571_EC_IBF, 0);
}

/* Takes the fan, at this duty. */
static int it5571_pmc_set(int channel, u8 duty)
{
	const struct it5571_pmc_fan *f = &it5571_n5_fans[channel];
	int i, err;

	for (i = 0; i < ARRAY_SIZE(f->duty) && f->duty[i]; i++) {
		err = it5571_pmc_write(f->duty[i], duty);
		if (err)
			return err;
	}
	return it5571_pmc_begin(f->set);
}

static int it5571_pmc_probe(struct device *dev, struct it5571_data *data)
{
	u8 v;
	int i, err;

	if (!devm_request_region(dev, IT5571_PMC_DATA, 1, DRVNAME) ||
	    !devm_request_region(dev, IT5571_PMC_CMD, 1, DRVNAME))
		return -EBUSY;
	/* Nothing decodes the ports: every bit reads back set. */
	if (inb(IT5571_PMC_CMD) == 0xff)
		return -ENODEV;
	/* The EC has to take the fan command, and answer it. */
	err = it5571_pmc_read(it5571_n5_fans[0].tach, &v);
	if (err)
		return err;

	for (i = 0; i < IT5571_FANS; i++) {
		data->duty[i] = 255;
		data->enable[i] = 2;
	}
	dev_info(dev, "%d fans behind PMC2, ports 0x68/0x6c\n",
		 data->model->fans);
	return 0;
}

static int it5571_pmc_fan_read(struct it5571_data *data, int channel,
			       long *val)
{
	u8 tach = it5571_n5_fans[channel].tach;
	u8 hi, lo, again;
	int i, err;

	/* The high byte read again, so a carry between the two is seen. */
	for (i = 0; i < 4; i++) {
		err = it5571_pmc_read(tach, &hi);
		if (!err)
			err = it5571_pmc_read(tach - 1, &lo);
		if (!err)
			err = it5571_pmc_read(tach, &again);
		if (err)
			return err;
		if (hi == again) {
			*val = (hi << 8) | lo;
			return 0;
		}
	}
	return -EAGAIN;
}

static int it5571_pmc_pwm_read(struct it5571_data *data, u32 attr,
			       int channel, long *val)
{
	*val = attr == hwmon_pwm_enable ? data->enable[channel]
					: data->duty[channel];
	return 0;
}

static int it5571_pmc_pwm_write(struct it5571_data *data, u32 attr,
				int channel, long val)
{
	int err = 0;

	if (attr == hwmon_pwm_enable) {
		if (val == 1)
			err = it5571_pmc_set(channel, data->duty[channel]);
		else
			err = it5571_pmc_begin(it5571_n5_fans[channel].curve);
		if (!err)
			data->enable[channel] = val;
		return err;
	}
	if (data->enable[channel] == 1)
		err = it5571_pmc_set(channel, val);
	if (!err)
		data->duty[channel] = val;
	return err;
}

static const struct it5571_access it5571_pmc = {
	.probe = it5571_pmc_probe,
	.fan_read = it5571_pmc_fan_read,
	.pwm_read = it5571_pmc_pwm_read,
	.pwm_write = it5571_pmc_pwm_write,
};

/* ------------------------------------------------------------ models --- */

static const struct it5571_model it5571_idx6011_pro = {
	.access = &it5571_ecram, .fans = 4, .tachs = 4,
	.tach = 0x34, .mode = 0xb0, .duty = 0xb1,
};

static const struct it5571_model it5571_idx6011 = {
	.access = &it5571_ecram, .fans = 2, .tachs = 2,
	.tach = 0x96, .mode = 0x9c, .duty = 0x9d,
};

static const struct it5571_model it5571_n5 = {
	.access = &it5571_pmc, .fans = 4, .tachs = 3,
};

/* ------------------------------------------------------------- hwmon --- */

static int it5571_read(struct device *dev, enum hwmon_sensor_types type,
		       u32 attr, int channel, long *val)
{
	struct it5571_data *data = dev_get_drvdata(dev);
	const struct it5571_access *a = data->model->access;
	int err;

	mutex_lock(&data->lock);
	switch (type) {
	case hwmon_fan:
		err = a->fan_read(data, channel, val);
		break;
	case hwmon_pwm:
		err = a->pwm_read(data, attr, channel, val);
		break;
	default:
		err = -EOPNOTSUPP;
	}
	mutex_unlock(&data->lock);
	return err;
}

static int it5571_write(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long val)
{
	struct it5571_data *data = dev_get_drvdata(dev);
	int err;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;
	/* 1 manual, 2 the EC's curve; there is no 0, full speed. */
	if (attr == hwmon_pwm_enable ? (val != 1 && val != 2)
				     : (val < 0 || val > 255))
		return -EINVAL;

	mutex_lock(&data->lock);
	err = data->model->access->pwm_write(data, attr, channel, val);
	mutex_unlock(&data->lock);
	return err;
}

static umode_t it5571_is_visible(const void *drvdata,
				 enum hwmon_sensor_types type,
				 u32 attr, int channel)
{
	const struct it5571_data *data = drvdata;

	/* Four channels declared, as many shown as the model has fans. */
	if (channel >= data->model->fans)
		return 0;

	switch (type) {
	case hwmon_fan:
		return channel < data->model->tachs ? 0444 : 0;
	case hwmon_pwm:
		return 0644;
	default:
		return 0;
	}
}

static const struct hwmon_channel_info *it5571_info[] = {
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT, HWMON_F_INPUT,
			   HWMON_F_INPUT, HWMON_F_INPUT),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE),
	NULL
};

static const struct hwmon_ops it5571_ops = {
	.is_visible = it5571_is_visible,
	.read = it5571_read,
	.write = it5571_write,
};

static const struct hwmon_chip_info it5571_chip_info = {
	.ops = &it5571_ops,
	.info = it5571_info,
};

static int it5571_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct it5571_data *data;
	struct device *hwmon;
	int err;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	mutex_init(&data->lock);
	data->model = it5571_model;

	err = data->model->access->probe(dev, data);
	if (err)
		return err;

	hwmon = devm_hwmon_device_register_with_info(dev, DRVNAME, data,
						     &it5571_chip_info, NULL);
	return PTR_ERR_OR_ZERO(hwmon);
}

static struct platform_driver it5571_driver = {
	.driver = {
		.name = DRVNAME,
	},
	.probe = it5571_probe,
};

static const struct dmi_system_id it5571_dmi_table[] __initconst = {
	/* The Pro first: "iDX6011" alone matches it too. */
	{
		.ident = "UGREEN iDX6011 Pro",
		.matches = {
			DMI_MATCH(DMI_PRODUCT_NAME, "iDX6011 Pro"),
		},
		.driver_data = (void *)&it5571_idx6011_pro,
	},
	{
		.ident = "UGREEN iDX6011 Pro, by board",
		.matches = {
			DMI_MATCH(DMI_BOARD_NAME, "iDX6011 Pro"),
		},
		.driver_data = (void *)&it5571_idx6011_pro,
	},
	{
		.ident = "UGREEN iDX6011",
		.matches = {
			DMI_MATCH(DMI_PRODUCT_NAME, "iDX6011"),
		},
		.driver_data = (void *)&it5571_idx6011,
	},
	{
		.ident = "UGREEN iDX6011, by board",
		.matches = {
			DMI_MATCH(DMI_BOARD_NAME, "iDX6011"),
		},
		.driver_data = (void *)&it5571_idx6011,
	},
	/* The N5's board is F8NAA, as the Pro's mostly is; the Air's F8NAB. */
	{
		.ident = "Minisforum N5, by board",
		.matches = {
			DMI_MATCH(DMI_BOARD_NAME, "F8NA"),
		},
		.driver_data = (void *)&it5571_n5,
	},
	{
		.ident = "Minisforum N5",
		.matches = {
			DMI_MATCH(DMI_SYS_VENDOR, "Micro Computer"),
			DMI_MATCH(DMI_PRODUCT_NAME, "N5"),
		},
		.driver_data = (void *)&it5571_n5,
	},
	{ }
};
MODULE_DEVICE_TABLE(dmi, it5571_dmi_table);

/*
 * The product name as the firmware has it. Under DSM, redpill's firmware
 * update blocker overwrites the kernel's copy -- what dmi_get_system_info()
 * and dmi_first_match() read -- with "Synoden", for as long as DSM runs,
 * and no product name in the table above would ever match. It leaves the
 * SMBIOS table alone, so the name is taken from there, from System
 * Information's string at 0x05; the board name it does not touch.
 */
static char it5571_product[80] __initdata;

static void __init it5571_dmi_decode(const struct dmi_header *dm, void *priv)
{
	const char *bp;
	u8 s;

	if (dm->type != DMI_ENTRY_SYSTEM || dm->length <= 0x05 ||
	    it5571_product[0])
		return;
	s = ((const u8 *)dm)[0x05];
	if (!s)
		return;
	/* The strings follow the formatted area, numbered from 1. */
	bp = (const char *)dm + dm->length;
	while (--s && *bp)
		bp += strlen(bp) + 1;
	strscpy(it5571_product, bp, sizeof(it5571_product));
}

/* Whether every field of one table entry matches, as dmi_matches() has it. */
static bool __init it5571_dmi_matches(const struct dmi_system_id *d)
{
	const struct dmi_strmatch *m;
	const char *v;
	int i;

	for (i = 0; i < ARRAY_SIZE(d->matches); i++) {
		m = &d->matches[i];
		if (m->slot == DMI_NONE)
			break;
		v = m->slot == DMI_PRODUCT_NAME ? it5571_product
						: dmi_get_system_info(m->slot);
		if (!v)
			return false;
		if (m->exact_match ? strcmp(v, m->substr) : !strstr(v, m->substr))
			return false;
	}
	return true;
}

/* dmi_first_match(), with the product name from the table. */
static const struct dmi_system_id * __init it5571_dmi_match(void)
{
	const struct dmi_system_id *d;
	const char *v;

	if (dmi_walk(it5571_dmi_decode, NULL) || !it5571_product[0]) {
		v = dmi_get_system_info(DMI_PRODUCT_NAME);
		strscpy(it5571_product, v ?: "", sizeof(it5571_product));
	}

	for (d = it5571_dmi_table; d->matches[0].slot != DMI_NONE; d++)
		if (it5571_dmi_matches(d))
			return d;
	return NULL;
}

/* The chip ID at a Super I/O config port, 0x2e or 0x4e, ITE's way in. */
static int __init it5571_chipid(int port)
{
	int id;

	if (!request_muxed_region(port, 2, DRVNAME))
		return -EBUSY;
	outb(0x87, port);
	outb(0x01, port);
	outb(0x55, port);
	outb(port == 0x4e ? 0xaa : 0x55, port);
	outb(0x20, port);
	id = inb(port + 1) << 8;
	outb(0x21, port);
	id |= inb(port + 1);
	/* And out of config mode again. */
	outb(0x02, port);
	outb(0x02, port + 1);
	release_region(port, 2);
	return id;
}

static struct platform_device *it5571_pdev;

static int __init it5571_init(void)
{
	const struct dmi_system_id *id;
	int err;

	/* DMI first: no port is touched on a machine no model is. */
	id = it5571_dmi_match();
	if (!id)
		return -ENODEV;
	if (it5571_chipid(0x2e) != IT5571_CHIPID &&
	    it5571_chipid(0x4e) != IT5571_CHIPID)
		return -ENODEV;
	it5571_model = id->driver_data;

	err = platform_driver_register(&it5571_driver);
	if (err)
		return err;

	it5571_pdev = platform_device_register_simple(DRVNAME, -1, NULL, 0);
	if (IS_ERR(it5571_pdev)) {
		platform_driver_unregister(&it5571_driver);
		return PTR_ERR(it5571_pdev);
	}

	/*
	 * Probed as it was registered: no driver bound means the EC did not
	 * answer, and a module with nothing to drive is not kept loaded.
	 */
	if (!it5571_pdev->dev.driver) {
		platform_device_unregister(it5571_pdev);
		platform_driver_unregister(&it5571_driver);
		return -ENODEV;
	}
	return 0;
}

static void __exit it5571_exit(void)
{
	platform_device_unregister(it5571_pdev);
	platform_driver_unregister(&it5571_driver);
}

module_init(it5571_init);
module_exit(it5571_exit);

MODULE_DESCRIPTION("Fans on the ITE IT5571 EC: UGREEN iDX6011 and Minisforum N5");
MODULE_LICENSE("GPL");
