#include <dm.h>
#include <i2c.h>
#include <linux/delay.h>
#include <linux/printk.h>
#include <power/pmic.h>
#include <power/max17320_fg.h>
#include <errno.h>

static int max17320_reg_count(struct udevice *dev)
{
	return MAX17320_NUM_OF_REGS;
}

static int max17320_write(struct udevice *dev, uint reg, const uint8_t *buff,
		int len)
{
	uint8_t data[2] = {0};
	int ret;

	// Unlock Write mode
	ret = dm_i2c_read(dev, max1730x_regs[COMMSTAT_REG], data, 2);

	data[0] &= 0x06;
	data[1] &= 0xFF;

	ret = dm_i2c_write(dev, max1730x_regs[COMMSTAT_REG], data, 2);
	ret = dm_i2c_write(dev, max1730x_regs[COMMSTAT_REG], data, 2);

	ret = dm_i2c_write(dev, max1730x_regs[reg], buff, len);
	if (ret)
		pr_err("write error to device: %p register: %#x!\n", dev, reg);

	// lock Write mode
	data[0] |= 0xF9;
	data[1] |= 0x00;
	ret = dm_i2c_write(dev, max1730x_regs[COMMSTAT_REG], data, 2);
	ret = dm_i2c_write(dev, max1730x_regs[COMMSTAT_REG], data, 2);

	return ret;
}

static int max17320_read(struct udevice *dev, uint reg, uint8_t *buff, int len)
{
	int ret;

	ret = dm_i2c_read(dev, max1730x_regs[reg], buff, len);
	if (ret)
		pr_err("read error from device: %p register: %#x!\n", dev, reg);
	return ret;
}

#define MAX17320_READ_RETRIES		3
#define MAX17320_RETRY_DELAY_MS		1

static int max17320_probe(struct udevice *dev)
{
	u16 val;
	int ret;
	int i;

	// Check for the device; retry in case it NAKs
	for (i = 0; i < MAX17320_READ_RETRIES; i++) {
		ret = max17320_read(dev, VERSION_REG, (uint8_t *)&val, 2);
		if (!ret)
			break;

		debug("max17320 VERSION_REG read attempt %d/%d failed: %d\n",
		      i + 1, MAX17320_READ_RETRIES, ret);

		if (i < MAX17320_READ_RETRIES - 1)
			mdelay(MAX17320_RETRY_DELAY_MS);
	}

	if (ret) {
		debug("max17320 VERSION_REG read failed after %d attempts\n",
		      MAX17320_READ_RETRIES);
		return -ENODEV;
	}

	if (val != 0x4209 && val != 0x420A && val != 0x420B) {
		debug("max17320 unknown VERSION_REG 0x%04x\n", val);
		return -ENODEV;
	}

	return 0;
}
static struct dm_pmic_ops max17320_ops = {
	.reg_count = max17320_reg_count,
	.read	= max17320_read,
	.write	= max17320_write,
};

static const struct udevice_id max17320_ids[] = {
	{ .compatible = "maxim,max17320" },
	{ },
};

U_BOOT_DRIVER(pmic_max17320) = {
	.name     = "max17320_fg",
	.id       = UCLASS_PMIC,
	.of_match = max17320_ids,
	.ops      = &max17320_ops,
	.probe    = max17320_probe,
};
