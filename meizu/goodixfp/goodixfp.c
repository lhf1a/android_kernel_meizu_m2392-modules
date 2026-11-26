// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goodix optical in-display fingerprint platform driver for Meizu 20 INFINITY
 * (m2392), ABI-compatible with Flyme 12.5.1 goodixfp.ko & GF_HAL.
 */

#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netlink.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <net/sock.h>
#include <net/netlink.h>

#define GF_DEV_NAME		"goodix_fp"
#define GF_CHRDEV_NAME		"goodix_fp_spi"
#define GF_INPUT_NAME		"uinput-goodix"
#define GF_CLASS_NAME		"goodix_fp"
#define GF_N_MINORS		32
#define GF_NETLINK_ROUTE	25
#define GF_MAX_MSGSIZE		32
#define GF_WAKELOCK_MS		2000

#define GF_IOC_MAGIC		'g'

struct gf_key {
	u32 key;
	u32 value;
};

struct gf_ioc_chip_info {
	u8 vendor_id;
	u8 mode;
	u8 operation;
	u8 reserved[5];
};

#define GF_IOC_INIT		_IOR(GF_IOC_MAGIC, 0, u8)
#define GF_IOC_EXIT		_IO(GF_IOC_MAGIC, 1)
#define GF_IOC_RESET		_IO(GF_IOC_MAGIC, 2)
#define GF_IOC_ENABLE_IRQ	_IO(GF_IOC_MAGIC, 3)
#define GF_IOC_DISABLE_IRQ	_IO(GF_IOC_MAGIC, 4)
#define GF_IOC_ENABLE_SPI_CLK	_IOW(GF_IOC_MAGIC, 5, u32)
#define GF_IOC_DISABLE_SPI_CLK	_IO(GF_IOC_MAGIC, 6)
#define GF_IOC_ENABLE_POWER	_IO(GF_IOC_MAGIC, 7)
#define GF_IOC_DISABLE_POWER	_IO(GF_IOC_MAGIC, 8)
#define GF_IOC_INPUT_KEY_EVENT	_IOW(GF_IOC_MAGIC, 9, struct gf_key)
#define GF_IOC_ENTER_SLEEP_MODE	_IO(GF_IOC_MAGIC, 10)
#define GF_IOC_GET_FW_INFO	_IOR(GF_IOC_MAGIC, 11, u8)
#define GF_IOC_REMOVE		_IO(GF_IOC_MAGIC, 12)
#define GF_IOC_CHIP_INFO	_IOW(GF_IOC_MAGIC, 13, struct gf_ioc_chip_info)
#define GF_IOC_NAV_EVENT	_IOW(GF_IOC_MAGIC, 14, u32)

enum gf_key_event {
	GF_KEY_NONE = 0,
	GF_KEY_HOME = 1,
	GF_KEY_POWER = 2,
	GF_KEY_MENU = 3,
	GF_KEY_BACK = 4,
	GF_KEY_CAMERA = 5,
};

enum gf_nav_event {
	GF_NAV_NONE = 0,
	GF_NAV_FINGER_UP = 1,
	GF_NAV_FINGER_DOWN = 2,
	GF_NAV_UP = 3,
	GF_NAV_DOWN = 4,
	GF_NAV_LEFT = 5,
	GF_NAV_RIGHT = 6,
	GF_NAV_CLICK = 7,
	GF_NAV_HEAVY = 8,
	GF_NAV_LONG_PRESS = 9,
	GF_NAV_DOUBLE_CLICK = 10,
};

struct gf_key_map {
	unsigned int type;
	unsigned int value;
};

static const struct gf_key_map gf_maps[] = {
	{ EV_KEY, KEY_HOME },       /* 102 */
	{ EV_KEY, KEY_MENU },       /* 139 */
	{ EV_KEY, KEY_BACK },       /* 158 */
	{ EV_KEY, KEY_POWER },      /* 116 */
	{ EV_KEY, KEY_UP },         /* 103 */
	{ EV_KEY, KEY_DOWN },       /* 108 */
	{ EV_KEY, KEY_RIGHT },      /* 106 */
	{ EV_KEY, KEY_LEFT },       /* 105 */
	{ EV_KEY, KEY_CAMERA },     /* 212 */
	{ EV_KEY, KEY_VOLUMEDOWN }, /* 114 */
	{ EV_KEY, KEY_VOLUMEUP },   /* 115 */
	{ EV_KEY, KEY_SEARCH },     /* 217 */
	{ EV_KEY, KEY_CHAT },       /* 216 */
};

