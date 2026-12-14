#ifndef XR_LINK_REQUEST_H
#define XR_LINK_REQUEST_H
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>

/* Desired transport only. Display pauses, signal loss and boot probes do
 * not authorize changing the USB-C link. No controller writes here. */
#ifndef XR_LINK_PATH
#define XR_LINK_PATH "/tmp/xreal-link.request"
#endif
enum link_choice { LINK_PORTAL, LINK_DP };
static int link_request(enum link_choice choice) {
    const char *value = choice == LINK_DP ? "dp\n" : "portal\n";
    char tmp[sizeof(XR_LINK_PATH) + 32];
    snprintf(tmp, sizeof(tmp), "%s.%ld", XR_LINK_PATH, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    int ok = write(fd, value, strlen(value)) == (ssize_t)strlen(value);
    if (close(fd) == 0 && ok && rename(tmp, XR_LINK_PATH) == 0) return 0;
    unlink(tmp);
    return -1;
}
#endif
