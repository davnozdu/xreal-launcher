/* Raw IMU packets for a second reader: /dev/shm/xreal_imu. libimu serves one process only,
 * so phost, which owns it, copies each packet here for sixd (head position). */
#pragma once
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#define IMU_RING_N 1024                 /* ~1.2 s */
struct imu_ring { volatile uint64_t head; uint64_t pad[15]; uint8_t pkt[IMU_RING_N][128]; };
static struct imu_ring *imu_ring_map(int create) {
    int fd = open("/dev/shm/xreal_imu", create ? O_RDWR | O_CREAT : O_RDONLY, 0666);
    if (fd < 0) return 0;
    if (create && ftruncate(fd, sizeof(struct imu_ring))) { close(fd); return 0; }
    void *m = mmap(0, sizeof(struct imu_ring), create ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    return m == MAP_FAILED ? 0 : m;
}
static inline void imu_ring_put(struct imu_ring *r, const uint8_t *p) {
    uint64_t h = r->head;
    memcpy(r->pkt[h % IMU_RING_N], p, 128);
    __sync_synchronize();
    r->head = h + 1;
}
/* 1 = copied packet number n; 0 = not there yet; -1 = already overwritten */
static inline int imu_ring_get(const struct imu_ring *r, uint64_t n, uint8_t *out) {
    uint64_t h = r->head; __sync_synchronize();
    if (n >= h) return 0;
    if (h - n > IMU_RING_N - 32) return -1;
    memcpy(out, r->pkt[n % IMU_RING_N], 128);
    __sync_synchronize();
    return r->head - n > IMU_RING_N - 1 ? -1 : 1;
}
