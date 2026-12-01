/* SPDX-License-Identifier: GPL-2.0 */
#include "fingerprint.h"
#include "silead.h"

#include <huawei_platform/fingerprint_interface/fingerprint_interface.h>
#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/spi/spidev.h>
#include <linux/uaccess.h>

#if defined(CONFIG_FB)
#include <linux/fb.h>
#include <linux/notifier.h>
#endif

#include "hisi_fb.h"

#if defined(CONFIG_TEE_TUI)
#include "tui.h"
#endif

#define HWLOG_TAG fingerprint
HWLOG_REGIST();

#define HBM_WAIT_TIMEOUT	(50 * HZ / 1000)
#define PEN_ANTI_TIME_MS	500
#define NAV_ANTI_TIME_MS	500

extern unsigned int runmode_is_factory(void);
extern int tp_gpio_num;

static struct fp_data *g_fingerprint;

static int tui_flg;
static DEFINE_MUTEX(tui_flg_lock);
static int fp_ready_flg;
static int fp_fiq_flg;

static unsigned long last_pen_stamp;
static unsigned long last_nav_stamp;
static atomic_t g_pen_in_range_status = ATOMIC_INIT(TS_PEN_OUT_RANGE);
static struct notifier_block pen_nb;

#if defined(CONFIG_HUAWEI_TS_KIT) || defined(CONFIG_HUAWEI_TS_KIT_3_0)
extern int ts_event_notifier_register(struct notifier_block *nb);
extern int ts_event_notifier_unregister(struct notifier_block *nb);
#else
static int ts_event_notifier_register(struct notifier_block *nb)
{
	return 0;
}

static int ts_event_notifier_unregister(struct notifier_block *nb)
{
	return 0;
}
#endif

int fp_get_tui_irq_level(struct fp_data *fp)
{
	int irq;

	mutex_lock(&tui_flg_lock);
	if (!tui_flg) {
		irq = gpio_get_value(fp->irq_gpio);
	} else if (!fp_fiq_flg) {
		irq = IRQ_GPIO_LOW;
	} else {
		irq = IRQ_GPIO_HIGH;
		fp_fiq_flg = false;
	}
	mutex_unlock(&tui_flg_lock);
	return irq;
}

int tui_fp_notify(void)
{
	struct fp_data *fp = g_fingerprint;

	if (!fp) {
		hwlog_err("%s failed g_fingerprint is NULL\n", __func__);
		return -EINVAL;
	}
	if (!fp_ready_flg)
		return 0;

	fp_fiq_flg = true;
	smp_rmb();

	if (fp->wakeup_enabled)
		__pm_wakeup_event(&fp->ttw_wl, FPC_TTW_HOLD_TIME);

	sysfs_notify(&fp->pf_dev->dev.kobj, NULL, "irq");
	return 0;
}
EXPORT_SYMBOL(tui_fp_notify);

void ud_fp_on_hbm_completed(void)
{
	struct fp_data *fp = g_fingerprint;

	if (!fp)
		return;
	fp->hbm_status = HBM_ON;
	wake_up(&fp->hbm_queue);
}

void fp_set_lcd_charge_time(int time)
{
	struct fp_data *fp = g_fingerprint;

	if (fp)
		fp->fingerprint_bigdata.lcd_charge_time = time;
}

void fp_set_lcd_light_on_time(int time)
{
	struct fp_data *fp = g_fingerprint;

	if (fp)
		fp->fingerprint_bigdata.lcd_on_time = time;
}

void fp_set_cpu_wake_up_time(int time)
{
	struct fp_data *fp = g_fingerprint;

	if (fp)
		fp->fingerprint_bigdata.cpu_wakeup_time = time;
}

static void update_last_nav_event_stamp(int key)
{
	switch (key) {
	case EVENT_LEFT:
	case EVENT_RIGHT:
	case EVENT_UP:
	case EVENT_DOWN:
	case EVENT_HOLD:
	case EVENT_CLICK:
		last_nav_stamp = jiffies;
		break;
	default:
		break;
	}
}

static bool fp_pen_anti_active(unsigned long lst_pen, unsigned long lst_nav)
{
	if (time_before(jiffies, lst_nav + msecs_to_jiffies(NAV_ANTI_TIME_MS)))
		hwlog_info("%s nav time not anti\n", __func__);

	if (time_before(jiffies, lst_pen + msecs_to_jiffies(PEN_ANTI_TIME_MS)))
		return true;

	return false;
}

