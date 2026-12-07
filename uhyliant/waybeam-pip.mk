# FPV Uhyliant (appended by build.sh): picture-in-picture with a USB camera in our Waybeam copy (uhyliant/waybeam,
# copied next to this file as $(WAYBEAM_PKGDIR)/uhyliant). Stops the build when the pinned Waybeam moved.
define WAYBEAM_UHYLIANT_PIP
	python3 $(WAYBEAM_PKGDIR)/uhyliant/apply.py $(@D)
endef
WAYBEAM_POST_PATCH_HOOKS += WAYBEAM_UHYLIANT_PIP
