
# FPV Uhyliant (appended by build.sh): the HTTP API listens on 127.0.0.1 only. Fails the build when the line moved.
define WAYBEAM_UHYLIANT_LOOPBACK
	grep -q 'addr.sin_addr.s_addr = htonl(INADDR_ANY);' $(@D)/src/venc_httpd.c
	sed -i 's/addr.sin_addr.s_addr = htonl(INADDR_ANY);/addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);/' $(@D)/src/venc_httpd.c
	grep -q 'htonl(INADDR_LOOPBACK)' $(@D)/src/venc_httpd.c
endef
WAYBEAM_POST_PATCH_HOOKS += WAYBEAM_UHYLIANT_LOOPBACK
