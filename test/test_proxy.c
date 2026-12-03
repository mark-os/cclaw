/* test_proxy.c — unit test for credential proxy thread.
 * Tests UDS accept, the decision function, CONNECT preamble, allowed_hosts enforcement. */
#define _POSIX_C_SOURCE 200809L
#include "proxy.h"
#include "test_proxy_util.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "test_util.h"

static char tmpdir[128];

/* In-memory allowlist for "testbot" — the broker holds no DB handle, so the
 * proxy takes the host list as data (caps->hosts in production). A hostname, a
 * public literal IP, and a loopback-only hostname (to exercise the SSRF filter). */
static char *grant_hosts[] = {"example.com", "8.8.8.8", "localhost"};
#define GRANT_HOST_COUNT (sizeof(grant_hosts) / sizeof(grant_hosts[0]))

static void setup_tmpdir(void) {
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/test_proxy_XXXXXX");
    assert(mkdtemp(tmpdir) != NULL);
}

static void cleanup_tmpdir(void) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
    system(cmd);
}

/* Connect to UDS and send a line, read response */
static int uds_connect(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int read_line(int fd, char *buf, int max) {
    int pos = 0;
    while (pos < max - 1) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n <= 0) return pos;
        buf[pos++] = c;
        if (c == '\n') break;
    }
    buf[pos] = '\0';
    return pos;
}

static void test_proxy_start_stop(void) {
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, NULL, 0);
    assert(rc == 0);
    assert(proxy_sock_path(&ctx) != NULL);

    /* Verify socket file exists */
    struct stat st;
    assert(stat(proxy_sock_path(&ctx), &st) == 0);
    assert(S_ISSOCK(st.st_mode));

    /* Verify we can connect */
    int fd = uds_connect(proxy_sock_path(&ctx));
    assert(fd >= 0);
    close(fd);

    proxy_stop(&ctx);

    /* Socket file should be removed */
    assert(stat(proxy_sock_path(&ctx), &st) != 0);
}

static void test_literal_grant_allowed(void) {
    /* A granted literal IP is allowed and is itself the address to dial. */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    char ip[64];
    assert(proxy_decide(&ctx, "8.8.8.8", ip, sizeof(ip), NULL) == PROXY_ALLOWED);
    assert(strcmp(ip, "8.8.8.8") == 0);

    proxy_stop(&ctx);
}

static void test_resolve_denied(void) {
    /* A host not in the grant set is denied by the allowlist (no resolve). */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    char ip[64];
    assert(proxy_decide(&ctx, "notallowed.test", ip, sizeof(ip), NULL) == PROXY_DENIED);

    proxy_stop(&ctx);
}

static void test_resolve_private_rejected(void) {
    /* "localhost" IS granted, but it resolves only to loopback (127.0.0.1/::1),
     * which is not itself explicitly granted — the SSRF filter rejects it so a
     * granted name cannot be rebound onto a host-internal address. */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    char ip[64];
    assert(proxy_decide(&ctx, "localhost", ip, sizeof(ip), NULL) == PROXY_UNRESOLVED);

    proxy_stop(&ctx);
}

static void test_connect_denied(void) {
    /* DB grants only "example.com" — connecting to other host denied */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    int fd = uds_connect(proxy_sock_path(&ctx));
    assert(fd >= 0);

    const char *req = "evil.com:80\n";
    write(fd, req, strlen(req));

    char resp[128];
    int n = read_line(fd, resp, sizeof(resp));
    assert(n > 0);
    assert(strncmp(resp, "DENIED", 6) == 0);
    close(fd);

    proxy_stop(&ctx);
}

/* Malformed preambles, in both spellings (the bare line net_shim sends and
 * the CONNECT request js's curl sends under NE_CODE): each gets a refusal in
 * the spelling it was asked in, or the connection closed — never a tunnel.
 * want NULL = closed with no answer. */
