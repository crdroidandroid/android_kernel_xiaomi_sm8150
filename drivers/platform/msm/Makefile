# SPDX-License-Identifier: GPL-2.0-only
#
# msm-5.4 techpack/dataipa (drivers/platform/msm) and the kernel's
# drivers/platform/msm/ipa_fmwk, built for SM8150 (IPA v4.1, GSI v2.0).

DATAIPADRVTOP := $(srctree)/drivers/platform/msm

subdir-ccflags-y += -I$(srctree)/drivers/soc/qcom/msm-5.4-uapi/include/uapi
subdir-ccflags-y += -I$(DATAIPADRVTOP)/gsi
subdir-ccflags-y += -I$(DATAIPADRVTOP)/ipa
subdir-ccflags-y += -I$(DATAIPADRVTOP)/ipa/ipa_v3
subdir-ccflags-y += -I$(DATAIPADRVTOP)/ipa/ipa_v3/ipahal
subdir-ccflags-y += -I$(DATAIPADRVTOP)/ipa/ipa_clients
subdir-ccflags-$(CONFIG_IPA3_REGDUMP) += -I$(DATAIPADRVTOP)/ipa/ipa_v3/dump
subdir-ccflags-$(CONFIG_IPA3_REGDUMP_IPA_4_1) += -I$(DATAIPADRVTOP)/ipa/ipa_v3/dump/ipa4.1

obj-$(CONFIG_IPA3) += ipa_fmwk/
obj-$(CONFIG_GSI) += gsi/
obj-$(CONFIG_IPA3) += ipa/
subdir-ccflags-y += -Wno-error
# msm-5.4 uapi/driver structs end in [0] arrays that are written as flexible arrays
subdir-ccflags-y += -fstrict-flex-arrays=0
# IPADBG/IPAWANDBG are pr_debug: make them switchable via /proc/dynamic_debug/control
subdir-ccflags-y += -DDYNAMIC_DEBUG_MODULE
