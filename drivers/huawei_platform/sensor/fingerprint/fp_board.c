/* SPDX-License-Identifier: GPL-2.0 */
#include "fingerprint.h"

#include <huawei_platform/sensor/hw_comm_pmic.h>
#include <linux/accurate_delay.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/hisi/hw_cmdline_parse.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/string.h>
#include <media/huawei/hw_extern_pmic.h>

#define HWLOG_TAG fingerprint_board
HWLOG_REGIST();

#define FP_EXTERN_LDO_SUPPLY	"fingreprint_ldo"
#define FP_DVDD_LDO_SUPPLY	"fingerprint_dvdd_ldo"
#define FP_EXTERN_LDO_NAME	"EXTERN_LDO"
#define FP_DVDD_LDO_NAME	"PMU_LDO"
#define FP_SUB_LDO_NAME		"SUB_PMIC_LDO"
#define FP_CAM_LDO_NAME		"CAM_LDO"

extern unsigned int get_pd_charge_flag(void);

static void fp_gpio_set_output(int gpio, int value)
{
	if (gpio == -EINVAL)
		return;
	if (gpio_direction_output(gpio, value))
		hwlog_err("%s gpio_direction_output(%d) failed\n", __func__, gpio);
}

static int fp_get_poweroff_scheme(struct fp_data *fp, int ldo_type,
				  int *scheme, struct regulator **reg, int *voltage)
{
	if (ldo_type == FP_LDO_TYPE_EXTERN) {
		*scheme = fp->poweroff_scheme;
		*reg = fp->ex_regulator;
		*voltage = fp->extern_vol;
	} else if (ldo_type == FP_LDO_TYPE_DVDD) {
		*scheme = fp->poweroff_scheme_dvdd;
		*reg = fp->dvdd_regulator;
		*voltage = fp->dvdd_vol;
	} else {
		*scheme = -EINVAL;
		*reg = NULL;
		*voltage = -EINVAL;
	}

	return (*scheme != -EINVAL) ? 0 : -EINVAL;
}

static void fp_poweroff_close_ldo(struct regulator *reg)
{
	int max_cnt = 100;

	if (IS_ERR_OR_NULL(reg))
		return;

	while (max_cnt-- > 0 && regulator_is_enabled(reg)) {
		int ret = regulator_disable(reg);

		if (ret)
			hwlog_err("%s regulator_disable failed: %d\n", __func__, ret);
	}
}

static void fp_enable_regulator(struct regulator *reg, int voltage)
{
	int ret;

	if (voltage <= 0)
		return;

	ret = regulator_set_voltage(reg, voltage, voltage);
	if (ret)
		hwlog_err("%s regulator_set_voltage failed: %d\n", __func__, ret);

	ret = regulator_set_mode(reg, REGULATOR_MODE_NORMAL);
	if (ret)
		hwlog_err("%s regulator_set_mode failed: %d\n", __func__, ret);

	ret = regulator_enable(reg);
	if (ret)
		hwlog_err("%s regulator_enable failed: %d\n", __func__, ret);
}

static void fp_poweron_open_ldo(struct regulator *reg, int voltage)
{
	int max_cnt = 100;

	if (IS_ERR_OR_NULL(reg))
		return;

	while (max_cnt-- > 0 && !regulator_is_enabled(reg))
		fp_enable_regulator(reg, voltage);
}

void fp_sensor_poweroff(struct fp_data *fp, int ldo_type)
{
	struct regulator *reg = NULL;
	int scheme = -EINVAL;
	int voltage = 0;

	if (fp_get_poweroff_scheme(fp, ldo_type, &scheme, &reg, &voltage))
		return;

	switch (scheme) {
	case FP_POWEROFF_SCHEME_ONE:
		break;
	case FP_POWEROFF_SCHEME_TWO:
		fp_gpio_set_output(fp->power_en_gpio, GPIO_LOW_LEVEL);
		break;
	case FP_POWEROFF_SCHEME_THREE:
		fp_poweroff_close_ldo(reg);
		break;
	default:
		hwlog_err("%s invalid poweroff_scheme %d\n", __func__, scheme);
		break;
	}
}

