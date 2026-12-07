/* ---- generic call proxies (both directions) for the plugin registry ----
 * Each thunk: mov x16,#id ; b tramp_common.  tramp_common saves x0-x8, q0-q7,
 * calls tramp_pre(regs) (may edit args), calls g_real[id], then tramp_log(regs). */
#define NTHUNK 4096
static void *g_real[NTHUNK];
static char g_label[NTHUNK][40];
static int g_nthunk;
static int g_argdump = -1;
static unsigned g_calls[NTHUNK];
extern char thunk_base[];
__asm__(
    ".text\n.align 4\n.globl tramp_common\n.hidden tramp_common\ntramp_common:\n"
    " sub sp, sp, #0x140\n"
    " stp x0, x1, [sp]\n stp x2, x3, [sp,#16]\n stp x4, x5, [sp,#32]\n stp x6, x7, [sp,#48]\n"
    " stp x8, x16, [sp,#64]\n stp x29, x30, [sp,#80]\n add x29, sp, #80\n"
    " stp q0, q1, [sp,#96]\n stp q2, q3, [sp,#128]\n stp q4, q5, [sp,#160]\n stp q6, q7, [sp,#192]\n"
    " mov x0, sp\n bl tramp_pre\n"
    " ldr x0, [sp,#72]\n bl tramp_target\n mov x17, x0\n"
    " ldp x0, x1, [sp]\n ldp x2, x3, [sp,#16]\n ldp x4, x5, [sp,#32]\n ldp x6, x7, [sp,#48]\n ldr x8, [sp,#64]\n"
    " ldp q0, q1, [sp,#96]\n ldp q2, q3, [sp,#128]\n ldp q4, q5, [sp,#160]\n ldp q6, q7, [sp,#192]\n"
    " blr x17\n"
    " stp x0, x1, [sp,#224]\n stp q0, q1, [sp,#256]\n"
    " mov x0, sp\n bl tramp_log\n"
    " ldp x0, x1, [sp,#224]\n ldp q0, q1, [sp,#256]\n"
    " ldp x29, x30, [sp,#80]\n add sp, sp, #0x140\n ret\n"
    ".align 4\n.globl thunk_base\n.hidden thunk_base\nthunk_base:\n"
    ".set tid, 0\n.rept 4096\n mov x16, #tid\n b tramp_common\n.set tid, tid+1\n.endr\n");
