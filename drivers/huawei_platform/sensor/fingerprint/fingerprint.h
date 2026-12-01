/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_SPI_FINGERPRINT_H
#define LINUX_SPI_FINGERPRINT_H

#include <huawei_platform/log/hw_log.h>
#include <linux/cdev.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/regulator/consumer.h>
#include <linux/wait.h>
#if defined(CONFIG_FB)
#include <linux/notifier.h>
#endif

struct attribute_group;
struct input_dev;
struct pinctrl;
struct pinctrl_state;
struct platform_device;
struct silead_ctx;

#define EVENT_CTS_HOME		172
#define EVENT_HOLD		28
#define EVENT_CLICK		174
#define EVENT_DCLICK		111
#define EVENT_UP		103
#define EVENT_DOWN		108
#define EVENT_LEFT		105
#define EVENT_RIGHT		106
#define EVENT_FINGER_UP		113
#define EVENT_FINGER_DOWN	117
#define EVENT_FINGER_IDENTIFY	118
#define EVENT_IDENTIFY_END	119
#define EVENT_FINGER_ENROLL	120

#define FP_KEY_MIN		0
#define FP_KEY_MAX		255

#define FP_MAX_MODULE_INFO_LEN	5
#define FP_MAX_SENSOR_ID_LEN	20
#define FP_MAX_CHIP_INFO_LEN	50
#define FP_DEFAULT_INFO_LEN	3
#define FP_RETURN_SUCCESS	0

#define NAVIGATION_ADJUST_NOREVERSE	0
#define NAVIGATION_ADJUST_REVERSE	1
#define NAVIGATION_ADJUST_NOTURN	0
#define NAVIGATION_ADJUST_TURN90	90
#define NAVIGATION_ADJUST_TURN180	180
#define NAVIGATION_ADJUST_TURN270	270

#define FPC_TTW_HOLD_TIME	1000
#define FP_DEV_NAME		"fingerprint"
#define FP_CLASS_NAME		"fpsensor"
#define FP_IOC_MAGIC		'f'

#if defined(CONFIG_FB)
#define FP_UNBLANK_NOTIFY_ENABLE	1
#define FP_UNBLANK_NOTIFY_DISABLE	0
#endif

#define FP_IOC_CMD_ENABLE_IRQ			_IO(FP_IOC_MAGIC, 1)
#define FP_IOC_CMD_DISABLE_IRQ			_IO(FP_IOC_MAGIC, 2)
#define FP_IOC_CMD_SEND_UEVENT			_IO(FP_IOC_MAGIC, 3)
#define FP_IOC_CMD_GET_IRQ_STATUS		_IO(FP_IOC_MAGIC, 4)
#define FP_IOC_CMD_SET_WAKELOCK_STATUS		_IO(FP_IOC_MAGIC, 5)
#define FP_IOC_CMD_SEND_SENSORID		_IO(FP_IOC_MAGIC, 6)
#define FP_IOC_CMD_SET_IPC_WAKELOCKS		_IO(FP_IOC_MAGIC, 7)
#define FP_IOC_CMD_CHECK_HBM_STATUS		_IO(FP_IOC_MAGIC, 8)
#define FP_IOC_CMD_RESET_HBM_STATUS		_IO(FP_IOC_MAGIC, 9)
#define FP_IOC_CMD_SET_POWEROFF			_IO(FP_IOC_MAGIC, 10)
#define FP_IOC_CMD_GET_BIGDATA			_IO(FP_IOC_MAGIC, 11)
#define FP_IOC_CMD_SEND_SENSORID_UD		_IO(FP_IOC_MAGIC, 12)
#define FP_IOC_CMD_NOTIFY_DISPLAY_FP_DOWN_UD	_IO(FP_IOC_MAGIC, 13)
#define FP_IOC_CMD_SET_POWERON			_IO(FP_IOC_MAGIC, 14)

#define MAX_SENSOR_ID_UD_LENGTH	20
#define FP_POWER_LDO_VOLTAGE	3300000
#define FP_POWER_ENABLE		1
#define FP_POWER_DISABLE	0
#define IRQ_DISABLE		0
#define IRQ_ENABLE		1
#define MAX_MODULE_ID_LEN	64
#define MAX_MODULE_ID_UD_LEN	64
#define DECIMAL_BASE		10
#define IRQ_GPIO_LOW		0
#define IRQ_GPIO_HIGH		1
#define GPIO_NUM_PER_GROUP	8
#define MAX_EXT_LDO_NAME_LEN	32
#define MAX_PRODUCT_NAME_LEN	20
#define MAX_IDEV_NAME_LEN	32
#define GPIO_LOW_LEVEL		0
#define GPIO_HIGH_LEVEL		1

enum module_vendor_info {
	MODULEID_LOW = 0,
	MODULEID_HIGT,
	MODULEID_FLOATING,
};

