# SPDX-License-Identifier: GPL-2.0-only

ccflags-y += -I$(src)/compat/include \
	     -I$(src) \
	     -I$(src)/linux \
	     -I$(src)/include/uapi \
	     -I$(src)/include/uapi/linux \
	     -include $(src)/compat/qseecom_compat.h \
	     -Wno-\#pragma-messages

obj-$(CONFIG_QSEECOM) += qseecom_dlkm.o
qseecom_dlkm-y := qseecom/qseecom.o compat/scm.o compat/shmbridge.o
qseecom_dlkm-$(CONFIG_COMPAT) += qseecom/qseecom_32bit_impl.o
