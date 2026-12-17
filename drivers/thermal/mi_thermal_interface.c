// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/soc/qcom/panel_event_notifier.h>
#include <linux/workqueue.h>

#include "../power/supply/qti_battery_charger.h"
#include "thermal_core.h"

#define THERMAL_MESSAGE_SIZE 128

struct thermal_value {
	struct device_attribute attribute;
	int value;
};

struct thermal_text {
	struct device_attribute attribute;
	char value[THERMAL_MESSAGE_SIZE];
};

struct thermal_cpu_limit {
	struct cpufreq_policy *policy;
	struct freq_qos_request request;
	unsigned int *freqs;
	unsigned int count;
};

static DEFINE_MUTEX(thermal_text_lock);
static DEFINE_MUTEX(cpu_limits_lock);
static struct thermal_cpu_limit *cpu_limits;
static struct device *message_device;
static struct device *powersave_device;
static struct device_node *thermal_message_node;
static const char *board_sensor = "invalid";
static bool screen_state;

static ssize_t thermal_value_show(struct device *dev,
				  struct device_attribute *attribute, char *buf)
{
	struct thermal_value *entry = container_of(attribute, struct thermal_value,
						    attribute);

	return sysfs_emit(buf, "%d\n", READ_ONCE(entry->value));
}

static ssize_t thermal_value_store(struct device *dev,
				   struct device_attribute *attribute,
				   const char *buf, size_t count)
{
	struct thermal_value *entry = container_of(attribute, struct thermal_value,
						    attribute);

	WRITE_ONCE(entry->value, (int)simple_strtol(buf, NULL, 10));
	return count;
}

#define THERMAL_VALUE(name, initial) \
	static struct thermal_value thermal_attr_##name = { \
		.attribute = __ATTR(name, 0664, thermal_value_show, thermal_value_store), \
		.value = initial, \
	}

THERMAL_VALUE(balance_mode, 0);
THERMAL_VALUE(board_sensor_temp_comp, 0);
THERMAL_VALUE(boot_complete, 0);
THERMAL_VALUE(charger_temp, -1);
THERMAL_VALUE(cpu_nolimit_temp, 0);
THERMAL_VALUE(display_therm_temp, 0);
THERMAL_VALUE(flash_state, 0);
THERMAL_VALUE(market_download_limit, 0);
THERMAL_VALUE(modem_level, 0);
THERMAL_VALUE(modem_limit, 0);
THERMAL_VALUE(ntn_limit, 0);
THERMAL_VALUE(poor_modem_limit, 0);
THERMAL_VALUE(power_level, -1);
THERMAL_VALUE(powersave_mode, -1);
THERMAL_VALUE(temp_state, 0);
THERMAL_VALUE(thermal_max_brightness, 0);
THERMAL_VALUE(torch_level, 0);
THERMAL_VALUE(torch_real_level, -1);
THERMAL_VALUE(voice_limit, 0);
THERMAL_VALUE(wifi_limit, 0);

static ssize_t thermal_text_show(struct device *dev,
				 struct device_attribute *attribute, char *buf)
{
	struct thermal_text *entry = container_of(attribute, struct thermal_text,
						   attribute);
	ssize_t count;

	mutex_lock(&thermal_text_lock);
	count = sysfs_emit(buf, "%s", entry->value);
	mutex_unlock(&thermal_text_lock);
	return count;
}

static ssize_t thermal_text_store(struct device *dev,
				  struct device_attribute *attribute,
				  const char *buf, size_t count)
{
	struct thermal_text *entry = container_of(attribute, struct thermal_text,
						   attribute);
	size_t len = min(count, sizeof(entry->value) - 1);

	mutex_lock(&thermal_text_lock);
	memcpy(entry->value, buf, len);
	entry->value[len] = '\0';
	mutex_unlock(&thermal_text_lock);
	return count;
}

#define THERMAL_TEXT(name, store) \
	static struct thermal_text thermal_attr_##name = { \
		.attribute = __ATTR(name, 0664, thermal_text_show, store), \
	}

