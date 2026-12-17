/* proxq - sample the XREAL One Pro cap-sensor (SX920x) wear state and raw counts.
 *
 * The vendor lib libproximity_sensor.so talks to /dev/cap_sensor with three
 * ioctls; both our launcher and the player poll only the first one and decide
 * "worn / removed" from a single byte, with no debounce of their own:
 *
 *   0x80014901  read 1 byte   wearing state (1 = worn, 2 = away)
 *   0x80044903  read 4 bytes  ch0: counts (low16), long-term average (high16)
 *   0x8004490b  read 4 bytes  ch1: counts (low16), long-term average (high16)
 *
 * Usage: proxq [hz] [seconds]   -> CSV on stdout, line buffered
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define DEV        "/dev/cap_sensor"
#define GET_STATE  0x80014901UL
#define GET_CH0    0x80044903UL
#define GET_CH1    0x8004490bUL

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int main(int argc, char **argv) {
    int hz = argc > 1 ? atoi(argv[1]) : 10;
    int secs = argc > 2 ? atoi(argv[2]) : 60;
    if (hz < 1) hz = 1;
    if (hz > 50) hz = 50;

    int fd = open(DEV, O_RDWR);
    if (fd < 0) {
        perror("open " DEV);
        return 1;
    }
    long long step = 1000 / hz;
    long long t0 = now_ms(), next = t0;
    printf("t_ms state ch0 ch0_lta ch1 ch1_lta\n");
    fflush(stdout);
    while (secs <= 0 || now_ms() - t0 < (long long)secs * 1000) {
        uint8_t state = 0;
        uint32_t ch0 = 0, ch1 = 0;
        int s = ioctl(fd, GET_STATE, &state);
        int a = ioctl(fd, GET_CH0, &ch0);
        int b = ioctl(fd, GET_CH1, &ch1);
        printf("%lld %d %u %u %u %u%s%s%s\n",
               now_ms() - t0,
               s == 0 ? (int)state : -1,
               ch0 & 0xffff, ch0 >> 16,
               ch1 & 0xffff, ch1 >> 16,
               a == 0 ? "" : " ch0err", b == 0 ? "" : " ch1err", s == 0 ? "" : " sterr");
        fflush(stdout);
        next += step;
        long long wait = next - now_ms();
        if (wait > 0) usleep((useconds_t)(wait * 1000));
    }
    close(fd);
    return 0;
}
