// SPDX-License-Identifier: GPL-2.0-only















#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "xcharge_notify_subsys.h"

static BLOCKING_NOTIFIER_HEAD(mpower_notifier_head);
static DEFINE_SPINLOCK(plug_lock);
static DEFINE_MUTEX(queue_lifecycle_lock);
static struct workqueue_struct *notify_wq;
static struct delayed_work plug_work;
static struct delayed_work psy_poll_work;
static struct notifier_block psy_nb;
static bool psy_nb_registered;
static unsigned int psy_poll_retries;
static bool plug_status[2];

/* 0=none, 1=USB, 2=wireless. Original .bss starts with no notification. */
static unsigned int last_type;

int register_mpower_notifier(struct notifier_block *nb)
{
	unsigned long flags;
	unsigned int type;
	int ret;

	ret = blocking_notifier_chain_register(&mpower_notifier_head, nb);
	if (ret)
		return ret;

	spin_lock_irqsave(&plug_lock, flags);
	type = plug_status[WLS_PLUG] ? 2 :
		plug_status[USB_PLUG] ? 1 : 0;
	spin_unlock_irqrestore(&plug_lock, flags);

	if (nb && nb->notifier_call) {
		if (type == 2)
			nb->notifier_call(nb, WLS_CHARGING, NULL);
		else if (type == 1)
			nb->notifier_call(nb, WIRE_CHARGING, NULL);
	}
	return 0;
}
EXPORT_SYMBOL(register_mpower_notifier);

int unregister_mpower_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&mpower_notifier_head, nb);
}
EXPORT_SYMBOL(unregister_mpower_notifier);

static void plug_work_fn(struct work_struct *work)
{
	unsigned long flags, event;
	unsigned int type;

	spin_lock_irqsave(&plug_lock, flags);
	type = plug_status[WLS_PLUG] ? 2 :
		plug_status[USB_PLUG] ? 1 : 0;
	spin_unlock_irqrestore(&plug_lock, flags);

	if (type == last_type)
		return;
	if (type == 2)
		event = WLS_CHARGING;
	else if (type == 1)
		event = WIRE_CHARGING;
	else if (last_type == 1)
		event = WIRE_NCHARGING;
	else
		event = WLS_NCHARGING;

	pr_info("xcharge_notify: plug state type=%u event=%lu\n", type, event);
	blocking_notifier_call_chain(&mpower_notifier_head, event, NULL);
	last_type = type;
}

void xcharge_notify_subsys_set_plug_status(
		enum xcharge_notify_subsys_plug_type type, bool plugged)
{
	unsigned long flags;

	if ((unsigned int)type >= PLUG_TYPE_MAX)
		return;
	spin_lock_irqsave(&plug_lock, flags);
	if (notify_wq && plug_status[type] != plugged) {
		plug_status[type] = plugged;
		/* Zero delay, with the last observed pair of USB/wireless states. */
		mod_delayed_work(notify_wq, &plug_work, 0);
	}
	spin_unlock_irqrestore(&plug_lock, flags);
}
EXPORT_SYMBOL(xcharge_notify_subsys_set_plug_status);

static bool xcharge_read_psy_online(const char *name, bool *found)
{
	struct power_supply *psy;
	union power_supply_propval val = { .intval = 0 };
	int ret;

	psy = power_supply_get_by_name(name);
	if (!psy) {
		if (found)
			*found = false;
		return false;
	}
	if (found)
		*found = true;
	ret = power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(psy);
	return !ret && val.intval > 0;
}

static void psy_poll_work_fn(struct work_struct *work)
{
	unsigned long flags;
	bool usb_found = false, ucsi_found = false;
	bool usb_on = xcharge_read_psy_online("usb", &usb_found) ||
		      xcharge_read_psy_online("ucsi-source-psy-pmic_glink.ucsi.01", &ucsi_found);
	bool wls_on = xcharge_read_psy_online("wireless", NULL);

	xcharge_notify_subsys_set_plug_status(USB_PLUG, usb_on);
	xcharge_notify_subsys_set_plug_status(WLS_PLUG, wls_on);

	if ((!usb_found || !ucsi_found) && psy_poll_retries < 15) {
		psy_poll_retries++;
		spin_lock_irqsave(&plug_lock, flags);
		if (notify_wq)
			mod_delayed_work(notify_wq, &psy_poll_work,
					 msecs_to_jiffies(1000));
		spin_unlock_irqrestore(&plug_lock, flags);
	}
}

