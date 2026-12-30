# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

# The idea of removing unused LuCI pages is from AliLostInTheDark/openwrt-galachip.
LUCI_RES:=$(TARGET_DIR)/www/luci-static/resources
define Image/Prepare
	rm -f $(addprefix $(LUCI_RES)/view/network/,wireless.js dhcp.js dns.js switch* routes.js diagnostics.js) \
	      $(addprefix $(LUCI_RES)/view/status/,wireless.js channel_analysis.js nftables.js iptables.js connections.js routes* load.js bandwidth.js) \
	      $(addprefix $(LUCI_RES)/view/status/include/,40_dhcp.js 50_dsl.js 60_wifi.js) \
	      $(addprefix $(LUCI_RES)/view/system/,plugins.js repokeys.js mounts.js crontab.js leds.js) \
	      $(addprefix $(LUCI_RES)/icons/,wireguard* wifi* signal* tunnel* vrf* port_pse*)
	rm -rf $(LUCI_RES)/view/system/led-trigger $(TARGET_DIR)/lib/apk/db
	rm -f $(TARGET_DIR)/usr/bin/udbg $(TARGET_DIR)/usr/bin/luci-bwc \
	      $(TARGET_DIR)/etc/init.d/packet_steering $(TARGET_DIR)/etc/rc.d/*packet_steering
	$(SCRIPT_DIR)/../target/linux/zx279125/image/trim-menu.py $(TARGET_DIR)
	find $(TARGET_DIR) ! -type l -perm /022 ! -perm -1000 -exec chmod go-w {} +
endef

define Build/zx-slot
	$(SCRIPT_DIR)/../target/linux/zx279125/image/mkslot.py $(IMAGE_KERNEL) $(IMAGE_ROOTFS) $@
endef

define Device/Default
  PROFILES := Default
  DEVICE_DTS_DIR := ../dts
  KERNEL_LOADADDR := 0x40008000
  KERNEL_NAME := zImage
  KERNEL := kernel-bin | append-dtb | uImage none
  BLOCKSIZE := 64k
endef

define Device/optilink_op-xont-71000
  DEVICE_VENDOR := Optilink
  DEVICE_MODEL := OP-XONT 71000
  DEVICE_DTS := optilink-op-xont-71000
  DEVICE_PACKAGES := luci-mod-admin-full luci-theme-bootstrap uhttpd uhttpd-mod-ubus uhttpd-mod-ucode gpon-onu \
	kmod-gpio-button-hotplug \
	-ca-bundle -libustream-mbedtls -uclient-fetch -urandom-seed -urngd
  # For firmware slot 2 (0x780000). Slot 1 keeps the stock firmware.
  IMAGES := slot2.bin
  IMAGE/slot2.bin := zx-slot
endef
TARGET_DEVICES += optilink_op-xont-71000

$(eval $(call BuildImage))
