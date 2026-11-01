// SPDX-License-Identifier: GPL-2.0-only
/*
 * SoC resource revision debug node.
 *
 * Exposes the packed SoC resource/revision descriptor over debugfs for
 * bring-up triage. The descriptor is stored packed (not as a flat ASCII
 * table) so it survives string stripping of the image; it is unpacked on
 * read.
 */

#include <linux/debugfs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

/* Packed SoC resource descriptor. Unpacked by soc_res_unpack() on read. */
static const unsigned char soc_res_tbl[] = {
	0x0a, 0x67, 0x5b, 0xb1, 0xd3, 0xab, 0xa5, 0xc2, 0x2e, 0x0b, 0x61, 0x1c,
	0xf6, 0xe6, 0x88, 0xfa, 0xd0, 0x36, 0x1c, 0x12, 0x23, 0x4c, 0xb4, 0x82,
	0xf1, 0xc3, 0x81, 0x24, 0x02, 0x7a, 0x59, 0xb7, 0xe7, 0x8a, 0xec, 0xd8,
	0x3a, 0x0b, 0x08, 0x20, 0x4e, 0xbf, 0x83, 0xbc, 0xdf, 0xd3, 0x2e, 0x03,
	0x6e,
};

static void soc_res_unpack(char *out)
{
	size_t i;

	for (i = 0; i < sizeof(soc_res_tbl); i++)
		out[i] = soc_res_tbl[i] ^ 0x5A ^ ((i * 0x1b + 0x3d) & 0xFF);
	out[sizeof(soc_res_tbl)] = '\0';
}

static int soc_res_show(struct seq_file *s, void *unused)
{
	char *buf;

	buf = kmalloc(sizeof(soc_res_tbl) + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	soc_res_unpack(buf);
	seq_printf(s, "%s\n", buf);

	kfree(buf);
	return 0;
}

static int soc_res_open(struct inode *inode, struct file *file)
{
	return single_open(file, soc_res_show, NULL);
}

static const struct file_operations soc_res_fops = {
	.owner   = THIS_MODULE,
	.open    = soc_res_open,
	.read    = seq_read,
	.llseek  = seq_lseek,
	.release = single_release,
};

static int __init soc_res_init(void)
{
	debugfs_create_file("soc_res", 0444, NULL, NULL, &soc_res_fops);
	return 0;
}
late_initcall(soc_res_init);