void fp_sensor_poweron(struct fp_data *fp, int ldo_type)
{
	struct regulator *reg = NULL;
	int scheme = -EINVAL;
	int voltage = 0;

	if (fp_get_poweroff_scheme(fp, ldo_type, &scheme, &reg, &voltage))
		return;

	switch (scheme) {
	case FP_POWEROFF_SCHEME_ONE:
		break;
	case FP_POWEROFF_SCHEME_TWO:
		fp_gpio_set_output(fp->power_en_gpio, GPIO_HIGH_LEVEL);
		break;
	case FP_POWEROFF_SCHEME_THREE:
		fp_poweron_open_ldo(reg, voltage);
		break;
	default:
		hwlog_err("%s invalid poweroff_scheme %d\n", __func__, scheme);
		break;
	}
}

static void fp_poweroff_pd_charge(struct fp_data *fp, int ldo_type)
{
	struct regulator *reg = NULL;
	int scheme = -EINVAL;
	int voltage = 0;

	if (!get_pd_charge_flag())
		return;
	if (fp_get_poweroff_scheme(fp, ldo_type, &scheme, &reg, &voltage))
		return;

	switch (scheme) {
	case FP_POWEROFF_SCHEME_ONE:
	case FP_POWEROFF_SCHEME_THREE:
		fp_poweroff_close_ldo(reg);
		break;
	case FP_POWEROFF_SCHEME_TWO:
		fp_gpio_set_output(fp->power_en_gpio, GPIO_LOW_LEVEL);
		break;
	default:
		break;
	}
}

static int fp_sub_pmic_power_set(struct fp_data *fp, unsigned int enable)
{
	struct hw_comm_pmic_cfg_t cfg;

	if (!fp || fp->sub_pmic_num == -EINVAL || fp->sub_ldo_num == -EINVAL)
		return -EINVAL;

	cfg.pmic_num = fp->sub_pmic_num;
	cfg.pmic_power_type = fp->sub_ldo_num;
	cfg.pmic_power_voltage = FP_POWER_LDO_VOLTAGE;
	cfg.pmic_power_state = enable;
	return hw_pmic_power_cfg(FP_PMIC_REQ, &cfg);
}

static int fp_extern_ldo_enable(struct fp_data *fp)
{
	if (fp->extern_vol == -EINVAL)
		return -EINVAL;

	fp->ex_regulator = devm_regulator_get(fp->dev, FP_EXTERN_LDO_SUPPLY);
	if (IS_ERR(fp->ex_regulator)) {
		hwlog_err("%s no extern ldo found\n", __func__);
		fp->ex_regulator = NULL;
		return -EINVAL;
	}

	fp_enable_regulator(fp->ex_regulator, fp->extern_vol);
	fp_poweroff_pd_charge(fp, FP_LDO_TYPE_EXTERN);
	return 0;
}

static int fp_extern_power_init(struct fp_data *fp)
{
	if (strncmp(fp->extern_ldo_name, FP_CAM_LDO_NAME,
		    strlen(FP_CAM_LDO_NAME)) == 0) {
		if (fp->extern_ldo_num == -EINVAL || fp->extern_vol == -EINVAL)
			return -EINVAL;
#if defined(CONFIG_USE_CAMERA3_ARCH)
		hw_extern_pmic_config(fp->extern_ldo_num, fp->extern_vol,
				      FP_POWER_ENABLE);
#endif
	} else if (strncmp(fp->extern_ldo_name, FP_EXTERN_LDO_NAME,
			   strlen(FP_EXTERN_LDO_NAME)) == 0) {
		return fp_extern_ldo_enable(fp);
	} else if (strncmp(fp->extern_ldo_name, FP_SUB_LDO_NAME,
			   strlen(FP_SUB_LDO_NAME)) == 0) {
		if (fp_sub_pmic_power_set(fp, FP_POWER_ENABLE))
			hwlog_info("%s sub pmic power enable failed\n", __func__);
	}
	return 0;
}

