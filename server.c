#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#pragma comment(lib, "ws2_32.lib")

#define HTTP_PORT 8080
#define FCGI_HOST "127.0.0.1"
#define FCGI_PORT 9000
#define DOC_ROOT "."
#define BUFFER_SIZE 8192
#define MAX_BODY (32 * 1024 * 1024)
#define PHP_CGI_PATH "C:\\Users\\eadarinel\\Desktop\\ctest\\php_server\\php-8.6.0\\php-cgi.exe"

#define FCGI_VERSION_1 1
#define FCGI_BEGIN_REQUEST 1
#define FCGI_END_REQUEST 3
#define FCGI_PARAMS 4
#define FCGI_STDIN 5
#define FCGI_STDOUT 6
#define FCGI_STDERR 7
#define FCGI_RESPONDER 1
#define FCGI_KEEP_CONN 0x01

#pragma pack(push, 1)
typedef struct {
    uint8_t version;
    uint8_t type;
    uint16_t requestId;
    uint16_t contentLength;
    uint8_t paddingLength;
    uint8_t reserved;
} FCGI_Header;

typedef struct {
    uint16_t role;
    uint8_t flags;
    uint8_t reserved[5];
} FCGI_BeginRequestBody;
#pragma pack(pop)

HANDLE g_hJob = NULL;
PROCESS_INFORMATION g_phpPi = {0};

/* Persistent FastCGI connection (single-threaded server, so a global is fine) */
static SOCKET    g_fcgi_sock   = INVALID_SOCKET;
static uint16_t  g_fcgi_req_id = 0;

/* ---------- PHP-FCGI lifecycle ---------- */
BOOL start_php_fcgi() {
    g_hJob = CreateJobObjectA(NULL, NULL);
    if (g_hJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {0};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_hJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    }

    SetEnvironmentVariableA("PHP_FCGI_MAX_REQUESTS", "0");

    char cmd_line[MAX_PATH + 64];
    snprintf(cmd_line, sizeof(cmd_line), "\"%s\" -b %s:%d", PHP_CGI_PATH, FCGI_HOST, FCGI_PORT);

    STARTUPINFOA si = {0};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    DWORD flags = CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;

    if (!CreateProcessA(PHP_CGI_PATH, cmd_line, NULL, NULL, FALSE, flags, NULL, NULL, &si, &g_phpPi)) {
        if (!CreateProcessA(PHP_CGI_PATH, cmd_line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &g_phpPi)) {
            printf("Failed to start php-cgi.exe. Error code: %lu\n", GetLastError());
            return FALSE;
        }
    }
    if (g_hJob) AssignProcessToJobObject(g_hJob, g_phpPi.hProcess);

    Sleep(150);
    printf("Started php-cgi.exe (PID: %lu) on %s:%d\n", g_phpPi.dwProcessId, FCGI_HOST, FCGI_PORT);
    return TRUE;
}

void stop_php_fcgi() {
    if (g_phpPi.hProcess) {
        TerminateProcess(g_phpPi.hProcess, 0);
        CloseHandle(g_phpPi.hProcess);
        CloseHandle(g_phpPi.hThread);
    }
    if (g_hJob) CloseHandle(g_hJob);
}

/* ---------- Socket helpers ---------- */
int send_all(SOCKET s, const char *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = send(s, buf + total, len - total, 0);
        if (n <= 0) return -1;
        total += n;
    }
    return total;
}

int recv_all(SOCKET s, char *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = recv(s, buf + total, len - total, 0);
        if (n <= 0) return -1;
        total += n;
    }
    return total;
}

/* ---------- FastCGI connection management (KEEP_CONN) ---------- */
static void fcgi_close_connection(void) {
    if (g_fcgi_sock != INVALID_SOCKET) {
        closesocket(g_fcgi_sock);
        g_fcgi_sock = INVALID_SOCKET;
    }
    g_fcgi_req_id = 0;
}

