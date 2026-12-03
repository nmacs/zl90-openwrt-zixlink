include $(TOPDIR)/rules.mk

PKG_NAME:=nbiotd
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=MIT

include $(INCLUDE_DIR)/package.mk

define Package/nbiotd
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=NB-IoT AT-modem TCP/serial bridge
  DEPENDS:=+libubox +libubus +libuci
endef

define Package/nbiotd/description
  Userspace bridge between an NB-IoT module AT socket API and a local TCP
  listener or a second serial port. Configured via UCI, controlled via ubus.
endef

define Package/nbiotd/conffiles
/etc/config/nbiotd
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) -std=gnu99 -Wall -Wextra \
		-o $(PKG_BUILD_DIR)/nbiotd \
		$(PKG_BUILD_DIR)/at.c $(PKG_BUILD_DIR)/gpio.c $(PKG_BUILD_DIR)/main.c \
		$(TARGET_LDFLAGS) -lubox -lubus -luci
endef

define Package/nbiotd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nbiotd $(1)/usr/sbin/nbiotd
	$(INSTALL_BIN) ./files/nbiotd.init $(1)/etc/init.d/nbiotd
	$(INSTALL_CONF) ./files/nbiotd.config $(1)/etc/config/nbiotd
endef

$(eval $(call BuildPackage,nbiotd))
