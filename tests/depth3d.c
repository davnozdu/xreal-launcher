/* Native ARM64: cc -O2 tests/depth3d.c -o /tmp/test-depth -lpthread -ldl */
#include "../dp/depth3d.c"
#include "../dp/depth_snapshot.h"
#include <assert.h>

static int ok(struct npu_buf *b) { (void)b; return 0; }
static int forwards;
static int forward_stub(void *m, void *r, struct npu_buf *i, struct npu_buf *o, int a, int b)
{ forwards++; return 0; }
static int fail_stub(void *m, void *r, struct npu_buf *i, struct npu_buf *o, int a, int b)
{ return -1; }

int main(void)
{
    static struct depth3d ctx;
    static uint8_t y[1080][1936], u[540][976], v[540][976];
    static uint8_t input[480*272*3/2], output[480*272];
    static float tiles[DEPTH_TILE_N];
    for (int i=0; i<540; i++) {
        memset(u[i]+480, 179, 480);
        memset(v[i], 81, 480);
    }
    memset(y, 100, sizeof y);
    memset(output, 127, sizeof output);
    ctx.in_ptr=input; ctx.out_ptr=output;
    ctx.api.flush=ctx.api.invalidate=ok;
    ctx.api.forward=forward_stub;
    for (int level=1; level<=4; level++) {
        assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
        assert(!depth3d_infer(&ctx,level,0,tiles,35,61));
        assert(tiles[0]==((float[]){0,6,12,20,30})[level]);
        depth_publish(tiles);
        if (level==2) assert(depth_pair[0]==6);
        assert(depth_latch() && depth_pair_valid && !depth_latch());
        assert(depth_pair[DEPTH_TILE_N-1]==tiles[0]);
    }
    /* The same picture four times: one NPU pass, three reuses. */
    assert(forwards==1);
    /* Invert on a repeated frame: no new pass, the map is re-normalized. */
    assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
    assert(!depth3d_infer(&ctx,4,1,tiles,35,61) && depth3d_reused(&ctx) && forwards==1);
    assert(tiles[0]==0.0f);   /* raw 127 -> 255 near; inverted -> far */
    /* A changed picture runs the NPU again. */
    y[500][700]=200;
    assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
    assert(!depth3d_infer(&ctx,4,0,tiles,35,61) && !depth3d_reused(&ctx) && forwards==2);
    /* A failed pass is never reused. */
    ctx.api.forward=fail_stub;
    y[500][700]=250;
    assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
    assert(depth3d_infer(&ctx,4,0,tiles,35,61)==-2);
    ctx.api.forward=forward_stub;
    assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
    assert(!depth3d_infer(&ctx,4,0,tiles,35,61) && !depth3d_reused(&ctx) && forwards==3);
    y[500][700]=100;
    assert(!depth3d_prepare(&ctx,*y,*u,*v,1936,976,976,1920,1080));
    for (int i=0; i<480*272; i++) assert(input[i]==100);
    for (int i=0; i<240*136; i++) {
        assert(input[480*272+i]==(i%240<120 ? 0 : 179));
        assert(input[480*272+240*136+i]==(i%240<120 ? 81 : 0));
    }
    depth_publish(NULL);
    assert(depth_latch() && !depth_pair_valid);
    depth_publish(NULL);
    assert(!depth_latch());
    puts("depth3d PASS");
}
