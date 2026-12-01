/* SPDX-License-Identifier: GPL-2.0 */
#include "fingerprint.h"

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/hisi/hisi_cpufreq_lowtemp.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>

#if defined(CONFIG_HUAWEI_DSM)
#include <dsm/dsm_pub.h>
#endif

#define HWLOG_TAG fingerprint_sysfs
HWLOG_REGIST();

#define FP_SENSOR_TYPE_COMMON	0
#define FP_SENSOR_TYPE_OPTICAL	1

extern unsigned int runmode_is_factory(void);

static const struct fp_sensor_info g_fp_sensor_info[] = {
	{ 0x021b, "FPC1021B" },
	{ 0x021f, "FPC1021F" },
	{ 0x0111, "FPC10221" },
	{ 0x0121, "FPC10222" },
	{ 0x1401, "FPC11401" },
	{ 0x140a, "FPC1140A" },
	{ 0x140b, "FPC1140B" },
	{ 0x140c, "FPC1140C" },
	{ 0x0321, "FPC1268X" },
	{ 0x0311, "FPC1265X" },
	{ 0x0711, "FPC1075S" },
	{ 0x0721, "FPC1075T" },
	{ 0x0611, "FPC1023SMA" },
	{ 0x0612, "FPC1023SMB" },
	{ 0x0621, "FPC1023TSC" },
	{ 0x0341, "FPC1266Z120" },
	{ 0x0074, "SYNA109A0" },
	{ 0x3266, "GOODIX3266" },
	{ 0x3288, "GOODIX3288" },
	{ 0x8206, "GOODIX8206" },
	{ 0x5266, "GOODIX5266" },
	{ 0x5296, "GOODIX5296" },
	{ 0x5288, "GOODIX5288" },
	{ 0x1204, "GOODIX1204" },
	{ 0x3658, "GOODIX3658" },
	{ 0x6185, "SILEAD6185" },
	{ 0x6165, "SILEAD6165" },
	{ 0x6175, "SILEAD6275" },
	{ 0x1500, "QFP1500" },
};

static int fp_get_module_name(struct fp_data *fp, char *module, size_t len)
{
	static const char *const module_prop[] = {
		"fingerprint,moduleid_low",
		"fingerprint,moduleid_high",
		"fingerprint,moduleid_float",
	};
	const char *module_info = NULL;
	int ret;

	if (!fp->dev || !fp->dev->of_node) {
		hwlog_err("%s failed, null device node\n", __func__);
		return -EINVAL;
	}

	switch (fp->module_vendor_info) {
	case MODULEID_LOW:
	case MODULEID_HIGT:
	case MODULEID_FLOATING:
		ret = of_property_read_string(fp->dev->of_node,
					      module_prop[fp->module_vendor_info],
					      &module_info);
		if (ret) {
			hwlog_err("%s failed to get %s from dts\n",
				  __func__, module_prop[fp->module_vendor_info]);
			return ret;
		}
		strlcpy(module, module_info, len);
		return 0;
	default:
		strlcpy(module, "NN", len);
		return 0;
	}
}

static const char *fp_get_sensor_name(unsigned int sensor_id)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(g_fp_sensor_info); i++) {
		if (sensor_id == g_fp_sensor_info[i].sensor_id) {
			hwlog_info("sensor_name:%s\n", g_fp_sensor_info[i].sensor_name);
			return g_fp_sensor_info[i].sensor_name;
		}
	}
	hwlog_err("sensor_name not found, sensor_id = %u\n", sensor_id);
	return NULL;
}

#if defined(CONFIG_HUAWEI_DSM)
#define DSM_FP_BUFFER_SIZE	1024

static struct dsm_dev dsm_fingerprint = {
	.name = "dsm_fingerprint",
	.device_name = "fingerprint",
	.ic_name = "NNN",
	.module_name = "NNN",
	.fops = NULL,
	.buff_size = DSM_FP_BUFFER_SIZE,
};

static struct dsm_client *fp_dclient;
static DEFINE_MUTEX(ic_name_lock);
static char dsm_module_buf[FP_MAX_MODULE_INFO_LEN];
static char dsm_ic_buf[FP_MAX_SENSOR_ID_LEN];

void fp_dsm_init(void)
{
	if (!fp_dclient)
		fp_dclient = dsm_register_client(&dsm_fingerprint);
}

void fp_dsm_update_vendor_info(struct fp_data *fp)
{
	const char *ic_name;

	if (!fp)
		return;

	mutex_lock(&ic_name_lock);
	if (fp_get_module_name(fp, dsm_module_buf, sizeof(dsm_module_buf)) == 0)
		dsm_fingerprint.module_name = dsm_module_buf;

	ic_name = fp_get_sensor_name(fp->sensor_id);
	if (ic_name) {
		strlcpy(dsm_ic_buf, ic_name, sizeof(dsm_ic_buf));
	} else {
		snprintf(dsm_ic_buf, sizeof(dsm_ic_buf), "%x", fp->sensor_id);
	}
	dsm_fingerprint.ic_name = dsm_ic_buf;
	if (dsm_update_client_vendor_info(&dsm_fingerprint))
		hwlog_err("dsm update client_vendor_info failed\n");
	mutex_unlock(&ic_name_lock);
}

