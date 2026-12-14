################################################################################
#
# kmpower
#
################################################################################

KMPOWER_VERSION = 1.0
KMPOWER_SITE = $(BR2_EXTERNAL_KM01_PATH)/../firmware/kmpower
KMPOWER_SITE_METHOD = local
KMPOWER_LICENSE = GPL-2.0-or-later

define KMPOWER_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall -o $(@D)/kmpower $(@D)/kmpower.c
endef

define KMPOWER_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/kmpower $(TARGET_DIR)/usr/bin/kmpower
endef

$(eval $(generic-package))