static int stylus_pen_notify_fp(struct notifier_block *nb,
				unsigned long event, void *data)
{
	struct fp_data *fp = g_fingerprint;
	int status = (int)event;

	if (!nb || !fp)
		return -EINVAL;
	if (!fp->pen_anti_enable)
		return 0;
	if (status < TS_PEN_OUT_RANGE || status > TS_PEN_IN_RANGE)
		return 0;
	if (atomic_read(&g_pen_in_range_status) == status)
		return 0;

	last_pen_stamp = jiffies;
	atomic_set(&g_pen_in_range_status, status);
	return 0;
}

static int fp_key_remap(const struct fp_data *fp, int key)
{
	static const int dir_ring[4] = {
		EVENT_UP, EVENT_RIGHT, EVENT_DOWN, EVENT_LEFT,
	};
	int idx = -1;
	int steps = 0;

	switch (key) {
	case EVENT_UP:
		idx = 0;
		break;
	case EVENT_RIGHT:
		idx = 1;
		break;
	case EVENT_DOWN:
		idx = 2;
		break;
	case EVENT_LEFT:
		idx = 3;
		break;
	default:
		return key;
	}

	if (fp->navigation_adjust1 == NAVIGATION_ADJUST_REVERSE &&
	    (idx == 1 || idx == 3))
		idx = (idx + 2) & 3;

	switch (fp->navigation_adjust2) {
	case NAVIGATION_ADJUST_TURN90:
		steps = 1;
		break;
	case NAVIGATION_ADJUST_TURN180:
		steps = 2;
		break;
	case NAVIGATION_ADJUST_TURN270:
		steps = 3;
		break;
	default:
		steps = 0;
		break;
	}

	return dir_ring[(idx + steps) & 3];
}

static void fp_input_report(struct fp_data *fp, int event)
{
	if (fp->pen_anti_enable) {
		int pen_status = atomic_read(&g_pen_in_range_status);

		if (pen_status == TS_PEN_IN_RANGE ||
		    fp_pen_anti_active(last_pen_stamp, last_nav_stamp)) {
			update_last_nav_event_stamp(event);
			return;
		}
		update_last_nav_event_stamp(event);
	}

	event = fp_key_remap(fp, event);
	input_report_key(fp->input_dev, event, true);
	input_sync(fp->input_dev);
	input_report_key(fp->input_dev, event, false);
	input_sync(fp->input_dev);
}

void fp_irq_enable(struct fp_data *fp)
{
	if (fp->use_tp_irq == USE_TP_IRQ)
		return;

	mutex_lock(&fp->lock);
	fp_ready_flg = true;
	if (fp->ttw_wl.active)
		__pm_relax(&fp->ttw_wl);
	if (!fp->irq_enabled) {
		enable_irq(gpio_to_irq(fp->irq_gpio));
		fp->irq_enabled = true;
	}
	mutex_unlock(&fp->lock);
}

void fp_irq_disable(struct fp_data *fp)
{
	if (fp->use_tp_irq == USE_TP_IRQ)
		return;

	mutex_lock(&fp->lock);
	fp_ready_flg = false;
	if (fp->irq_enabled) {
		disable_irq(gpio_to_irq(fp->irq_gpio));
		fp->irq_enabled = false;
	}
	mutex_unlock(&fp->lock);
}

int fp_get_irq_status(struct fp_data *fp)
{
	return gpio_get_value_cansleep(fp->irq_gpio);
}

static irqreturn_t fingerprint_irq_handler(int irq, void *handle)
{
	struct fp_data *fp = handle;

	smp_rmb();

	if (fp->use_tp_irq == USE_TP_IRQ)
		return IRQ_HANDLED;
	if (fp->wakeup_enabled)
		__pm_wakeup_event(&fp->ttw_wl, FPC_TTW_HOLD_TIME);

	if (fp->irq_custom_scheme == FP_IRQ_SCHEME_ONE &&
	    gpio_get_value(fp->irq_gpio) == IRQ_GPIO_LOW)
		return IRQ_HANDLED;

	silead_on_irq(fp);
	sysfs_notify(&fp->pf_dev->dev.kobj, NULL, "irq");
	return IRQ_HANDLED;
}

