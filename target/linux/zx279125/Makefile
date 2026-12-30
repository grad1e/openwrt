# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

ARCH:=arm
BOARD:=zx279125
BOARDNAME:=ZTE ZX279125 (GPON ONU)
FEATURES:=squashfs small_flash low_mem source-only
CPU_TYPE:=cortex-a9
SUBTARGETS:=generic
DEVICE_TYPE:=basic
KERNEL_PATCHVER:=6.18
KERNELNAME:=zImage

include $(INCLUDE_DIR)/target.mk

$(eval $(call BuildTarget))
