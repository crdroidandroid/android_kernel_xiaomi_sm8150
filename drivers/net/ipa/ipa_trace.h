/* SPDX-License-Identifier: GPL-2.0 */

/* Step-by-step bring-up logging for the modem netdev (raphael debug). */
#ifndef _IPA_TRACE_H_
#define _IPA_TRACE_H_

#include <linux/device.h>
#include <linux/types.h>

/* ipa.trace=0 on the command line or /sys/module/ipa/parameters/trace */
extern bool ipa_trace;

#define ipa_trace_info(dev, fmt, ...)					\
	do {								\
		if (ipa_trace)						\
			dev_info(dev, "trace: " fmt, ##__VA_ARGS__);	\
	} while (0)

#endif /* _IPA_TRACE_H_ */