struct gf_dev {
	dev_t devt;
	struct list_head device_entry;
	struct platform_device *pdev;
	struct input_dev *input;
	unsigned int users;
	int irq_gpio;
	int reset_gpio;
	int pwr_gpio;
	int irq;
	int irq_enabled;
	u8 is_power_on;
};

static int gf_major;
static struct class *gf_class;
static DECLARE_BITMAP(gf_minors, GF_N_MINORS);
static LIST_HEAD(gf_device_list);
static DEFINE_MUTEX(gf_device_list_lock);
static struct gf_dev gf_instance;
static struct wakeup_source *gf_ws;
static struct sock *gf_nl_sk;
static int gf_nl_pid = -1;

static void gf_sendnlmsg(const char *msg)
{
	struct sk_buff *skb;
	struct nlmsghdr *nlh;
	size_t slen;
	int ret;

	if (!msg || !gf_nl_sk || gf_nl_pid <= 0)
		return;

	skb = alloc_skb(NLMSG_SPACE(GF_MAX_MSGSIZE), GFP_ATOMIC);
	if (!skb) {
		pr_err("goodixfp: alloc_skb error\n");
		return;
	}

	slen = strnlen(msg, GF_MAX_MSGSIZE - 1);
	nlh = nlmsg_put(skb, 0, 0, 0, GF_MAX_MSGSIZE, 0);
	if (!nlh) {
		kfree_skb(skb);
		return;
	}

	NETLINK_CB(skb).portid = 0;
	NETLINK_CB(skb).dst_group = 0;
	memcpy(nlmsg_data(nlh), msg, slen + 1);

	ret = netlink_unicast(gf_nl_sk, skb, gf_nl_pid, MSG_DONTWAIT);
	if (ret < 0)
		pr_err("goodixfp: netlink_unicast failed ret=%d\n", ret);
}

static void gf_nl_data_ready(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;

	if (!skb || skb->len < NLMSG_SPACE(0))
		return;

	nlh = nlmsg_hdr(skb);
	gf_nl_pid = nlh->nlmsg_pid;
}

static int gf_netlink_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = gf_nl_data_ready,
	};

	gf_nl_sk = netlink_kernel_create(&init_net, GF_NETLINK_ROUTE, &cfg);
	if (!gf_nl_sk) {
		pr_err("goodixfp: create netlink socket error\n");
		return -ENOMEM;
	}
	return 0;
}

static void gf_netlink_exit(void)
{
	if (gf_nl_sk) {
		netlink_kernel_release(gf_nl_sk);
		gf_nl_sk = NULL;
	}
}

static int gf_parse_dts(struct gf_dev *gf_dev)
{
	struct device *dev = &gf_dev->pdev->dev;
	struct device_node *np = dev->of_node;
	int rc;

	gf_dev->pwr_gpio = of_get_named_gpio(np, "power_enable", 0);
	if (!gpio_is_valid(gf_dev->pwr_gpio)) {
		dev_err(dev, "goodixfp: PWR GPIO is invalid (%d)\n", gf_dev->pwr_gpio);
		return -EINVAL;
	}
	rc = gpio_request(gf_dev->pwr_gpio, "power_enable");
	if (rc) {
		dev_err(dev, "goodixfp: Failed to request PWR GPIO, rc=%d\n", rc);
		return rc;
	}

	gf_dev->reset_gpio = of_get_named_gpio(np, "fp-gpio-reset", 0);
	if (!gpio_is_valid(gf_dev->reset_gpio)) {
		dev_err(dev, "goodixfp: RESET GPIO is invalid (%d)\n", gf_dev->reset_gpio);
		gpio_free(gf_dev->pwr_gpio);
		gf_dev->pwr_gpio = -EINVAL;
		return -EINVAL;
	}

	gf_dev->irq_gpio = of_get_named_gpio(np, "fp-gpio-irq", 0);
	if (!gpio_is_valid(gf_dev->irq_gpio)) {
		dev_err(dev, "goodixfp: IRQ GPIO is invalid (%d)\n", gf_dev->irq_gpio);
		gpio_free(gf_dev->pwr_gpio);
		gf_dev->pwr_gpio = -EINVAL;
		gf_dev->reset_gpio = -EINVAL;
		return -EINVAL;
	}

	dev_info(dev, "goodixfp: dts pwr=%d reset=%d irq=%d\n",
		 gf_dev->pwr_gpio, gf_dev->reset_gpio, gf_dev->irq_gpio);
	return 0;
}

