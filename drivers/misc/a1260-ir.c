// SPDX-License-Identifier: GPL-2.0-only
/* A1260 external IR controller. Preserve the original byte-stream ABI;
 * carrier/pulse encoding belongs in userspace, not in this I2C transport.
 */
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define IR_MAX_BYTES 2048

/* Shipping ARM32 HAL layout, including its explicit two-byte padding. */
struct ir_raw {
	__u16 len;
	__u16 padding;
	__u32 data;
};

struct a1260_ir {
	struct i2c_client *client;
	struct gpio_desc *enable, *reset, *handshake;
	struct miscdevice misc;
	struct mutex lock;
	struct kref refs;
	bool removed, opened;
	unsigned int mode, level;
	u64 tx, rx, errors;
	int last_error;
};

static void ir_free(struct kref *ref)
{
	kfree(container_of(ref, struct a1260_ir, refs));
}

static int ir_open(struct inode *inode, struct file *file)
{
	struct a1260_ir *ir = container_of(file->private_data, struct a1260_ir, misc);
	int ret = 0;

	mutex_lock(&ir->lock);
	if (ir->removed)
		ret = -ENODEV;
	else if (ir->opened)
		ret = -EBUSY;
	else {
		ir->opened = true;
		kref_get(&ir->refs);
		file->private_data = ir;
	}
	mutex_unlock(&ir->lock);
	return ret ?: nonseekable_open(inode, file);
}

static int ir_release(struct inode *inode, struct file *file)
{
	struct a1260_ir *ir = file->private_data;

	mutex_lock(&ir->lock);
	ir->opened = false;
	mutex_unlock(&ir->lock);
	kref_put(&ir->refs, ir_free);
	return 0;
}

static int ir_level(struct a1260_ir *ir, int value)
{
	int ret = gpiod_direction_output(ir->handshake, value);

	if (!ret)
		ir->level = value;
	return ret;
}

static int ir_handshake(struct a1260_ir *ir)
{
	int ret = ir_level(ir, 0);

	if (ret)
		return ret;
	msleep(10);
	ret = ir_level(ir, 1);
	if (!ret)
		msleep(10);
	return ret;
}

/* Called under lock; the GPIO and I2C device lifetimes are protected by remove. */
static int ir_xfer(struct a1260_ir *ir, u8 *data, size_t size, bool receive)
{
	int ret;

	ret = receive ? i2c_master_recv(ir->client, data, size) :
			i2c_master_send(ir->client, data, size);
	if (ret >= 0 && ret != size)
		ret = -EIO;
	if (ret < 0) {
		ir->errors++;
		ir->last_error = ret;
	} else if (receive) {
		ir->rx += ret;
	} else {
		ir->tx += ret;
	}
	return ret;
}

static ssize_t ir_read(struct file *file, char __user *buffer, size_t count,
		       loff_t *pos)
{
	struct a1260_ir *ir = file->private_data;
	u8 *data;
	int ret;

	if (!count)
		return 0;
	if (count > IR_MAX_BYTES)
		return -EMSGSIZE;
	data = kmalloc(count, GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	mutex_lock(&ir->lock);
	if (ir->removed) {
		ret = -ENODEV;
	} else {
		pm_stay_awake(&ir->client->dev);
		ret = ir_xfer(ir, data, count, true);
		pm_relax(&ir->client->dev);
	}
	mutex_unlock(&ir->lock);
	if (ret > 0 && copy_to_user(buffer, data, ret))
		ret = -EFAULT;
	kfree(data);
	return ret;
}

static ssize_t ir_write(struct file *file, const char __user *buffer, size_t count,
			loff_t *pos)
{
	struct a1260_ir *ir = file->private_data;
	u8 *data;
	int ret;

	if (!count)
		return 0;
	if (count > IR_MAX_BYTES)
		return -EMSGSIZE;
	data = memdup_user(buffer, count);
	if (IS_ERR(data))
		return PTR_ERR(data);
	mutex_lock(&ir->lock);
	if (ir->removed) {
		ret = -ENODEV;
		goto out;
	}
	pm_stay_awake(&ir->client->dev);
	ret = ir_handshake(ir);
	if (!ret)
		ret = ir_xfer(ir, data, count, false);
	pm_relax(&ir->client->dev);
out:
	mutex_unlock(&ir->lock);
	kfree(data);
	return ret;
}

static long ir_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct a1260_ir *ir = file->private_data;
	struct ir_raw raw;
	u8 *data = NULL;
	void __user *ptr = NULL;
	u32 level;
	int ret = 0;

	if (cmd == 0x40047207 || cmd == 0x40047208) {
		if (copy_from_user(&raw, (void __user *)arg, sizeof(raw)))
			return -EFAULT;
		if (!raw.len || raw.len > IR_MAX_BYTES ||
		    (cmd == 0x40047208 && raw.len < 2))
			return -EINVAL;
		ptr = u64_to_user_ptr((u64)raw.data);
		data = memdup_user(ptr, raw.len);
		if (IS_ERR(data))
			return PTR_ERR(data);
	}
	mutex_lock(&ir->lock);
	if (ir->removed) {
		ret = -ENODEV;
		goto out;
	}
	pm_stay_awake(&ir->client->dev);
	switch (cmd) {
	case 0x1000:
		ret = ir->mode;
		break;
	case 0x1001:
		if (arg > 1) { ret = -EINVAL; break; }
		if (arg) ret = ir_level(ir, 1);
		else ret = gpiod_direction_input(ir->handshake);
		if (!ret) ir->mode = arg;
		break;
	case 0x40047213:
		ret = gpiod_direction_input(ir->handshake);
		if (!ret) ir->mode = 0;
		break;
	case 0x40047214:
		ret = ir_level(ir, 1);
		if (!ret) ir->mode = 1;
		break;
	case 0x1002:
		ret = gpiod_get_value_cansleep(ir->handshake);
		break;
	case 0x1003:
		if (arg > 1) ret = -EINVAL;
		else ret = ir_level(ir, arg);
		break;
	case 0x1004:
		if (arg > 1) ret = -EINVAL;
		else gpiod_set_value_cansleep(ir->reset, !arg);
		break;
	case 0x80047212:
		ret = gpiod_get_value_cansleep(ir->handshake);
		if (ret < 0) break;
		level = ret;
		ret = copy_to_user((void __user *)arg, &level, sizeof(level)) ? -EFAULT : 0;
		break;
	case 0x40047215:
		ret = ir_level(ir, 0);
		break;
	case 0x40047216:
		ret = ir_handshake(ir);
		break;
	case 0x40047210:
		break;
	case 0x40047206: /* Original USERIR boot selection, not a firmware update. */
		level = ir->level;
		ret = ir_level(ir, 0);
		if (ret) break;
		usleep_range(1000, 1500);
		gpiod_set_value_cansleep(ir->reset, 1);
		msleep(10);
		gpiod_set_value_cansleep(ir->reset, 0);
		msleep(64);
		ret = ir->mode ? ir_level(ir, level) : gpiod_direction_input(ir->handshake);
		break;
	case 0x40047207:
		/* Raw ioctl intentionally does NOT repeat normal-write GPIO handshaking. */
		ret = ir_xfer(ir, data, raw.len, false);
		break;
	case 0x40047208:
		ret = ir_xfer(ir, data, 2, false);
		if (ret < 0) break;
		ret = ir_xfer(ir, data, raw.len, true);
		if (ret > 0 && copy_to_user(ptr, data, ret)) ret = -EFAULT;
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	pm_relax(&ir->client->dev);
out:
	mutex_unlock(&ir->lock);
	kfree(data);
	return ret;
}

static const struct file_operations ir_fops = {
	.owner = THIS_MODULE,
	.open = ir_open,
	.release = ir_release,
	.read = ir_read,
	.write = ir_write,
	.unlocked_ioctl = ir_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = compat_ptr_ioctl,
#endif
};

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct a1260_ir *ir = dev_get_drvdata(dev);
	ssize_t size;

	mutex_lock(&ir->lock);
	size = sysfs_emit(buf, "mode=%u level=%u tx=%llu rx=%llu errors=%llu last_error=%d\n",
		ir->mode, ir->level, ir->tx, ir->rx, ir->errors, ir->last_error);
	mutex_unlock(&ir->lock);
	return size;
}
static DEVICE_ATTR_RO(state);
static struct attribute *ir_attrs[] = { &dev_attr_state.attr, NULL };
ATTRIBUTE_GROUPS(ir);

