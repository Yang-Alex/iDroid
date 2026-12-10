/* Authenticated, one-transfer loopback transport for pipes in separate app UIDs.
 * No payload paths or filesystem-copy operations: receive writes only stdout;
 * send reads only stdin. TOKEN_FILE must be a private regular file of 32 bytes.
 *
 *   app-stream receive TOKEN_FILE       # stderr: port=N; socket -> stdout
 *   app-stream send PORT TOKEN_FILE     # stdin -> socket
 *
 * TCP EOF terminates the payload. The caller must check both process statuses
 * and independently validate the receiving tar/content stream.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TOKEN_BYTES 32
#define AUTH_MS 5000
#define BUFFER_BYTES (1024u * 1024u)
#define PROGRESS_BYTES (UINT64_C(512) * 1024 * 1024)

static void fail(const char *message) {
    fprintf(stderr, "app-stream: %s\n", message);
    exit(1);
}

static void sysfail(const char *message) {
    int error = errno;
    fprintf(stderr, "app-stream: %s: %s\n", message, strerror(error));
    exit(1);
}

static int64_t now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) sysfail("read monotonic clock");
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void clear_token(unsigned char token[TOKEN_BYTES]) {
    volatile unsigned char *p = token;
    for (unsigned i = 0; i < TOKEN_BYTES; ++i) p[i] = 0;
}

static void read_token(const char *path, unsigned char token[TOKEN_BYTES]) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) sysfail("open token file");
    struct stat st;
    if (fstat(fd, &st)) sysfail("stat token file");
    if (!S_ISREG(st.st_mode) || st.st_size != TOKEN_BYTES)
        fail("token file must contain exactly 32 bytes");
    if ((st.st_mode & 077) || st.st_uid != getuid())
        fail("token file must be private and owned by the current UID");
    size_t at = 0;
    while (at < TOKEN_BYTES) {
        ssize_t n = read(fd, token + at, TOKEN_BYTES - at);
        if (n < 0) { if (errno == EINTR) continue; sysfail("read token file"); }
        if (!n) fail("token file was truncated");
        at += (size_t)n;
    }
    unsigned char extra;
    ssize_t n;
    do n = read(fd, &extra, 1); while (n < 0 && errno == EINTR);
    if (n < 0) sysfail("finish reading token file");
    if (n) fail("token file grew while reading");
    if (close(fd)) sysfail("close token file");
}

static void write_all(int fd, const void *bytes, size_t count) {
    const unsigned char *p = bytes;
    while (count) {
        ssize_t n = write(fd, p, count);
        if (n < 0) { if (errno == EINTR) continue; sysfail("write stream"); }
        if (!n) fail("stream write made no progress");
        p += n; count -= (size_t)n;
    }
}

/* An absolute deadline prevents a peer extending authentication indefinitely by
 * sending one byte just before each per-read timeout. No bytes reach stdout. */
static bool authenticate(int fd, const unsigned char expected[TOKEN_BYTES]) {
    unsigned char received[TOKEN_BYTES];
    size_t at = 0;
    int64_t deadline = now_ms() + AUTH_MS;
    while (at < TOKEN_BYTES) {
        int64_t left = deadline - now_ms();
        if (left <= 0) { clear_token(received); return false; }
        struct pollfd poll_fd = {.fd = fd, .events = POLLIN};
        int ready = poll(&poll_fd, 1, (int)left);
        if (ready < 0) { if (errno == EINTR) continue; sysfail("poll authentication"); }
        if (!ready) { clear_token(received); return false; }
        ssize_t n = recv(fd, received + at, TOKEN_BYTES - at, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            clear_token(received); return false;
        }
        if (!n) { clear_token(received); return false; }
        at += (size_t)n;
    }
    unsigned difference = 0;
    for (unsigned i = 0; i < TOKEN_BYTES; ++i) difference |= received[i] ^ expected[i];
    clear_token(received);
    return difference == 0;
}

static int new_socket(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) sysfail("create loopback socket");
    int on = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on)) sysfail("set TCP_NODELAY");
    return fd;
}

