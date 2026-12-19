#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>


#include "ws_server.h"
#include "session.h"
#include "logger.h"
#include "runr.h"

extern pthread_key_t thread_current_session;

#define MAX_HEADER   8192
#define MAX_MESSAGE  (1 << 20)   /* 1 MiB per message */
#define WS_GUID      "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

#define ROL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))

static void sha1(const uint8_t *data, size_t len, uint8_t out[20])
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg = calloc(total, 1);
    if (!msg) { memset(out, 0, 20); return; }
    memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) msg[total - 1 - i] = (uint8_t)(bits >> (8 * i));

    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)msg[off + 4*i] << 24 | (uint32_t)msg[off + 4*i + 1] << 16 |
                   (uint32_t)msg[off + 4*i + 2] << 8 | msg[off + 4*i + 3];
        for (int i = 16; i < 80; i++) w[i] = ROL(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | (~b & d);          k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;                   k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;                   k = 0xCA62C1D6; }
            uint32_t t = ROL(a, 5) + f + e + k + w[i];
            e = d; d = c; c = ROL(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    free(msg);
    for (int i = 0; i < 5; i++) {
        out[4*i]     = (uint8_t)(h[i] >> 24);
        out[4*i + 1] = (uint8_t)(h[i] >> 16);
        out[4*i + 2] = (uint8_t)(h[i] >> 8);
        out[4*i + 3] = (uint8_t)h[i];
    }
}

/* ------------------------------------------------------------------ */
/* Base64                                                              */
/* ------------------------------------------------------------------ */
static void base64(const uint8_t *in, size_t len, char *out)
{
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i, j = 0;
    for (i = 0; i + 2 < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i+1] << 8 | in[i+2];
        out[j++] = t[v >> 18 & 63]; out[j++] = t[v >> 12 & 63];
        out[j++] = t[v >> 6 & 63];  out[j++] = t[v & 63];
    }
    if (i < len) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < len ? (uint32_t)in[i+1] << 8 : 0);
        out[j++] = t[v >> 18 & 63];
        out[j++] = t[v >> 12 & 63];
        out[j++] = (i + 1 < len) ? t[v >> 6 & 63] : '=';
        out[j++] = '=';
    }
    out[j] = '\0';
}

int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

int recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n == 0) return -1;
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

/* Find a header value (case-insensitive name). Copies into out. */
static int get_header(const char *req, const char *name, char *out, size_t outsz)
{
    size_t nlen = strlen(name);
    const char *line = strstr(req, "\r\n");
    while (line && line[2] != '\r') {
        line += 2;
        if (strncasecmp(line, name, nlen) == 0 && line[nlen] == ':') {
            const char *v = line + nlen + 1;
            while (*v == ' ' || *v == '\t') v++;
            const char *end = strstr(v, "\r\n");
            if (!end) return -1;
            while (end > v && (end[-1] == ' ' || end[-1] == '\t')) end--;
            size_t vlen = (size_t)(end - v);
            if (vlen >= outsz) return -1;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return 0;
        }
        line = strstr(line, "\r\n");
    }
    return -1;
}

/* Case-insensitive search for a token in a comma-separated header value. */
static int header_has_token(const char *value, const char *token)
{
    size_t tl = strlen(token);
    for (const char *p = value; *p; ) {
        while (*p == ' ' || *p == ',') p++;
        const char *s = p;
        while (*p && *p != ',') p++;
        const char *e = p;
        while (e > s && e[-1] == ' ') e--;
        if ((size_t)(e - s) == tl && strncasecmp(s, token, tl) == 0) return 1;
    }
    return 0;
}

enum { OP_CONT = 0x0, OP_TEXT = 0x1, OP_BIN = 0x2,
       OP_CLOSE = 0x8, OP_PING = 0x9, OP_PONG = 0xA };

/* Server -> client frames are never masked. */
int ws_send(int fd, int opcode, const void *data, size_t len)
{
    uint8_t hdr[10];
    size_t h = 0;
    hdr[h++] = (uint8_t)(0x80 | (opcode & 0x0F));   /* FIN + opcode */
    if (len < 126) {
        hdr[h++] = (uint8_t)len;
    } else if (len <= 0xFFFF) {
        hdr[h++] = 126;
        hdr[h++] = (uint8_t)(len >> 8);
        hdr[h++] = (uint8_t)len;
    } else {
        hdr[h++] = 127;
        for (int i = 7; i >= 0; i--) hdr[h++] = (uint8_t)((uint64_t)len >> (8 * i));
    }
    if (send_all(fd, hdr, h) < 0) return -1;
    return len ? send_all(fd, data, len) : 0;
}