void fp_dsm_notify_probe_fail(int ret)
{
	if (ret && fp_dclient && !dsm_client_ocuppy(fp_dclient)) {
		dsm_client_record(fp_dclient, "fingerprint_probe failed ret=%d\n", ret);
		dsm_client_notify(fp_dclient, DSM_FINGERPRINT_PROBE_FAIL_ERROR_NO);
	}
}
#endif

static ssize_t irq_get(struct device *device,
		       struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);
	int irq;

	if (!fp)
		return -EINVAL;
	if (fp->use_tp_irq == USE_TP_IRQ) {
		pr_err("%s: USE_TP_IRQ\n", __func__);
		return -EINVAL;
	}

	irq = fp_get_tui_irq_level(fp);
	return scnprintf(buffer, PAGE_SIZE, "%i\n", irq);
}

static ssize_t irq_ack(struct device *device,
		       struct device_attribute *attribute,
		       const char *buffer, size_t count)
{
	return count;
}

static ssize_t result_show(struct device *device,
			   struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	return scnprintf(buffer, PAGE_SIZE, "%lu", fp->finger_num);
}

static ssize_t result_store(struct device *device,
			    struct device_attribute *attribute,
			    const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);
	unsigned long val = 0;

	if (!fp)
		return -EINVAL;
	if (kstrtoul(buffer, DECIMAL_BASE, &val))
		return -EINVAL;
	fp->finger_num = val;
	sysfs_notify(&fp->pf_dev->dev.kobj, NULL, "result");
	return count;
}

static ssize_t read_image_flag_show(struct device *device,
				    struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	return scnprintf(buffer, PAGE_SIZE, "%d", fp->read_image_flag ? 1 : 0);
}

static ssize_t read_image_flag_store(struct device *device,
				     struct device_attribute *attribute,
				     const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);
	unsigned long val = 0;

	if (!fp)
		return -EINVAL;
	if (kstrtoul(buffer, DECIMAL_BASE, &val))
		return -EINVAL;
	fp->read_image_flag = (val != 0);
	return count;
}

static ssize_t irq_sensorhub_enabled_show(struct device *device,
					  struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	return scnprintf(buffer, PAGE_SIZE, "%d",
			 fp->irq_sensorhub_enabled ? IRQ_ENABLE : IRQ_DISABLE);
}

static ssize_t irq_sensorhub_enabled_store(struct device *device,
					   struct device_attribute *attribute,
					   const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);
	unsigned long val = 0;

	if (!fp)
		return -EINVAL;
	if (kstrtoul(buffer, DECIMAL_BASE, &val))
		return -EINVAL;
	fp->irq_sensorhub_enabled = (val != 0);
	hwlog_info("%s irq_sensorhub_enabled = %d\n", __func__,
		   (int)fp->irq_sensorhub_enabled);
	return count;
}

static ssize_t test_power_en_show(struct device *device,
				  struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	if (fp->power_en_gpio == -EINVAL)
		return scnprintf(buffer, PAGE_SIZE, "%d", -EIO);
	return scnprintf(buffer, PAGE_SIZE, "%d",
			 gpio_get_value_cansleep(fp->power_en_gpio));
}

static ssize_t test_power_en_store(struct device *device,
				   struct device_attribute *attribute,
				   const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);
	unsigned long val = FP_POWER_DISABLE;
	int ret;

	if (!fp || fp->power_en_gpio == -EINVAL || !runmode_is_factory())
		return -EIO;
	if (kstrtoul(buffer, DECIMAL_BASE, &val))
		return -EINVAL;
	if (val != FP_POWER_DISABLE && val != FP_POWER_ENABLE)
		return -EINVAL;

	if (val == FP_POWER_DISABLE)
		msleep(50);

	ret = gpio_direction_output(fp->power_en_gpio, val);
	if (ret) {
		hwlog_err("%s gpio_direction_output failed\n", __func__);
		return ret;
	}
	return count;
}

static ssize_t nav_show(struct device *device,
			struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	return scnprintf(buffer, PAGE_SIZE, "%u", fp->nav_stat);
}

static ssize_t nav_store(struct device *device,
			 struct device_attribute *attribute,
			 const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);
	unsigned long val = 0;

	if (!fp)
		return -EINVAL;
	if (kstrtoul(buffer, DECIMAL_BASE, &val))
		return -EINVAL;
	fp->nav_stat = (unsigned int)val;
	return count;
}

static ssize_t module_id_show(struct device *device,
			      struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	return scnprintf(buffer, MAX_MODULE_ID_LEN, "%s", fp->module_id);
}