static int xcharge_psy_notifier_cb(struct notifier_block *nb,
				   unsigned long event, void *ptr)
{
	struct power_supply *psy = ptr;
	unsigned long flags;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;
	if (strcmp(psy->desc->name, "usb") != 0 &&
	    strcmp(psy->desc->name, "wireless") != 0 &&
	    strncmp(psy->desc->name, "ucsi-source-psy-", 16) != 0)
		return NOTIFY_OK;

	spin_lock_irqsave(&plug_lock, flags);
	if (notify_wq)
		mod_delayed_work(notify_wq, &psy_poll_work, 0);
	spin_unlock_irqrestore(&plug_lock, flags);
	return NOTIFY_OK;
}

static int xcharge_notify_start(void)
{
	struct workqueue_struct *wq;
	unsigned long flags;
	int ret;

	mutex_lock(&queue_lifecycle_lock);
	if (notify_wq) {
		mutex_unlock(&queue_lifecycle_lock);
		return 0;
	}
	wq = alloc_ordered_workqueue("xcharge_notify_subsys_wq", WQ_MEM_RECLAIM | WQ_FREEZABLE);
	if (!wq) {
		mutex_unlock(&queue_lifecycle_lock);
		return -ENOMEM;
	}
	spin_lock_irqsave(&plug_lock, flags);
	INIT_DELAYED_WORK(&plug_work, plug_work_fn);
	INIT_DELAYED_WORK(&psy_poll_work, psy_poll_work_fn);
	psy_poll_retries = 0;
	plug_status[0] = false;
	plug_status[1] = false;
	last_type = 0;
	notify_wq = wq;
	spin_unlock_irqrestore(&plug_lock, flags);

	psy_nb.notifier_call = xcharge_psy_notifier_cb;
	ret = power_supply_reg_notifier(&psy_nb);
	if (ret) {
		pr_warn("xcharge_notify: power_supply_reg_notifier failed: %d\n", ret);
		psy_nb_registered = false;
	} else {
		psy_nb_registered = true;
	}
	mod_delayed_work(wq, &psy_poll_work, 0);
	mutex_unlock(&queue_lifecycle_lock);
	return 0;
}

static void xcharge_notify_stop(void)
{
	struct workqueue_struct *wq;
	unsigned long flags;

	mutex_lock(&queue_lifecycle_lock);
	if (psy_nb_registered) {
		power_supply_unreg_notifier(&psy_nb);
		psy_nb_registered = false;
	}
	spin_lock_irqsave(&plug_lock, flags);
	wq = notify_wq;
	notify_wq = NULL;
	spin_unlock_irqrestore(&plug_lock, flags);
	if (wq) {
		cancel_delayed_work_sync(&psy_poll_work);
		cancel_delayed_work_sync(&plug_work);
		destroy_workqueue(wq);
	}
	mutex_unlock(&queue_lifecycle_lock);
}

static int xcharge_notify_probe(struct platform_device *pdev)
{
	return xcharge_notify_start();
}

static void xcharge_notify_remove(struct platform_device *pdev)
{
	xcharge_notify_stop();
}

static const struct of_device_id xcharge_notify_match[] = {
	{ .compatible = "xcharge,notify_subsys" },
	{ }
};
MODULE_DEVICE_TABLE(of, xcharge_notify_match);

static struct platform_driver xcharge_notify_driver = {
	.probe = xcharge_notify_probe,
	.remove = xcharge_notify_remove,
	.driver = {
		.name = "xcharge_notify_subsys",
		.of_match_table = xcharge_notify_match,
	},
};

static int __init xcharge_notify_init(void)
{
	int ret;

	ret = xcharge_notify_start();
	if (ret)
		return ret;
	ret = platform_driver_register(&xcharge_notify_driver);
	if (ret)
		xcharge_notify_stop();
	return ret;
}

static void __exit xcharge_notify_exit(void)
{
	platform_driver_unregister(&xcharge_notify_driver);
	xcharge_notify_stop();
}

module_init(xcharge_notify_init);
module_exit(xcharge_notify_exit);

MODULE_DESCRIPTION("Meizu M2391 power plug notification");
MODULE_LICENSE("GPL v2");
