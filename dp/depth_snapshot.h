#ifndef DEPTH_SNAPSHOT_H
#define DEPTH_SNAPSHOT_H
#include <pthread.h>
#include <string.h>
#define DEPTH_TILE_N (35 * 61)
/* One producer. Only the display thread latches a new map, once per eye pair. */
static pthread_mutex_t depth_lock = PTHREAD_MUTEX_INITIALIZER;
static float depth_pending[DEPTH_TILE_N], depth_pair[DEPTH_TILE_N];
static int depth_pending_valid, depth_changed, depth_pair_valid;

static void depth_publish(const float *tiles)
{
    pthread_mutex_lock(&depth_lock);
    if (tiles) memcpy(depth_pending, tiles, sizeof depth_pending);
    if (tiles || depth_pending_valid) depth_changed = 1;
    depth_pending_valid = tiles != NULL;
    pthread_mutex_unlock(&depth_lock);
}

static int depth_latch(void)
{
    if (pthread_mutex_trylock(&depth_lock)) return 0;
    int changed = depth_changed;
    if (changed) {
        depth_pair_valid = depth_pending_valid;
        if (depth_pair_valid) memcpy(depth_pair, depth_pending, sizeof depth_pair);
        depth_changed = 0;
    }
    pthread_mutex_unlock(&depth_lock);
    return changed;
}
#endif
