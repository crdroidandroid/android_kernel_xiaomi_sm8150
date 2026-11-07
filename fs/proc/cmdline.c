// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include "internal.h"

#if defined(CONFIG_CMDLINE_HWC_IS_SKU) || defined(CONFIG_CMDLINE_HWC_IS_PRODUCT_SKU)
#define ALTER_CMDLINE
#include <asm/setup.h>

#define HWC_STR_FIND "androidboot.hwc="

static char proc_command_line[COMMAND_LINE_SIZE];

static void proc_command_line_append(const char *key, const char *val,
				     size_t len)
{
	size_t used = strlen(proc_command_line);

	snprintf(proc_command_line + used, sizeof(proc_command_line) - used,
		 " %s=%.*s", key, (int)len, val);
}

static void __init proc_command_line_init(void)
{
	const char *hwc;
	size_t len;

	strscpy(proc_command_line, saved_command_line, sizeof(proc_command_line));

	hwc = strstr(saved_command_line, HWC_STR_FIND);
	if (!hwc)
		return;
	hwc += strlen(HWC_STR_FIND);
	len = strcspn(hwc, " ");
	if (!len)
		return;

	if (IS_ENABLED(CONFIG_CMDLINE_HWC_IS_SKU))
		proc_command_line_append("androidboot.hardware.sku", hwc, len);
	if (IS_ENABLED(CONFIG_CMDLINE_HWC_IS_PRODUCT_SKU))
		proc_command_line_append("androidboot.product.hardware.sku",
					 hwc, len);
}
#endif

#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
extern struct static_key_false susfs_is_fake_cmdline_or_bootconfig_buffer_set;
extern void susfs_spoof_cmdline_or_bootconfig(struct seq_file *m);
#endif

static int cmdline_proc_show(struct seq_file *m, void *v)
{
#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
	if (static_branch_unlikely(&susfs_is_fake_cmdline_or_bootconfig_buffer_set)) {
		susfs_spoof_cmdline_or_bootconfig(m);
		if (!m->count || m->buf[m->count - 1] != '\n')
			seq_putc(m, '\n');
		return 0;
	}
#endif
#ifdef ALTER_CMDLINE
	seq_puts(m, proc_command_line);
#else
	seq_puts(m, saved_command_line);
#endif
	seq_putc(m, '\n');
	return 0;
}

static int __init proc_cmdline_init(void)
{
	struct proc_dir_entry *pde;

#ifdef ALTER_CMDLINE
	proc_command_line_init();
#endif
	pde = proc_create_single("cmdline", 0, NULL, cmdline_proc_show);
	pde_make_permanent(pde);
#ifdef ALTER_CMDLINE
	pde->size = strlen(proc_command_line) + 1;
#else
	pde->size = saved_command_line_len + 1;
#endif
	return 0;
}
fs_initcall(proc_cmdline_init);
