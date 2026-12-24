/* XREAL One Pro audio_service 0af86b9930f9080a9f0701d09ef2b81b.
 * Its WAV reader uses std::ifstream. The filebuf is at stream + 16.
 * Keep real reads for the parser and replace only PCM from our own memfd.
 *
 * The firmware lets only the newest mix entry through (UacDataList keeps the head of its
 * list): while our WAV plays, host USB audio (DP from a laptop, phone) is dropped. So the
 * stream must END when xreal_audiod has nothing to play. The reader loop (0x428d90..
 * 0x429078) ignores EOF and stops only when its "bytes left" local at caller fp+0xac reaches
 * zero; fp+0x90 holds the block it is reading. xreal_audiod ends a stream by closing the
 * pull socket; then we make this block the last one. While it is served, the counter is
 * kept far from zero, so a stream has no length limit (films longer than 93 min). */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
/* open (0x4281d4) and the read loop (0x428dcc) are one function, one thread per stream */
static __thread void *stream;
static __thread int fd = -1;

/* the reader's frame: our caller's frame pointer, checked before anything is written */
static void end_stream(void *caller_fp, long n) {
  uint32_t *block = (uint32_t *)((char *)caller_fp + 0x90);
  uint32_t *left = (uint32_t *)((char *)caller_fp + 0xac);
  if (caller_fp && *block == (uint32_t)n && *left >= (uint32_t)n)
    *left = (uint32_t)n; /* audio_service subtracts the block next: 0 -> mix play exit */
  stream = NULL;
}

/* a live stream never runs out: the WAV header can declare at most ~93 min (u32 bytes),
 * so the counter is topped up while xreal_audiod serves the stream */
static void keep_stream(void *caller_fp, long n) {
  uint32_t *block = (uint32_t *)((char *)caller_fp + 0x90);
  uint32_t *left = (uint32_t *)((char *)caller_fp + 0xac);
  if (caller_fp && *block == (uint32_t)n && *left >= (uint32_t)n && *left < 0x40000000u)
    *left = 0x7FFF0000u;
}

void *_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode(
    void *o, const char *path, int mode) {
  static void *(*fn)(void *, const char *, int);
  if (!fn)
    fn = dlsym(RTLD_NEXT,
               "_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode");
  void *v = fn(o, path, mode);
  if (__builtin_return_address(0) == (void *)0x4281d8) {
    char name[96] = {0};
    stream = NULL;
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
    if (v && !strncmp(path, "/proc/", 6) && readlink(path, name, 95) > 0 &&
        !strcmp(name, "/memfd:xr-pcm (deleted)"))
      stream = (char *)o - 16;
  }
  return v;
}

