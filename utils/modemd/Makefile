include $(TOPDIR)/rules.mk
PKG_NAME:=modemd
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_BUILD_DIR:=$(BUILD_DIR)/$(PKG_NAME)-$(PKG_VERSION)
include $(INCLUDE_DIR)/package.mk

define Package/modemd
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Dual-SIM LTE modem manager (SIMCom A7602E-H, RNDIS)
  DEPENDS:=+libuci +libubox +libblobmsg-json +ip-tiny
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
	  CC="$(TARGET_CC)" \
	  CFLAGS="$(TARGET_CFLAGS) -DHAVE_GPIOD=1 -Wall -Wextra -std=gnu11" \
	  LDFLAGS="$(TARGET_LDFLAGS)" LDLIBS="-luci -lubox -lblobmsg_json"
endef

define Package/modemd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config $(1)/usr/lib/modemd $(1)/usr/libexec/modemd
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/modemd $(1)/usr/sbin/modemd
	$(INSTALL_BIN) ./files/modemd.init $(1)/etc/init.d/modemd
	$(INSTALL_CONF) ./files/modemd.config $(1)/etc/config/modemd
	$(INSTALL_BIN) ./files/dhcp.script $(1)/usr/lib/modemd/dhcp.script
	$(INSTALL_BIN) ./files/sms-received $(1)/usr/libexec/modemd/sms-received
endef

define Package/modemd/install
	$(INSTALL_DIR) $(1)/etc/modemd/
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_DIR) $(1)/usr/lib/modemd $(1)/usr/libexec/modemd $(1)/etc/uci-defaults
	$(INSTALL_BIN)  $(PKG_BUILD_DIR)/modemd        $(1)/usr/sbin/modemd
	$(INSTALL_BIN)  ./files/modemd.init            $(1)/etc/init.d/modemd
	$(INSTALL_CONF) ./files/modemd.config          $(1)/etc/config/modemd
	$(INSTALL_BIN)  ./files/dhcp.script            $(1)/usr/lib/modemd/dhcp.script
	$(INSTALL_BIN)  ./files/sms-commands           $(1)/usr/libexec/modemd/sms-commands
	$(INSTALL_BIN)  ./files/sms-received           $(1)/etc/modemd/sms-received
	$(INSTALL_BIN)  ./files/99-modemd-sms          $(1)/etc/uci-defaults/99-modemd-sms
endef

$(eval $(call BuildPackage,modemd))
