# SPDX-License-Identifier: GPL-2.0-only
#
# Makefile for the RMNET module
#

rmnet-y		 := rmnet_config.o
rmnet-y		 += rmnet_vnd.o
rmnet-y		 += rmnet_handlers.o
rmnet-y		 += rmnet_map_data.o
rmnet-y		 += rmnet_map_command.o
rmnet-$(CONFIG_RMNET_QMI_DFC) += qmi_rmnet.o dfc_qmi.o
rmnet-$(CONFIG_RMNET_WDA_POWERSAVE) += wda_qmi.o
obj-$(CONFIG_RMNET) += rmnet.o