static SOCKET fcgi_ensure_connection(void) {
    if (g_fcgi_sock != INVALID_SOCKET) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_fcgi_sock, &rfds);
        struct timeval tv = {0, 0};
        int r = select(0, &rfds, NULL, NULL, &tv);
        // r == 0: idle, assume still valid.
        // r > 0: readable (unexpected data, EOF, or error) -> reconnect.
        // r < 0: select error -> reconnect.
        if (r != 0) {
            fcgi_close_connection();
        } else {
            return g_fcgi_sock;
        }
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(FCGI_PORT);
    inet_pton(AF_INET, FCGI_HOST, &addr.sin_addr);

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    g_fcgi_sock = s;
    g_fcgi_req_id = 0;
    return g_fcgi_sock;
}

/* ---------- FastCGI framing ---------- */
int fcgi_send_record(SOCKET fcgi_sock, uint8_t type, uint16_t req_id, const void *data, uint16_t len) {
    FCGI_Header hdr = {0};
    hdr.version = FCGI_VERSION_1;
    hdr.type = type;
    hdr.requestId = htons(req_id);
    hdr.contentLength = htons(len);
    hdr.paddingLength = (8 - (len % 8)) % 8;

    if (send_all(fcgi_sock, (const char *)&hdr, sizeof(hdr)) < 0) return -1;
    if (len > 0 && data != NULL) {
        if (send_all(fcgi_sock, (const char *)data, len) < 0) return -1;
    }
    if (hdr.paddingLength > 0) {
        char pad[8] = {0};
        if (send_all(fcgi_sock, pad, hdr.paddingLength) < 0) return -1;
    }
    return 0;
}

int fcgi_add_param(char *buf, int buf_size, int offset, const char *key, const char *val) {
    uint32_t klen = (uint32_t)strlen(key);
    uint32_t vlen = (uint32_t)strlen(val);
    int needed = (klen < 128 ? 1 : 4) + (vlen < 128 ? 1 : 4) + (int)klen + (int)vlen;
    if (offset + needed > buf_size) return -1;

    if (klen < 128) {
        buf[offset++] = (uint8_t)klen;
    } else {
        uint32_t v = htonl(klen | 0x80000000u);
        memcpy(buf + offset, &v, 4);
        offset += 4;
    }

    if (vlen < 128) {
        buf[offset++] = (uint8_t)vlen;
    } else {
        uint32_t v = htonl(vlen | 0x80000000u);
        memcpy(buf + offset, &v, 4);
        offset += 4;
    }

    memcpy(buf + offset, key, klen);
    offset += klen;
    memcpy(buf + offset, val, vlen);
    offset += vlen;

    return offset;
}

/* ---------- HTTP header parsing ---------- */
/* Возвращает указатель на начало значения и длину в out_len.
   Останавливается на первой пустой строке (конец заголовков),
   поэтому безопасно вызывать на буфере, в котором после \r\n\r\n
   ещё лежит тело. */
static const char *find_header_value(const char *headers, const char *name, int *out_len) {
    size_t nlen = strlen(name);
    const char *p = headers;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol) return NULL;
        if (eol == p) return NULL; /* пустая строка -> конец заголовков */
        if (_strnicmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v  = p + nlen + 1;
            const char *ve = eol;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            if (out_len) *out_len = (int)(ve - v);
            return v;
        }
        p = eol + 2;
    }
    return NULL;
}

/* ---------- Chunked transfer decoding ---------- */
typedef struct {
    SOCKET      sock;
    const char *pending;      /* байты, уже прочитанные вместе с заголовками */
    int         pending_len;
    int         pending_pos;
    char        buf[4096];
    int         buf_len;
    int         buf_pos;
} ChunkedReader;

static int cr_read(ChunkedReader *r, char *dst, int n) {
    int got = 0;
    while (got < n) {
        if (r->pending_pos < r->pending_len) {
            int avail = r->pending_len - r->pending_pos;
            int take  = avail < (n - got) ? avail : (n - got);
            memcpy(dst + got, r->pending + r->pending_pos, take);
            r->pending_pos += take;
            got += take;
        } else if (r->buf_pos < r->buf_len) {
            int avail = r->buf_len - r->buf_pos;
            int take  = avail < (n - got) ? avail : (n - got);
            memcpy(dst + got, r->buf + r->buf_pos, take);
            r->buf_pos += take;
            got += take;
        } else {
            int recvd = recv(r->sock, r->buf, sizeof(r->buf), 0);
            if (recvd <= 0) return -1;
            r->buf_len = recvd;
            r->buf_pos = 0;
        }
    }
    return n;
}

