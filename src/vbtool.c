/* vbtool - release the MPP VB pools Pilot owns, so the H.264 decoder has room for 1080p.
 *
 *   vbtool down <id>...  destroy the listed idle pools from /tmp/vb_config_file and save
 *                 the released records to /tmp/vb_released
 *   vbtool up     recreate the released pools in the same order and sizes; exit 0
 *                 only when every pool got its original id back
 *
 * Measured on One Pro: MMZ has ~40 MB free with Pilot running and a 1080p decoder
 * session needs ~57 MB plus the display buffers. Pool 6 (5 x 5.1 MB) is safe to
 * release (+25 MB) and leaves room for the player's own display pool. Do not lend
 * the DP-input pool 4 to the player: its blocks get overwritten (white stripes). Pool 2 is NOT released: media_service keeps
 * using its blocks and floods the kernel log (~24% CPU). The small 4 KB pools
 * carry audio. Ids are the record ids written by mpp_vb_config on this firmware.
 *
 * No libc headers: the build links GLIBC_2.17 stubs and declares what it uses.
 * Pool record written by mpp_vb_config: 6 x int64 [pool_id, block_size, block_count, 0, 0, 0]. */
typedef unsigned long size_t;
typedef long ssize_t;
int printf(const char *, ...);
int strcmp(const char *, const char *);
long strtol(const char *, char **, int);
int open(const char *, int, ...);
ssize_t read(int, void *, size_t);
ssize_t write(int, const void *, size_t);
int close(int);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
char *dlerror(void);

enum { RTLD_NOW = 2, RTLD_GLOBAL = 0x100, O_RDONLY = 0, O_WRONLY = 01, O_CREAT = 0100, O_TRUNC = 01000 };
enum { MAX_POOLS = 16 };
#define CONFIG "/tmp/vb_config_file"
#define RELEASED "/tmp/vb_released"

struct record {
    long long id, block_size, block_count, reserved[3];
};
struct pool_config {
    unsigned long long block_size;
    unsigned block_count, remap_mode;
    char memory_zone[24];
};
_Static_assert(sizeof(struct record) == 48, "vb_config_file record");
_Static_assert(sizeof(struct pool_config) == 40, "VB pool ABI");

static int load(const char *path, struct record *records) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, records, sizeof(struct record) * MAX_POOLS);
    close(fd);
    return n < 0 ? -1 : (int)(n / (ssize_t)sizeof(struct record));
}

int main(int argc, char **argv) {
    int down = argc >= 3 && !strcmp(argv[1], "down");
    if (!down && !(argc == 2 && !strcmp(argv[1], "up"))) {
        printf("usage: vbtool down <pool id>... | vbtool up\n");
        return 2;
    }
    void *library = dlopen("/lib/libdisplayservice.so", RTLD_NOW | RTLD_GLOBAL);
    if (!library) {
        printf("vbtool: %s\n", dlerror());
        return 1;
    }
    int (*init)(void) = (int (*)(void))dlsym(library, "AR_MPI_SYS_Init");
    int (*destroy)(unsigned) = (int (*)(unsigned))dlsym(library, "AR_MPI_VB_DestroyPool");
    int (*create)(struct pool_config *) = (int (*)(struct pool_config *))dlsym(library, "AR_MPI_VB_CreatePool");
    if (!init || !destroy || !create || init() != 0) {
        printf("vbtool: MPI unavailable\n");
        return 1;
    }

    struct record pools[MAX_POOLS], released[MAX_POOLS];
    if (down) {
        int count = load(CONFIG, pools), kept = 0;
        if (count <= 0) {
            printf("vbtool: cannot read " CONFIG "\n");
            return 1;
        }
        for (int i = 0; i < count; i++) {
            int listed = 0;
            for (int a = 2; a < argc; a++)
                if (pools[i].id == strtol(argv[a], 0, 10)) listed = 1;
            if (!listed || pools[i].block_count <= 0) continue;
            int busy = destroy((unsigned)pools[i].id) != 0;
            printf("vbtool: pool %lld (%lld x %lld) %s\n", pools[i].id, pools[i].block_count,
                   pools[i].block_size, busy ? "busy, kept" : "released");
            if (!busy) released[kept++] = pools[i];
        }
        int fd = open(RELEASED, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return 1;
        ssize_t bytes = (ssize_t)(sizeof(struct record) * (size_t)kept);
        int ok = write(fd, released, (size_t)bytes) == bytes;
        close(fd);
        return ok ? 0 : 1;
    }

    int count = load(RELEASED, pools), ok = 1;
    if (count < 0) {
        printf("vbtool: nothing to restore\n");
        return 0;
    }
    for (int i = 0; i < count; i++) {
        struct pool_config config = {(unsigned long long)pools[i].block_size, (unsigned)pools[i].block_count, 0, {0}};
        int id = create(&config);
        printf("vbtool: pool %lld recreated as %d\n", pools[i].id, id);
        if (id != pools[i].id) ok = 0;
    }
    return ok ? 0 : 3;
}
