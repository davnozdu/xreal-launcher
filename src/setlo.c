/* setlo - bring the loopback interface up with 127.0.0.1/8.
 * The glasses boot without an address on lo and busybox has no `ip`; local bridges
 * (YouTube Local, IPTV, torrent streaming) talk over 127.0.0.1. */
#include <arpa/inet.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int set_addr(int fd, unsigned long req, const char *ip)
{
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    inet_pton(AF_INET, ip, &sin->sin_addr);
    return ioctl(fd, req, &ifr);
}

int main(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    if (set_addr(fd, SIOCSIFADDR, "127.0.0.1") < 0) perror("addr");
    if (set_addr(fd, SIOCSIFNETMASK, "255.0.0.0") < 0) perror("mask");
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);
    if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) { perror("flags"); return 1; }
    ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) < 0) { perror("up"); return 1; }
    close(fd);
    puts("lo up 127.0.0.1/8");
    return 0;
}