static int cr_getc(ChunkedReader *r) {
    unsigned char c;
    if (cr_read(r, (char *)&c, 1) != 1) return -1;
    return c;
}

static char *decode_chunked_body(ChunkedReader *r, int *out_len) {
    int   cap = 1024;
    int   len = 0;
    char *body = (char *)malloc(cap);
    if (!body) return NULL;

    for (;;) {
        /* Размер чанка в hex (может быть с расширением после ';') */
        long long size = 0;
        int digits = 0;
        int c;
        for (;;) {
            c = cr_getc(r);
            if (c < 0) goto fail;
            if (c >= '0' && c <= '9')      { size = size * 16 + (c - '0');      digits++; }
            else if (c >= 'a' && c <= 'f') { size = size * 16 + (c - 'a' + 10); digits++; }
            else if (c >= 'A' && c <= 'F') { size = size * 16 + (c - 'A' + 10); digits++; }
            else if (c == ';') {
                /* пропускаем chunk extension до CRLF */
                while ((c = cr_getc(r)) >= 0 && c != '\r') {}
                if (c < 0) goto fail;
                if ((c = cr_getc(r)) != '\n') goto fail;
                break;
            } else if (c == '\r') {
                if ((c = cr_getc(r)) != '\n') goto fail;
                break;
            } else {
                goto fail;
            }
        }
        if (digits == 0) goto fail;

        if (size == 0) {
            /* trailer-секция: строки до пустой строки */
            for (;;) {
                c = cr_getc(r);
                if (c < 0) goto fail;
                if (c == '\r') {
                    if ((c = cr_getc(r)) != '\n') goto fail;
                    break;
                }
                while ((c = cr_getc(r)) >= 0 && c != '\r') {}
                if (c < 0) goto fail;
                if ((c = cr_getc(r)) != '\n') goto fail;
            }
            break;
        }

        if (size > MAX_BODY || (long long)len + size > MAX_BODY) goto fail;

        while (len + (int)size > cap) {
            int ncap = cap * 2;
            if (ncap > MAX_BODY) ncap = MAX_BODY;
            char *nb = (char *)realloc(body, ncap);
            if (!nb) goto fail;
            body = nb;
            cap = ncap;
        }

        if (cr_read(r, body + len, (int)size) != (int)size) goto fail;
        len += (int)size;

        if (cr_getc(r) != '\r') goto fail;
        if (cr_getc(r) != '\n') goto fail;
    }

    *out_len = len;
    return body;

fail:
    free(body);
    return NULL;
}