#if defined(CONFIG_TEE_TUI_HI3650)
static int tui_fp_init(void *data, int secure)
{
	struct fp_data *fp = g_fingerprint;

	if (!fp || fp->use_tp_irq == USE_TP_IRQ)
		return -EINVAL;

	if (fp->irq_gpio / GPIO_NUM_PER_GROUP == tp_gpio_num / GPIO_NUM_PER_GROUP) {
		mutex_lock(&tui_flg_lock);
		tui_flg = secure ? 1 : 0;
		mutex_unlock(&tui_flg_lock);
		if (secure)
			fp_irq_disable(fp);
		else
			fp_irq_enable(fp);
	}
	return 0;
}
#endif

static int fp_open(struct inode *inode, struct file *file)
{
	file->private_data = container_of(inode->i_cdev, struct fp_data, cdev);
	return 0;
}

static ssize_t fp_write(struct file *file, const char __user *buff,
			size_t count, loff_t *ppos)
{
	return count;
}

static ssize_t fp_read(struct file *file, char __user *buff,
		       size_t count, loff_t *ppos)
{
	return silead_read(file, buff, count);
}

static unsigned int fp_poll(struct file *file, poll_table *wait)
{
	return silead_poll(file, wait);
}

static int fp_release(struct inode *inode, struct file *file)
{
	struct fp_data *fp = file->private_data;

	silead_release(fp, file);
	return 0;
}

static int fp_ioc_send_uevent(struct fp_data *fp, const void __user *argp)
{
	int event = FP_KEY_MIN;

	if (copy_from_user(&event, argp, sizeof(event)))
		return -EFAULT;
	if (event < FP_KEY_MIN || event > FP_KEY_MAX)
		return -EFAULT;

	fp_input_report(fp, event);
	return 0;
}

static int fp_ioc_get_irq_status(struct fp_data *fp, void __user *argp)
{
	int status = fp_get_irq_status(fp);

	if (status != GPIO_LOW_LEVEL && status != GPIO_HIGH_LEVEL)
		return -EFAULT;
	if (copy_to_user(argp, &status, sizeof(status)))
		return -EFAULT;
	return 0;
}

static int fp_ioc_set_wakelock_status(struct fp_data *fp, const void __user *argp)
{
	int value = 0;

	if (copy_from_user(&value, argp, sizeof(value)))
		return -EFAULT;
	fp->wakeup_enabled = (value != 0);
	return 0;
}

static int fp_ioc_send_sensorid(struct fp_data *fp, const void __user *argp)
{
	unsigned int sensor_id = 0;

	if (copy_from_user(&sensor_id, argp, sizeof(sensor_id)))
		return -EFAULT;
	fp->sensor_id = sensor_id;
	fp_dsm_update_vendor_info(fp);
	return 0;
}

static int fp_ioc_send_sensorid_ud(struct fp_data *fp, const void __user *argp)
{
	unsigned int sensor_id = 0;

	if (copy_from_user(&sensor_id, argp, sizeof(sensor_id)))
		return -EFAULT;
	fp->sensor_id_ud = sensor_id;
	return 0;
}

static int fp_ioc_set_ipc_wakelocks(struct fp_data *fp, const void __user *argp)
{
	unsigned int val = 0;

	if (copy_from_user(&val, argp, sizeof(val)))
		return -EFAULT;
	if (val)
		pm_stay_awake(fp->dev);
	else
		pm_relax(fp->dev);
	return 0;
}

static int fp_ioc_check_hbm_status(struct fp_data *fp)
{
	if (fp->hbm_status == HBM_ON)
		return 0;
	if (wait_event_timeout(fp->hbm_queue, fp->hbm_status == HBM_ON,
			       HBM_WAIT_TIMEOUT) <= 0)
		return -EFAULT;
	return 0;
}

static int fp_ioc_get_bigdata(struct fp_data *fp, void __user *argp)
{
	if (copy_to_user(argp, &fp->fingerprint_bigdata,
			 sizeof(fp->fingerprint_bigdata)))
		return -EFAULT;
	return 0;
}

static int fp_ioc_update_te(void)
{
	de_open_update_te();
	return 0;
}

