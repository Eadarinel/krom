#define _CRT_SECURE_NO_WARNINGS
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <windows.h>

ws_config_t g_cfg;

static int get_exe_dir(char *buf, size_t size) {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
    if (n == 0 || n >= size) return -1;
    char *slash = strrchr(buf, '\\');
    if (!slash) slash = strrchr(buf, '/');
    if (!slash) return -1;
    *slash = '\0';
    return 0;
}

static void resolve_relative_to_exe(char *path, size_t size) {
    if (!path[0]) return;
    /* абсолютный путь? проверяем "C:\" или "\\" или "/" */
    if ((path[0] && path[1] == ':') ||
        path[0] == '\\' || path[0] == '/')
        return;

    char dir[WS_PATH_MAX];
    if (get_exe_dir(dir, sizeof dir) != 0) return;

    char combined[WS_PATH_MAX];
    snprintf(combined, sizeof combined, "%s\\%s", dir, path);

    char abs[WS_PATH_MAX];
    if (_fullpath(abs, combined, sizeof abs))
        snprintf(path, size, "%s", abs);
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return s;
    char *e = s + strlen(s) - 1;
    while (e > s && isspace((unsigned char)*e)) *e-- = '\0';
    return s;
}

static void unquote(char *s) {
    size_t n = strlen(s);
    if (n >= 2 && ((s[0]=='"'  && s[n-1]=='"') ||
                   (s[0]=='\'' && s[n-1]=='\''))) {
        memmove(s, s+1, n-2);
        s[n-2] = '\0';
    }
}

static void copy_str(char *dst, size_t dst_size, const char *src) {
    if (dst_size == 0) return;
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

/* '#' или ';' — комментарий, если это начало строки или после пробела.
   Так пути вида C:\foo#bar не пострадают. */
static void strip_comment(char *p) {
    for (char *q = p; *q; q++) {
        if ((*q == '#' || *q == ';') &&
            (q == p || isspace((unsigned char)q[-1]))) {
            *q = '\0';
            return;
        }
    }
}

void config_defaults(ws_config_t *c) {
    memset(c, 0, sizeof *c);
    c->http_port   = 8080;
    c->buffer_size = WS_BUFFER_SIZE_DEFAULT;
    copy_str(c->fcgi_host,    sizeof c->fcgi_host,    "127.0.0.1");
    c->fcgi_port   = 9000;
    copy_str(c->php_cgi_path, sizeof c->php_cgi_path, "php-cgi.exe");
    copy_str(c->doc_root,     sizeof c->doc_root,     ".");
    c->max_body    = 32LL * 1024 * 1024;
}

static int apply_kv(ws_config_t *c, const char *k, const char *v,
                    const char *file, int line) {
    if (!strcmp(k, "http_port")) {
        int n = atoi(v);
        if (n < 1 || n > 65535) {
            fprintf(stderr, "%s:%d: http_port out of range\n", file, line);
            return -1;
        }
        c->http_port = n;
    } else if (!strcmp(k, "buffer_size")) {
        int n = atoi(v);
        if (n < 2048 || n > WS_BUFFER_SIZE_MAX) {
            fprintf(stderr, "%s:%d: buffer_size must be in [2048..%d]\n",
                    file, line, WS_BUFFER_SIZE_MAX);
            return -1;
        }
        c->buffer_size = n;
    } else if (!strcmp(k, "fcgi_host")) {
        copy_str(c->fcgi_host, sizeof c->fcgi_host, v);
    } else if (!strcmp(k, "fcgi_port")) {
        int n = atoi(v);
        if (n < 1 || n > 65535) {
            fprintf(stderr, "%s:%d: fcgi_port out of range\n", file, line);
            return -1;
        }
        c->fcgi_port = n;
    } else if (!strcmp(k, "php_cgi_path")) {
        copy_str(c->php_cgi_path, sizeof c->php_cgi_path, v);
    } else if (!strcmp(k, "doc_root")) {
        copy_str(c->doc_root, sizeof c->doc_root, v);
    } else if (!strcmp(k, "max_body")) {
        long long n = _atoi64(v);
        if (n < 1024 || n > (1024LL * 1024 * 1024)) {
            fprintf(stderr, "%s:%d: max_body out of range [1024..1GiB]\n",
                    file, line);
            return -1;
        }
        c->max_body = n;
    } else {
        fprintf(stderr, "%s:%d: unknown key '%s' (ignored)\n",
                file, line, k);
    }
    return 0;
}

int config_load(const char *path, ws_config_t *out) {
    config_defaults(out);

    char full[WS_PATH_MAX];
    if (!path) {
        char dir[WS_PATH_MAX];
        if (get_exe_dir(dir, sizeof dir) != 0) {
            fprintf(stderr, "config: cannot locate executable directory\n");
            return -1;
        }
        snprintf(full, sizeof full, "%s\\server.conf", dir);
        path = full;
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "config: cannot open '%s' (%s); using defaults\n",
                path, strerror(errno));
        return -1;
    }

    printf("config: loading '%s'\n", path);

    char line[2048];
    int lineno = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        char *p = line;

        if (lineno == 1 &&
            (unsigned char)p[0] == 0xEF &&
            (unsigned char)p[1] == 0xBB &&
            (unsigned char)p[2] == 0xBF)
            p += 3;

        strip_comment(p);
        p = trim(p);
        if (!*p) continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            fprintf(stderr, "%s:%d: missing '='\n", path, lineno);
            continue;
        }
        *eq = '\0';

        char *k = trim(p);
        char *v = trim(eq + 1);
        unquote(v);
        apply_kv(out, k, v, path, lineno);
    }
    fclose(f);
	resolve_relative_to_exe(out->doc_root,     sizeof out->doc_root);
	resolve_relative_to_exe(out->php_cgi_path, sizeof out->php_cgi_path);
    return 0;
}

void config_dump(const ws_config_t *c) {
    printf("config:\n");
    printf("  http_port     = %d\n",  c->http_port);
    printf("  buffer_size   = %d\n",  c->buffer_size);
    printf("  fcgi_host     = %s\n",  c->fcgi_host);
    printf("  fcgi_port     = %d\n",  c->fcgi_port);
    printf("  php_cgi_path  = %s\n",  c->php_cgi_path);
    printf("  doc_root      = %s\n",  c->doc_root);
    printf("  max_body      = %lld\n", c->max_body);
}