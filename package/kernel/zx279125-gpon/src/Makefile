# SPDX-License-Identifier: GPL-2.0-only
obj-m := zx279125-gpon.o
zx279125-gpon-y := gpon_zx279125.o gpon_ploam.o gpon_ploam_diag.o gpon_sn.o gpon_gem_us.o gpon_ddm.o \
	gpon_range_gate.o gpon_omci_core.o gpon_omci_me.o gpon_omci_trace.o
ccflags-y += -I$(src) -DCONFIG_GPON_PLOAM_DIAG=1 -DCONFIG_OLT_CTC=1
