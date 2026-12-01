/* SPDX-License-Identifier: GPL-2.0 */
#define pr_fmt(fmt) "silead_fp: " fmt

#include "silead.h"

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/hisi/hisi_idle_sleep.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/uaccess.h>

/* Kirin 710A AO_CRG registers controlling SPI2 clock and reset */
#define SIL_AO_CRG_BASE		0xffd7e000
#define SIL_AO_CRG_SIZE		0x1000
#define SIL_AO_CRG_CLK_EN	0x10
#define SIL_AO_CRG_RST_DIS	0x24
#define SIL_AO_CRG_RST_STAT	0x28
#define SIL_AO_CRG_SPI2_BIT	BIT(30)

static void silead_queue_push(struct silead_ctx *s, u8 msg)
{
	unsigned long flags;

	spin_lock_irqsave(&s->q_lock, flags);
	if (s->q_cnt < SIL_MSG_QLEN) {
		s->q[(s->q_head + s->q_cnt) % SIL_MSG_QLEN] = msg;
		WRITE_ONCE(s->q_cnt, s->q_cnt + 1);
	}
	spin_unlock_irqrestore(&s->q_lock, flags);
	wake_up_interruptible_all(&s->wq);
}

static bool silead_queue_pop(struct silead_ctx *s, u8 *msg)
{
	unsigned long flags;
	bool ok = false;

	spin_lock_irqsave(&s->q_lock, flags);
	if (s->q_cnt) {
		*msg = s->q[s->q_head];
		s->q_head = (s->q_head + 1) % SIL_MSG_QLEN;
		WRITE_ONCE(s->q_cnt, s->q_cnt - 1);
		ok = true;
	}
	spin_unlock_irqrestore(&s->q_lock, flags);
	return ok;
}

static void silead_queue_drop(struct silead_ctx *s, int msg)
{
	unsigned long flags;
	unsigned int i, n = 0;
	u8 tmp[SIL_MSG_QLEN];

	spin_lock_irqsave(&s->q_lock, flags);
	for (i = 0; i < s->q_cnt; i++) {
		u8 m = s->q[(s->q_head + i) % SIL_MSG_QLEN];

		if (msg < 0 || m == msg)
			continue;
		tmp[n++] = m;
	}
	memcpy(s->q, tmp, n);
	s->q_head = 0;
	WRITE_ONCE(s->q_cnt, n);
	spin_unlock_irqrestore(&s->q_lock, flags);
}

static void silead_hw_power_reset(struct fp_data *fp)
{
	fp_sensor_poweron(fp, FP_LDO_TYPE_EXTERN);
	usleep_range(5000, 5500);

	if (gpio_is_valid(fp->cs0_gpio)) {
		int cs_req = gpio_request(fp->cs0_gpio, "fp_probe_cs");

		gpio_direction_output(fp->cs0_gpio, 1);
		if (cs_req == 0)
			gpio_free(fp->cs0_gpio);
	}
	if (gpio_is_valid(fp->rst_gpio)) {
		gpio_direction_output(fp->rst_gpio, 0);
		usleep_range(5000, 5500);
		gpio_direction_output(fp->rst_gpio, 1);
		usleep_range(10000, 11000);
	}
}

static int silead_hw_enable_spi_clk(void)
{
	void __iomem *ao_crg = ioremap(SIL_AO_CRG_BASE, SIL_AO_CRG_SIZE);

	if (!ao_crg)
		return -ENOMEM;

	writel(SIL_AO_CRG_SPI2_BIT, ao_crg + SIL_AO_CRG_CLK_EN);
	writel(SIL_AO_CRG_SPI2_BIT, ao_crg + SIL_AO_CRG_RST_DIS);
	udelay(50);
	(void)readl(ao_crg + SIL_AO_CRG_RST_STAT);
	iounmap(ao_crg);
	return 0;
}

static int silead_do_init_locked(struct fp_data *fp, struct file *file,
				 void __user *argp)
{
	struct silead_ctx *s = fp->silead;
	struct fp_dev_conf_t conf;
	int r;

	BUILD_BUG_ON(sizeof(struct fp_dev_conf_t) != 48);

	if (s->inited && s->owner != file)
		return -EBUSY;

	if (!s->inited) {
		silead_vote_acquire(s);
		silead_hw_power_reset(fp);
		r = silead_hw_enable_spi_clk();
		silead_vote_release(s);
		if (r)
			return r;

		silead_queue_drop(s, -1);
		atomic_set(&s->irq_pending, 0);
		atomic_set(&s->wait_cancel, 0);
		silead_inval_cache(s);
		s->page = 0;
		s->win = 0;
		s->owner = file;
		WRITE_ONCE(s->inited, true);
	}

	memset(&conf, 0, sizeof(conf));
	conf.bits = 8;
	conf.delay = 100;
	conf.speed = 8000000;
	BUILD_BUG_ON(sizeof("/dev/" FP_DEV_NAME) - 1 != sizeof(conf.dev));
	memcpy(conf.dev, "/dev/" FP_DEV_NAME, sizeof(conf.dev));
	if (copy_to_user(argp, &conf, sizeof(conf)))
		return -EFAULT;
	return 0;
}

