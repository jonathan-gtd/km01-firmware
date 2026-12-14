################################################################################
#
# kmpub
#
################################################################################

KMPUB_VERSION = 1.0
KMPUB_SITE = $(BR2_EXTERNAL_KM01_PATH)/../firmware/kmpub
KMPUB_SITE_METHOD = local
KMPUB_LICENSE = GPL-2.0-or-later

define KMPUB_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall -o $(@D)/kmpub $(@D)/kmpub.c
endef

define KMPUB_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/kmpub $(TARGET_DIR)/usr/bin/kmpub
endef

$(eval $(generic-package))
