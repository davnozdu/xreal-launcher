/* XREAL One Pro audio_service 0af86b9930f9080a9f0701d09ef2b81b.
 * Its WAV reader uses std::ifstream. The filebuf is at stream + 16.
 * Keep real reads for the parser and replace only PCM from our own memfd. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
static _Atomic(void *) stream;
static __thread int fd = -1;
void *_ZNSt13basic_filebufIcSt11char_traitsIcEE4openEPKcSt13_Ios_Openmode(
    void *o, const char *path, int mode) {
  void *(*fn)(void *, const char *, int) = dlsym(
      RTLD_NEXT,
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
void *_ZNSi4readEPcl(void *o, char *buf, long n) {
  void *(*fn)(void *, char *, long) = dlsym(RTLD_NEXT, "_ZNSi4readEPcl");
  void *v = fn(o, buf, n);
  if (o != stream || __builtin_return_address(0) != (void *)0x428dd0 ||
      n != 23040)
    return v;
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
      return v;
    }
  }
  if (send(fd, &n, 4, MSG_NOSIGNAL) != 4 ||
      recv(fd, buf, n, MSG_WAITALL) != n) {
    memset(buf, 0, n);
    close(fd);
    fd = -1;
  }
  return v;
}
