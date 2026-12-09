# FPV Uhyliant (appended by build.sh): picture-in-picture with a USB camera in our Waybeam copy (uhyliant/waybeam,
# copied next to this file as $(WAYBEAM_PKGDIR)/uhyliant). Stops the build when the pinned Waybeam moved.
define WAYBEAM_UHYLIANT_PIP
	python3 $(WAYBEAM_PKGDIR)/uhyliant/apply.py $(@D)
endef
WAYBEAM_POST_PATCH_HOOKS += WAYBEAM_UHYLIANT_PIP

# The lowest bitrate this Waybeam really encodes (VENC_BITRATE_MIN_KBPS after apply.py: 256), read from the patched
# header so the two never differ. The camera's agent asks no less and tells the station what the encoder really runs
# at; an image without this file is Waybeam's old 1000.
define WAYBEAM_UHYLIANT_FLOOR
	floor=$$(sed -n 's/^#define VENC_BITRATE_MIN_KBPS \([0-9][0-9]*\)$$/\1/p' $(@D)/include/venc_config.h); \
	[ -n "$$floor" ] || { echo "ERROR: VENC_BITRATE_MIN_KBPS not found in Waybeam" >&2; exit 1; }; \
	$(INSTALL) -m 0755 -d $(TARGET_DIR)/usr/share/uhyliant; \
	echo "$$floor" >$(TARGET_DIR)/usr/share/uhyliant/venc-min-kbps
endef
WAYBEAM_POST_INSTALL_TARGET_HOOKS += WAYBEAM_UHYLIANT_FLOOR