static ssize_t module_id_store(struct device *device,
			       struct device_attribute *attribute,
			       const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	strlcpy(fp->module_id, buffer, sizeof(fp->module_id));
	return count;
}

static ssize_t module_id_ud_show(struct device *device,
				 struct device_attribute *attribute, char *buffer)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!buffer || !fp)
		return -EINVAL;
	return scnprintf(buffer, MAX_MODULE_ID_UD_LEN, "%s", fp->module_id_ud);
}

static ssize_t module_id_ud_store(struct device *device,
				  struct device_attribute *attribute,
				  const char *buffer, size_t count)
{
	struct fp_data *fp = dev_get_drvdata(device);

	if (!fp)
		return -EINVAL;
	strlcpy(fp->module_id_ud, buffer, sizeof(fp->module_id_ud));
	return count;
}

static ssize_t low_temperature_show(struct device *device,
				    struct device_attribute *attribute, char *buffer)
{
	if (!buffer)
		return -EINVAL;
	return scnprintf(buffer, PAGE_SIZE, "%d", is_low_temprature() ? 1 : 0);
}

static ssize_t low_temperature_store(struct device *device,
				     struct device_attribute *attribute,
				     const char *buffer, size_t count)
{
	return count;
}

static ssize_t chip_info_show(struct device *device, unsigned int sensor_type,
			      char *chip_info)
{
	struct fp_data *fp;
	const char *ic_name;
	char module_name[FP_MAX_MODULE_INFO_LEN] = { 0 };
	unsigned int sensor_id;
	int ret;

	if (!device || !chip_info)
		return -EINVAL;
	fp = dev_get_drvdata(device);
	if (!fp)
		return -EINVAL;

	if (sensor_type == FP_SENSOR_TYPE_COMMON)
		sensor_id = fp->sensor_id;
	else if (sensor_type == FP_SENSOR_TYPE_OPTICAL)
		sensor_id = fp->sensor_id_ud;
	else
		return -EFAULT;

	if (fp_get_module_name(fp, module_name, sizeof(module_name)) != 0)
		strlcpy(module_name, "NN", sizeof(module_name));

	ic_name = fp_get_sensor_name(sensor_id);
	if (ic_name)
		ret = snprintf(chip_info, FP_MAX_SENSOR_ID_LEN, "%s--%s\n",
			       ic_name, module_name);
	else
		ret = snprintf(chip_info, FP_MAX_SENSOR_ID_LEN, "%x--%s\n",
			       sensor_id, module_name);

	if (ret >= FP_MAX_SENSOR_ID_LEN) {
		hwlog_err("%s: chip_info truncated to '%s'\n", __func__, chip_info);
		return -EFAULT;
	}
	return ret;
}

static ssize_t fingerprint_chip_info_show(struct device *device,
					  struct device_attribute *attribute, char *buf)
{
	return chip_info_show(device, FP_SENSOR_TYPE_COMMON, buf);
}

static ssize_t ud_fingerprint_chip_info_show(struct device *device,
					     struct device_attribute *attribute, char *buf)
{
	return chip_info_show(device, FP_SENSOR_TYPE_OPTICAL, buf);
}

static DEVICE_ATTR(irq, 0600, irq_get, irq_ack);
static DEVICE_ATTR(result, 0600, result_show, result_store);
static DEVICE_ATTR(read_image_flag, 0600, read_image_flag_show, read_image_flag_store);
static DEVICE_ATTR(test_power_en, 0600, test_power_en_show, test_power_en_store);
static DEVICE_ATTR(nav, 0660, nav_show, nav_store);
static DEVICE_ATTR(module_id, 0660, module_id_show, module_id_store);
static DEVICE_ATTR(irq_enabled, 0600, irq_sensorhub_enabled_show,
		   irq_sensorhub_enabled_store);
static DEVICE_ATTR(module_id_ud, 0660, module_id_ud_show, module_id_ud_store);
static DEVICE_ATTR(low_temperature, 0660, low_temperature_show, low_temperature_store);
static DEVICE_ATTR(fingerprint_chip_info, 0440, fingerprint_chip_info_show, NULL);
static DEVICE_ATTR(ud_fingerprint_chip_info, 0440, ud_fingerprint_chip_info_show, NULL);

static struct attribute *fp_attributes[] = {
	&dev_attr_irq.attr,
	&dev_attr_fingerprint_chip_info.attr,
	&dev_attr_result.attr,
	&dev_attr_read_image_flag.attr,
	&dev_attr_test_power_en.attr,
	&dev_attr_nav.attr,
	&dev_attr_module_id.attr,
	&dev_attr_irq_enabled.attr,
	&dev_attr_module_id_ud.attr,
	&dev_attr_low_temperature.attr,
	&dev_attr_ud_fingerprint_chip_info.attr,
	NULL,
};

const struct attribute_group fp_attr_group = {
	.attrs = fp_attributes,
};