static void gf_cleanup_gpios(struct gf_dev *gf_dev)
{
	if (gpio_is_valid(gf_dev->irq_gpio)) {
		gpio_free(gf_dev->irq_gpio);
		gf_dev->irq_gpio = -EINVAL;
	}
	if (gpio_is_valid(gf_dev->reset_gpio)) {
		gpio_free(gf_dev->reset_gpio);
		gf_dev->reset_gpio = -EINVAL;
	}
	if (gpio_is_valid(gf_dev->pwr_gpio)) {
		gpio_free(gf_dev->pwr_gpio);
		gf_dev->pwr_gpio = -EINVAL;
	}
}

static int gf_power_on(struct gf_dev *gf_dev)
{
	int rc = 0;

	if (gpio_is_valid(gf_dev->pwr_gpio)) {
		rc = gpio_direction_output(gf_dev->pwr_gpio, 1);
		pr_info("goodixfp: power on result: %d\n", rc);
	}
	msleep(10);
	return rc;
}

static int gf_power_off(struct gf_dev *gf_dev)
{
	int rc = 0;

	if (gpio_is_valid(gf_dev->pwr_gpio)) {
		rc = gpio_direction_output(gf_dev->pwr_gpio, 0);
		pr_info("goodixfp: power off result: %d\n", rc);
	}
	return rc;
}

static int gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms)
{
	if (!gf_dev || !gpio_is_valid(gf_dev->reset_gpio))
		return -EINVAL;

	gpio_direction_output(gf_dev->reset_gpio, 0);
	udelay(3000);
	gpio_set_value(gf_dev->reset_gpio, 1);
	if (delay_ms)
		mdelay(delay_ms);
	return 0;
}

static void gf_enable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		pr_debug("goodixfp: IRQ already enabled\n");
	} else {
		enable_irq(gf_dev->irq);
		gf_dev->irq_enabled = 1;
	}
}

static void gf_disable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		gf_dev->irq_enabled = 0;
		disable_irq(gf_dev->irq);
	} else {
		pr_debug("goodixfp: IRQ already disabled\n");
	}
}

static irqreturn_t gf_irq_handler(int irq, void *handle)
{
	char msg[2] = { 1, 0 };

	if (gf_ws)
		pm_wakeup_ws_event(gf_ws, GF_WAKELOCK_MS, false);
	gf_sendnlmsg(msg);
	return IRQ_HANDLED;
}

static void gf_nav_event_input(struct gf_dev *gf_dev, u32 nav_event)
{
	unsigned int key = 0;

	switch (nav_event) {
	case GF_NAV_FINGER_DOWN:
	case GF_NAV_FINGER_UP:
		return;
	case GF_NAV_UP:
		key = KEY_UP;
		break;
	case GF_NAV_DOWN:
		key = KEY_DOWN;
		break;
	case GF_NAV_LEFT:
		key = KEY_LEFT;
		break;
	case GF_NAV_RIGHT:
		key = KEY_RIGHT;
		break;
	case GF_NAV_CLICK:
		key = KEY_VOLUMEDOWN;
		break;
	case GF_NAV_HEAVY:
		key = KEY_CHAT;
		break;
	case GF_NAV_DOUBLE_CLICK:
		key = KEY_VOLUMEUP;
		break;
	case GF_NAV_LONG_PRESS:
		key = KEY_SEARCH;
		break;
	default:
		pr_warn("goodixfp: unknown nav event: %u\n", nav_event);
		break;
	}

	if (gf_dev->input) {
		input_report_key(gf_dev->input, key, 1);
		input_sync(gf_dev->input);
		input_report_key(gf_dev->input, key, 0);
		input_sync(gf_dev->input);
	}
}