static void ws_close(int fd, uint16_t code)
{
    uint8_t p[2] = { (uint8_t)(code >> 8), (uint8_t)code };
    ws_send(fd, OP_CLOSE, p, 2);
}

/* Read one frame. Returns 0 on success, -1 on error / protocol violation.
 * *payload is malloc'd (may be NULL when len == 0). */
static int ws_read_frame(int fd, int *fin, int *opcode, uint8_t **payload, uint64_t *len)
{
    uint8_t h[2];
    if (recv_all(fd, h, 2) < 0) return -1;
    *fin    = h[0] >> 7;
    *opcode = h[0] & 0x0F;
    if (h[0] & 0x70) return -1;                 /* RSV bits must be 0 */
    if (!(h[1] & 0x80)) return -1;              /* clients MUST mask */

    uint64_t n = h[1] & 0x7F;
    if (n == 126) {
        uint8_t e[2];
        if (recv_all(fd, e, 2) < 0) return -1;
        n = (uint64_t)e[0] << 8 | e[1];
    } else if (n == 127) {
        uint8_t e[8];
        if (recv_all(fd, e, 8) < 0) return -1;
        n = 0;
        for (int i = 0; i < 8; i++) n = n << 8 | e[i];
    }
    if (*opcode & 0x8) {                         /* control frame rules */
        if (!*fin || n > 125) return -1;
    }
    if (n > MAX_MESSAGE) return -1;

    uint8_t mask[4];
    if (recv_all(fd, mask, 4) < 0) return -1;

    uint8_t *buf = NULL;
    if (n) {
        buf = malloc((size_t)n);
        if (!buf || recv_all(fd, buf, (size_t)n) < 0) { free(buf); return -1; }
        for (uint64_t i = 0; i < n; i++) buf[i] ^= mask[i & 3];
    }
    *payload = buf;
    *len = n;
    return 0;
}

static int run_cmd(char *const argv[], pid_t *pid) {
    int p[2];
    if (pipe2(p, O_CLOEXEC) == -1) return -1;

    *pid = fork();
    if (*pid == -1) { close(p[0]); close(p[1]); return -1; }

    if (*pid == 0) {                       /* child */
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);
        execvp(argv[0], argv);
        _exit(127);                        /* exec failed */
    }

    close(p[1]);                           /* parent: or read never ends */
    return p[0];
}

static int 
handle_run(int ws_fd, const char *command) 
{
    int p[2];
    char *argv[] = { "/bin/busybox", "sh", "-c", command, NULL };
    LOG("handle_run");
    //t_session *sess = pthread_getspecific(thread_current_session);
    //print_user(sess->logged_in_user);
    //fprintf(stderr, "running '%s'\n", command);

    if (pipe2(p, O_CLOEXEC) == -1) return -1;

    // run command
    //char line[1024] = {0};
    size_t len;
    char cmd_stderr_redir[1024] = {0};
    int r = snprintf(cmd_stderr_redir, sizeof(cmd_stderr_redir), 
                     "%s 2>&1", command);
    
    fprintf(stderr, "executing '%s'\n", cmd_stderr_redir);
        pid_t pid = fork();
    if (pid == -1) {
        close(p[0]); close(p[1]);
        ws_send(ws_fd, OP_TEXT, "error: fork", 11);
        return -1;
    }
    if (pid == 0) {                         /* child */
        dup2(p[1], STDOUT_FILENO);
        dup2(p[1], STDERR_FILENO);          /* remove to match popen exactly */
        execvp(argv[0], argv);
        _exit(127);
    }
    close(p[1]);                            /* parent only reads */
     /**/
    /*
    FILE *fp = popen(command, "r");
    if (fp) {
        // send data as soon as a line is complete
        // TODO what if the first data has no line
        while (fgets(line, sizeof(line), fp)) 
        {
            len = strcspn(line, "\n");   // length without '\n'
            ws_send(ws_fd, OP_TEXT, line, len);    
        }
    } 
    else  // error
    {
        ws_send(ws_fd, OP_TEXT, "error: fopen", 12);
    }
    pclose(fp);
    */
    char line[4096];
    size_t used = 0;

    for (;;) {
        struct pollfd pfd = { .fd = p[0], .events = POLLIN };
        int r = poll(&pfd, 1, used ? 100 : -1);

        if (r == -1) { if (errno == EINTR) continue; break; }
        if (r == 0) {                       /* timeout: send partial line */
            ws_send(ws_fd, OP_TEXT, line, used);
            used = 0;
            continue;
        }

        ssize_t n = read(p[0], line + used, sizeof line - used);
        if (n == -1 && errno == EINTR) continue;
        if (n <= 0) break;                  /* end of output or error */
        used += (size_t)n;

        char *start = line, *end = line + used, *nl;
        while ((nl = memchr(start, '\n', (size_t)(end - start)))) {
            ws_send(ws_fd, OP_TEXT, start, (size_t)(nl - start));
            start = nl + 1;
        }
        used = (size_t)(end - start);
        memmove(line, start, used);         /* keep the unfinished line */

        if (used == sizeof line) {          /* line longer than buffer */
            ws_send(ws_fd, OP_TEXT, line, used);
            used = 0;
        }
    }
    if (used) ws_send(ws_fd, OP_TEXT, line, used);   /* last line without '\n' */
    close(p[0]);

    int status;
    while (waitpid(pid, &status, 0) == -1) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
        ws_send(ws_fd, OP_TEXT, "error: command not found", 24);

    return 0;
}