static void test_connect_bad_preamble(void) {
    static const struct { const char *req; const char *want; } t[] = {
        { "badpreamble\n", "ERROR" },
        { "host:0\n", "ERROR" },
        { "host:http\n", "ERROR" },
        { "CONNECT \r\n\r\n", "HTTP/1.1 400" },
        { "CONNECT nocolon HTTP/1.1\r\n\r\n", "HTTP/1.1 400" },
        { "CONNECT example.com:99999 HTTP/1.1\r\n\r\n", "HTTP/1.1 400" },
        { "CONNECT example.com:80x HTTP/1.1\r\n\r\n", "HTTP/1.1 400" },
        { "CONNECT [::1 HTTP/1.1\r\n\r\n", "HTTP/1.1 403" },
        { "CONNECT evil.com:80 HTTP/1.1\r\nHost: evil.com:80\r\n\r\n", "HTTP/1.1 403" },
        { "CONNECT evil.com:80 HTTP/1.1\r\nHost: x\r\n", NULL },  /* no blank line */
        { "CONNECT evil.com:80 HTTP/1.1", NULL },                   /* no newline at all */
    };
    ProxyContext ctx;
    assert(proxy_start(&ctx, tmpdir, NULL, 0) == 0);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int fd = uds_connect(proxy_sock_path(&ctx));
        assert(fd >= 0);
        write(fd, t[i].req, strlen(t[i].req));
        shutdown(fd, SHUT_WR);
        char resp[128] = "";
        int n = read_line(fd, resp, sizeof(resp));
        int ok = t[i].want ? n > 0 && strncmp(resp, t[i].want, strlen(t[i].want)) == 0
                           : n <= 0;
        if (!ok) printf("    row %zu: n=%d \"%s\"\n", i, n, resp);
        assert(ok);
        close(fd);
    }
    proxy_stop(&ctx);
}

static void test_connect_literal_private_ip_denied(void) {
    /* A raw literal private IP that is not explicitly granted is refused — the anti-SSRF rule for direct numeric connects to
     * private space. */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    int fd = uds_connect(proxy_sock_path(&ctx));
    assert(fd >= 0);

    const char *req = "10.9.9.9:80\n";
    write(fd, req, strlen(req));

    char resp[128];
    int n = read_line(fd, resp, sizeof(resp));
    assert(n > 0);
    assert(strncmp(resp, "DENIED", 6) == 0);
    close(fd);

    proxy_stop(&ctx);
}

static void test_connect_literal_ungranted_public_ip_denied(void) {
    /* A raw literal public IP with no covering CIDR grant is DENIED — a
     * hostname grant (e.g. "8.8.8.8" or "example.com" in grant_hosts) never
     * authorizes an unrelated literal IP. host_decide's numeric branch is
     * deliberately NOT symmetric with addr_permitted (the post-resolution
     * check): addr_permitted only ever runs after a hostname already passed
     * host_match, so unconditionally allowing the resulting public IP is
     * spending a grant that was already earned. A raw literal skips that
     * vetting entirely, so it needs its own CIDR grant — otherwise any tool
     * call could reach an arbitrary public host by IP with zero grants,
     * defeating the allowlist. Asked of proxy_decide directly: a numeric
     * CONNECT takes the same decision, but would then hand a real,
     * unreachable address to dial_ip(). */
    ProxyContext ctx;
    int rc = proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT);
    assert(rc == 0);

    char ip[64];
    assert(proxy_decide(&ctx, "1.2.3.4", ip, sizeof(ip), NULL) == PROXY_DENIED);

    proxy_stop(&ctx);
}

/* A throwaway loopback listener that accepts and holds connections open, so the
 * broker's dial succeeds and the relay stays live (occupying a relay slot). */
static int g_sink_fds[PROXY_MAX_RELAYS + 8];
static int g_sink_n;
static void *sink_accept(void *arg) {
    int lfd = *(int *)arg;
    /* Testing rule: listener must time out rather than block forever if the
     * client side dies before connecting. */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (;;) {
        int c = accept(lfd, NULL, NULL);
        if (c < 0) return NULL;
        if (g_sink_n < (int)(sizeof(g_sink_fds) / sizeof(g_sink_fds[0])))
            g_sink_fds[g_sink_n++] = c;  /* hold it open */
    }
}

