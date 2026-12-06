################################################################################
#
# uhyliant-base: only a marker package; its files come as a late overlay and a post-build hook
# (uhyliant/late-overlays.list, late-post-build-hooks.list), applied after OpenIPC's own overlay.
#
################################################################################

UHYLIANT_BASE_VERSION = 1
UHYLIANT_BASE_SITE = $(UHYLIANT_BASE_PKGDIR)/overlay
UHYLIANT_BASE_SITE_METHOD = local
UHYLIANT_BASE_LICENSE = Proprietary

$(eval $(generic-package))