static ssize_t board_sensor_temp_store(struct device *dev,
				       struct device_attribute *attribute,
				       const char *buf, size_t count)
{
	int temp = simple_strtol(buf, NULL, 10);

	thermal_text_store(dev, attribute, buf, count);
	charger_notifier_call_chain(THERMAL_BOARD_TEMP, temp / 100);
	return count;
}

THERMAL_TEXT(ambient_sensor_temp, thermal_text_store);
THERMAL_TEXT(board_sensor_temp, board_sensor_temp_store);
THERMAL_TEXT(board_sensor_second_temp, thermal_text_store);
THERMAL_TEXT(board_sensor_other_temp, thermal_text_store);
static struct thermal_text thermal_attr_boost = {
	.attribute = __ATTR(boost, 0644, thermal_text_show, thermal_text_store),
};

static ssize_t board_sensor_show(struct device *dev,
				 struct device_attribute *attribute, char *buf)
{
	return sysfs_emit(buf, "%s", board_sensor);
}
static DEVICE_ATTR(board_sensor, 0664, board_sensor_show, NULL);

static ssize_t ambient_sensor_show(struct device *dev,
				   struct device_attribute *attribute, char *buf)
{
	return sysfs_emit(buf, "ABT-SENSOR");
}
static DEVICE_ATTR(ambient_sensor, 0664, ambient_sensor_show, NULL);

static int sconfig = -1;

static ssize_t sconfig_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(sconfig));
}

static ssize_t sconfig_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	int scene = simple_strtol(buf, NULL, 10);

	WRITE_ONCE(sconfig, scene);
	charger_notifier_call_chain(THERMAL_SCENE, scene);
	return count;
}
static DEVICE_ATTR(sconfig, 0664, sconfig_show, sconfig_store);

static ssize_t screen_state_show(struct device *dev,
				  struct device_attribute *attribute, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(screen_state));
}
static DEVICE_ATTR(screen_state, 0664, screen_state_show, NULL);

static int thermal_panel_event(struct notifier_block *observer,
			       unsigned long tag, void *event)
{
	struct panel_event_notification *notification = event;
	bool active;

	if (tag != PANEL_EVENT_NOTIFICATION_PRIMARY || !notification ||
	    notification->notif_data.early_trigger)
		return NOTIFY_DONE;

	switch (notification->notif_type) {
	case DRM_PANEL_EVENT_UNBLANK:
		active = true;
		break;
	case DRM_PANEL_EVENT_BLANK:
	case DRM_PANEL_EVENT_BLANK_LP:
		active = false;
		break;
	default:
		return NOTIFY_DONE;
	}

	if (xchg(&screen_state, active) != active)
		sysfs_notify(&message_device->kobj, NULL, "screen_state");
	return NOTIFY_OK;
}

static struct notifier_block thermal_panel_observer = {
	.notifier_call = thermal_panel_event,
};

static int usb_online;

static void update_usb_online(struct work_struct *work)
{
	union power_supply_propval online;
	struct power_supply *usb;
	int ret;

	usb = power_supply_get_by_name("usb");
	if (!usb)
		return;
	ret = power_supply_get_property(usb, POWER_SUPPLY_PROP_ONLINE, &online);
	power_supply_put(usb);
	if (ret)
		return;
	WRITE_ONCE(usb_online, online.intval);
	sysfs_notify(&message_device->kobj, NULL, "usb_online");
}
static DECLARE_WORK(usb_online_work, update_usb_online);

static ssize_t usb_online_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(usb_online));
}
static DEVICE_ATTR(usb_online, 0664, usb_online_show, NULL);

static int thermal_usb_event(struct notifier_block *observer,
			     unsigned long event, void *data)
{
	struct power_supply *supply = data;

	if (!strcmp(supply->desc->name, "usb"))
		schedule_work(&usb_online_work);
	return NOTIFY_OK;
}

static struct notifier_block thermal_usb_observer = {
	.notifier_call = thermal_usb_event,
};

