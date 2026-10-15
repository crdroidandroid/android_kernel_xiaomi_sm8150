/* SPDX-License-Identifier: GPL-2.0-only */
/* DEBUG: raphael.trace_comm= syscall tracing for bring-up (revert before release) */
#ifndef _LINUX_RAPHAEL_TRACE_H
#define _LINUX_RAPHAEL_TRACE_H

#include <linux/types.h>

bool raphael_trace_match(void);
void raphael_trace_buf(const char *what, const void *buf, size_t len);
void raphael_trace_logerr_buf(const void *buf, size_t len);

#endif