static void silead_do_deinit_locked(struct fp_data *fp)
{
	struct silead_ctx *s = fp->silead;

	if (!s || !s->inited)
		return;

	fp_irq_disable(fp);
	silead_queue_drop(s, -1);
	atomic_set(&s->irq_pending, 0);
	atomic_set(&s->wait_cancel, 1);
	WRITE_ONCE(s->inited, false);
	silead_queue_push(s, SIL_MSG_DISCONNECT);
	silead_inval_cache(s);
	s->owner = NULL;
	if (s->vote_cnt) {
		hisi_idle_sleep_vote(ID_IOMCU, 0);
		s->vote_cnt = 0;
	}
	__pm_relax(&s->ws);
}

int silead_probe(struct fp_data *fp)
{
	struct silead_ctx *s;

	s = devm_kzalloc(fp->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;

	s->cap_buf = devm_kzalloc(fp->dev, SIL_FRAME_OUT_LEN, GFP_KERNEL);
	if (!s->cap_buf)
		return -ENOMEM;

	mutex_init(&s->lock);
	spin_lock_init(&s->q_lock);
	init_waitqueue_head(&s->wq);
	wakeup_source_init(&s->ws, "silead_fp");

	s->spi_bits = 8;
	s->spi_speed = 8000000;
	s->cur_page = SIL_PAGE_INVALID;
	s->mode_cur = SIL_MODE_UNKNOWN;
	s->fw_n = 1;
	atomic_set(&s->irq_pending, 0);
	atomic_set(&s->wait_cancel, 0);

	fp->silead = s;
	return 0;
}

void silead_remove(struct fp_data *fp)
{
	struct silead_ctx *s = fp->silead;

	if (!s)
		return;

	mutex_lock(&s->lock);
	silead_do_deinit_locked(fp);
	mutex_unlock(&s->lock);
	wakeup_source_trash(&s->ws);
	mutex_destroy(&s->lock);
	fp->silead = NULL;
}

void silead_on_irq(struct fp_data *fp)
{
	struct silead_ctx *s = fp->silead;

	if (!s || !READ_ONCE(s->inited))
		return;
	if (!gpio_get_value(fp->irq_gpio))
		return;

	__pm_wakeup_event(&s->ws, SIL_WS_IRQ_MS);
	atomic_set(&s->irq_pending, 1);
	silead_queue_push(s, SIL_MSG_IRQ);
}

ssize_t silead_read(struct file *file, char __user *buff, size_t count)
{
	struct fp_data *fp = file->private_data;
	struct silead_ctx *s = fp ? fp->silead : NULL;
	u8 msg;

	if (!count || !s)
		return 0;

	while (!silead_queue_pop(s, &msg)) {
		if (!READ_ONCE(s->inited))
			return 0;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(s->wq,
				READ_ONCE(s->q_cnt) || !READ_ONCE(s->inited)))
			return -ERESTARTSYS;
	}
	if (copy_to_user(buff, &msg, 1))
		return -EFAULT;
	return 1;
}

unsigned int silead_poll(struct file *file, poll_table *wait)
{
	struct fp_data *fp = file->private_data;
	struct silead_ctx *s = fp ? fp->silead : NULL;

	if (!s)
		return DEFAULT_POLLMASK;

	poll_wait(file, &s->wq, wait);
	if (READ_ONCE(s->q_cnt))
		return POLLIN | POLLRDNORM;
	if (!READ_ONCE(s->inited))
		return DEFAULT_POLLMASK;
	return 0;
}

void silead_release(struct fp_data *fp, struct file *file)
{
	struct silead_ctx *s = fp ? fp->silead : NULL;

	if (!s)
		return;

	mutex_lock(&s->lock);
	if (file == s->owner)
		silead_do_deinit_locked(fp);
	mutex_unlock(&s->lock);
}

static long silead_wait_irq_legacy(struct silead_ctx *s, struct file *file,
				   void __user *argp)
{
	u8 msg;

	while (!silead_queue_pop(s, &msg)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (!READ_ONCE(s->inited))
			return -ENODEV;
		if (wait_event_interruptible(s->wq,
				READ_ONCE(s->q_cnt) || !READ_ONCE(s->inited)))
			return -ERESTARTSYS;
	}
	return put_user(msg, (u8 __user *)argp);
}