static void test_relay_cap(void) {
    /* Grant the loopback literal so numeric CONNECTs to it dial directly (the
     * operator-opt-in path bypasses the SSRF filter). Open PROXY_MAX_RELAYS live
     * tunnels; the next must be refused cleanly without wedging the broker. */
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(lfd >= 0);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(lfd, 128) == 0);
    socklen_t al = sizeof(sa);
    assert(getsockname(lfd, (struct sockaddr *)&sa, &al) == 0);
    int sink_port = ntohs(sa.sin_port);
    pthread_t th;
    pthread_create(&th, NULL, sink_accept, &lfd);

    char *hosts[] = {"127.0.0.1"};
    ProxyContext ctx;
    assert(proxy_start(&ctx, tmpdir, hosts, 1) == 0);

    int clients[PROXY_MAX_RELAYS];
    for (int i = 0; i < PROXY_MAX_RELAYS; i++) {
        int fd = uds_connect(proxy_sock_path(&ctx));
        assert(fd >= 0);
        char req[64];
        int rn = snprintf(req, sizeof(req), "127.0.0.1:%d\n", sink_port);
        assert(write(fd, req, (size_t)rn) == rn);
        char resp[64];
        assert(read_line(fd, resp, sizeof(resp)) > 0);
        assert(strncmp(resp, "OK", 2) == 0);
        clients[i] = fd;  /* keep open → relay stays live */
    }

    /* One past the cap: refused cleanly (DENIED), broker still serving. */
    int over = uds_connect(proxy_sock_path(&ctx));
    assert(over >= 0);
    char req[64];
    int rn = snprintf(req, sizeof(req), "127.0.0.1:%d\n", sink_port);
    assert(write(over, req, (size_t)rn) == rn);
    char resp[64];
    assert(read_line(over, resp, sizeof(resp)) > 0);
    assert(strncmp(resp, "ERROR busy", 10) == 0);
    close(over);

    /* Free one slot and confirm a new tunnel is admitted again. */
    close(clients[0]);
    nanosleep(&(struct timespec){.tv_nsec = 50000000}, NULL);
    int again = uds_connect(proxy_sock_path(&ctx));
    assert(again >= 0);
    assert(write(again, req, (size_t)rn) == rn);
    assert(read_line(again, resp, sizeof(resp)) > 0);
    assert(strncmp(resp, "OK", 2) == 0);
    close(again);

    for (int i = 1; i < PROXY_MAX_RELAYS; i++) close(clients[i]);
    proxy_stop(&ctx);
    close(lfd);
}

static void test_pending_cap(void) {
    /* Occupy PROXY_MAX_PENDING conn_active slots by opening connections that
     * never send a preamble line — each conn_thread blocks in
     * proxy_read_line() before ever reaching host_decide/dial_ip, exactly
     * like a hostname whose DNS never responds. The next connection must be
     * refused cleanly (accept-then-close, no response line) without wedging
     * the broker; releasing a few slots lets the broker admit fresh work. */
    ProxyContext ctx;
    assert(proxy_start(&ctx, tmpdir, grant_hosts, GRANT_HOST_COUNT) == 0);

    int pending[PROXY_MAX_PENDING];
    for (int i = 0; i < PROXY_MAX_PENDING; i++) {
        int fd = uds_connect(proxy_sock_path(&ctx));
        assert(fd >= 0);
        pending[i] = fd;  /* held open, no preamble written */
    }
    /* Give the accept loop a moment to drain its backlog and register all
     * conn_active slots before probing the cap. */
    nanosleep(&(struct timespec){.tv_nsec = 200000000}, NULL);

    /* One past the cap: silently dropped at the TCP/UDS level — accepted
     * then immediately closed, no DENIED/ERROR line to read. */
    int over = uds_connect(proxy_sock_path(&ctx));
    assert(over >= 0);
    char buf[8];
    ssize_t n = read(over, buf, sizeof(buf));
    assert(n == 0);
    close(over);

    /* Free some slots and confirm the broker still serves normally. */
    for (int i = 0; i < 10; i++) close(pending[i]);
    nanosleep(&(struct timespec){.tv_nsec = 200000000}, NULL);

    int again = uds_connect(proxy_sock_path(&ctx));
    assert(again >= 0);
    const char *req = "badpreamble\n";
    write(again, req, strlen(req));
    char resp[64];
    assert(read_line(again, resp, sizeof(resp)) > 0);
    assert(strncmp(resp, "ERROR", 5) == 0);
    close(again);

    for (int i = 10; i < PROXY_MAX_PENDING; i++) close(pending[i]);
    proxy_stop(&ctx);
}

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* proxy_stop must wake the accept thread, not wait out its 500 ms poll: the
 * broker holds the tool's result frame until the join returns. The thread is
 * given 50 ms to be inside poll(), so a stop that only waits takes ~450 ms
 * every time; best-of-three keeps a busy box from failing a working wake. */