static void gf_kernel_key_input(struct gf_dev *gf_dev, const struct gf_key *gf_key)
{
	unsigned int key;

	switch (gf_key->key) {
	case GF_KEY_HOME:
		key = KEY_HOME;
		break;
	case GF_KEY_POWER:
		key = KEY_POWER;
		break;
	case GF_KEY_CAMERA:
		key = KEY_CAMERA;
		break;
	default:
		key = gf_key->key;
		break;
	}

	if (!gf_dev->input)
		return;

	if (gf_key->key == GF_KEY_CAMERA || gf_key->key == GF_KEY_POWER) {
		if (gf_key->value == 1) {
			input_report_key(gf_dev->input, key, 1);
			input_sync(gf_dev->input);
			input_report_key(gf_dev->input, key, 0);
			input_sync(gf_dev->input);
		}
	} else if (gf_key->key == GF_KEY_HOME) {
		input_report_key(gf_dev->input, key, gf_key->value ? 1 : 0);
		input_sync(gf_dev->input);
	}
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf_dev = &gf_instance;
	struct gf_key gf_key;
	struct gf_ioc_chip_info info;
	u8 netlink_route = GF_NETLINK_ROUTE;
	u32 nav_event = 0;
	int retval = 0;

	if (_IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENODEV;

	if ((_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) &&
	    !access_ok((void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;

	if (!gf_dev->is_power_on) {
		if (cmd != GF_IOC_ENABLE_POWER && cmd != GF_IOC_DISABLE_POWER) {
			pr_debug("goodixfp: cmd %u while sensor powered off\n", _IOC_NR(cmd));
			return -ENODEV;
		}
	}

	switch (cmd) {
	case GF_IOC_INIT:
		if (copy_to_user((void __user *)arg, &netlink_route, sizeof(u8)))
			retval = -EFAULT;
		break;
	case GF_IOC_EXIT:
	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
	case GF_IOC_ENTER_SLEEP_MODE:
	case GF_IOC_GET_FW_INFO:
	case GF_IOC_REMOVE:
		break;
	case GF_IOC_RESET:
		gf_hw_reset(gf_dev, 3);
		break;
	case GF_IOC_ENABLE_IRQ:
		gf_enable_irq(gf_dev);
		break;
	case GF_IOC_DISABLE_IRQ:
		gf_disable_irq(gf_dev);
		break;
	case GF_IOC_ENABLE_POWER:
		if (!gf_dev->is_power_on) {
			gf_power_on(gf_dev);
			gf_dev->is_power_on = 1;
		}
		break;
	case GF_IOC_DISABLE_POWER:
		if (gf_dev->is_power_on) {
			gf_power_off(gf_dev);
			gf_dev->is_power_on = 0;
		}
		break;
	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&gf_key, (void __user *)arg, sizeof(gf_key))) {
			retval = -EFAULT;
			break;
		}
		gf_kernel_key_input(gf_dev, &gf_key);
		break;
	case GF_IOC_NAV_EVENT:
		if (copy_from_user(&nav_event, (void __user *)arg, sizeof(nav_event))) {
			retval = -EFAULT;
			break;
		}
		gf_nav_event_input(gf_dev, nav_event);
		break;
	case GF_IOC_CHIP_INFO:
		if (copy_from_user(&info, (void __user *)arg, sizeof(info))) {
			retval = -EFAULT;
			break;
		}
		pr_info("goodixfp: chip vendor_id=0x%x mode=0x%x op=0x%x\n",
			info.vendor_id, info.mode, info.operation);
		break;
	default:
		pr_warn("goodixfp: unsupported cmd: 0x%x\n", cmd);
		break;
	}

	return retval;
}

#ifdef CONFIG_COMPAT
static long gf_compat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	return gf_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev = NULL;
	int status = -ENXIO;
	int rc;

	mutex_lock(&gf_device_list_lock);
	list_for_each_entry(gf_dev, &gf_device_list, device_entry) {
		if (gf_dev->devt == inode->i_rdev) {
			status = 0;
			break;
		}
	}

	if (status) {
		pr_warn("goodixfp: no device for minor %d\n", iminor(inode));
		mutex_unlock(&gf_device_list_lock);
		return status;
	}

	if (gf_dev->users == 0) {
		rc = gf_parse_dts(gf_dev);
		if (rc) {
			mutex_unlock(&gf_device_list_lock);
			return rc;
		}

		rc = gpio_request(gf_dev->reset_gpio, "fp-gpio-reset");
		if (rc) {
			dev_err(&gf_dev->pdev->dev, "goodixfp: Failed to request RESET GPIO, rc=%d\n", rc);
			gf_cleanup_gpios(gf_dev);
			mutex_unlock(&gf_device_list_lock);
			return rc;
		}
		gpio_direction_output(gf_dev->reset_gpio, 0);

		rc = gpio_request(gf_dev->irq_gpio, "fp-gpio-irq");
		if (rc) {
			dev_err(&gf_dev->pdev->dev, "goodixfp: Failed to request IRQ GPIO, rc=%d\n", rc);
			gf_cleanup_gpios(gf_dev);
			mutex_unlock(&gf_device_list_lock);
			return rc;
		}
		gpio_direction_input(gf_dev->irq_gpio);

		gf_dev->irq = gpio_to_irq(gf_dev->irq_gpio);
		rc = request_threaded_irq(gf_dev->irq, NULL, gf_irq_handler,
					  IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					  "gf", gf_dev);
		if (!rc) {
			irq_set_irq_wake(gf_dev->irq, 1);
			gf_dev->irq_enabled = 0;
			disable_irq(gf_dev->irq);
		} else {
			dev_err(&gf_dev->pdev->dev, "goodixfp: request_threaded_irq(%d) failed: %d\n",
				gf_dev->irq, rc);
		}
	}

	gf_dev->users++;
	filp->private_data = gf_dev;
	nonseekable_open(inode, filp);
	pr_info("goodixfp: opened /dev/%s irq=%d users=%u\n",
		GF_DEV_NAME, gf_dev->irq, gf_dev->users);
	mutex_unlock(&gf_device_list_lock);
	return 0;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev;

	mutex_lock(&gf_device_list_lock);
	gf_dev = filp->private_data;
	filp->private_data = NULL;
	if (gf_dev && gf_dev->users > 0) {
		gf_dev->users--;
		if (gf_dev->users == 0) {
			if (gf_dev->irq > 0) {
				if (gf_dev->irq_enabled) {
					gf_dev->irq_enabled = 0;
					disable_irq(gf_dev->irq);
				}
				free_irq(gf_dev->irq, gf_dev);
				gf_dev->irq = 0;
			}
			gf_dev->is_power_on = 0;
			gf_power_off(gf_dev);
			gf_cleanup_gpios(gf_dev);
		}
	}
	mutex_unlock(&gf_device_list_lock);
	return 0;
}

static const struct file_operations gf_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= gf_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= gf_compat_ioctl,
#endif
	.open		= gf_open,
	.release	= gf_release,
};

