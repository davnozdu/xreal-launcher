#include "../dp/depth_quality.h"
#include <assert.h>
#include <stdio.h>
static void fill(float *s, float value) {
    for (int i=0;i<DQ_SIZE;i++) s[i]=value;
}
static float sample(const float *s, int tile, float x, float y, float sign, float zoom) {
    float m[9]={zoom,0,0,0,zoom,0,0,0,1};
    depth_warp_plane(m,s,tile,sign,48);
    assert(isfinite(m[0]) && isfinite(m[1]) && isfinite(m[2]));
    assert(m[0] >= zoom*0.859f && m[0] <= zoom*1.141f);
    return m[0]*x + m[1]*y + m[2] - x*zoom;
}
int main(void) {
    struct depth_history h={0};
    float s[DQ_SIZE];
    int mid = DQ_W*16+29;
    fill(s,5); depth_stabilize(&h,s,2,0.65f,0.75f);
    assert(s[mid]==5);
    fill(s,5.25f); depth_stabilize(&h,s,2,0.65f,0.75f);
    assert(s[mid] > 5 && s[mid]<5.13f);
    fill(s,12); depth_stabilize(&h,s,2,0.65f,0.75f);
    assert(s[mid]==12);
    assert(sample(s,mid,944,528,-1,1)==-12);
    assert(sample(s,mid,944,528,1,1)==12);
    for (int i=0; i<DQ_SIZE; ++i) s[i]=(i%DQ_W<30)?0:12;
    depth_stabilize(&h,s,2,0.65f,0.75f);
    float seam_x=30.f*1920.f/DQ_W;
    float l=sample(s,mid,seam_x,528,1,1),r=sample(s,mid+1,seam_x,528,1,1);
    printf("12 px step: boundary discontinuity %.3f px\n",fabsf(l-r));
    assert(fabsf(l-r)<3.5f);
    assert(sample(s,mid+4,1072,528,1,0.5f)==0);
    for (int i=0;i<DQ_SIZE;i++) s[i]=(float)(i/DQ_W);
    int bottom=(DQ_H-1)*DQ_W+DQ_W/2;
    float bx=(DQ_W/2+0.5f)*1920.f/DQ_W, by=(DQ_H-0.5f)*1080.f/DQ_H;
    float bottom_shift=sample(s,bottom,bx,by,1,1);
    printf("bottom grid row shift %.2f px\n",bottom_shift);
    assert(bottom_shift>30.f);
    float bm[9]={1,0,0,0,1,0,0,0,1};
    depth_warp_plane(bm,s,bottom,1,0);
    assert(fabsf(bm[1]-(float)DQ_H/1080.f)<0.001f);
    for (int i=0; i<DQ_SIZE; ++i) {
        float x=((i%DQ_W)+0.5f)*1920.f/DQ_W,y=((i/DQ_W)+0.5f)*1080.f/DQ_H;
        float a=sample(s,i,x,y,-1,1),b=sample(s,i,x,y,1,1);
        assert(fabsf(a+b)<0.001f);
    }
    for (int level=1;level<=4;level++) {
        float max=((float[]){0,6,12,20,30})[level];
        assert(fabsf(depth_natural(max*0.32f,level))<1e-5f);
        assert(depth_natural(0,level)<0 && depth_natural(0,level)>=-4);
        assert(depth_natural(max,level)>0 && depth_natural(max,level)<max);
        for (int j=1;j<=100;j++)
            assert(depth_natural(max*j/100,level)>=depth_natural(max*(j-1)/100,level));
    }
    for (int profile=1;profile<=3;profile++) for (int level=1;level<=4;level++) {
        float peak=((float[]){0,6,12,20,30})[level];
        float worst=0;
        h.valid=0;
        for (int frame=0;frame<16;frame++) {
            for (int i=0;i<DQ_SIZE;i++) {
                int x=i%DQ_W,y=i/DQ_W;
                s[i]=depth_profile(x+(frame>=8?y/2:0)<20+frame?0:peak,level,profile);
            }
            depth_stabilize(&h,s,level,.65f,.75f);
            depth_limit(s);
            for (int i=0;i<DQ_SIZE;i++) {
                int col=i%DQ_W, row=i/DQ_W;
                if (col) assert(fabsf(s[i]-s[i-1])<=3.501f);
                if (row) assert(fabsf(s[i]-s[i-DQ_W])<=3.501f);
                if (col<4 || col>55 || row>31) continue;
                float x=col*1920.f/DQ_W, y=(row+0.5f)*1080.f/DQ_H;
                float seam=fabsf(sample(s,i,x,y,1,1)-sample(s,i-1,x,y,1,1));
                if (seam>worst) worst=seam;
            }
        }
        printf("profile=%d level=%d worst horizontal seam %.2f px\n",profile,level,worst);
        assert(worst<4);
    }
    /* comfort limit: STRONG's 20 px nearly untouched, BOOST never past 22 px */
    assert(depth_comfort(12.f)==12.f && depth_comfort(-4.f)==-4.f && depth_comfort(18.f)==18.f);
    assert(depth_comfort(20.f)>19.7f && depth_comfort(20.f)<20.f);
    assert(depth_comfort(30.f)>21.9f && depth_comfort(30.f)<22.f && depth_comfort(-30.f)==-depth_comfort(30.f));
    for (float v=0; v<40; v+=0.25f) assert(depth_comfort(v+0.25f)>=depth_comfort(v));
    printf("comfort: 20 -> %.2f, 30 -> %.2f px\n", depth_comfort(20.f), depth_comfort(30.f));
    /* stability per second: unchanged at 60 maps/s, the same per second at 20 maps/s */
    assert(fabsf(depth_temporal_for_dt(.65f,1.f/60)-.65f)<1e-6f);
    float t20=depth_temporal_for_dt(.65f,1.f/20);
    assert(fabsf(t20-.65f*.65f*.65f)<1e-5f);
    assert(depth_temporal_for_dt(0.f,.05f)==0.f && depth_temporal_for_dt(.65f,0.f)==.65f);
    assert(depth_temporal_for_dt(.9f,5.f)==depth_temporal_for_dt(.9f,.1f));
    puts("quality PASS");
}