static void test_stop_is_prompt(void) {
    double best = 1e9;
    for (int i = 0; i < 3; i++) {
        ProxyContext ctx;
        assert(proxy_start(&ctx, tmpdir, NULL, 0) == 0);
        nanosleep(&(struct timespec){ .tv_nsec = 50 * 1000 * 1000 }, NULL);
        double t0 = mono_ms();
        proxy_stop(&ctx);
        double dt = mono_ms() - t0;
        if (dt < best) best = dt;
    }
    if (best >= 200.0) {
        printf("  FAIL: proxy_stop took %.0f ms (best of 3)\n", best);
        exit(1);
    }
    /* Stop racing a thread that may not have reached poll() yet: must neither
     * hang (alarm) nor lose the wake. */
    for (int i = 0; i < 20; i++) {
        ProxyContext ctx;
        assert(proxy_start(&ctx, tmpdir, NULL, 0) == 0);
        proxy_stop(&ctx);
    }
}

/* An upstream that answers after a silence, then stays silent with the
 * connection open — a slow server, then a peer that never closes. */
static void *slow_upstream(void *arg) {
    int lfd = *(int *)arg;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int c = accept(lfd, NULL, NULL);
    if (c < 0) return NULL;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char b[64];
    if (read(c, b, sizeof(b)) > 0) {
        nanosleep(&(struct timespec){ .tv_sec = 1, .tv_nsec = 500 * 1000 * 1000 }, NULL);
        write(c, "PONG\n", 5);
    }
    while (read(c, b, sizeof(b)) > 0) {}   /* until the relay lets go */
    close(c);
    return NULL;
}

/* The relay has no idle limit of its own — a fixed 30 s one cut any server
 * slower than that to its first byte, whatever timeout the call had (reproduced
 * by hand: EOF at 30 s for a 31 s silence). The call bounds it instead, which
 * holds only if proxy_stop ends a relay both ends are still holding open: on
 * the old code the stop below waited for a side to close (here the mock's own
 * 5 s read timeout; 30 s in the field) and failed the 1 s bound. */
static void test_relay_silence_bounded_by_call(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(lfd >= 0);
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(lfd, 4) == 0);
    socklen_t al = sizeof(sa);
    assert(getsockname(lfd, (struct sockaddr *)&sa, &al) == 0);
    pthread_t th;
    pthread_create(&th, NULL, slow_upstream, &lfd);

    char *hosts[] = {"127.0.0.1"};
    ProxyContext ctx;
    assert(proxy_start(&ctx, tmpdir, hosts, 1) == 0);
    int fd = uds_connect(proxy_sock_path(&ctx));
    assert(fd >= 0);
    char req[64], resp[64];
    int rn = snprintf(req, sizeof(req), "127.0.0.1:%d\n", ntohs(sa.sin_port));
    assert(write(fd, req, (size_t)rn) == rn);
    assert(read_line(fd, resp, sizeof(resp)) > 0 && strncmp(resp, "OK", 2) == 0);

    /* The answer after the silence comes through. */
    assert(write(fd, "PING\n", 5) == 5);
    assert(read_line(fd, resp, sizeof(resp)) > 0 && strcmp(resp, "PONG\n") == 0);

    /* Both ends now silent and open: the call ending must end the relay. */
    double t0 = mono_ms();
    proxy_stop(&ctx);
    double dt = mono_ms() - t0;
    if (dt >= 1000.0) {
        printf("  FAIL: proxy_stop with a live relay took %.0f ms\n", dt);
        exit(1);
    }
    char b[8];
    assert(read(fd, b, sizeof(b)) == 0);   /* the child sees the tunnel close */
    close(fd);
    pthread_join(th, NULL);
    close(lfd);
}

int main(void) {
    TEST_INIT();
    alarm(10);
    setup_tmpdir();

    RUN(test_proxy_start_stop);
    RUN(test_stop_is_prompt);
    RUN(test_literal_grant_allowed);
    RUN(test_resolve_denied);
    RUN(test_resolve_private_rejected);
    RUN(test_connect_denied);
    RUN(test_connect_literal_private_ip_denied);
    RUN(test_connect_literal_ungranted_public_ip_denied);
    RUN(test_connect_bad_preamble);
    RUN(test_relay_cap);
    RUN(test_pending_cap);
    RUN(test_relay_silence_bounded_by_call);

    cleanup_tmpdir();
    return 0;
}