/* ---------- FastCGI request ---------- */
void handle_fastcgi(SOCKET client_fd, const char *method, const char *script_path,
                    const char *query, const char *post_data, int post_len,
                    const char *content_type) {
    SOCKET fcgi_sock = fcgi_ensure_connection();
    if (fcgi_sock == INVALID_SOCKET) {
        const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n502 Bad Gateway: php-cgi is not running";
        send_all(client_fd, err, (int)strlen(err));
        return;
    }

    g_fcgi_req_id++;
    if (g_fcgi_req_id == 0) g_fcgi_req_id = 1;
    uint16_t req_id = g_fcgi_req_id;

    FCGI_BeginRequestBody begin_body = {0};
    begin_body.role  = htons(FCGI_RESPONDER);
    begin_body.flags = FCGI_KEEP_CONN;

    char params_buf[4096];
    int  p_len = 0;
    int  err_code = 0;

    if (fcgi_send_record(fcgi_sock, FCGI_BEGIN_REQUEST, req_id, &begin_body, sizeof(begin_body)) < 0) {
        err_code = 502; goto fcgi_error;
    }

    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "SCRIPT_FILENAME",   script_path)) < 0) { err_code = 500; goto fcgi_error; }
    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "REQUEST_METHOD",    method))      < 0) { err_code = 500; goto fcgi_error; }
    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "QUERY_STRING",      query ? query : "")) < 0) { err_code = 500; goto fcgi_error; }
    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "SERVER_PROTOCOL",   "HTTP/1.1")) < 0) { err_code = 500; goto fcgi_error; }
    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "GATEWAY_INTERFACE", "CGI/1.1"))   < 0) { err_code = 500; goto fcgi_error; }
    if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "REDIRECT_STATUS",   "200"))      < 0) { err_code = 500; goto fcgi_error; }

    if (post_len > 0) {
        char cl_str[32];
        snprintf(cl_str, sizeof(cl_str), "%d", post_len);
        if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "CONTENT_LENGTH", cl_str)) < 0) { err_code = 500; goto fcgi_error; }
        if ((p_len = fcgi_add_param(params_buf, sizeof(params_buf), p_len, "CONTENT_TYPE",
                                    content_type ? content_type : "application/x-www-form-urlencoded")) < 0) { err_code = 500; goto fcgi_error; }
    }

    if (fcgi_send_record(fcgi_sock, FCGI_PARAMS, req_id, params_buf, (uint16_t)p_len) < 0) { err_code = 502; goto fcgi_error; }
    if (fcgi_send_record(fcgi_sock, FCGI_PARAMS, req_id, NULL, 0) < 0)                    { err_code = 502; goto fcgi_error; }

    if (post_len > 0 && post_data) {
        int remaining = post_len;
        const char *p = post_data;
        while (remaining > 0) {
            int chunk = remaining > 65535 ? 65535 : remaining;
            if (fcgi_send_record(fcgi_sock, FCGI_STDIN, req_id, p, (uint16_t)chunk) < 0) { err_code = 502; goto fcgi_error; }
            p += chunk;
            remaining -= chunk;
        }
    }
    if (fcgi_send_record(fcgi_sock, FCGI_STDIN, req_id, NULL, 0) < 0) { err_code = 502; goto fcgi_error; }

    {
        const char *http_status = "HTTP/1.1 200 OK\r\nConnection: close\r\n";
        send_all(client_fd, http_status, (int)strlen(http_status));
    }

    {
        FCGI_Header resp_hdr;
        char payload[65536];
        char pad[256];
        int client_ok = 1;
        int fcgi_ok   = 1;

        while (recv_all(fcgi_sock, (char *)&resp_hdr, sizeof(resp_hdr)) > 0) {
            uint16_t content_len = ntohs(resp_hdr.contentLength);
            if (content_len > 0) {
                if (recv_all(fcgi_sock, payload, content_len) <= 0) { fcgi_ok = 0; break; }
            }
            if (resp_hdr.paddingLength > 0) {
                if (recv_all(fcgi_sock, pad, resp_hdr.paddingLength) <= 0) { fcgi_ok = 0; break; }
            }

            if (resp_hdr.type == FCGI_STDOUT && content_len > 0) {
                if (client_ok && send_all(client_fd, payload, content_len) < 0) client_ok = 0;
            } else if (resp_hdr.type == FCGI_STDERR && content_len > 0) {
                fwrite(payload, 1, content_len, stderr);
            } else if (resp_hdr.type == FCGI_END_REQUEST) {
                break;
            }
        }
        if (!fcgi_ok) fcgi_close_connection();
    }
    return;

fcgi_error:
    fcgi_close_connection();
    if (err_code == 500) {
        const char *e = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n500 Internal Server Error (params overflow)";
        send_all(client_fd, e, (int)strlen(e));
    } else {
        const char *e = "HTTP/1.1 502 Bad Gateway\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n502 Bad Gateway (FCGI send failed)";
        send_all(client_fd, e, (int)strlen(e));
    }
}

