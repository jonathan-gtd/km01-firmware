################################################################################
#
# kmmotor
#
################################################################################

KMMOTOR_VERSION = 1.0
KMMOTOR_SITE = $(BR2_EXTERNAL_KM01_PATH)/../firmware/kmmotor
KMMOTOR_SITE_METHOD = local
KMMOTOR_LICENSE = GPL-2.0-or-later

define KMMOTOR_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -std=gnu99 -Wall -o $(@D)/kmmotor $(@D)/kmmotor.c
endef

define KMMOTOR_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/kmmotor $(TARGET_DIR)/usr/bin/kmmotor
endef

$(eval $(generic-package))
