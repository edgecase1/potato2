/*
 * tls_server.c - TLS echo server where the application talks to the client
 *                through a plain file descriptor (read()/write()), not
 *                SSL_read()/SSL_write().
 *
 * OpenSSL only does the handshake. After that the plaintext fd comes from:
 *   1. Kernel TLS (kTLS): the kernel encrypts/decrypts on the socket itself,
 *      so read()/write() on the socket fd carry plaintext.  Zero copies, no
 *      extra thread.  Needs Linux `tls` module (modprobe tls) and an OpenSSL
 *      built with kTLS support.
 *   2. Fallback: a socketpair() plus a pump thread that moves data between
 *      the app's end of the pair and SSL_read()/SSL_write().  Works anywhere.
 *
 * Build:
 *   gcc -Wall -O2 -pthread -o tls_server tls_server.c -lssl -lcrypto
 *
 * Self-signed cert (once):
 *   openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
 *       -keyout server.key -out server.crt -subj "/CN=localhost"
 *
 * Run / connect:
 *   ./tls_server 4433 server.crt server.key
 *   openssl s_client -connect localhost:4433
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include <openssl/ssl.h>
#include <openssl/err.h>

/* ------------------------------------------------------------------ */
/* Socket + TLS context setup                                          */
/* ------------------------------------------------------------------ */

static int create_listen_socket(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); exit(EXIT_FAILURE); }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind");   exit(EXIT_FAILURE); }
    if (listen(fd, 16) < 0)                                     { perror("listen"); exit(EXIT_FAILURE); }
    return fd;
}

static SSL_CTX *create_context(const char *cert, const char *key)
{
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) { ERR_print_errors_fp(stderr); exit(EXIT_FAILURE); }

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

#ifdef SSL_OP_ENABLE_KTLS
    /* Ask OpenSSL to hand the record keys to the kernel after the handshake. */
    SSL_CTX_set_options(ctx, SSL_OP_ENABLE_KTLS);
#endif
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    /* s_client often drops TCP without close_notify; treat as normal EOF. */
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif

    if (SSL_CTX_use_certificate_chain_file(ctx, cert) <= 0 ||
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) <= 0 ||
        !SSL_CTX_check_private_key(ctx)) {
        ERR_print_errors_fp(stderr);
        exit(EXIT_FAILURE);
    }
    return ctx;
}

/* ------------------------------------------------------------------ */
/* Fallback: socketpair + pump thread                                  */
/* ------------------------------------------------------------------ */

struct pump {
    SSL      *ssl;
    int       sock;      /* encrypted TCP socket             */
    int       inner;     /* pump's end of the socketpair     */
    pthread_t thread;
};

static int write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static void *pump_main(void *arg)
{
    struct pump *pm = arg;
    char buf[16384];
    struct pollfd pfd[2] = {
        { .fd = pm->sock,  .events = POLLIN },
        { .fd = pm->inner, .events = POLLIN },
    };

    for (;;) {
        /* Data already decrypted inside OpenSSL won't show up in poll(). */
        if (SSL_pending(pm->ssl) == 0 && poll(pfd, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* network -> app */
        if (SSL_pending(pm->ssl) > 0 || (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = SSL_read(pm->ssl, buf, sizeof(buf));
            if (n <= 0) {
                int e = SSL_get_error(pm->ssl, n);
                if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) continue;
                break;                               /* client closed / error */
            }
            if (write_all(pm->inner, buf, (size_t)n) < 0) break;
        }

        /* app -> network */
        if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(pm->inner, buf, sizeof(buf));
            if (n <= 0) {                            /* app closed its fd */
                SSL_shutdown(pm->ssl);
                break;
            }
            if (SSL_write(pm->ssl, buf, (int)n) <= 0) break;
        }
    }

    /* Closing our end makes the app's read() return 0 (EOF). */
    close(pm->inner);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Turn a finished TLS session into a plaintext fd                     */
/* ------------------------------------------------------------------ */

struct tls_fd {
    int          fd;     /* what the application reads/writes   */
    int          ktls;   /* 1 = kernel TLS, 0 = pump thread     */
    struct pump *pump;
};

static int tls_fd_open(SSL *ssl, int sock, struct tls_fd *out)
{
    memset(out, 0, sizeof(*out));

    int ktx = BIO_get_ktls_send(SSL_get_wbio(ssl));
    int krx = BIO_get_ktls_recv(SSL_get_rbio(ssl));
    printf("kTLS: send=%s recv=%s\n", ktx ? "yes" : "no", krx ? "yes" : "no");

    /* Both directions in the kernel and nothing left buffered in OpenSSL:
       the socket itself is now a plaintext fd. */
    if (ktx && krx && SSL_pending(ssl) == 0) {
        out->fd   = sock;
        out->ktls = 1;
        return 0;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) { perror("socketpair"); return -1; }

    struct pump *pm = calloc(1, sizeof(*pm));
    pm->ssl = ssl; pm->sock = sock; pm->inner = sv[1];
    if (pthread_create(&pm->thread, NULL, pump_main, pm) != 0) {
        perror("pthread_create");
        close(sv[0]); close(sv[1]); free(pm);
        return -1;
    }
    out->fd   = sv[0];
    out->pump = pm;
    return 0;
}

static void tls_fd_close(SSL *ssl, struct tls_fd *t)
{
    if (t->ktls) {
        SSL_shutdown(ssl);           /* close_notify goes out through kTLS */
    } else {
        close(t->fd);                /* pump sees EOF, sends close_notify */
        pthread_join(t->pump->thread, NULL);
        free(t->pump);
    }
}

/* ------------------------------------------------------------------ */
/* Application code: only plain read()/write() on an fd                */
/* ------------------------------------------------------------------ */

static void handle_client(int fd)
{
    char buf[4096];
    const char *hello = "Hello from the C TLS server! Type something, it will be echoed.\n";
    write_all(fd, hello, strlen(hello));

    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        /* 0 = EOF. With kTLS, a TLS alert (e.g. close_notify) shows up as
           -1/EIO, which we also treat as "connection over". */
        if (n <= 0) break;

        printf("received %zd bytes: %.*s", n, (int)n, buf);
        fflush(stdout);
        if (write_all(fd, buf, (size_t)n) < 0) break;
    }
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s <port> <cert.pem> <key.pem>\n", argv[0]);
        return EXIT_FAILURE;
    }
    signal(SIGPIPE, SIG_IGN);

    int port = atoi(argv[1]);
    SSL_CTX *ctx = create_context(argv[2], argv[3]);
    int listen_fd = create_listen_socket(port);
    printf("listening on port %d\n", port);

    for (;;) {
        struct sockaddr_in caddr;
        socklen_t clen = sizeof(caddr);
        int sock = accept(listen_fd, (struct sockaddr *)&caddr, &clen);
        if (sock < 0) { perror("accept"); continue; }

        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &caddr.sin_addr, ip, sizeof(ip));
        printf("connection from %s:%d\n", ip, ntohs(caddr.sin_port));

        SSL *ssl = SSL_new(ctx);
        SSL_set_fd(ssl, sock);

        if (SSL_accept(ssl) <= 0) {
            ERR_print_errors_fp(stderr);
        } else {
            printf("handshake ok: %s, cipher %s\n", SSL_get_version(ssl), SSL_get_cipher(ssl));

            struct tls_fd t;
            if (tls_fd_open(ssl, sock, &t) == 0) {
                handle_client(t.fd);          /* <-- plain fd from here on */
                tls_fd_close(ssl, &t);
            }
        }

        SSL_free(ssl);
        close(sock);
        printf("connection closed\n");
    }
}