/* ---------- Static files ---------- */
const char* get_mime_type(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    if (_stricmp(ext, ".html") == 0 || _stricmp(ext, ".htm") == 0) return "text/html; charset=UTF-8";
    if (_stricmp(ext, ".css") == 0)  return "text/css; charset=UTF-8";
    if (_stricmp(ext, ".js") == 0)   return "application/javascript; charset=UTF-8";
    if (_stricmp(ext, ".json") == 0) return "application/json; charset=UTF-8";
    if (_stricmp(ext, ".png") == 0)  return "image/png";
    if (_stricmp(ext, ".jpg") == 0 || _stricmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (_stricmp(ext, ".gif") == 0)  return "image/gif";
    if (_stricmp(ext, ".svg") == 0)  return "image/svg+xml";
    if (_stricmp(ext, ".ico") == 0)  return "image/x-icon";
    if (_stricmp(ext, ".woff") == 0) return "font/woff";
    if (_stricmp(ext, ".woff2") == 0)return "font/woff2";
    if (_stricmp(ext, ".txt") == 0)  return "text/plain; charset=UTF-8";
    return "application/octet-stream";
}

void serve_static_file(SOCKET client_fd, const char *full_path) {
    FILE *file = fopen(full_path, "rb");
    if (!file) {
        const char *err = "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n403 Forbidden";
        send_all(client_fd, err, (int)strlen(err));
        return;
    }

    _fseeki64(file, 0, SEEK_END);
    long long file_size = _ftelli64(file);
    _fseeki64(file, 0, SEEK_SET);

    const char *mime = get_mime_type(full_path);

    char header[512];
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %lld\r\n"
        "Connection: close\r\n"
        "\r\n",
        mime, file_size);

    send_all(client_fd, header, header_len);

    char chunk[8192];
    size_t bytes_read;
    while ((bytes_read = fread(chunk, 1, sizeof(chunk), file)) > 0) {
        if (send_all(client_fd, chunk, (int)bytes_read) < 0) break;
    }

    fclose(file);
}