static int ir_probe(struct i2c_client *client)
{
	struct a1260_ir *ir;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;
	ir = kzalloc(sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;
	kref_init(&ir->refs);
	mutex_init(&ir->lock);
	ir->client = client;
	ir->mode = ir->level = 1;
	i2c_set_clientdata(client, ir);
	ir->enable = devm_gpiod_get(&client->dev, "enable", GPIOD_OUT_LOW);
	if (IS_ERR(ir->enable)) { ret = PTR_ERR(ir->enable); goto fail; }
	ir->handshake = devm_gpiod_get(&client->dev, "handshake", GPIOD_OUT_HIGH);
	if (IS_ERR(ir->handshake)) { ret = PTR_ERR(ir->handshake); goto fail; }
	ir->reset = devm_gpiod_get(&client->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ir->reset)) { ret = PTR_ERR(ir->reset); goto fail; }
	gpiod_set_value_cansleep(ir->enable, 1);
	msleep(10);
	gpiod_set_value_cansleep(ir->reset, 0);
	ret = device_init_wakeup(&client->dev, true);
	if (ret) goto power_off;
	ir->misc = (struct miscdevice) {
		.minor = MISC_DYNAMIC_MINOR, .name = "remote_ctrl_dev",
		.fops = &ir_fops, .parent = &client->dev, .mode = 0600,
	};
	ret = misc_register(&ir->misc);
	if (ret) goto wake_off;
	dev_info(&client->dev, "A1260 IR byte transport at 7-bit address %#x\n", client->addr);
	return 0;
wake_off:
	device_init_wakeup(&client->dev, false);
power_off:
	gpiod_set_value_cansleep(ir->enable, 0);
fail:
	kref_put(&ir->refs, ir_free);
	return dev_err_probe(&client->dev, ret, "Cannot initialize IR transport\n");
}

static void ir_remove(struct i2c_client *client)
{
	struct a1260_ir *ir = i2c_get_clientdata(client);

	misc_deregister(&ir->misc);
	mutex_lock(&ir->lock);
	ir->removed = true;
	gpiod_set_value_cansleep(ir->enable, 0);
	mutex_unlock(&ir->lock);
	device_init_wakeup(&client->dev, false);
	kref_put(&ir->refs, ir_free);
}

static const struct of_device_id ir_of_match[] = {
	{ .compatible = "aic,a1260-ir" }, { }
};
MODULE_DEVICE_TABLE(of, ir_of_match);

static struct i2c_driver ir_driver = {
	.driver = { .name = "a1260-ir", .of_match_table = ir_of_match, .dev_groups = ir_groups },
	.probe = ir_probe,
	.remove = ir_remove,
};
module_i2c_driver(ir_driver);
MODULE_DESCRIPTION("AIC A1260 external infrared controller byte transport");
MODULE_LICENSE("GPL");
