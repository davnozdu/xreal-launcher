/* Run in an empty temporary working directory. No display or USB access. */
#define XR_LINK_PATH "./request"
#include "../src/link_request.h"
static int expect(const char *s) {
    char buf[32] = {0};
    int fd = open(XR_LINK_PATH, O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf)-1);
    close(fd);
    return n == (ssize_t)strlen(s) && !strcmp(buf, s);
}
int main(void) {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.%ld", XR_LINK_PATH, (long)getpid());
    if (!access(XR_LINK_PATH, F_OK)) return 1;
    if (link_request(LINK_PORTAL) || !expect("portal\n")) return 2;
    int fd = open(tmp, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0 || close(fd)) return 3;
    if (!link_request(LINK_DP) || !expect("portal\n")) return 4;
    if (unlink(tmp) || link_request(LINK_DP) || !expect("dp\n")) return 5;
    if (link_request(LINK_PORTAL) || !expect("portal\n")) return 6;
    if (unlink(XR_LINK_PATH)) return 7;
    puts("PASS portal, failed write preserves state, DP, portal, cleanup");
    return 0;
}