/* ---------- main ---------- */
int main() {
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    if (!start_php_fcgi()) {
        WSACleanup();
        return 1;
    }

    SOCKET server_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in server_addr = {0};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(HTTP_PORT);

    bind(server_fd, (struct sockaddr *)&server_addr, sizeof(server_addr));
    listen(server_fd, SOMAXCONN);

    printf("FastCGI HTTP Server listening on http://localhost:%d\n", HTTP_PORT);

    char root_abs[MAX_PATH];
    _fullpath(root_abs, DOC_ROOT, MAX_PATH);
    size_t root_len = strlen(root_abs);

    char buffer[BUFFER_SIZE];
    while (1) {
        struct sockaddr_in client_addr;
        int addr_len = sizeof(client_addr);
        SOCKET client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd == INVALID_SOCKET) continue;

        /* 1. Читаем заголовки до \r\n\r\n (заголовки могут прийти частями) */
        int total    = 0;
        int complete = 0;
        while (total < BUFFER_SIZE - 1) {
            int n = recv(client_fd, buffer + total, BUFFER_SIZE - 1 - total, 0);
            if (n <= 0) break;
            total += n;
            buffer[total] = '\0';
            if (strstr(buffer, "\r\n\r\n") != NULL) { complete = 1; break; }
        }

        if (!complete) {
            if (total > 0) {
                const char *bad = "HTTP/1.1 431 Request Header Fields Too Large\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n431";
                send_all(client_fd, bad, (int)strlen(bad));
            }
            closesocket(client_fd);
            continue;
        }

        char *hdr_end     = strstr(buffer, "\r\n\r\n");
        int   headers_len = (int)(hdr_end - buffer) + 4;

        /* 2. Request line */
        char method[16] = {0}, uri[512] = {0}, version[16] = {0};
        if (sscanf(buffer, "%15s %511s %15s", method, uri, version) != 3 ||
            strncmp(version, "HTTP/", 5) != 0) {
            const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n400 Bad Request";
            send_all(client_fd, bad, (int)strlen(bad));
            closesocket(client_fd);
            continue;
        }

        char *query = strchr(uri, '?');
        if (query) { *query = '\0'; query++; } else { query = ""; }

        /* 3. Разбираем нужные заголовки */
        int ct_len = 0, cl_len = 0, te_len = 0;
        const char *ct_val = find_header_value(buffer, "Content-Type",      &ct_len);
        const char *cl_val = find_header_value(buffer, "Content-Length",    &cl_len);
        const char *te_val = find_header_value(buffer, "Transfer-Encoding", &te_len);

        char content_type_buf[256] = {0};
        const char *content_type = NULL;
        if (ct_val && ct_len > 0 && ct_len < (int)sizeof(content_type_buf)) {
            memcpy(content_type_buf, ct_val, ct_len);
            content_type_buf[ct_len] = '\0';
            content_type = content_type_buf;
        }

        int content_length = 0;
        if (cl_val && cl_len > 0 && cl_len < 32) {
            char tmp[32] = {0};
            memcpy(tmp, cl_val, cl_len);
            content_length = atoi(tmp);
            if (content_length < 0) content_length = 0;
        }

        int is_chunked = 0;
        if (te_val && te_len > 0 && te_len < 128) {
            char tmp[128] = {0};
            memcpy(tmp, te_val, te_len);
            for (int i = 0; i + 7 <= te_len; i++) {
                if (_strnicmp(tmp + i, "chunked", 7) == 0) { is_chunked = 1; break; }
            }
        }

        /* 4. Expect: 100-continue */
        int exp_len = 0;
        const char *exp_val = find_header_value(buffer, "Expect", &exp_len);
        if (exp_val && exp_len >= 12 && _strnicmp(exp_val, "100-continue", 12) == 0) {
            const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
            send_all(client_fd, cont, (int)strlen(cont));
        }

        /* 5. Читаем тело (chunked или по Content-Length) */
        char *body     = NULL;
        int   body_len = 0;

        if (is_chunked) {
            ChunkedReader r;
            memset(&r, 0, sizeof(r));
            r.sock        = client_fd;
            r.pending     = buffer + headers_len;
            r.pending_len = total - headers_len;
            if (r.pending_len < 0) r.pending_len = 0;
            body = decode_chunked_body(&r, &body_len);
            if (!body) {
                const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n400 Bad Request (bad chunked body)";
                send_all(client_fd, bad, (int)strlen(bad));
                closesocket(client_fd);
                continue;
            }
        } else if (content_length > 0) {
            if (content_length > MAX_BODY) {
                const char *bad = "HTTP/1.1 413 Payload Too Large\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n413";
                send_all(client_fd, bad, (int)strlen(bad));
                closesocket(client_fd);
                continue;
            }
            body = (char *)malloc(content_length);
            if (!body) {
                const char *bad = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n500";
                send_all(client_fd, bad, (int)strlen(bad));
                closesocket(client_fd);
                continue;
            }
            int already = total - headers_len;
            if (already > content_length) already = content_length;
            if (already > 0) memcpy(body, buffer + headers_len, already);
            body_len = already;
            while (body_len < content_length) {
                int n = recv(client_fd, body + body_len, content_length - body_len, 0);
                if (n <= 0) break;
                body_len += n;
            }
            if (body_len < content_length) {
                free(body);
                const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n400 Bad Request (incomplete body)";
                send_all(client_fd, bad, (int)strlen(bad));
                closesocket(client_fd);
                continue;
            }
        }

        /* 6. Маршрутизация */
        char path[512];
        if (strcmp(uri, "/") == 0) {
            char test_php[MAX_PATH];
            snprintf(test_php, sizeof(test_php), "%s\\index.php", root_abs);
            if (GetFileAttributesA(test_php) != INVALID_FILE_ATTRIBUTES) {
                strcpy(path, "/index.php");
            } else {
                strcpy(path, "/index.html");
            }
        } else {
            strncpy(path, uri, sizeof(path) - 1);
            path[sizeof(path) - 1] = '\0';
        }

        char full_path[MAX_PATH], rel_path[512];
        snprintf(rel_path, sizeof(rel_path), "%s%s", DOC_ROOT, path);
        _fullpath(full_path, rel_path, MAX_PATH);

        if (_strnicmp(full_path, root_abs, root_len) != 0) {
            const char *forbidden = "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n403 Access Denied";
            send_all(client_fd, forbidden, (int)strlen(forbidden));
        } else {
            DWORD attr = GetFileAttributesA(full_path);
            if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                char *ext = strrchr(full_path, '.');
                if (ext && _stricmp(ext, ".php") == 0) {
                    handle_fastcgi(client_fd, method, full_path, query, body, body_len, content_type);
                } else {
                    serve_static_file(client_fd, full_path);
                }
            } else {
                const char *not_found = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n404 Not Found";
                send_all(client_fd, not_found, (int)strlen(not_found));
            }
        }

        if (body) free(body);
        closesocket(client_fd);
    }

    stop_php_fcgi();
    fcgi_close_connection();
    closesocket(server_fd);
    WSACleanup();
    return 0;
}