static uint64_t copy_stream(int in, int out, const char *role) {
    unsigned char *buffer = malloc(BUFFER_BYTES);
    if (!buffer) sysfail("allocate stream buffer");
    uint64_t total = 0, reported = 0;
    int64_t start = now_ms(), last = start;
    for (;;) {
        ssize_t n = read(in, buffer, BUFFER_BYTES);
        if (n < 0) { if (errno == EINTR) continue; sysfail("read stream"); }
        if (!n) break;
        write_all(out, buffer, (size_t)n);
        if (total > UINT64_MAX - (uint64_t)n) fail("stream byte count overflow");
        total += (uint64_t)n;
        int64_t now = now_ms();
        if (total - reported >= PROGRESS_BYTES || now - last >= 5000) {
            fprintf(stderr, "app-stream: %s bytes=%" PRIu64 " elapsed_ms=%" PRId64 "\n",
                    role, total, now - start);
            reported = total; last = now;
        }
    }
    free(buffer);
    fprintf(stderr, "app-stream: %s complete bytes=%" PRIu64 " elapsed_ms=%" PRId64 "\n",
            role, total, now_ms() - start);
    return total;
}

static void receive_stream(const char *path) {
    unsigned char token[TOKEN_BYTES];
    read_token(path, token);
    int listener = new_socket();
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = 0,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (bind(listener, (struct sockaddr *)&address, sizeof address)) sysfail("bind loopback listener");
    if (listen(listener, 4)) sysfail("listen on loopback");
    socklen_t size = sizeof address;
    if (getsockname(listener, (struct sockaddr *)&address, &size)) sysfail("read listener port");
    fprintf(stderr, "port=%u\n", (unsigned)ntohs(address.sin_port));
    fflush(stderr);
    int peer;
    for (;;) {
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        peer = accept4(listener, (struct sockaddr *)&from, &len, SOCK_CLOEXEC);
        if (peer < 0) { if (errno == EINTR) continue; sysfail("accept loopback peer"); }
        bool loopback = len >= sizeof from && from.sin_family == AF_INET &&
                        (ntohl(from.sin_addr.s_addr) >> 24) == 127;
        if (loopback && authenticate(peer, token)) break;
        close(peer);
        fprintf(stderr, "app-stream: rejected unauthenticated connection\n");
    }
    clear_token(token);
    if (close(listener)) sysfail("close listener");
    (void)copy_stream(peer, STDOUT_FILENO, "receive");
    if (close(peer)) sysfail("close receive socket");
}

static void send_stream(const char *port_text, const char *path) {
    if (!*port_text || strspn(port_text, "0123456789") != strlen(port_text)) fail("invalid port");
    errno = 0;
    char *end;
    unsigned long port = strtoul(port_text, &end, 10);
    if (errno || *end || !port || port > 65535) fail("invalid port");
    unsigned char token[TOKEN_BYTES];
    read_token(path, token);
    int fd = new_socket();
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int connected = connect(fd, (struct sockaddr *)&address, sizeof address);
    if (connected < 0 && errno == EINTR) {
        struct pollfd p = {.fd = fd, .events = POLLOUT};
        int result;
        do result = poll(&p, 1, 10000); while (result < 0 && errno == EINTR);
        if (result < 0) sysfail("wait for loopback connection");
        if (!result) fail("loopback connection timed out");
        int error = 0;
        socklen_t len = sizeof error;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len)) sysfail("check loopback connection");
        if (error) { errno = error; sysfail("connect loopback"); }
    } else if (connected < 0) sysfail("connect loopback");
    write_all(fd, token, sizeof token);
    clear_token(token);
    (void)copy_stream(STDIN_FILENO, fd, "send");
    if (shutdown(fd, SHUT_WR)) sysfail("finish sending stream");
    if (close(fd)) sysfail("close send socket");
}

int main(int argc, char **argv) {
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) sysfail("ignore SIGPIPE");
    if (argc == 3 && !strcmp(argv[1], "receive")) receive_stream(argv[2]);
    else if (argc == 4 && !strcmp(argv[1], "send")) send_stream(argv[2], argv[3]);
    else {
        fprintf(stderr, "Usage: app-stream receive TOKEN_FILE\n"
                        "       app-stream send PORT TOKEN_FILE\n");
        return 2;
    }
    return 0;
}