enum hbm_status {
	HBM_ON = 0,
	HBM_NONE,
};

enum fp_irq_scheme {
	FP_IRQ_SCHEME_ONE = 1,
};

enum fp_ldo_type {
	FP_LDO_TYPE_EXTERN = 1,
	FP_LDO_TYPE_DVDD = 2,
};

enum fp_poweroff_scheme {
	FP_POWEROFF_SCHEME_ONE = 1,
	FP_POWEROFF_SCHEME_TWO = 2,
	FP_POWEROFF_SCHEME_THREE = 3,
};

enum fp_custom_timing_scheme {
	FP_CUSTOM_TIMING_SCHEME_ONE = 1,
	FP_CUSTOM_TIMING_SCHEME_TWO = 2,
	FP_CUSTOM_TIMING_SCHEME_THREE = 3,
	FP_CUSTOM_TIMING_SCHEME_FOUR = 4,
};

enum fp_irq_source {
	USE_SELF_IRQ = 0,
	USE_TP_IRQ,
};

enum ts_notify_event_type {
	TS_PEN_OUT_RANGE = 0,
	TS_PEN_IN_RANGE,
	TS_EVENT_MAX,
};

struct fingerprint_bigdata {
	int lcd_charge_time;
	int lcd_on_time;
	int cpu_wakeup_time;
};

struct fp_sensor_info {
	unsigned int sensor_id;
	const char *sensor_name;
};

struct fp_data {
	struct device *dev;
	struct cdev cdev;
	struct class *class;
	struct device *device;
	dev_t devno;
	struct platform_device *pf_dev;
	unsigned long finger_num;
	unsigned int nav_stat;
	struct wakeup_source ttw_wl;
	int irq_gpio;
	int cs0_gpio;
	int cs1_gpio;
	int rst_gpio;
	int rst1_gpio;
	int power_en_gpio;
	int module_id_gpio;
	char extern_ldo_name[MAX_EXT_LDO_NAME_LEN];
	char product_name[MAX_PRODUCT_NAME_LEN];
	int extern_ldo_num;
	int extern_vol;
	int module_vendor_info;
	int navigation_adjust1;
	int navigation_adjust2;
	struct input_dev *input_dev;
	int irq_num;
	int qup_id;
	char idev_name[MAX_IDEV_NAME_LEN];
	int event_type;
	int event_code;
	struct mutex lock;
	bool prepared;
	bool wakeup_enabled;
	bool read_image_flag;
	unsigned int sensor_id;
	unsigned int sensor_id_ud;
	struct pinctrl *pctrl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_idle;
	char module_id[MAX_MODULE_ID_LEN];
	char module_id_ud[MAX_MODULE_ID_UD_LEN];
	bool irq_enabled;
	bool irq_sensorhub_enabled;
	unsigned int pen_anti_enable;
	int hbm_status;
	wait_queue_head_t hbm_queue;
	unsigned int irq_custom_scheme;
	struct fingerprint_bigdata fingerprint_bigdata;
	int cts_home;
	unsigned int use_tp_irq;
	int sub_pmic_num;
	int sub_ldo_num;
	char dvdd_ldo_name[MAX_EXT_LDO_NAME_LEN];
	int dvdd_ldo_num;
	int dvdd_vol;
	int poweroff_scheme;
	int poweroff_scheme_dvdd;
	struct regulator *ex_regulator;
	struct regulator *dvdd_regulator;
	struct silead_ctx *silead;
#if defined(CONFIG_FB)
	struct notifier_block fb_fp_notify;
	unsigned int notify_enable;
#endif
};

/* Internal helpers shared across fingerprint driver compilation units */
int fp_parse_dts(struct device *dev, struct fp_data *fp);
int fp_reset_gpio_init(struct fp_data *fp);
int fp_read_module_vendor(struct fp_data *fp);
void fp_power_init(struct fp_data *fp);
void fp_power_remove(struct fp_data *fp);
void fp_apply_custom_timing(struct fp_data *fp);
void fp_sensor_poweron(struct fp_data *fp, int ldo_type);
void fp_sensor_poweroff(struct fp_data *fp, int ldo_type);

void fp_irq_enable(struct fp_data *fp);
void fp_irq_disable(struct fp_data *fp);
int fp_get_irq_status(struct fp_data *fp);
int fp_get_tui_irq_level(struct fp_data *fp);
int tui_fp_notify(void);

extern const struct attribute_group fp_attr_group;

#if defined(CONFIG_HUAWEI_DSM)
void fp_dsm_init(void);
void fp_dsm_update_vendor_info(struct fp_data *fp);
void fp_dsm_notify_probe_fail(int ret);
#else
static inline void fp_dsm_init(void) {}
static inline void fp_dsm_update_vendor_info(struct fp_data *fp) {}
static inline void fp_dsm_notify_probe_fail(int ret) {}
#endif

#endif
