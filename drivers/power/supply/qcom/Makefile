# SPDX-License-Identifier: GPL-2.0

ccflags-y += -I$(src)

# Built in only: CLO links these helpers into every module, which would
# clash once the drivers are built into the kernel.
obj-$(CONFIG_QCOM_POWER_SUPPLY_LIB)	+= pmic-voter.o battery-profile-loader.o

obj-$(CONFIG_QPNP_SMB5)		+= storm-watch.o step-chg-jeita.o battery.o \
				   smb5-lib.o smb5-iio.o smbx-get-chan.o \
				   qpnp-smb5.o schgm-flash.o
obj-$(CONFIG_QPNP_FG_GEN4)	+= qpnp-fg-gen4.o fg-alg.o fg-memif.o fg-util.o \
				   pmic-revid-compat.o
obj-$(CONFIG_SMB1390_CHARGE_PUMP_PSY)	+= smb1390-charger-psy.o
