/* The angle the DP sound is turned by, from dpgdc's /dev/shm/xreal_screen_az. */
#ifndef XREAL_SCREEN_YAW_H
#define XREAL_SCREEN_YAW_H
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "xreal_screen_az.h"

enum { YAW_PERIOD = 960,      /* new filters at most every 20 ms; their crossfade takes 5 */
       YAW_RETRY = 48000 };   /* dpgdc not started yet: look again once a second */

struct screen_yaw { int yaw, tracked, wait, retry; };

/* target angle, 0 and *fresh = 0 when dpgdc is not drawing an anchored screen */
static float screen_yaw_target(const struct xreal_screen_az *sh, uint64_t now, int *fresh) {
  uint64_t t = __atomic_load_n(&sh->mono_ns, __ATOMIC_ACQUIRE);
  float az;
  __atomic_load(&sh->az_deg, &az, __ATOMIC_RELAXED);
  *fresh = t && (now <= t || now - t < 300000000ull) && az >= -180.0f && az <= 180.0f;
  return *fresh ? az : 0;
}

static int screen_yaw_next(struct screen_yaw *y, float az, int fresh) {
  float d = az - (float)y->yaw;
  if (d > 180) d -= 360;
  if (d < -180) d += 360;
  if (d >= 1.5f || d <= -1.5f || fresh != y->tracked)
    y->yaw = (int)(az + (az < 0 ? -0.5f : 0.5f));
  y->tracked = fresh;
  return y->yaw;
}

static int screen_yaw_step(struct screen_yaw *y, int frames) {
  static const struct xreal_screen_az *sh; /* one capture thread */
  if (!sh) {
    if ((y->retry -= frames) > 0) return y->yaw;
    y->retry = YAW_RETRY;
    int f = open(XREAL_SCREEN_AZ_PATH, O_RDONLY | O_CLOEXEC);
    if (f < 0) return y->yaw;
    /* an empty file would fault on access: dpgdc sizes it right after creating it */
    void *m = lseek(f, 0, SEEK_END) >= (off_t)sizeof(*sh) ? mmap(0, 4096, PROT_READ, MAP_SHARED, f, 0) : MAP_FAILED;
    close(f);
    if (m == MAP_FAILED) return y->yaw;
    sh = m;
  }
  if ((y->wait -= frames) > 0) return y->yaw;
  y->wait = YAW_PERIOD;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  int fresh;
  float az = screen_yaw_target(sh, (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, &fresh);
  return screen_yaw_next(y, az, fresh);
}
#endif