static bool __init cache_cpu_policy(unsigned int cpu, struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *entry;
	struct thermal_cpu_limit *limit = &cpu_limits[cpu];
	unsigned int index = 0, highest = 0;
	unsigned int *freqs = NULL;
	int count;

	down_read(&policy->rwsem);
	if (policy->cpu != cpu || !policy->freq_table)
		goto unlock;
	count = cpufreq_table_count_valid_entries(policy);
	if (count <= 0)
		goto unlock;
	freqs = kcalloc(count, sizeof(*freqs), GFP_KERNEL);
	if (!freqs)
		goto unlock;
	cpufreq_for_each_valid_entry(entry, policy->freq_table) {
		freqs[index++] = entry->frequency;
		highest = max(highest, entry->frequency);
	}
unlock:
	up_read(&policy->rwsem);
	if (!freqs)
		return false;
	if (freq_qos_add_request(&policy->constraints, &limit->request,
				 FREQ_QOS_MAX, highest) < 0) {
		kfree(freqs);
		return false;
	}
	limit->policy = policy;
	limit->freqs = freqs;
	limit->count = index;
	return true;
}

static void release_cpu_limit(struct thermal_cpu_limit *limit)
{
	if (!limit->policy)
		return;

	freq_qos_remove_request(&limit->request);
	kfree(limit->freqs);
	cpufreq_cpu_put(limit->policy);
	limit->policy = NULL;
	limit->freqs = NULL;
	limit->count = 0;
}

static int thermal_cpu_policy_event(struct notifier_block *nb, unsigned long event,
				   void *data)
{
	struct cpufreq_policy *policy = data;
	unsigned int cpu;

	if (event != CPUFREQ_REMOVE_POLICY)
		return NOTIFY_DONE;

	mutex_lock(&cpu_limits_lock);
	for_each_possible_cpu(cpu) {
		if (cpu_limits[cpu].policy == policy) {
			release_cpu_limit(&cpu_limits[cpu]);
			break;
		}
	}
	mutex_unlock(&cpu_limits_lock);
	return NOTIFY_OK;
}

static struct notifier_block thermal_cpu_policy_notifier = {
	.notifier_call = thermal_cpu_policy_event,
};

static int __init cache_cpu_limits(void)
{
	struct cpufreq_policy *policy;
	unsigned int cpu;
	int ret;

	ret = cpufreq_register_notifier(&thermal_cpu_policy_notifier,
					CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;

	cpus_read_lock();
	mutex_lock(&cpu_limits_lock);
	for_each_online_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (policy && !cache_cpu_policy(cpu, policy))
			cpufreq_cpu_put(policy);
	}
	mutex_unlock(&cpu_limits_lock);
	cpus_read_unlock();
	return 0;
}

static void release_cpu_limits(void)
{
	unsigned int cpu;

	cpufreq_unregister_notifier(&thermal_cpu_policy_notifier,
				    CPUFREQ_POLICY_NOTIFIER);
	for_each_possible_cpu(cpu)
		release_cpu_limit(&cpu_limits[cpu]);
	kfree(cpu_limits);
}

static ssize_t cpu_limits_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct thermal_cpu_limit *limit;
	unsigned int cpu, khz, selected = 0, index;

	if (sscanf(buf, "cpu%u %u", &cpu, &khz) != 2)
		return -EINVAL;
	if (cpu >= nr_cpu_ids || !cpu_possible(cpu))
		return count;

	limit = &cpu_limits[cpu];
	mutex_lock(&cpu_limits_lock);
	for (index = 0; index < limit->count; index++) {
		if (limit->freqs[index] <= khz)
			selected = max(selected, limit->freqs[index]);
	}
	if (selected)
		freq_qos_update_request(&limit->request, selected);
	mutex_unlock(&cpu_limits_lock);
	return count;
}

static ssize_t cpu_limits_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return 0;
}
static DEVICE_ATTR(cpu_limits, 0664, cpu_limits_show, cpu_limits_store);