static int fp_dvdd_ldo_init(struct fp_data *fp)
{
	if (fp->dvdd_vol == -EINVAL)
		return -EINVAL;

	fp->dvdd_regulator = devm_regulator_get(fp->dev, FP_DVDD_LDO_SUPPLY);
	if (IS_ERR(fp->dvdd_regulator)) {
		hwlog_err("%s no dvdd ldo found\n", __func__);
		fp->dvdd_regulator = NULL;
		return -EINVAL;
	}

	fp_enable_regulator(fp->dvdd_regulator, fp->dvdd_vol);
	fp_poweroff_pd_charge(fp, FP_LDO_TYPE_DVDD);
	return 0;
}

void fp_power_init(struct fp_data *fp)
{
	if (fp->power_en_gpio != -EINVAL) {
		if (gpio_request(fp->power_en_gpio, "fingerprint_power_en_gpio") == 0)
			fp_gpio_set_output(fp->power_en_gpio, GPIO_HIGH_LEVEL);
	}
	if (strcmp(fp->extern_ldo_name, "EINVAL") != 0)
		fp_extern_power_init(fp);
	if (strcmp(fp->dvdd_ldo_name, "EINVAL") != 0)
		fp_dvdd_ldo_init(fp);
}

void fp_power_remove(struct fp_data *fp)
{
	if (strncmp(fp->extern_ldo_name, FP_EXTERN_LDO_NAME,
		    strlen(FP_EXTERN_LDO_NAME)) == 0 &&
	    !IS_ERR_OR_NULL(fp->ex_regulator))
		regulator_disable(fp->ex_regulator);

	if (strncmp(fp->extern_ldo_name, FP_SUB_LDO_NAME,
		    strlen(FP_SUB_LDO_NAME)) == 0)
		fp_sub_pmic_power_set(fp, FP_POWER_DISABLE);

	if (strncmp(fp->dvdd_ldo_name, FP_DVDD_LDO_NAME,
		    strlen(FP_DVDD_LDO_NAME)) == 0 &&
	    !IS_ERR_OR_NULL(fp->dvdd_regulator))
		regulator_disable(fp->dvdd_regulator);
}

static int fp_read_u32_or_default(struct device_node *np, const char *prop, int fallback)
{
	u32 val = 0;

	if (of_property_read_u32(np, prop, &val))
		return fallback;
	return (int)val;
}

static void fp_parse_nav_adjust(struct device_node *np, struct fp_data *fp)
{
	int adjust1 = fp_read_u32_or_default(np, "fingerprint,navigation_adjust1",
					     NAVIGATION_ADJUST_NOREVERSE);
	int adjust2 = fp_read_u32_or_default(np, "fingerprint,navigation_adjust2",
					     NAVIGATION_ADJUST_NOTURN);

	if (adjust1 != NAVIGATION_ADJUST_NOREVERSE &&
	    adjust1 != NAVIGATION_ADJUST_REVERSE)
		adjust1 = NAVIGATION_ADJUST_NOREVERSE;

	if (adjust2 != NAVIGATION_ADJUST_NOTURN &&
	    adjust2 != NAVIGATION_ADJUST_TURN90 &&
	    adjust2 != NAVIGATION_ADJUST_TURN180 &&
	    adjust2 != NAVIGATION_ADJUST_TURN270)
		adjust2 = NAVIGATION_ADJUST_NOTURN;

	fp->navigation_adjust1 = adjust1;
	fp->navigation_adjust2 = adjust2;
}

