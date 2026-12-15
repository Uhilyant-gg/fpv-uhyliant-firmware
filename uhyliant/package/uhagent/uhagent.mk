################################################################################
#
# uhagent
#
################################################################################

UHAGENT_VERSION = 1
UHAGENT_SITE = $(UHAGENT_PKGDIR)/src
UHAGENT_SITE_METHOD = local
UHAGENT_LICENSE = Proprietary

# Hardened (audit 2026-12-15, №6: it parses packets from the network as root): stack protector, FORTIFY, a PIE with
# read-only relocations. tools/check_image.py checks the built program has them.
UHAGENT_HARDEN = -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 -fPIE -pie -Wl,-z,relro,-z,now

define UHAGENT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -Os -Wall $(UHAGENT_HARDEN) -o $(@D)/uhagent $(@D)/uhagent.c -lpthread
endef

define UHAGENT_INSTALL_TARGET_CMDS
	$(INSTALL) -m 0755 -D $(@D)/uhagent $(TARGET_DIR)/usr/bin/uhagent
endef

$(eval $(generic-package))
