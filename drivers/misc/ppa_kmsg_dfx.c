// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/hisi/kirin_partition.h>
#include <linux/hisi/hisi_partition.h>
#include <linux/hisi/rdr_hisi_platform.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/reboot.h>
#include <linux/stat.h>
#include <linux/syscalls.h>
#include <linux/workqueue.h>

#define DFX_FIRST_DELAY (5 * HZ)
#define DFX_POLL (1 * HZ)
#define DFX_FAST_PERIOD (1 * HZ)
#define DFX_FAST_RUNS 30
#define DFX_PERIOD (15 * HZ)
#define DFX_RUNS 70

static struct delayed_work dfx_work;
static int dfx_runs;
static DEFINE_MUTEX(dfx_lock);

static bool dfx_node_ready(void)
{
	char path[64];
	struct kstat st;

	if (flash_find_ptn_s(PART_DFX, path, sizeof(path)))
		return false;
	return !vfs_stat(path, &st);
}

static void dfx_save(void)
{
	mutex_lock(&dfx_lock);
	/* writes the fixed temp slot only, the dfx ring head is untouched */
	save_log_to_dfx_tempbuffer(AP_S_PRESS6S);
	sys_sync();
	mutex_unlock(&dfx_lock);
}

static void dfx_work_fn(struct work_struct *work)
{
	if (!dfx_node_ready()) {
		schedule_delayed_work(&dfx_work, DFX_POLL);
		return;
	}

	dfx_save();
	if (++dfx_runs < DFX_RUNS)
		schedule_delayed_work(&dfx_work, dfx_runs < DFX_FAST_RUNS ?
				      DFX_FAST_PERIOD : DFX_PERIOD);
}

static int dfx_reboot_event(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	if (dfx_node_ready())
		dfx_save();
	return NOTIFY_DONE;
}

static struct notifier_block dfx_reboot_nb = {
	.notifier_call = dfx_reboot_event,
	.priority = INT_MAX,
};

static int __init ppa_kmsg_dfx_init(void)
{
	INIT_DELAYED_WORK(&dfx_work, dfx_work_fn);
	schedule_delayed_work(&dfx_work, DFX_FIRST_DELAY);
	register_reboot_notifier(&dfx_reboot_nb);
	return 0;
}
late_initcall(ppa_kmsg_dfx_init);