static long fp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct fp_data *fp = file->private_data;
	void __user *argp = (void __user *)(uintptr_t)arg;

	if (!fp)
		return -EFAULT;

	if (_IOC_TYPE(cmd) == SIFP_IOC_MAGIC)
		return silead_ioctl(file, fp, cmd, argp);
	if (_IOC_TYPE(cmd) == SPI_IOC_MAGIC)
		return silead_spi_ioctl(fp, cmd, argp);
	if (_IOC_TYPE(cmd) != FP_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case FP_IOC_CMD_ENABLE_IRQ:
		fp_irq_enable(fp);
		return 0;
	case FP_IOC_CMD_DISABLE_IRQ:
		fp_irq_disable(fp);
		return 0;
	case FP_IOC_CMD_SEND_UEVENT:
		return fp_ioc_send_uevent(fp, argp);
	case FP_IOC_CMD_GET_IRQ_STATUS:
		return fp_ioc_get_irq_status(fp, argp);
	case FP_IOC_CMD_SET_WAKELOCK_STATUS:
		return fp_ioc_set_wakelock_status(fp, argp);
	case FP_IOC_CMD_SEND_SENSORID:
		return fp_ioc_send_sensorid(fp, argp);
	case FP_IOC_CMD_SEND_SENSORID_UD:
		return fp_ioc_send_sensorid_ud(fp, argp);
	case FP_IOC_CMD_SET_IPC_WAKELOCKS:
		return fp_ioc_set_ipc_wakelocks(fp, argp);
	case FP_IOC_CMD_CHECK_HBM_STATUS:
		return fp_ioc_check_hbm_status(fp);
	case FP_IOC_CMD_RESET_HBM_STATUS:
		fp->hbm_status = HBM_NONE;
		return 0;
	case FP_IOC_CMD_SET_POWEROFF:
		fp_sensor_poweroff(fp, FP_LDO_TYPE_EXTERN);
		fp_sensor_poweroff(fp, FP_LDO_TYPE_DVDD);
		return 0;
	case FP_IOC_CMD_GET_BIGDATA:
		return fp_ioc_get_bigdata(fp, argp);
	case FP_IOC_CMD_NOTIFY_DISPLAY_FP_DOWN_UD:
		return fp_ioc_update_te();
	case FP_IOC_CMD_SET_POWERON:
		fp_sensor_poweron(fp, FP_LDO_TYPE_EXTERN);
		fp_sensor_poweron(fp, FP_LDO_TYPE_DVDD);
		return 0;
	default:
		return -EFAULT;
	}
}

#ifdef CONFIG_COMPAT
static long fp_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return fp_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations fp_fops = {
	.owner		= THIS_MODULE,
	.open		= fp_open,
	.write		= fp_write,
	.read		= fp_read,
	.poll		= fp_poll,
	.release	= fp_release,
	.unlocked_ioctl	= fp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= fp_compat_ioctl,
#endif
};

static void fp_input_configure(struct fp_data *fp)
{
	static const unsigned int nav_keys[] = {
		EVENT_UP, EVENT_DOWN, EVENT_LEFT, EVENT_RIGHT,
		EVENT_HOLD, EVENT_CLICK, EVENT_DCLICK,
		EVENT_FINGER_UP, EVENT_FINGER_DOWN,
		EVENT_FINGER_IDENTIFY, EVENT_IDENTIFY_END, EVENT_FINGER_ENROLL,
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(nav_keys); i++)
		input_set_capability(fp->input_dev, EV_KEY, nav_keys[i]);

	if (fp->cts_home > 0)
		input_set_capability(fp->input_dev, EV_KEY, EVENT_CTS_HOME);
}

#if defined(CONFIG_FB)
static int fp_fb_notifier_cb(struct notifier_block *self,
			     unsigned long event, void *data)
{
	struct fb_event *ev = data;
	struct fp_data *fp;
	int *blank;

	if (!ev || !self)
		return 0;

	fp = container_of(self, struct fp_data, fb_fp_notify);
	smp_rmb();

	if (ev->data && event == FB_EVENT_BLANK && ev->info == registered_fb[0]) {
		blank = ev->data;
		if (*blank == FB_BLANK_UNBLANK && fp->irq_enabled)
			sysfs_notify(&fp->pf_dev->dev.kobj, NULL, "irq");
	}
	return 0;
}
#endif