/* Called for every complete (possibly reassembled) data message. */
static void 
on_message(int fd, int opcode, const uint8_t *data, size_t len)
{
    if (opcode == OP_TEXT)
    {
        printf("[fd %d] text (%zu bytes): %.*s\n", fd, len, (int)(len > 200 ? 200 : len), data);
        // custom protocol logic
        if (strncmp(data, "ping", 4) == 0) {        // ping request, send pong
        }
        else if(strncmp(data, "cmd=", 4) == 0) {    // command, execute
            handle_run(fd, data+4);
        }
    } 
    else
    {
        printf("[fd %d] binary (%zu bytes)\n", fd, len);
    }
    fflush(stdout);
    //ws_send(fd, opcode, data, len);              /* echo it back */
}


void 
ws_loop(int fd)
{
    uint8_t *msg = NULL;     /* buffer for fragmented messages */
    size_t   msg_len = 0;
    int      msg_op = 0;     /* 0 = no message in progress */
    for (;;) {
        int fin, op;
        uint8_t *p;
        uint64_t n;
        if (ws_read_frame(fd, &fin, &op, &p, &n) < 0) { ws_close(fd, 1002); break; }

        if (op == OP_PING) {
            ws_send(fd, OP_PONG, p, (size_t)n);
        } else if (op == OP_PONG) {
            /* ignore unsolicited pongs */
        } else if (op == OP_CLOSE) {
            ws_send(fd, OP_CLOSE, p, n >= 2 ? 2 : 0);   /* echo status code */
            free(p);
            break;
        } else if (op == OP_TEXT || op == OP_BIN) {
            if (msg_op) { free(p); ws_close(fd, 1002); break; }
            if (fin) {
                on_message(fd, op, p, (size_t)n);
            } else {
                msg = p; msg_len = (size_t)n; msg_op = op; p = NULL;
            }
        } else if (op == OP_CONT) {
            if (!msg_op || msg_len + n > MAX_MESSAGE) { free(p); ws_close(fd, 1009); break; }
            uint8_t *nb = realloc(msg, msg_len + (size_t)n + 1);
            if (!nb) { free(p); break; }
            msg = nb;
            if (n) memcpy(msg + msg_len, p, (size_t)n);
            msg_len += (size_t)n;
            if (fin) {
                on_message(fd, msg_op, msg, msg_len);
                free(msg); msg = NULL; msg_len = 0; msg_op = 0;
            }
        } else {
            free(p); ws_close(fd, 1002); break;  /* unknown opcode */
        }
        free(p);
    }
    free(msg);
}

int ws_handshake(int fd, const char *req)
{
    char key[128], upgrade[64], conn[256], version[16];
    if (
        get_header(req, "Upgrade", upgrade, sizeof upgrade) < 0 ||
        strcasecmp(upgrade, "websocket") != 0 ||
        get_header(req, "Sec-WebSocket-Protocol", conn, sizeof conn) < 0 || // auth, xxxyyyzzz
        get_header(req, "Connection", conn, sizeof conn) < 0 ||
        !header_has_token(conn, "upgrade") ||
        get_header(req, "Sec-WebSocket-Key", key, sizeof key) < 0
    ){
        http_respond(fd, "400 Bad Request", "text/plain", "Bad WebSocket handshake\n");
        return -1;
    }
    if (get_header(req, "Sec-WebSocket-Version", version, sizeof version) < 0 ||
        strcmp(version, "13") != 0) {
        const char *r = "HTTP/1.1 426 Upgrade Required\r\nSec-WebSocket-Version: 13\r\n"
                        "Content-Length: 0\r\n\r\n";
        send_all(fd, r, strlen(r));
        return -1;
    }

    char concat[128 + sizeof WS_GUID];
    snprintf(concat, sizeof concat, "%s%s", key, WS_GUID);
    uint8_t digest[20];
    sha1((const uint8_t *)concat, strlen(concat), digest);
    char accept[32];
    base64(digest, 20, accept);

    char resp[256];
    int n = snprintf(resp, sizeof resp,
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    return send_all(fd, resp, (size_t)n);
}