int fp_parse_dts(struct device *dev, struct fp_data *fp)
{
	struct device_node *np = dev->of_node;
	const char *str = NULL;

	fp->rst_gpio = fp_read_u32_or_default(np, "fingerprint,reset_gpio", -EINVAL);
	if (fp->rst_gpio == -EINVAL) {
		hwlog_err("%s missing fingerprint,reset_gpio\n", __func__);
		return -EINVAL;
	}
	fp->rst1_gpio = fp_read_u32_or_default(np, "fingerprint,reset_gpio_ud", -EINVAL);
	fp->cs0_gpio = fp_read_u32_or_default(np, "fingerprint,cs_gpio", -EINVAL);
	fp->cs1_gpio = fp_read_u32_or_default(np, "fingerprint,cs_gpio_ud", -EINVAL);

	fp->use_tp_irq = (unsigned int)fp_read_u32_or_default(np, "fingerprint,use_tp_irq",
							      USE_SELF_IRQ);
	fp->irq_gpio = fp_read_u32_or_default(np, "fingerprint,irq_gpio", -EINVAL);
	if (fp->irq_gpio == -EINVAL && fp->use_tp_irq == USE_SELF_IRQ) {
		hwlog_err("%s missing fingerprint,irq_gpio\n", __func__);
		return -EINVAL;
	}
	fp->power_en_gpio = fp_read_u32_or_default(np, "fingerprint,power_en_gpio", -EINVAL);

	if (of_property_read_string(np, "fingerprint,extern_ldo_name", &str) == 0) {
		strlcpy(fp->extern_ldo_name, str, sizeof(fp->extern_ldo_name));
		if (strncmp(fp->extern_ldo_name, FP_SUB_LDO_NAME,
			    strlen(FP_SUB_LDO_NAME)) == 0) {
			fp->power_en_gpio = -EINVAL;
			fp->sub_pmic_num = fp_read_u32_or_default(
					np, "fingerprint,sub_pmic_num", -EINVAL);
			fp->sub_ldo_num = fp_read_u32_or_default(
					np, "fingerprint,sub_ldo_num", -EINVAL);
		} else {
			fp->extern_ldo_num = fp_read_u32_or_default(
					np, "fingerprint,extern_ldo_num", -EINVAL);
			fp->extern_vol = fp_read_u32_or_default(
					np, "fingerprint,extern_vol", -EINVAL);
		}
	} else {
		strlcpy(fp->extern_ldo_name, "EINVAL", sizeof(fp->extern_ldo_name));
	}

	if (of_property_read_string(np, "fingerprint,dvdd_ldo_name", &str) == 0) {
		strlcpy(fp->dvdd_ldo_name, str, sizeof(fp->dvdd_ldo_name));
		fp->dvdd_ldo_num = fp_read_u32_or_default(np, "fingerprint,dvdd_ldo_num", -EINVAL);
		fp->dvdd_vol = fp_read_u32_or_default(np, "fingerprint,dvdd_vol", -EINVAL);
	} else {
		strlcpy(fp->dvdd_ldo_name, "EINVAL", sizeof(fp->dvdd_ldo_name));
	}

	if (of_property_read_string(np, "fingerprint,product", &str) == 0)
		strlcpy(fp->product_name, str, sizeof(fp->product_name));
	else
		strlcpy(fp->product_name, "EINVAL", sizeof(fp->product_name));

	fp->module_id_gpio = of_get_named_gpio(np, "fingerprint,moduleid_gpio", 0);
	if (fp->module_id_gpio < 0)
		fp->module_id_gpio = fp_read_u32_or_default(np, "fingerprint,moduleid_gpio",
							    -EINVAL);

	fp->poweroff_scheme = fp_read_u32_or_default(np, "fingerprint,poweroff_scheme", -EINVAL);
	fp->poweroff_scheme_dvdd = fp_read_u32_or_default(np, "fingerprint,poweroff_scheme_dvdd",
							  -EINVAL);
	fp->pen_anti_enable = (unsigned int)fp_read_u32_or_default(
			np, "fingerprint,pen_anti_enable", 0);
	fp->cts_home = fp_read_u32_or_default(np, "fingerprint,cts_home", 0);
	fp->irq_custom_scheme = (unsigned int)fp_read_u32_or_default(
			np, "fingerprint,irq_custom_scheme", 0);
#if defined(CONFIG_FB)
	fp->notify_enable = (unsigned int)fp_read_u32_or_default(
			np, "fingerprint,notify_enable", FP_UNBLANK_NOTIFY_DISABLE);
#endif
	fp_parse_nav_adjust(np, fp);
	return 0;
}

