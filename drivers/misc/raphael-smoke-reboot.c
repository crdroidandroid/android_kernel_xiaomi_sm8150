// SPDX-License-Identifier: GPL-2.0-only
/*
 * raphael.smoke_reboot=<seconds>: restart the phone that long after boot.
 * For unattended test boots of a full userspace that offers no remote
 * shell: the phone comes back to its normal (flashed) boot on its own.
 * raphael.smoke_reboot_cmd=<cmd> passes a restart command instead, e.g.
 * "bootloader" to land in fastboot with the pstore records still in RAM.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/reboot.h>
#include <linux/string.h>
#include <linux/workqueue.h>

static unsigned int raphael_smoke_secs;
static char raphael_smoke_cmd[32];

static int __init raphael_smoke_reboot_setup(char *str)
{
	return kstrtouint(str, 0, &raphael_smoke_secs) == 0;
}
__setup("raphael.smoke_reboot=", raphael_smoke_reboot_setup);

static int __init raphael_smoke_cmd_setup(char *str)
{
	strscpy(raphael_smoke_cmd, str, sizeof(raphael_smoke_cmd));
	return 1;
}
__setup("raphael.smoke_reboot_cmd=", raphael_smoke_cmd_setup);

static void raphael_smoke_reboot_fn(struct work_struct *work)
{
	pr_emerg("raphael: smoke_reboot: %u s elapsed, restarting %s\n",
		 raphael_smoke_secs, raphael_smoke_cmd);
	kernel_restart(raphael_smoke_cmd[0] ? raphael_smoke_cmd : NULL);
}
static DECLARE_DELAYED_WORK(raphael_smoke_reboot_work, raphael_smoke_reboot_fn);

static int __init raphael_smoke_reboot_init(void)
{
	if (!raphael_smoke_secs)
		return 0;

	pr_info("raphael: smoke_reboot: restarting in %u s\n", raphael_smoke_secs);
	schedule_delayed_work(&raphael_smoke_reboot_work,
			      msecs_to_jiffies(raphael_smoke_secs * 1000U));
	return 0;
}
late_initcall(raphael_smoke_reboot_init);
