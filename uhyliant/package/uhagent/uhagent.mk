################################################################################
#
# uhagent
#
################################################################################

# The station's own agent build, byte for byte (owner 2026-12-15, drone check 2.1.24: buildroot's own build of the
# same source was another program, so the station wrote its build onto the flash overlay after every update). The
# binary is overlay/usr/bin/uhagent (tools/sync_agent.py runs the station's tools/build_agent.py at AGENT_COMMIT; CI
# builds it again and compares; tools/check_image.py checks the image's copy against AGENT_MD5). It goes in as a late
# overlay (late-overlays.list), after buildroot's strip, so not a byte changes. Hardened by the station's build
# (static PIE, stack protector; the station's CI runs it under qemu).
UHAGENT_VERSION = 2
UHAGENT_SITE = $(UHAGENT_PKGDIR)/overlay
UHAGENT_SITE_METHOD = local
UHAGENT_LICENSE = Proprietary

$(eval $(generic-package))
