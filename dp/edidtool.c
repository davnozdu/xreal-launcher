/* edidtool get | set <id> - the DP EDID the glasses offer the host (NRDpGet/SetCurrentEdidBsp).
 * Use device/opt/bin/dp-edid.sh, not this directly: a switch drops the DP video clock for a
 * few seconds and reading the DP RX video registers (sysfs dprx_video_attrs) meanwhile hangs
 * the SoC; the script masks them and falls back if the host does not come back.
 * Only the One Pro (gina) ids decoded from media_service are accepted: 1 1080p60, 3 1080p90,
 * 4 1080p120, 5 3840x1080@60, 9 multirefresh 90/60/120 (boot default), 41 2560x1080@60,
 * 47 2560x1080 60/90, 80 1920x2160@60. An undefined id rebooted the glasses.
 * Exits with _exit: the library destructor hangs. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    void *l = dlopen("libdisplayservice.so", RTLD_NOW);
    if (!l) { fprintf(stderr, "dlopen: %s\n", dlerror()); _exit(1); }
    int (*get)(int *) = (int (*)(int *))dlsym(l, "NRDpGetCurrentEdidBsp");
    int (*set)(int) = (int (*)(int))dlsym(l, "NRDpSetCurrentEdidBsp");
    if (!get || !set) { fprintf(stderr, "no EDID functions\n"); _exit(1); }
    int cur = -1, rc = get(&cur);
    if (argc >= 3 && !strcmp(argv[1], "set")) {
        static const int ok[] = {1, 3, 4, 5, 9, 41, 47, 80};
        int id = atoi(argv[2]), valid = 0;
        for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) if (ok[i] == id) valid = 1;
        if (!valid) { fprintf(stderr, "refusing unknown EDID id %d\n", id); _exit(2); }
        printf("edid %d -> %d\n", cur, id);
        fflush(stdout);
        rc = set(id);
        printf("set rc %d\n", rc);
        fflush(stdout);
        _exit(rc ? 1 : 0);
    }
    printf("%d\n", rc ? -1 : cur);
    fflush(stdout);
    _exit(rc ? 1 : 0);
}