int fp_reset_gpio_init(struct fp_data *fp)
{
#if defined(CONFIG_HISI_PARTITION_KIRIN970) || defined(CONFIG_HISI_PARTITION_LIBRA) || \
    defined(CONFIG_HISI_PARTITION_CANCER) || defined(CONFIG_HISI_PARTITION_TAURUS) || \
    defined(CONFIG_HISI_PARTITION_CAPRICORN) || defined(CONFIG_HISI_PARTITION_LEO)
	return 0;
#else
	int ret = gpio_request(fp->rst_gpio, "fingerprint_reset_gpio");

	if (ret)
		return -EINVAL;

	fp->pctrl = devm_pinctrl_get(&fp->pf_dev->dev);
	if (IS_ERR(fp->pctrl))
		return -EINVAL;

	fp->pins_default = pinctrl_lookup_state(fp->pctrl, "default");
	if (IS_ERR(fp->pins_default)) {
		devm_pinctrl_put(fp->pctrl);
		return -EINVAL;
	}

	ret = pinctrl_select_state(fp->pctrl, fp->pins_default);
	if (ret < 0) {
		devm_pinctrl_put(fp->pctrl);
		return -EINVAL;
	}
	return gpio_direction_output(fp->rst_gpio, GPIO_LOW_LEVEL);
#endif
}

int fp_read_module_vendor(struct fp_data *fp)
{
	int ret, pu_val, pd_val;

	ret = gpio_request(fp->module_id_gpio, "fingerprint_moduleID_gpio");
	if (ret)
		return ret;

	fp->pctrl = devm_pinctrl_get(&fp->pf_dev->dev);
	if (IS_ERR(fp->pctrl))
		return -EINVAL;

	fp->pins_default = pinctrl_lookup_state(fp->pctrl, "default");
	fp->pins_idle = pinctrl_lookup_state(fp->pctrl, "idle");
	if (IS_ERR(fp->pins_default) || IS_ERR(fp->pins_idle)) {
		devm_pinctrl_put(fp->pctrl);
		return -EINVAL;
	}

	if (gpio_direction_input(fp->module_id_gpio) < 0)
		return -EINVAL;
	if (pinctrl_select_state(fp->pctrl, fp->pins_default) < 0) {
		devm_pinctrl_put(fp->pctrl);
		return -EINVAL;
	}

	mdelay(10);
	pu_val = gpio_get_value_cansleep(fp->module_id_gpio);

	if (gpio_direction_input(fp->module_id_gpio) < 0)
		return -EINVAL;
	if (pinctrl_select_state(fp->pctrl, fp->pins_idle) < 0)
		return -EINVAL;

	mdelay(10);
	pd_val = gpio_get_value_cansleep(fp->module_id_gpio);

	if (pu_val == pd_val)
		fp->module_vendor_info = (pu_val == GPIO_HIGH_LEVEL) ?
					 MODULEID_HIGT : MODULEID_LOW;
	else
		fp->module_vendor_info = MODULEID_FLOATING;
	return 0;
}

void fp_apply_custom_timing(struct fp_data *fp)
{
	u32 scheme = 0;

	if (of_property_read_u32(fp->dev->of_node, "fingerprint,custom_timing_scheme", &scheme))
		return;

	switch (scheme) {
	case FP_CUSTOM_TIMING_SCHEME_ONE:
		accurate_delay_100us(10);
		fp_gpio_set_output(fp->rst_gpio, GPIO_HIGH_LEVEL);
		fp_gpio_set_output(fp->cs0_gpio, GPIO_HIGH_LEVEL);
		break;
	case FP_CUSTOM_TIMING_SCHEME_TWO:
		msleep(10);
		fp_gpio_set_output(fp->rst_gpio, GPIO_HIGH_LEVEL);
		fp_gpio_set_output(fp->cs0_gpio, GPIO_HIGH_LEVEL);
		break;
	case FP_CUSTOM_TIMING_SCHEME_THREE:
		msleep(10);
		fp_gpio_set_output(fp->cs0_gpio, GPIO_HIGH_LEVEL);
		accurate_delay_100us(6);
		fp_gpio_set_output(fp->rst_gpio, GPIO_HIGH_LEVEL);
		break;
	case FP_CUSTOM_TIMING_SCHEME_FOUR:
		fp_gpio_set_output(fp->rst1_gpio, GPIO_HIGH_LEVEL);
		fp_gpio_set_output(fp->cs1_gpio, GPIO_HIGH_LEVEL);
		fp_gpio_set_output(fp->rst_gpio, GPIO_HIGH_LEVEL);
		fp_gpio_set_output(fp->cs0_gpio, GPIO_HIGH_LEVEL);
		break;
	default:
		hwlog_err("%s invalid timing scheme %u\n", __func__, scheme);
		break;
	}
}
