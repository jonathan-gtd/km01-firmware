################################################################################
#
# kmvideo
#
################################################################################

KMVIDEO_VERSION = 1.0
KMVIDEO_SITE = $(BR2_EXTERNAL_KM01_PATH)/../firmware/kmvideo
KMVIDEO_SITE_METHOD = local
KMVIDEO_LICENSE = GPL-2.0-or-later

define KMVIDEO_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall -o $(@D)/kmvideo $(@D)/kmvideo.c
endef

define KMVIDEO_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/kmvideo $(TARGET_DIR)/usr/bin/kmvideo
endef

$(eval $(generic-package))
