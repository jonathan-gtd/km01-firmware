################################################################################
#
# kmaudio
#
################################################################################

KMAUDIO_VERSION = 1.0
KMAUDIO_SITE = $(BR2_EXTERNAL_KM01_PATH)/../firmware/kmaudio
KMAUDIO_SITE_METHOD = local
KMAUDIO_LICENSE = GPL-2.0-or-later

define KMAUDIO_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall -o $(@D)/kmaudio $(@D)/kmaudio.c -lm
endef

define KMAUDIO_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/kmaudio $(TARGET_DIR)/usr/bin/kmaudio
endef

$(eval $(generic-package))