__attribute__((noinline)) void *_ZNSi4readEPcl(void *o, char *buf, long n) {
  static void *(*fn)(void *, char *, long);
  if (!fn)
    fn = dlsym(RTLD_NEXT, "_ZNSi4readEPcl");
  void *v = fn(o, buf, n);
  if (o != stream || __builtin_return_address(0) != (void *)0x428dd0 ||
      n != 23040)
    return v;
  /* AArch64 frame record: [x29] holds the caller's x29 (built with frame pointers) */
  void *caller_fp = *(void **)__builtin_frame_address(0);
  memset(buf, 0, n);
  if (fd < 0) {
    struct sockaddr_un a = {.sun_family = AF_UNIX,
                            .sun_path = "/tmp/xreal-audiod.pull.sock"};
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
      return v;
    struct timeval t = {0, 20000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
    if (connect(fd, (void *)&a, sizeof(a))) {
      close(fd);
      fd = -1;
      end_stream(caller_fp, n); /* no daemon: do not hold the speakers */
      return v;
    }
  }
  int32_t req = (int32_t)n;
  ssize_t s = send(fd, &req, 4, MSG_NOSIGNAL);
  ssize_t r = s == 4 ? recv(fd, buf, n, MSG_WAITALL) : -1;
  if (r == n) {
    keep_stream(caller_fp, n);
    return v;
  }
  int eof = r == 0 || (s < 0 && (errno == EPIPE || errno == ECONNRESET));
  memset(buf, 0, n);
  close(fd);
  fd = -1;
  if (eof)
    end_stream(caller_fp, n); /* xreal_audiod closed us: this stream is over */
  else
    keep_stream(caller_fp, n); /* a timeout: silence now, reconnect next block */
  return v;
}

#include "dp_audio.h"
#include "xreal_spatial.h"

/* Firmware 0af86b99: the only snd_pcm_readi caller is UAC capture.
 * The local player's WAV path above never passes through this hook. */
static int host_format_ok(void) {
  char buf[512];
  int f = open("/proc/asound/card0/pcm0c/sub0/hw_params", O_RDONLY | O_CLOEXEC);
  if (f < 0) return 0;
  ssize_t n = read(f, buf, sizeof(buf)-1);
  close(f);
  if (n <= 0) return 0;
  buf[n] = 0;
  return strstr(buf, "access: RW_INTERLEAVED\n") && strstr(buf, "format: S32_LE\n") &&
         strstr(buf, "channels: 2\n") && strstr(buf, "rate: 48000 ");
}

static int dp_spatial_requested(void) {
  if (access(DP_AUDIO_FLAG, F_OK)) return 0;
  char buf[8];
  int f = open("/tmp/dp.mode", O_RDONLY | O_CLOEXEC);
  if (f < 0) return 0;
  ssize_t n = read(f, buf, sizeof(buf));
  close(f);
  return n >= 2 && buf[0] == 'o' && buf[1] == 'n' && (n == 2 || buf[2] == '\n');
}

#include "xreal_hf.h"
#include "xreal_peak.h"
static int level_requested(const char *path) {
  char c = '0';
  int f = open(path, O_RDONLY | O_CLOEXEC);
  if (f < 0) return 0;
  ssize_t n = read(f, &c, 1);
  close(f);
  return n == 1 && c >= '0' && c <= '3' ? c - '0' : 0;
}

#include "screen_yaw.h"
#include <sched.h>

struct dp_audio {
  struct xreal_spatial spatial;
  struct screen_yaw yaw;
  struct xreal_hf hf;
  struct xreal_peak peak;
  int enabled, mix, poll_in, rt, hf_level, peak_level, format_ok;
};

static void dp_process(struct dp_audio *a, int32_t *pcm, long frames) {
  enum { FADE = 960, BLOCK = 128 };
  while (frames > 0 && (a->enabled || a->mix)) {
    int n = frames > BLOCK ? BLOCK : (int)frames;
    int32_t wet[2*BLOCK];
    memcpy(wet, pcm, n*8);
    int yaw = screen_yaw_step(&a->yaw, n);
    spatial_render(&a->spatial, wet, n, 2, yaw, !a->yaw.tracked);
    for (int i = 0; i < n; i++) {
      if (a->enabled && a->mix < FADE) a->mix++;
      if (!a->enabled && a->mix) a->mix--;
      for (int j = 2*i; j < 2*i+2; j++) {
        pcm[j] = a->mix == FADE ? wet[j] :
          ((int64_t)wet[j]*a->mix + (int64_t)pcm[j]*(FADE-a->mix))/FADE;
      }
    }
    pcm += 2*n;
    frames -= n;
    if (!a->mix) memset(&a->spatial, 0, sizeof(a->spatial));
  }
}

long snd_pcm_readi(void *pcm, void *buf, unsigned long frames) {
  static __thread long (*real_read)(void *, void *, unsigned long);
  static __thread struct dp_audio a;
  if (!real_read) real_read = dlsym(RTLD_NEXT, "snd_pcm_readi");
  if (!real_read) return -ENOSYS;
  long n = real_read(pcm, buf, frames);
  if (__builtin_return_address(0) != (void *)0x40f30c) return n;
  if (n <= 0) {
    if (n == -EPIPE || n == -ESTRPIPE) memset(&a, 0, sizeof(a)); /* rt is set again, harmless */
    return n;
  }
  int saved = errno;
  if (a.poll_in <= 0) {
    a.format_ok = host_format_ok();
    a.enabled = a.format_ok && dp_spatial_requested();
    a.hf_level = a.format_ok ? level_requested(HF_FLAG) : 0;
    a.peak_level = a.format_ok ? level_requested(PEAK_FLAG) : 0;
    a.poll_in = 12000;
  }
  a.poll_in -= n;
  if ((a.enabled || a.hf_level || a.peak_level) && !a.rt) {
    /* The capture buffer holds 10.7 ms. At normal priority video work kept us off the CPU
     * longer than that and sound was lost (7 times in 7 s, 2026-12-24). Below the display
     * and interrupt threads (50+), above the rest. */
    struct sched_param sp = {.sched_priority = 30};
    sched_setscheduler(0, SCHED_FIFO, &sp);
    a.rt = 1;
  }
  dp_process(&a, buf, n);
  if (a.format_ok) {
    hf_process(&a.hf, buf, n, a.hf_level);
    peak_process(&a.peak, buf, n, a.peak_level);
  }
  errno = saved;
  return n;
}
