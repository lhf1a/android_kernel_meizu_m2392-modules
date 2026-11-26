// SPDX-License-Identifier: GPL-2.0-only
/*
 * Meizu 20 / 20 INFINITY (star / m2392) Type-C SBU UART switch & board GPIO driver
 *
 * Binds to /soc/dummy ("star,dummy"). On normal boots (console=null / ttynull
 * or no hardware UART console), selects the "uart_inactive" pinctrl state
 * (tlmm gpio6 output-high) to disconnect the factory debug UART analog switch
 * from Type-C SBU1/SBU2 so PM8550B Liquid Presence Detection (LPD) measures
 * open-circuit SBU impedance instead of ~26.6 kOhm UART load.
 */

#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>

struct star_dummy_dev {
	struct device *dev;
	struct pinctrl *pinctrl;
	struct pinctrl_state *uart_inactive;
	struct gpio_desc *dummy_gpiod;
	struct proc_dir_entry *proc_dir;
};

static bool star_dummy_should_disable_typec_uart(void)
{
	struct device_node *chosen;
	const char *bootargs = NULL;
	const char *p, *last_val = NULL;
	size_t val_len = 0;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return true;

	if (of_property_read_string(chosen, "bootargs", &bootargs) || !bootargs) {
		of_node_put(chosen);
		return true;
	}

	p = bootargs;
	while ((p = strstr(p, "console=")) != NULL) {
		if (p == bootargs || p[-1] == ' ' || p[-1] == '\t') {
			const char *val = p + strlen("console=");
			const char *end = strpbrk(val, " \t,");

			last_val = val;
			val_len = end ? (size_t)(end - val) : strlen(val);
		}
		p += strlen("console=");
	}

	if (!last_val || val_len == 0 ||
	    (val_len == 4 && !strncmp(last_val, "null", 4)) ||
	    (val_len == 7 && !strncmp(last_val, "ttynull", 7))) {
		of_node_put(chosen);
		return true;
	}

	of_node_put(chosen);
	return false;
}

static int star_dummy_gpio_show(struct seq_file *m, void *v)
{
	struct star_dummy_dev *dmd = m->private;
	int val = dmd->dummy_gpiod ? gpiod_get_raw_value_cansleep(dmd->dummy_gpiod) : -EINVAL;

	seq_printf(m, "%d\n", val);
	return 0;
}

static int star_dummy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct star_dummy_dev *dmd;
	int ret;

	dmd = devm_kzalloc(dev, sizeof(*dmd), GFP_KERNEL);
	if (!dmd)
		return -ENOMEM;

	dmd->dev = dev;
	platform_set_drvdata(pdev, dmd);

	dmd->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(dmd->pinctrl))
		return dev_err_probe(dev, PTR_ERR(dmd->pinctrl), "failed to get pinctrl\n");

	dmd->uart_inactive = pinctrl_lookup_state(dmd->pinctrl, "uart_inactive");
	if (IS_ERR(dmd->uart_inactive)) {
		dev_warn(dev, "could not get uart_inactive pinstate: %ld\n",
			 PTR_ERR(dmd->uart_inactive));
		dmd->uart_inactive = NULL;
	} else if (star_dummy_should_disable_typec_uart()) {
		ret = pinctrl_select_state(dmd->pinctrl, dmd->uart_inactive);
		if (ret)
			dev_err(dev, "Disable uart failed with %d\n", ret);
		else
			dev_info(dev, "Console disabled by type-c\n");
	}

	dmd->dummy_gpiod = devm_gpiod_get_optional(dev, "dummy", GPIOD_IN);
	if (IS_ERR(dmd->dummy_gpiod)) {
		dev_warn(dev, "dummy-gpios request failed: %ld\n", PTR_ERR(dmd->dummy_gpiod));
		dmd->dummy_gpiod = NULL;
	}

	dmd->proc_dir = proc_mkdir("gpio_info", NULL);
	if (dmd->proc_dir)
		proc_create_single_data("gpio53", 0444, dmd->proc_dir,
					star_dummy_gpio_show, dmd);

	return 0;
}

static void star_dummy_remove(struct platform_device *pdev)
{
	struct star_dummy_dev *dmd = platform_get_drvdata(pdev);

	if (dmd && dmd->proc_dir)
		proc_remove(dmd->proc_dir);
}

static const struct of_device_id star_dummy_of_match[] = {
	{ .compatible = "star,dummy" },
	{ }
};
MODULE_DEVICE_TABLE(of, star_dummy_of_match);

static struct platform_driver star_dummy_driver = {
	.probe = star_dummy_probe,
	.remove = star_dummy_remove,
	.driver = {
		.name = "star_dummy",
		.of_match_table = star_dummy_of_match,
	},
};
module_platform_driver(star_dummy_driver);

MODULE_DESCRIPTION("Meizu star Type-C SBU UART switch and GPIO info driver");
MODULE_LICENSE("GPL");
