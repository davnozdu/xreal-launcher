/* xreal_timesync: sets the clock from SNTP as soon as the glasses have internet.
 *
 * The glasses have no battery-backed clock that survives everything and no NTP client in
 * the firmware; timesync.sh runs this when the uplink comes up (and every few hours), so TLS
 * certificate checks (xreal-plex) and logs see the real date.
 *
 *   xreal_timesync            try a few servers, set the clock, exit 0 on success
 *   xreal_timesync --print [host]    only print the offset
 */
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define NTP_UNIX_DELTA 2208988800ULL

static const char *servers[] = {"162.159.200.1", "216.239.35.0",
                                "time.cloudflare.com", "pool.ntp.org", "time.google.com"};

static double now_real(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static double ntp_time(const unsigned char *p) {
    return (double)(be32(p) - (uint32_t)NTP_UNIX_DELTA) + be32(p + 4) / 4294967296.0;
}

/* offset (server - local) in seconds; 0 = ok */
static int query(const char *host, double *offset) {
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(123);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
        addr.sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
        freeaddrinfo(res);
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    unsigned char pkt[48];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x23;   /* LI 0, version 4, mode 3 (client) */
    double t1 = now_real();
    /* our transmit time goes back as the server's "originate": checks the reply is ours */
    uint32_t sec = (uint32_t)((uint64_t)t1 + NTP_UNIX_DELTA), frac = (uint32_t)((t1 - (double)(uint64_t)t1) * 4294967296.0);
    for (int i = 0; i < 4; i++) {
        pkt[40 + i] = (unsigned char)(sec >> (24 - 8 * i));
        pkt[44 + i] = (unsigned char)(frac >> (24 - 8 * i));
    }
    unsigned char sent[8];
    memcpy(sent, pkt + 40, 8);
    int ok = -1;
    if (send(fd, pkt, sizeof(pkt), 0) == (ssize_t)sizeof(pkt)) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, 2500) > 0) {
            unsigned char r[512];
            ssize_t n = recv(fd, r, sizeof(r), 0);
            double t4 = now_real();
            if (n >= 48 && (r[0] & 7) == 4 && (r[0] >> 6) != 3 &&
                r[1] >= 1 && r[1] <= 15 && !memcmp(r + 24, sent, 8) &&
                be32(r + 32) != 0 && be32(r + 40) != 0) {
                double t2 = ntp_time(r + 32), t3 = ntp_time(r + 40);
                *offset = ((t2 - t1) + (t3 - t4)) / 2;
                ok = 0;
            }
        }
    }
    close(fd);
    return ok;
}

int main(int argc, char **argv) {
    alarm(25);   /* DNS without a network can block for a long time: never hang net.sh */
    int print_only = argc > 1 && !strcmp(argv[1], "--print");
    if (argc > (print_only ? 3 : 1)) return 2;
    size_t count = argc == 3 ? 1 : sizeof(servers) / sizeof(servers[0]);
    for (size_t i = 0; i < count; i++) {
        const char *server = argc == 3 ? argv[2] : servers[i];
        double offset = 0;
        if (query(server, &offset) != 0) {
            printf("timesync: %s no answer\n", server);
            continue;
        }
        printf("timesync: %s offset %.3f s\n", server, offset);
        if (print_only) return 0;
        if (offset > -0.5 && offset < 0.5) return 0;
        double target = now_real() + offset;
        struct timeval tv = {.tv_sec = (time_t)target, .tv_usec = (suseconds_t)((target - (double)(time_t)target) * 1e6)};
        if (settimeofday(&tv, NULL) != 0) {
            puts("timesync: settimeofday failed");
            return 1;
        }
        printf("timesync: clock set (%+.1f s)\n", offset);
        return 0;
    }
    return 1;
}
