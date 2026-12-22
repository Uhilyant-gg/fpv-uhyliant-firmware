/* Host tests of uh_pip.c: the few names it takes from Waybeam's HTTP server. */
#ifndef UH_HOST_VENC_HTTPD_H
#define UH_HOST_VENC_HTTPD_H
typedef struct {
	char query[1024];
} HttpRequest;
typedef int (*httpd_handler_fn)(int client_fd, const HttpRequest *req, void *ctx);
int venc_httpd_route(const char *method, const char *path_prefix, httpd_handler_fn handler, void *ctx);
int httpd_send_json(int client_fd, int status_code, const char *json_str);
#endif
