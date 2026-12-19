#ifndef XREAL_DEPTH_CONTROLS_H
#define XREAL_DEPTH_CONTROLS_H
enum { DC_FILTER, DC_GAIN, DC_PLANE, DC_TIME, DC_EDGE, DC_BORDER, DC_INVERT, DC_RATE, DC_COUNT };
struct depth_control { const char *key, *label, *unit; int lo, hi, step, def; };
static const struct depth_control depth_ctl[DC_COUNT] = {
    {"depth3d_filter", "Profile", "", 1,3,1,3},
    {"depth3d_gain", "Strength", "%", 25,125,5,100},
    {"depth3d_plane", "Screen plane", " px", -8,8,1,0},
    {"depth3d_time", "Stability", "%", 0,90,5,65},
    {"depth3d_edge", "Edge smoothing", "%", 0,100,5,75},
    {"depth3d_border", "Border fade", " px", 0,128,8,48},
    {"depth3d_invert", "Invert depth", "", 0,1,1,0},
    {"depth3d_rate", "Depth rate cap", " Hz", 20,60,5,60},
};
static inline int depth_bound(int i, int v) {
    return v < depth_ctl[i].lo ? depth_ctl[i].lo : v > depth_ctl[i].hi ? depth_ctl[i].hi : v;
}
#endif
