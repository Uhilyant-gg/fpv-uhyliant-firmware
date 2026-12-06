################################################################################
#
# uhagent
#
################################################################################

UHAGENT_VERSION = 1
UHAGENT_SITE = $(UHAGENT_PKGDIR)/src
UHAGENT_SITE_METHOD = local
UHAGENT_LICENSE = Proprietary

define UHAGENT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Os -Wall -o $(@D)/uhagent $(@D)/uhagent.c -lpthread
endef

define UHAGENT_INSTALL_TARGET_CMDS
	$(INSTALL) -m 0755 -D $(@D)/uhagent $(TARGET_DIR)/usr/bin/uhagent
endef

$(eval $(generic-package))