#define THERMAL_ATTRIBUTE(name) (&thermal_attr_##name.attribute.attr)
static struct attribute *thermal_message_attrs[] = {
	&dev_attr_ambient_sensor.attr,
	&dev_attr_board_sensor.attr,
	&dev_attr_cpu_limits.attr,
	&dev_attr_sconfig.attr,
	&dev_attr_screen_state.attr,
	&dev_attr_usb_online.attr,
	THERMAL_ATTRIBUTE(ambient_sensor_temp),
	THERMAL_ATTRIBUTE(balance_mode),
	THERMAL_ATTRIBUTE(board_sensor_temp),
	THERMAL_ATTRIBUTE(board_sensor_second_temp),
	THERMAL_ATTRIBUTE(board_sensor_other_temp),
	THERMAL_ATTRIBUTE(board_sensor_temp_comp),
	THERMAL_ATTRIBUTE(boot_complete),
	THERMAL_ATTRIBUTE(boost),
	THERMAL_ATTRIBUTE(charger_temp),
	THERMAL_ATTRIBUTE(cpu_nolimit_temp),
	THERMAL_ATTRIBUTE(display_therm_temp),
	THERMAL_ATTRIBUTE(flash_state),
	THERMAL_ATTRIBUTE(market_download_limit),
	THERMAL_ATTRIBUTE(modem_level),
	THERMAL_ATTRIBUTE(modem_limit),
	THERMAL_ATTRIBUTE(ntn_limit),
	THERMAL_ATTRIBUTE(poor_modem_limit),
	THERMAL_ATTRIBUTE(temp_state),
	THERMAL_ATTRIBUTE(thermal_max_brightness),
	THERMAL_ATTRIBUTE(torch_level),
	THERMAL_ATTRIBUTE(torch_real_level),
	THERMAL_ATTRIBUTE(voice_limit),
	THERMAL_ATTRIBUTE(wifi_limit),
	NULL,
};
ATTRIBUTE_GROUPS(thermal_message);

static struct attribute *power_save_attrs[] = {
	THERMAL_ATTRIBUTE(powersave_mode),
	THERMAL_ATTRIBUTE(power_level),
	NULL,
};
ATTRIBUTE_GROUPS(power_save);

static void thermal_message_release(void)
{
	if (!IS_ERR(powersave_device))
		device_unregister(powersave_device);
	device_unregister(message_device);
	release_cpu_limits();
	of_node_put(thermal_message_node);
}

static int __init thermal_message_init(void)
{
	const char *sensor;
	int ret;

	cpu_limits = kcalloc(nr_cpu_ids, sizeof(*cpu_limits), GFP_KERNEL);
	if (!cpu_limits)
		return -ENOMEM;
	ret = cache_cpu_limits();
	if (ret) {
		kfree(cpu_limits);
		return ret;
	}
	thermal_message_node = of_find_node_by_name(NULL, "thermal-message");
	if (thermal_message_node &&
	    !of_property_read_string(thermal_message_node, "board-sensor", &sensor))
		board_sensor = sensor;
	message_device = thermal_message_register(thermal_message_groups);
	if (IS_ERR(message_device)) {
		of_node_put(thermal_message_node);
		release_cpu_limits();
		return PTR_ERR(message_device);
	}

	powersave_device = device_create_with_groups(message_device->class, NULL, 0, NULL,
						    power_save_groups, "power_save");
	if (IS_ERR(powersave_device)) {
		ret = PTR_ERR(powersave_device);
		goto unregister_device;
	}
	ret = panel_event_observer_register(&thermal_panel_observer);
	if (ret)
		goto unregister_device;
	ret = power_supply_reg_notifier(&thermal_usb_observer);
	if (!ret)
		return 0;

	panel_event_observer_unregister(&thermal_panel_observer);
unregister_device:
	thermal_message_release();
	return ret;
}
module_init(thermal_message_init);

static void __exit thermal_message_exit(void)
{
	power_supply_unreg_notifier(&thermal_usb_observer);
	cancel_work_sync(&usb_online_work);
	panel_event_observer_unregister(&thermal_panel_observer);
	thermal_message_release();
}
module_exit(thermal_message_exit);

MODULE_DESCRIPTION("Xiaomi thermal userspace interface");
MODULE_LICENSE("GPL");
