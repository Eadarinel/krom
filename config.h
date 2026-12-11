#ifndef WS_CONFIG_H
#define WS_CONFIG_H

#include <stddef.h>

#define WS_PATH_MAX            1024
#define WS_BUFFER_SIZE_DEFAULT 8192
#define WS_BUFFER_SIZE_MAX     32768

typedef struct {
    /* HTTP */
    int      http_port;
    int      buffer_size;

    /* FastCGI */
    char     fcgi_host[64];
    int      fcgi_port;
    char     php_cgi_path[WS_PATH_MAX];

    /* Files */
    char     doc_root[WS_PATH_MAX];
    long long max_body;
} ws_config_t;

extern ws_config_t g_cfg;

void config_defaults(ws_config_t *out);
int  config_load(const char *path, ws_config_t *out);
void config_dump(const ws_config_t *c);

#endif