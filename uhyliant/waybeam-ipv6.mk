
# FPV Uhyliant (appended by build.sh): video to an IPv6 address (owner, 2026-12-08: «Увімкни ipv6»). Waybeam sends
# only to IPv4; our patch lets outgoing.server be udp://[2001:db8::1]:5600 (an IPv6 socket for an IPv6 destination,
# IPv4 unchanged). Stops the build when the pinned Waybeam moved and the patch no longer applies.
define WAYBEAM_UHYLIANT_IPV6
	patch -d $(@D) -p1 --forward --batch <$(WAYBEAM_PKGDIR)/uhyliant/waybeam-ipv6.patch
	grep -q 'AF_INET6, bare' $(@D)/src/output_socket.c
endef
WAYBEAM_POST_PATCH_HOOKS += WAYBEAM_UHYLIANT_IPV6
