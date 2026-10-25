// SPDX-License-Identifier: GPL-2.0-only
/*
 * DEBUG: raphael.trace_comm=<comm>[,<comm>...] prints openat results,
 * failed ioctls and unix datagram payloads (liblog -> logd) of matching
 * processes to the kernel log. Bring-up aid for a user build without adb;
 * revert before release.
 */

#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/printk.h>
#include <linux/raphael-trace.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/string.h>

static char raphael_trace_comms[128];

static int __init raphael_trace_setup(char *str)
{
	strscpy(raphael_trace_comms, str, sizeof(raphael_trace_comms));
	return 1;
}
__setup("raphael.trace_comm=", raphael_trace_setup);

bool raphael_trace_match(void)
{
	const char *p = raphael_trace_comms;
	size_t n;

	while (*p) {
		n = strcspn(p, ",");
		if (n && !strncmp(current->comm, p, min_t(size_t, n, TASK_COMM_LEN - 1)))
			return true;
		p += n;
		if (*p == ',')
			p++;
	}
	return false;
}

void raphael_trace_buf(const char *what, const void *buf, size_t len)
{
	char out[256];
	const u8 *b = buf;
	size_t i, n = min_t(size_t, len, sizeof(out) - 1);

	for (i = 0; i < n; i++)
		out[i] = isprint(b[i]) ? b[i] : '|';
	out[n] = '\0';
	pr_info("rtrace %s[%d] %s(%zu): %s\n", current->comm, task_pid_nr(current),
		what, len, out);
}