static int fp_chardev_create(struct fp_data *fp, struct device *dev)
{
	int ret;

	fp->class = class_create(THIS_MODULE, FP_CLASS_NAME);
	if (IS_ERR(fp->class)) {
		ret = PTR_ERR(fp->class);
		fp->class = NULL;
		return ret;
	}

	ret = alloc_chrdev_region(&fp->devno, 0, 1, FP_DEV_NAME);
	if (ret)
		goto err_class;

	fp->device = device_create(fp->class, NULL, fp->devno, NULL, "%s", FP_DEV_NAME);
	if (IS_ERR(fp->device)) {
		ret = PTR_ERR(fp->device);
		fp->device = NULL;
		goto err_chrdev;
	}

	cdev_init(&fp->cdev, &fp_fops);
	fp->cdev.owner = THIS_MODULE;
	ret = cdev_add(&fp->cdev, fp->devno, 1);
	if (ret)
		goto err_device;

	fp->input_dev = devm_input_allocate_device(dev);
	if (!fp->input_dev) {
		ret = -ENOMEM;
		goto err_cdev;
	}
	fp->input_dev->name = "fingerprint";
	fp_input_configure(fp);

	ret = input_register_device(fp->input_dev);
	if (ret)
		goto err_cdev;

	return 0;

err_cdev:
	cdev_del(&fp->cdev);
err_device:
	device_destroy(fp->class, fp->devno);
	fp->device = NULL;
err_chrdev:
	unregister_chrdev_region(fp->devno, 1);
err_class:
	class_destroy(fp->class);
	fp->class = NULL;
	return ret;
}

static void fp_chardev_destroy(struct fp_data *fp)
{
	cdev_del(&fp->cdev);
	if (fp->class) {
		if (fp->device) {
			device_destroy(fp->class, fp->devno);
			fp->device = NULL;
		}
		unregister_chrdev_region(fp->devno, 1);
		class_destroy(fp->class);
		fp->class = NULL;
	}
}

static int fp_irq_init(struct fp_data *fp, struct device *dev)
{
	unsigned long irqf = IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_SUSPEND;
	int ret;

	if (fp->irq_custom_scheme == FP_IRQ_SCHEME_ONE)
		irqf |= IRQF_TRIGGER_FALLING;

	device_init_wakeup(dev, true);
	wakeup_source_init(&fp->ttw_wl, "fpc_ttw_wl");
	init_waitqueue_head(&fp->hbm_queue);
	mutex_init(&fp->lock);

	if (fp->use_tp_irq != USE_TP_IRQ) {
		ret = devm_request_threaded_irq(dev, gpio_to_irq(fp->irq_gpio), NULL,
						fingerprint_irq_handler, irqf,
						dev_name(dev), fp);
		if (ret) {
			hwlog_err("%s request_irq(%d) failed: %d\n",
				  __func__, gpio_to_irq(fp->irq_gpio), ret);
			wakeup_source_trash(&fp->ttw_wl);
			mutex_destroy(&fp->lock);
			return ret;
		}
		enable_irq_wake(gpio_to_irq(fp->irq_gpio));
		fp->wakeup_enabled = true;
		fp->irq_enabled = true;
	}

	fp->nav_stat = 0;
	fp->sensor_id = 0;
	fp->hbm_status = HBM_NONE;
	fp->fingerprint_bigdata.lcd_charge_time = 60;
	fp->fingerprint_bigdata.lcd_on_time = 50;
	fp->fingerprint_bigdata.cpu_wakeup_time = 80;

	g_fingerprint = fp;
	if (fp->pen_anti_enable) {
		pen_nb.notifier_call = stylus_pen_notify_fp;
		ts_event_notifier_register(&pen_nb);
	}
	return 0;
}

static int fingerprint_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct fp_data *fp;
	int ret;

	fp_dsm_init();

	if (!dev->of_node) {
		ret = -EINVAL;
		goto fail;
	}

	fp = devm_kzalloc(dev, sizeof(*fp), GFP_KERNEL);
	if (!fp) {
		ret = -ENOMEM;
		goto fail;
	}

	fp->dev = dev;
	fp->pf_dev = pdev;
	dev_set_drvdata(dev, fp);

	ret = fp_parse_dts(dev, fp);
	if (ret)
		goto fail;

	ret = fp_reset_gpio_init(fp);
	if (ret)
		goto fail;

	fp_power_init(fp);
	fp_apply_custom_timing(fp);