static long silead_fast_wait_irq(struct silead_ctx *s, struct file *file,
				 void __user *argp)
{
	struct sil_wait_irq_arg req;
	long rem;
	int ev = -1;

	BUILD_BUG_ON(sizeof(struct sil_wait_irq_arg) != 16);

	if (argp) {
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
	} else {
		memset(&req, 0, sizeof(req));
	}

	if (req.flags & SIL_WAIT_F_CLEAR_IRQ) {
		atomic_set(&s->irq_pending, 0);
		silead_queue_drop(s, SIL_MSG_IRQ);
	}
	if (req.flags & SIL_WAIT_F_CLEAR_CANCEL)
		atomic_set(&s->wait_cancel, 0);

	for (;;) {
		if (atomic_xchg(&s->wait_cancel, 0)) {
			ev = SIL_WAIT_EVENT_CANCEL;
			break;
		}
		if (!READ_ONCE(s->inited))
			return -ENODEV;
		if (atomic_xchg(&s->irq_pending, 0)) {
			silead_queue_drop(s, SIL_MSG_IRQ);
			ev = SIL_WAIT_EVENT_IRQ;
			break;
		}
		if (ev == SIL_WAIT_EVENT_TIMEOUT)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (!req.timeout_ms) {
			if (wait_event_interruptible(s->wq,
					atomic_read(&s->wait_cancel) ||
					atomic_read(&s->irq_pending) ||
					!READ_ONCE(s->inited)))
				return -ERESTARTSYS;
		} else {
			rem = wait_event_interruptible_timeout(s->wq,
					atomic_read(&s->wait_cancel) ||
					atomic_read(&s->irq_pending) ||
					!READ_ONCE(s->inited),
					msecs_to_jiffies(req.timeout_ms));
			if (rem < 0)
				return -ERESTARTSYS;
			if (rem == 0)
				ev = SIL_WAIT_EVENT_TIMEOUT;
		}
	}

	if (argp) {
		req.out_event = (u32)ev;
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
	}
	return ev;
}

long silead_ioctl(struct file *file, struct fp_data *fp, unsigned int cmd,
		  void __user *argp)
{
	static const char ver[10] = "0.1.1";
	struct silead_ctx *s = fp->silead;
	long ret = 0;
	u8 v8;

	if (!s)
		return -ENODEV;

	if (cmd == SIFP_IOC_WAIT_IRQ)
		return silead_wait_irq_legacy(s, file, argp);
	if (cmd == SIL_IOC_WAIT_IRQ)
		return silead_fast_wait_irq(s, file, argp);
	if (cmd == SIL_IOC_CANCEL_WAIT) {
		atomic_set(&s->wait_cancel, 1);
		wake_up_interruptible_all(&s->wq);
		return 0;
	}
	if (cmd == SIL_IOC_CAPTURE_FRAME)
		return silead_capture_frame(fp, argp);

	mutex_lock(&s->lock);
	switch (cmd) {
	case SIFP_IOC_INIT:
		ret = silead_do_init_locked(fp, file, argp);
		break;
	case SIFP_IOC_DEINIT:
		silead_do_deinit_locked(fp);
		break;
	case SIFP_IOC_RESET:
		ret = get_user(v8, (u8 __user *)argp);
		if (ret)
			break;
		if (!gpio_is_valid(fp->rst_gpio)) {
			ret = -ENODEV;
			break;
		}
		if (!v8)
			v8 = 5;
		gpio_direction_output(fp->rst_gpio, 0);
		usleep_range(v8 * 1000, v8 * 1000 + 500);
		gpio_direction_output(fp->rst_gpio, 1);
		usleep_range(v8 * 1000, v8 * 1000 + 500);
		silead_inval_cache(s);
		break;
	case SIFP_IOC_ENABLE_IRQ:
		silead_queue_drop(s, SIL_MSG_IRQ);
		atomic_set(&s->irq_pending, 0);
		atomic_set(&s->wait_cancel, 0);
		fp_irq_enable(fp);
		break;
	case SIFP_IOC_DISABLE_IRQ:
		fp_irq_disable(fp);
		break;
	case SIFP_IOC_CLR_IRQ:
		silead_queue_drop(s, SIL_MSG_IRQ);
		atomic_set(&s->irq_pending, 0);
		atomic_set(&s->wait_cancel, 0);
		break;
	case SIL_IOC_EXEC_REGS:
		ret = silead_exec_regs(fp, argp);
		break;
	case SIFP_IOC_IRQ_STATUS:
		ret = put_user((u8)fp_get_irq_status(fp), (u8 __user *)argp);
		break;
	case SIFP_IOC_SCR_STATUS:
		ret = put_user((u8)1, (u8 __user *)argp);
		break;
	case SIFP_IOC_GET_VER:
		ret = copy_to_user(argp, ver, sizeof(ver)) ? -EFAULT : 0;
		break;
	case SIFP_IOC_PKG_SIZE:
		ret = put_user((u8)0, (u8 __user *)argp);
		break;
	case SIFP_IOC_DBG_LEVEL:
		ret = get_user(v8, (u8 __user *)argp);
		if (!ret) {
			s->dbg_level = v8;
			ret = put_user(s->dbg_level, (u8 __user *)argp);
		}
		break;
	case SIFP_IOC_WAKELOCK:
		ret = get_user(v8, (u8 __user *)argp);
		if (ret)
			break;
		if (v8)
			__pm_stay_awake(&s->ws);
		else
			__pm_wakeup_event(&s->ws, SIL_WS_GRACE_MS);
		break;
	case SIFP_IOC_ACQ_SPI:
	case SIFP_IOC_RLS_SPI:
	case SIFP_IOC_PWDN:
	case SIFP_IOC_SET_KMAP:
	case SIFP_IOC_PROC_NODE:
	case SIFP_IOC_KEY_EVENT:
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&s->lock);
	return ret;
}
