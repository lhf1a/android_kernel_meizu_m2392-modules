// SPDX-License-Identifier: GPL-2.0-only
/*
 * m2392: restore the two charger reporting zones consumed by QTI Thermal 2.0.
 * qcom_battmgr provides the battery thermal zone, not the downstream
 * battery_charger OF sensor provider. The USB connector has a PMIC ADC zone.
 * All temperatures are already in millidegrees C. No charger writes or
 * cooling devices: hardware protection remains with the original zones.
 */
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

struct report_zone {
	const char *name;
	const char *source;
	const char *trip_path;
	struct thermal_zone_device *tz;
	struct thermal_trip trips[2];
	int sample;
	bool owned_elsewhere;
};

static struct report_zone reports[] = {
	{
		.name = "usb-user",
		.source = "usb-therm",
		.trip_path = "/soc/thermal-zones/usb-user/trips/usb-config-high",
	}, {
		.name = "battery-user",
		.source = "battery",
		.trip_path = "/soc/thermal-zones/battery-user/trips/battery-config-high",
	},
};

static int report_temp(struct thermal_zone_device *tz, int *temp)
{
	struct report_zone *r = thermal_zone_device_priv(tz);

	/* Invalid data is suppressed by thermal core, never replaced by 25 C. */
	*temp = READ_ONCE(r->sample);
	return 0;
}

static const struct thermal_zone_device_ops report_ops = {
	.get_temp = report_temp,
};

static const struct thermal_zone_params report_params = {
	.governor_name = "user_space",
	.no_hwmon = true,
};

static int init_trips(struct report_zone *r)
{
	struct device_node *np;
	u32 temp, hyst;
	int ret;

	np = of_find_node_by_path(r->trip_path);
	if (!np)
		return -ENODEV;
	ret = of_property_read_u32(np, "temperature", &temp);
	if (!ret)
		ret = of_property_read_u32(np, "hysteresis", &hyst);
	of_node_put(np);
	if (ret)
		return ret;
	if (temp > INT_MAX || hyst > INT_MAX)
		return -EINVAL;
	r->trips[0].type = THERMAL_TRIP_PASSIVE;
	r->trips[0].temperature = temp;
	r->trips[0].hysteresis = hyst;
	/* QTI ThermalCommon::initThreshold programs slot 1 on monitored zones. */
	r->trips[1].type = THERMAL_TRIP_PASSIVE;
	r->trips[1].temperature = THERMAL_TEMP_INVALID;
	r->trips[1].flags = THERMAL_TRIP_FLAG_RW;
	return 0;
}

/* Never nest zone locks or search the global list inside a get_temp op. */
static int sample_source(const char *name)
{
	struct thermal_zone_device *tz;
	int temp, ret;

	tz = thermal_zone_get_by_name(name);
	if (IS_ERR(tz))
		return THERMAL_TEMP_INVALID;
	ret = thermal_zone_get_temp(tz, &temp);
	put_device(thermal_zone_device(tz));
	return ret ? THERMAL_TEMP_INVALID : temp;
}

static int update_report(struct report_zone *r)
{
	struct thermal_zone_device *tz;
	int temp, ret;

	if (r->owned_elsewhere)
		return 0;

	temp = sample_source(r->source);
	WRITE_ONCE(r->sample, temp);
	if (r->tz) {
		thermal_zone_device_update(r->tz, THERMAL_EVENT_TEMP_SAMPLE);
		return 0;
	}

	/* The PMIC or battery driver can still be probing at vendor_dlkm load. */
	if (temp == THERMAL_TEMP_INVALID)
		return 0;
	tz = thermal_zone_get_by_name(r->name);
	if (!IS_ERR(tz)) {
		put_device(thermal_zone_device(tz));
		r->owned_elsewhere = true;
		return 0;
	}
	if (PTR_ERR(tz) != -ENODEV)
		return PTR_ERR(tz);

	tz = thermal_zone_device_register_with_trips(r->name, r->trips,
			ARRAY_SIZE(r->trips), r, &report_ops, &report_params, 0, 0);
	if (IS_ERR(tz))
		return PTR_ERR(tz);
	ret = thermal_zone_device_enable(tz);
	if (ret) {
		thermal_zone_device_unregister(tz);
		return ret;
	}
	r->tz = tz;
	return 0;
}

static void refresh(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(refresh_work, refresh);

static void refresh(struct work_struct *work)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(reports); i++) {
		int ret = update_report(&reports[i]);

		if (ret)
			pr_warn_once("m2392 thermal: %s not ready (%d)\n",
				     reports[i].name, ret);
	}
	/* Coalesce reads, do not wake an idle CPU or poll during suspend. */
	queue_delayed_work(system_freezable_power_efficient_wq, &refresh_work,
			   round_jiffies_relative(3 * HZ));
}

static void release_zones(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(reports); i++)
		if (reports[i].tz)
			thermal_zone_device_unregister(reports[i].tz);
}

static int __init m2392_thermal_init(void)
{
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("qcom,kalama"))
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(reports); i++) {
		ret = init_trips(&reports[i]);
		if (!ret)
			ret = update_report(&reports[i]);
		if (ret) {
			release_zones();
			return ret;
		}
	}
	if (!reports[0].owned_elsewhere || !reports[1].owned_elsewhere)
		queue_delayed_work(system_freezable_power_efficient_wq,
				   &refresh_work, HZ);
	return 0;
}

static void __exit m2392_thermal_exit(void)
{
	cancel_delayed_work_sync(&refresh_work);
	release_zones();
}

module_init(m2392_thermal_init);
module_exit(m2392_thermal_exit);
MODULE_DESCRIPTION("Meizu m2392 USB and battery thermal reporting zones");
MODULE_LICENSE("GPL");
