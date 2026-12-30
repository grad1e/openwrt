# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zx279125-gpon
PKG_RELEASE:=2

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zx279125-gpon
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279125 GPON (fibre) driver
  DEPENDS:=@TARGET_zx279125
  FILES:=$(PKG_BUILD_DIR)/zx279125-gpon.ko
endef

define KernelPackage/zx279125-gpon/description
  GPON registration, OMCI and the bridge between the fibre and the LAN.
  Not loaded by itself: the gpon-onu package loads it with the settings.
endef

define Package/gpon-onu
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Settings and web page for the GPON fibre link
  DEPENDS:=+kmod-zx279125-gpon +rpcd-mod-ucode +ucode-mod-fs +ucode-mod-uci +ucode-mod-uloop
endef

define Package/gpon-onu/conffiles
/etc/config/gpon
endef

define Build/Compile
	+$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

define Package/gpon-onu/install
	$(INSTALL_DIR) $(1)/etc/config $(1)/etc/init.d $(1)/usr/share/luci/menu.d $(1)/usr/share/rpcd/acl.d \
		$(1)/www/luci-static/resources/view/network $(1)/www/luci-static/resources/view/gpon \
		$(1)/www/luci-static/resources/gpon $(1)/usr/share/rpcd/ucode $(1)/usr/share/ucode/gpon
	$(INSTALL_CONF) ./files/gpon.config $(1)/etc/config/gpon
	$(INSTALL_BIN) ./files/gpon.init $(1)/etc/init.d/gpon
	$(INSTALL_DATA) ./files/menu.json $(1)/usr/share/luci/menu.d/luci-app-gpon.json
	$(INSTALL_DATA) ./files/acl.json $(1)/usr/share/rpcd/acl.d/luci-app-gpon.json
	$(INSTALL_DATA) ./files/gpon.js $(1)/www/luci-static/resources/view/network/gpon.js
	$(INSTALL_DATA) ./files/status.js $(1)/www/luci-static/resources/view/gpon/status.js
	$(INSTALL_DATA) ./files/res/* $(1)/www/luci-static/resources/gpon/
	$(INSTALL_DATA) ./files/gpon.uc $(1)/usr/share/rpcd/ucode/gpon.uc
	$(INSTALL_DATA) ./files/history.uc $(1)/usr/share/ucode/gpon/history.uc
ifneq ($(CONFIG_USE_APK),)
	# LuCI adds the date of the package list to the address of its scripts. Images without a
	# package manager have no list, so browsers keep the old pages after an update. The image
	# build sets the date of this empty file. A real apk list goes first.
	$(INSTALL_DIR) $(1)/usr/lib/opkg
	touch $(1)/usr/lib/opkg/status
endif
endef

$(eval $(call KernelPackage,zx279125-gpon))
$(eval $(call BuildPackage,gpon-onu))
