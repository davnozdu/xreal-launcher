/* Native ARM64: cc -O2 tests/depth_layout.c -o /tmp/test-layout -lpthread -ldl -lm
 * (zig cc -O2 defines NDEBUG: add -UNDEBUG there, or the asserts compile away) */
#include "../dp/depth3d.c"
#include <assert.h>
#include <math.h>

static int ok(struct npu_buf *b) { (void)b; return 0; }
static int fwd(void *m, void *r, struct npu_buf *i, struct npu_buf *o, int a, int b) { return 0; }

static struct depth3d ctx;
static uint8_t y[1080][1920], u[540][960], v[540][960];
static uint8_t input[480*272*3/2];
static int8_t out8[480*272];
static float out32[480*272];
static float tiles[35*61];

static void run(int level)
{
    /* the NPU stub returns whatever out8/out32 hold: change the picture so the
     * repeated-frame reuse does not keep the previous output */
    static uint8_t tick;
    y[1079][1919] = (uint8_t)(16 + 64 * (++tick % 3));
    assert(!depth3d_prepare(&ctx, *y, *u, *v, 1920, 960, 960, 1920, 1080));
    assert(!depth3d_infer(&ctx, level, 0, tiles, 35, 61));
}
static void setup(int model)
{
    memset(&ctx, 0, sizeof ctx);
    ctx.model = model;
    ctx.in_ptr = input;
    ctx.out_ptr = model ? (uint8_t *)out32 : (uint8_t *)out8;
    ctx.api.flush = ctx.api.invalidate = ok;
    ctx.api.forward = fwd;
    memset(u, 128, sizeof u); memset(v, 128, sizeof v);
}
/* output pixel (x, y) of the 480x272 map */
static void out_rect(int x0, int y0, int x1, int y1, int val)
{
    for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) out8[yy*480 + xx] = (int8_t)val;
}
static float tile(int r, int c) { return tiles[r*61 + c]; }

int main(void)
{
    setup(0);
    /* 1. Letterbox 2.39:1: bars of 136 source rows = 34 input rows each */
    memset(y, 100, sizeof y);
    memset(y, 16, 136*1920);
    memset(y[1080-136], 16, 136*1920);
    out_rect(0, 0, 480, 272, -128);        /* bars and background: far */
    out_rect(0, 34, 480, 238, 0);          /* picture: middle depth */
    out_rect(0, 34, 480, 40, 100);         /* picture top edge: near */
    run(2);
    int bt, bb, sub;
    depth3d_layout(&ctx, &bt, &bb, &sub);
    printf("bars %d/%d subtitles %d\n", bt, bb, sub);
    assert(bt == 34 && bb == 34 && sub == 0);
    /* rows whose centre is in the top bar copy the first picture row, per column */
    for (int c = 0; c < 61; c++) for (int r = 0; r < 4; r++) assert(tile(r, c) == tile(4, c));
    for (int c = 0; c < 61; c++) for (int r = 31; r < 35; r++) assert(tile(r, c) == tile(30, c));
    assert(tile(0, 30) > 0.f);              /* not the far junk of the bar */

    /* 2. A dark scene is not a letterbox */
    memset(y, 20, sizeof y);
    run(2);
    depth3d_layout(&ctx, &bt, &bb, &sub);
    assert(bt == 0 && bb == 0);

    /* 3. Subtitles in the picture take the near depth around them */
    memset(y, 100, sizeof y);
    out_rect(0, 0, 480, 272, 0);
    for (int yy = 920; yy < 960; yy++)                 /* text rows 230..239 of the input */
        for (int xx = 600; xx < 1320; xx++)
            y[yy][xx] = ((xx / 16) % 2) ? 235 : 16;    /* letters with dark gaps */
    out_rect(140, 224, 340, 246, -128);                /* the model puts the text far back */
    out_rect(140, 200, 340, 216, 60);                  /* the picture just above is nearer */
    run(3);
    depth3d_layout(&ctx, &bt, &bb, &sub);
    printf("subtitle band %d rows\n", sub);
    assert(sub >= 8 && sub <= 14);
    float above = tile(27, 30);     /* nearest of the two rows above the band */
    for (int r = 29; r <= 31; r++) for (int c = 20; c <= 40; c++) assert(tile(r, c) >= above - 1e-4f);
    /* no text: nothing pinned */
    memset(y, 100, sizeof y);
    run(3);
    depth3d_layout(&ctx, &bt, &bb, &sub);
    assert(sub == 0);
    assert(tile(29, 30) < above);                       /* the far guess is back */

    /* 4. A thin near object between two cell centres still raises its cell */
    out_rect(0, 0, 480, 272, 0);
    run(4);
    float flat = tile(17, 30);
    out_rect(243, 0, 245, 272, 127);   /* cell 30 spans x 236.1..244.0, centre sample at 239.5 */
    run(4);
    assert(sample_dmap(ctx.dmap, 239.5f, 135.f) == 128.f);   /* one centre sample misses it */
    printf("thin object: %.2f -> %.2f px\n", flat, tile(17, 30));
    assert(tile(17, 30) > flat + 1.f);

    /* 5. Old fp32 model: a small near object does not push the scene back; a cut snaps */
    setup(1);
    memset(y, 100, sizeof y);
    for (int i = 0; i < 480*272; i++) out32[i] = (i % 480) / 479.f;          /* 0..1 */
    run(2);
    float t0 = tile(17, 30);
    for (int yy = 0; yy < 27; yy++) for (int xx = 0; xx < 48; xx++) out32[yy*480 + xx] = 3.f; /* 1 %, near */
    run(2);
    float t1 = tile(17, 30);
    printf("old model: %.2f -> %.2f px (a per-frame min..max would give %.2f)\n", t0, t1,
           ((0.5f*255.f/3.f) - 38.f > 0 ? ((0.5f*255.f/3.f) - 38.f) * 12.f / 217.f : 0.f));
    assert(fabsf(t1 - t0) < 0.6f);
    for (int i = 0; i < 480*272; i++) out32[i] = 10.f + 10.f * (i % 480) / 479.f;
    run(2);
    printf("range after cut %.2f..%.2f\n", ctx.range_lo, ctx.range_hi);
    assert(ctx.range_lo >= 10.f && ctx.range_lo < 10.3f && ctx.range_hi > 19.7f && ctx.range_hi <= 20.1f);
    puts("layout PASS");
}