static int gf_probe(struct platform_device *pdev)
{
	struct gf_dev *gf_dev = &gf_instance;
	struct device *dev;
	unsigned long minor;
	int status = 0;
	int i;

	INIT_LIST_HEAD(&gf_dev->device_entry);
	gf_dev->pdev = pdev;
	gf_dev->irq_gpio = -EINVAL;
	gf_dev->reset_gpio = -EINVAL;
	gf_dev->pwr_gpio = -EINVAL;
	gf_dev->irq = 0;
	gf_dev->irq_enabled = 0;
	gf_dev->is_power_on = 0;
	gf_dev->users = 0;

	mutex_lock(&gf_device_list_lock);
	minor = find_first_zero_bit(gf_minors, GF_N_MINORS);
	if (minor < GF_N_MINORS) {
		gf_dev->devt = MKDEV(gf_major, minor);
		dev = device_create(gf_class, &pdev->dev, gf_dev->devt,
				    gf_dev, GF_DEV_NAME);
		status = IS_ERR(dev) ? PTR_ERR(dev) : 0;
	} else {
		dev_err(&pdev->dev, "goodixfp: no minor number available\n");
		status = -ENODEV;
	}

	if (!status) {
		set_bit(minor, gf_minors);
		list_add(&gf_dev->device_entry, &gf_device_list);
	} else {
		gf_dev->devt = 0;
	}
	mutex_unlock(&gf_device_list_lock);

	if (status)
		return status;

	gf_dev->input = input_allocate_device();
	if (!gf_dev->input) {
		dev_err(&pdev->dev, "goodixfp: failed to allocate input device\n");
		status = -ENOMEM;
		goto err_dev;
	}

	for (i = 0; i < ARRAY_SIZE(gf_maps); i++)
		input_set_capability(gf_dev->input, gf_maps[i].type, gf_maps[i].value);
	gf_dev->input->name = GF_INPUT_NAME;

	status = input_register_device(gf_dev->input);
	if (status) {
		dev_err(&pdev->dev, "goodixfp: failed to register input device: %d\n", status);
		input_free_device(gf_dev->input);
		gf_dev->input = NULL;
		goto err_dev;
	}

	gf_ws = wakeup_source_register(&pdev->dev, "fp_wakelock");
	dev_info(&pdev->dev, "goodixfp: probed /dev/%s successfully (V1.2.01)\n", GF_DEV_NAME);
	return 0;

err_dev:
	mutex_lock(&gf_device_list_lock);
	list_del(&gf_dev->device_entry);
	device_destroy(gf_class, gf_dev->devt);
	clear_bit(MINOR(gf_dev->devt), gf_minors);
	gf_dev->devt = 0;
	mutex_unlock(&gf_device_list_lock);
	return status;
}

