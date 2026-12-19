#ifndef DEPTH3D_H
#define DEPTH3D_H
#include <stdint.h>

struct depth3d;
struct depth3d *depth3d_open(int model); /* 0 new int8, 1 old fp32 */
void depth3d_close(struct depth3d *c);
int depth3d_process(struct depth3d *c, int level, int invert,
                    const uint8_t *y, const uint8_t *u, const uint8_t *v,
                    int ys, int us, int vs, int w, int h,
                    uint8_t *out_l, uint8_t *out_r);
int depth3d_prepare(struct depth3d *c, const uint8_t *y, const uint8_t *u, const uint8_t *v,
                    int ys, int us, int vs, int w, int h);
int64_t depth3d_forward_us(const struct depth3d *c);
/* 1 when the last depth3d_infer reused the previous NPU output (unchanged input) */
int depth3d_reused(const struct depth3d *c);
/* picture layout seen by the last depth3d_infer, in 480x272 input rows: black bars
 * at the top and bottom, height of the subtitle band (0 = none) */
void depth3d_layout(const struct depth3d *c, int *bar_top, int *bar_bot, int *sub_rows);
int depth3d_infer(struct depth3d *c, int level, int invert, float *tiles, int rows, int cols);
#endif