#if defined(CONFIG_TEE_TUI_HI3650)
	register_tui_driver(tui_fp_init, "fp", NULL);
#endif

	if (fp->module_id_gpio >= 0) {
		ret = fp_read_module_vendor(fp);
		if (ret < 0)
			goto fail;
	}

	ret = silead_probe(fp);
	if (ret)
		goto fail;

	ret = fp_chardev_create(fp, dev);
	if (ret)
		goto err_silead;

	ret = sysfs_create_group(&pdev->dev.kobj, &fp_attr_group);
	if (ret)
		goto err_chardev;

	ret = fp_irq_init(fp, dev);
	if (ret)
		goto err_sysfs;

#if defined(CONFIG_FB)
	if (fp->notify_enable == FP_UNBLANK_NOTIFY_ENABLE) {
		fp->fb_fp_notify.priority = -1;
		fp->fb_fp_notify.notifier_call = fp_fb_notifier_cb;
		if (fb_register_client(&fp->fb_fp_notify))
			hwlog_err("%s fb_register_client failed\n", __func__);
	}
#endif

	hwlog_info("fingerprint_probe OK\n");
	return 0;

err_sysfs:
	sysfs_remove_group(&pdev->dev.kobj, &fp_attr_group);
err_chardev:
	fp_chardev_destroy(fp);
err_silead:
	silead_remove(fp);
fail:
	fp_dsm_notify_probe_fail(ret);
	return ret;
}

static int fingerprint_remove(struct platform_device *pdev)
{
	struct fp_data *fp = dev_get_drvdata(&pdev->dev);

	if (!fp)
		return -EINVAL;

	silead_remove(fp);
	g_fingerprint = NULL;

	if (fp->use_tp_irq != USE_TP_IRQ)
		disable_irq_wake(gpio_to_irq(fp->irq_gpio));

	fp_power_remove(fp);

	if (fp->pen_anti_enable)
		ts_event_notifier_unregister(&pen_nb);

#if defined(CONFIG_FB)
	if (fp->notify_enable == FP_UNBLANK_NOTIFY_ENABLE)
		fb_unregister_client(&fp->fb_fp_notify);
#endif

	sysfs_remove_group(&pdev->dev.kobj, &fp_attr_group);
	fp_chardev_destroy(fp);
	mutex_destroy(&fp->lock);
	wakeup_source_trash(&fp->ttw_wl);
	return 0;
}

static int fingerprint_suspend(struct device *dev)
{
#if defined(CONFIG_HUAWEI_DSM)
	struct fp_data *fp = dev_get_drvdata(dev);

	if (!fp)
		return -EINVAL;
	if (!runmode_is_factory() && fp->sensor_id != 0 &&
	    fp->navigation_adjust1 == NAVIGATION_ADJUST_REVERSE &&
	    !(fp->irq_enabled || fp->irq_sensorhub_enabled))
		hwlog_err("irq not enabled before suspend\n");
#endif
	atomic_set(&g_pen_in_range_status, TS_PEN_OUT_RANGE);
	return 0;
}

static int fingerprint_resume(struct device *dev)
{
	return 0;
}

static const struct dev_pm_ops fingerprint_pm = {
	.suspend = fingerprint_suspend,
	.resume = fingerprint_resume,
};

static const struct of_device_id fingerprint_of_match[] = {
	{ .compatible = "fpc,fingerprint" },
	{},
};
MODULE_DEVICE_TABLE(of, fingerprint_of_match);

static struct platform_driver fingerprint_driver = {
	.driver = {
		.name = "fingerprint",
		.owner = THIS_MODULE,
		.of_match_table = fingerprint_of_match,
		.pm = &fingerprint_pm,
	},
	.probe = fingerprint_probe,
	.remove = fingerprint_remove,
};

static int __init fingerprint_init(void)
{
	int ret = platform_driver_register(&fingerprint_driver);

	if (ret)
		hwlog_err("%s failed: %d\n", __func__, ret);
	return ret;
}

static void __exit fingerprint_exit(void)
{
	platform_driver_unregister(&fingerprint_driver);
#if defined(CONFIG_TEE_TUI)
	unregister_tui_driver("fp");
#endif
}

module_init(fingerprint_init);
module_exit(fingerprint_exit);

MODULE_LICENSE("GPL v2");