static void gf_remove(struct platform_device *pdev)
{
	struct gf_dev *gf_dev = &gf_instance;

	if (gf_ws) {
		wakeup_source_unregister(gf_ws);
		gf_ws = NULL;
	}
	if (gf_dev->irq > 0) {
		free_irq(gf_dev->irq, gf_dev);
		gf_dev->irq = 0;
	}
	if (gf_dev->input) {
		input_unregister_device(gf_dev->input);
		gf_dev->input = NULL;
	}
	mutex_lock(&gf_device_list_lock);
	if (gf_dev->devt) {
		list_del(&gf_dev->device_entry);
		device_destroy(gf_class, gf_dev->devt);
		clear_bit(MINOR(gf_dev->devt), gf_minors);
		gf_dev->devt = 0;
	}
	if (gf_dev->users == 0)
		gf_cleanup_gpios(gf_dev);
	mutex_unlock(&gf_device_list_lock);
}

static const struct of_device_id gf_of_match[] = {
	{ .compatible = "goodix,fingerprint" },
	{ }
};
MODULE_DEVICE_TABLE(of, gf_of_match);

static struct platform_driver gf_driver = {
	.driver = {
		.name		= GF_DEV_NAME,
		.of_match_table	= gf_of_match,
	},
	.probe	= gf_probe,
	.remove	= gf_remove,
};

static int __init gf_init(void)
{
	int status;

	status = register_chrdev(0, GF_CHRDEV_NAME, &gf_fops);
	if (status < 0) {
		pr_err("goodixfp: failed to register char device: %d\n", status);
		return status;
	}
	gf_major = status;

	gf_class = class_create(GF_CLASS_NAME);
	if (IS_ERR(gf_class)) {
		status = PTR_ERR(gf_class);
		unregister_chrdev(gf_major, GF_CHRDEV_NAME);
		pr_err("goodixfp: failed to create class: %d\n", status);
		return status;
	}

	status = platform_driver_register(&gf_driver);
	if (status < 0) {
		class_destroy(gf_class);
		unregister_chrdev(gf_major, GF_CHRDEV_NAME);
		pr_err("goodixfp: failed to register platform driver: %d\n", status);
		return status;
	}

	status = gf_netlink_init();
	if (status) {
		platform_driver_unregister(&gf_driver);
		class_destroy(gf_class);
		unregister_chrdev(gf_major, GF_CHRDEV_NAME);
		return status;
	}

	pr_info("goodixfp: initialized major=%d netlink=%d\n", gf_major, GF_NETLINK_ROUTE);
	return 0;
}

static void __exit gf_exit(void)
{
	gf_netlink_exit();
	platform_driver_unregister(&gf_driver);
	class_destroy(gf_class);
	unregister_chrdev(gf_major, GF_CHRDEV_NAME);
}

module_init(gf_init);
module_exit(gf_exit);

MODULE_DESCRIPTION("Goodix optical fingerprint driver for m2392 (Linux 6.18)");
MODULE_LICENSE("GPL");