static void *thunk_for(void *real, const char *label) {
    if (!real || g_nthunk >= NTHUNK) return real;
    int id = __atomic_fetch_add(&g_nthunk, 1, __ATOMIC_SEQ_CST);
    if (id >= NTHUNK) return real;
    snprintf(g_label[id], sizeof g_label[id], "%s", label);
    __atomic_store_n(&g_real[id], real, __ATOMIC_SEQ_CST);
    return thunk_base + 8 * id;
}
__attribute__((used)) void *tramp_target(long id) { return g_real[id]; }
static void proxy_table(void *tbl, long size, const char *tag);
static uintptr_t perc_lo, perc_hi;
static int in_perc(uint64_t v) {
    if (!perc_lo) {
        uintptr_t base = 0;
        FILE *mf = fopen("/proc/self/maps", "r");
        if (mf) { char ln[512]; while (fgets(ln, sizeof ln, mf)) { unsigned long a, off; char pm[8];
            if (strstr(ln, "libnr_perception.so") && sscanf(ln, "%lx-%*lx %7s %lx", &a, pm, &off) == 3 && off == 0) { base = a; break; } } fclose(mf); }
        if (base) { perc_lo = base; perc_hi = perc_lo + 0xc04ef8; perc_lo += 0x943b0; }
    }
    return perc_lo && v >= perc_lo && v < perc_hi;
}
static void wrap_desc_callbacks(int id, uint64_t *r) {
    for (int k = 1; k <= 4; k++) {
        uint64_t p = r[k], len = r[k + 1];
        if (len < 8 || len > 0x80 || !readable((void *)p, len)) continue;
        for (uint64_t off = 0; off + 8 <= len; off += 8) {
            uint64_t *slot = (uint64_t *)(p + off);
            if (in_perc(*slot) && readable((void *)*slot, 4)) {
                char lab[40]; snprintf(lab, sizeof lab, "CB%.8s.%lx", g_label[id], (unsigned long)off);
                void *t = thunk_for((void *)*slot, lab);
                logf_("WRAP %s cb perception+0x%lx (desc a%d len %lu)\n", lab, (unsigned long)(*slot - perc_lo + 0x943b0), k, (unsigned long)len);
                *slot = (uint64_t)t;
            }
        }
    }
}
static void dump_ptr_args(int id, uint64_t *r, const char *when) {
    if (g_label[id][0] == 'C' || g_label[id][0] == 'P' || g_label[id][0] == 'H' || g_calls[id] >= 2) return;
    for (int k = 0; k < 5; k++) {
        uint64_t v = r[k];
        if (v < 0x100000 || (char *)v >= thunk_base && (char *)v < thunk_base + 8 * NTHUNK) continue;
        if (!readable((void *)v, 64)) continue;
        char t[64]; snprintf(t, sizeof t, "%s %s a%d", when, g_label[id], k);
        hexdump(t, (void *)v, 64);
    }
}
static void dump_blobs(int id, uint64_t *r) {
    if (g_label[id][0] == 'C' || g_label[id][0] == 'P' || g_label[id][0] == 'H' || g_calls[id] >= 3) return;
    for (int k = 1; k < 5; k++) for (int j = 1; j < 5; j++) {
        if (j == k || r[k] < 0x100000 || r[j] < 0x100000) continue;
        if (!readable((void *)r[k], 8) || !readable((void *)r[j], 4)) continue;
        uint64_t ptr = *(uint64_t *)r[k]; uint32_t len = *(uint32_t *)r[j];
        if (ptr < 0x100000 || len == 0 || len > (1u << 20) || !readable((void *)ptr, len)) continue;
        char fn[160]; snprintf(fn, sizeof fn, DIR "blob_%s_%u_a%d_a%d.bin", g_label[id], g_calls[id], k, j);
        int fd = open(fn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { (void)!write(fd, (void *)ptr, len); close(fd); }
        logf_("BLOB %s a%d->ptr %lx a%d->len %u\n", g_label[id], k, (unsigned long)ptr, j, len);
    }
}
__attribute__((used)) void tramp_pre(uint64_t *r) {
    int id = (int)r[9];
    if (g_argdump < 0) g_argdump = access(DIR "argdump.on", F_OK) == 0;
    if (g_argdump) dump_ptr_args(id, r, "PRE");
    if (g_label[id][0] != 'C' && g_label[id][0] != 'P' && g_label[id][0] != 'F' && strncmp(g_label[id], "c6414659", 8)) wrap_desc_callbacks(id, r);
    if ((!strncmp(g_label[id], "CB", 2) || g_label[id][0] == 'H') && g_calls[id] < 2) {
        for (int k = 0; k < 3; k++) if (readable((void *)r[k], 96)) { char t[64]; snprintf(t, sizeof t, "%s a%d", g_label[id], k); hexdump(t, (void *)r[k], 96); }
    }
    /* host "register provider" call: (obj, guid*, table*, size) -> proxy the plugin's table */
    if (!strncmp(g_label[id], "214cdf45.0", 10) && readable((void *)r[1], 16) && (long)r[3] > 0 && (long)r[3] <= 0x400) {
        char gs[40]; guidstr((void *)r[1], gs); gs[8] = 0;
        char tag[24]; snprintf(tag, sizeof tag, "P%s", gs);
        logf_("REGISTER provider guid %.32s size %ld obj %lx\n", gs, (long)r[3], (long)r[0]);
        proxy_table((void *)r[2], (long)r[3], tag);
    }
}
__attribute__((used)) void tramp_log(uint64_t *r) {
    int id = (int)r[9];
    if (g_argdump > 0) { dump_ptr_args(id, r, "POST"); dump_blobs(id, r); }
    unsigned n = ++g_calls[id];
    if (n > 4 && (n & (n - 1))) return;
    char ex[512]; int el = 0; ex[0] = 0;
    for (int k = 0; k < 6; k++) {
        uint64_t v = r[k];
        if (k < 5 && r[k + 1] > 0 && r[k + 1] < 200 && readable((void *)v, r[k + 1])) {
            const char *sp = (const char *)v; int ok = 1;
            for (uint64_t j = 0; j < r[k + 1]; j++) if (sp[j] < 32 || sp[j] > 126) { ok = 0; break; }
            if (ok && el < 400) el += snprintf(ex + el, sizeof ex - el, " a%d=\"%.*s\"", k, (int)r[k + 1], sp);
        }
        Dl_info di;
        if (v > 0x10000 && readable((void *)v, 4) && dladdr((void *)v, &di) && di.dli_fname && di.dli_saddr == NULL) {
            /* pointer into a library image: show module+off (callbacks, vtables) */
            const char *lb = strrchr(di.dli_fname, '/'); lb = lb ? lb + 1 : di.dli_fname;
            if (el < 400) el += snprintf(ex + el, sizeof ex - el, " a%d@%s+0x%lx", k, lb, (unsigned long)(v - (uintptr_t)di.dli_fbase));
        }
    }
    float *q = (float *)&r[12];   /* q0 at +96 */
    double *qd = (double *)&r[12];
    logf_("C %s #%u (%lx, %lx, %lx, %lx, %lx) -> x0 %lx d0 %g s0 %g [%g %g]%s\n", g_label[id], n,
          (long)r[0], (long)r[1], (long)r[2], (long)r[3], (long)r[4], (long)r[28], *(double *)&r[32], *(float *)&r[32],
          q[0], q[1], ex);
}
static void *proxied_src[512]; static void *proxied_dst[512]; static int nproxied;
static void proxy_table(void *tbl, long size, const char *tag) {
    int n = (int)(size / 8);
    for (int i = 0; i < n; i++) {
        void **e = (void **)tbl + i;
        if (!readable(e, 8) || !*e || !readable(*e, 4)) continue;
        if ((char *)*e >= thunk_base && (char *)*e < thunk_base + 8 * NTHUNK) continue;
        char lab[40]; snprintf(lab, sizeof lab, "%s.%d", tag, i);
        *e = thunk_for(*e, lab);
    }
}
/* plugin->host: return a proxy copy of the host table (cached per real table) */
static void *proxy_host_table(void *tbl, long size, const char *guid8) {
    for (int i = 0; i < nproxied; i++) if (proxied_src[i] == tbl) return proxied_dst[i];
    if (nproxied >= 512 || size <= 0 || size > 0x1000) return tbl;
    void **copy = malloc(size);
    memcpy(copy, tbl, size);
    proxy_table(copy, size, guid8);
    proxied_src[nproxied] = tbl; proxied_dst[nproxied++] = copy;
    return copy;
}
/* heap scan: wrap every pointer into perception .text found in rw anonymous memory */
#include <pthread.h>
static void *heapscan_thread(void *arg) {
    (void)arg;
    sleep(20);
    in_perc(0);
    if (!perc_lo) { logf_("heapscan: perception not found\n"); return NULL; }
    FILE *m = fopen("/proc/self/maps", "r");
    if (!m) return NULL;
    char line[512]; int wrapped = 0, found = 0;
    while (fgets(line, sizeof line, m)) {
        unsigned long lo, hi; char perm[8]; char path[256] = "";
        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &lo, &hi, perm, path) < 3) continue;
        if (perm[0] != 'r' || perm[1] != 'w') continue;
        if (path[0] && strcmp(path, "[heap]")) continue;       /* anon + heap only (not stacks? [stack] skipped) */
        if (hi - lo > 64ul << 20) continue;
        for (uint64_t *p = (uint64_t *)lo; p < (uint64_t *)hi; p++) {
            uint64_t v = *p;
            if (!in_perc(v) || (v & 3)) continue;
            uint32_t prev = *(uint32_t *)(v - 4);
            if ((prev & 0xfc000000u) == 0x94000000u || (prev & 0xfffffc1fu) == 0xd63f0000u) continue; /* return address */
            found++;
            if (wrapped >= 2500 || g_nthunk >= NTHUNK - 10) continue;
            char lab[40]; snprintf(lab, sizeof lab, "H%lx", (unsigned long)(v - perc_lo + 0x943b0));
            void *t = thunk_for((void *)v, lab);
            if (t != (void *)v) { __atomic_store_n(p, (uint64_t)t, __ATOMIC_RELEASE); wrapped++; }
        }
    }
    fclose(m);
    logf_("heapscan: found %d perception code pointers, wrapped %d\n", found, wrapped);
    return NULL;
}
__attribute__((constructor)) static void heapscan_start(void) {
    if (access(DIR "heapscan.on", F_OK) == 0) { pthread_t t; pthread_create(&t, NULL, heapscan_thread, NULL); pthread_detach(t); }
}
/* posefind: ask Pilot's own registry which function serves GetDevicePose(type) */
__asm__(".text\n.align 4\n.globl call_sret4\n.hidden call_sret4\ncall_sret4:\n"
         /* x0=fn x1=a0 x2=a1 x3=a2 x4=a3 x5=out */
         " stp x29, x30, [sp,#-16]!\n mov x29, sp\n mov x16, x0\n mov x8, x5\n"
         " mov x0, x1\n mov x1, x2\n mov x2, x3\n mov x3, x4\n blr x16\n ldp x29, x30, [sp], #16\n ret\n");
