// test_k_selector.cpp — KSelector v2 纯核测试
#include <cstdio>
#include <cmath>
#include "mgpu/runtime/k_selector.h"
using namespace mgpu::fg;
static int g_fail=0,g_pass=0;
#define CHECK(c) do{ if(c){++g_pass;} else {++g_fail; std::printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#c);} }while(0)

static KSelector::Sample mk(double now,double frameMs,double out,double in,double target,int cur,int maxc,double execMs=0.0){
    KSelector::Sample s{};
    s.nowMs=now; s.frameMs=frameMs; s.presentedFps=out; s.inputFps=in; s.execMs=execMs;
    s.targetFps=target; s.refreshFps=120.0; s.maxCount=maxc; s.currentCount=cur; s.minCount=1; s.foreground=true; return s;
}
int main(){
    // A: 欠供 -> 升档(2->3)。in=40 可到 target((k+1)*in=120>=116)
    { KSelector ks; int c=1; double t=0;
      for(int i=0;i<40 && c==1;i++){ t+=50; c=ks.Update(mk(t,25.0,80.0,40.0,116.0,c,5)); }
      CHECK(c==2);
      CHECK(ks.LastReason()==KSelector::Reason::Up);
    }
    // B: 贴顶+限帧器在压 -> 降探针通过并保留 (k4 -> k3)。自然 in=40 足够撑 k3
    { KSelector ks; int c=3; double t=0; KSelector::Reason upr=KSelector::Reason::None;
      for(int i=0;i<40 && c==3;i++){ t+=50; c=ks.Update(mk(t,33.3,120.0,40.0,116.0,c,5)); upr=ks.LastReason(); }
      CHECK(c==2); CHECK(upr==KSelector::Reason::Probe);
      // 校验窗(1.2s≈24 tick)：降后仍贴顶(120) -> 保留 c=2（用 26 tick 不越过下一次 down 的 800ms hold）
      for(int i=0;i<26;i++){ t+=50; c=ks.Update(mk(t,25.0,120.0,40.0,116.0,c,5)); }
      CHECK(c==2);
    }
    // C: 降探针后掉太多 -> 撤销回 k4，并阻塞下一次降档
    { KSelector ks; int c=3; double t=0;
      for(int i=0;i<40 && c==3;i++){ t+=50; c=ks.Update(mk(t,33.3,120.0,30.0,116.0,c,5)); }
      CHECK(c==2);
      KSelector::Reason lastr=KSelector::Reason::None;
      for(int i=0;i<40;i++){ t+=50; c=ks.Update(mk(t,33.3,93.0,28.0,116.0,c,5)); lastr=ks.LastReason(); if(lastr==KSelector::Reason::Undo) break; }
      CHECK(c==3); CHECK(lastr==KSelector::Reason::Undo);
      // 刚撤销后不应立刻再降（backoff 6s）
      int c2=c; for(int i=0;i<20;i++){ t+=50; c=ks.Update(mk(t,33.3,120.0,30.0,116.0,c,5)); }
      CHECK(c==c2);
    }
    // D: 死区(0.90C..0.97C之间) -> 不动（out_eff = 4*27 = 108 ∈ [104.4,112.5)）
    { KSelector ks; int c=3; double t=0;
      for(int i=0;i<60;i++){ t+=50; c=ks.Update(mk(t,37.0,108.0,27.0,116.0,c,5)); }
      CHECK(c==3);
    }
    // E: hitch 忽略（大帧不改档）
    { KSelector ks; int c=3; double t=0;
      for(int i=0;i<30;i++){ t+=50; c=ks.Update(mk(t,33.3,120.0,30.0,116.0,c,5)); }
      int c0=c;
      for(int i=0;i<2;i++){ t+=50; c=ks.Update(mk(t,200.0,60.0,30.0,116.0,c0,5)); }
      CHECK(c==c0);
    }
    // F: 冻结(foreground=false) -> 不动
    { KSelector ks; int c=3; double t=0;
      for(int i=0;i<40;i++){ t+=50; KSelector::Sample s=mk(t,33.3,80.0,40.0,116.0,c,5); s.foreground=false; c=ks.Update(s); }
      CHECK(c==3);
    }
    // G: 消费卡受限(k_sustain) -> 欠供也不升（c=2 k=3, in=30 -> out_eff=90 欠供；exec=40 受限）
    { KSelector ks; int c=2; double t=0;
      for(int i=0;i<40;i++){ t+=50; c=ks.Update(mk(t,33.3,90.0,30.0,116.0,c,5,40.0)); }
      CHECK(c==2);
    }
    // H: 低输入(20fps)从 k=4 欠供 -> 能逐档升到 k=6 (c=5)
    { KSelector ks; int c=3; double t=0;
      for(int i=0;i<120 && c<5;i++){
        t+=50;
        double out=static_cast<double>(c+1)*20.0;   // 当前 k 下的实际输出
        c=ks.Update(mk(t,50.0,out,20.0,116.0,c,5));
      }
      CHECK(c==5);
    }
    std::printf("test_k_selector: %d passed, %d failed\n",g_pass,g_fail);
    return g_fail?1:0;
}
