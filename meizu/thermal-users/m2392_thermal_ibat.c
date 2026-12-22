// SPDX-License-Identifier: GPL-2.0-only
/*
 * m2392: QTI Thermal HAL uses writable trip 1. The physical IBAT zones
 * have only trip 0, and changing their trips programs the PMIC. Provide
 * a separate software event zone. It does not replace the BCL comparator,
 * IRQ handling, or any cooling device. All readings are signed mA.
 */
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#define SOURCE_NAME "pm8550b-ibat-lvl0"
#define REPORT_NAME "pm8550b-ibat-hal0"

static struct thermal_zone_device *report;
static int sample_ma = THERMAL_TEMP_INVALID;

/* The thermal core calls this with the zone lock held, sometimes also
 * thermal_list_lock. Never look up or lock the BCL zone from here.
 */
static int report_get_temp(struct thermal_zone_device *tz, int *temp)
{
	*temp = READ_ONCE(sample_ma);
	return 0;
}

static const struct thermal_zone_device_ops report_ops = {
	.get_temp = report_get_temp,
};

static const struct thermal_zone_params report_params = {
	.governor_name = "user_space",
	.no_hwmon = true,
};

/* Copy the passive level as read-only metadata, never its flags or priv. */
static int copy_trip(struct thermal_trip *src, void *data)
{
	struct thermal_trip *dst = data;

	if (src->type != THERMAL_TRIP_PASSIVE || src->temperature <= 0)
		return -EINVAL;
	if (dst->temperature == THERMAL_TEMP_INVALID) {
		dst->temperature = src->temperature;
		dst->hysteresis = src->hysteresis;
	}
	return 0;
}

static int start_report(struct thermal_zone_device *source)
{
	struct thermal_trip trips[] = {
		{ .type = THERMAL_TRIP_PASSIVE, .temperature = THERMAL_TEMP_INVALID },
		{ .type = THERMAL_TRIP_PASSIVE, .temperature = THERMAL_TEMP_INVALID,
		  .flags = THERMAL_TRIP_FLAG_RW },
	};
	struct thermal_zone_device *tz;
	int ret;

	tz = thermal_zone_get_by_name(REPORT_NAME);
	if (!IS_ERR(tz)) {
		put_device(thermal_zone_device(tz));
		return -EEXIST;
	}
	if (PTR_ERR(tz) != -ENODEV)
		return PTR_ERR(tz);
	ret = thermal_zone_for_each_trip(source, copy_trip, &trips[0]);
	if (ret)
		return ret;
	if (trips[0].temperature == THERMAL_TEMP_INVALID)
		return -ENODATA;

	tz = thermal_zone_device_register_with_trips(REPORT_NAME, trips,
			ARRAY_SIZE(trips), NULL, &report_ops, &report_params, 0, 0);
	if (IS_ERR(tz))
		return PTR_ERR(tz);
	ret = thermal_zone_device_enable(tz);
	if (ret) {
		thermal_zone_device_unregister(tz);
		return ret;
	}
	report = tz;
	return 0;
}

static int sample(void)
{
	struct thermal_zone_device *source;
	int ma, ret;

	source = thermal_zone_get_by_name(SOURCE_NAME);
	if (IS_ERR(source)) {
		WRITE_ONCE(sample_ma, THERMAL_TEMP_INVALID);
		return PTR_ERR(source);
	}
	ret = thermal_zone_get_temp(source, &ma);
	WRITE_ONCE(sample_ma, ret ? THERMAL_TEMP_INVALID : ma);
	if (!ret && !report)
		ret = start_report(source);
	else if (!ret)
		thermal_zone_device_update(report, THERMAL_EVENT_TEMP_SAMPLE);
	put_device(thermal_zone_device(source));
	return ret;
}

/* Wake no idle CPU for telemetry. Increase sampling near the HAL warning
 * band only; BCL's hardware protection works independently of this timer.
 */
static void refresh(struct work_struct *work);
static DECLARE_DEFERRABLE_WORK(refresh_work, refresh);

static void refresh(struct work_struct *work)
{
	unsigned long delay;
	int ret = sample();

	if (ret && ret != -ENODEV && ret != -EAGAIN)
		pr_warn_once("m2392 IBAT: sensor unavailable (%d)\n", ret);
	delay = READ_ONCE(sample_ma) >= 8000 ? msecs_to_jiffies(250) : HZ;
	queue_delayed_work(system_freezable_power_efficient_wq,
			   &refresh_work, delay);
}

static int __init m2392_ibat_init(void)
{
	struct device_node *np;
	int ret;

	if (!of_machine_is_compatible("qcom,kalama"))
		return -ENODEV;
	np = of_find_node_by_path("/soc/thermal-zones/" SOURCE_NAME);
	if (!np)
		return -ENODEV;
	of_node_put(np);

	/* The BCL device can still be probing during modules.load. */
	ret = sample();
	if (ret && ret != -ENODEV && ret != -EAGAIN && ret != -ENODATA)
		return ret;
	queue_delayed_work(system_freezable_power_efficient_wq, &refresh_work, HZ);
	return 0;
}

static void __exit m2392_ibat_exit(void)
{
	cancel_delayed_work_sync(&refresh_work);
	if (report)
		thermal_zone_device_unregister(report);
}

module_init(m2392_ibat_init);
module_exit(m2392_ibat_exit);
MODULE_DESCRIPTION("Meizu m2392 independent IBAT thermal reporting trips");
MODULE_LICENSE("GPL");