extern void call_sret4(void *fn, long a0, long a1, long a2, long a3, void *out);
static void *posefind_thread(void *arg) {
    (void)arg;
    sleep(25);
    void *(*singA)(void) = (void *)0x4584f8;
    void *(*singB)(void) = (void *)0x463fb8;
    uint8_t guid[16]; memcpy(guid, (void *)0xcef5f0, 16);
    char gs[40]; guidstr(guid, gs);
    void *A = singA(), *B = singB();
    logf_("posefind: A=%p B=%p guid %s\n", A, B, gs);
    for (int type = 0; type < 8; type++) {
        long id = *(long *)((char *)B + type * 8 + 0x108);
        uint64_t lo, hi; memcpy(&lo, guid, 8); memcpy(&hi, guid + 8, 8);
        void *out[2] = {0, 0};
        call_sret4((void *)0x503710, (long)A, id, (long)lo, (long)hi, out);
        logf_("posefind: type %d id %lx -> provider %p ctrl %p\n", type, id, out[0], out[1]);
        if (out[0] && readable(out[0], 64)) dump_table("  prov", out[0], 8);
    }
    return NULL;
}
__attribute__((constructor)) static void posefind_start(void) {
    if (access(DIR "posefind.on", F_OK) == 0) { pthread_t t; pthread_create(&t, NULL, posefind_thread, NULL); pthread_detach(t); }
}
