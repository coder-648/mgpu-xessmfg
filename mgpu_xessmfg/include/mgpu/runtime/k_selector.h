#pragma once
// ============================================================================
//  k_selector.h — KSelector v2（双卡链路：渲染卡生产 / 消费卡插值+呈现）
//
//  目标：输出平滑贴顶 target(C)，并选【最小 k】（= 最高原生输入率/GPU 利用、最低延迟/
//        消费卡开销、最少插值伪影）。
//  成本模型（取代 OptiScaler kWorth/帧成本学习）：渲染卡侧生成帧≈0 -> 不因成本抑制升档；
//        仅消费卡容量(k_sustain, 由 execMs/k 预算)兜底；延迟随 k 增大 -> 偏小 k。
//  规则：升保守（明显欠供才升）；降主动（out 贴顶且 in≈C/k 即限帧器在压=有多余 -> 降探针，
//        校验通过才留）。保留 EMA/hitch/hold/校验窗+撤销/退避 等稳健脚手架。
//  纯核、可单测。
// ============================================================================
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mgpu::fg {

class KSelector {
public:
    struct Sample {
        double nowMs = 0.0;
        double frameMs = 0.0;        // 新鲜输入帧间隔(ms)：hitch + EMA 输入率
        double presentedFps = 0.0;   // out_meas 实测上屏率
        double inputFps = 0.0;       // in_meas（0 = 用 frameMs EMA 反推）
        double execMs = 0.0;         // 消费卡 XeFG exec(ms)（0=未知；用于 k_sustain）
        double targetFps = 0.0;      // C（屏幕上限/目标）
        double refreshFps = 0.0;
        int    maxCount = 1;         // 最大插值张数(k_max-1)
        int    currentCount = 1;     // 当前插值张数(k-1)
        int    minCount = 1;         // 最小插值张数(0=允许 1X / k=1)
        bool   foreground = true;    // false = 冻结（菜单/加载/失焦）
    };
    enum class Reason { None, Up, Down, Probe, Undo };

    int  Update(const Sample& s);
    void Reset() { *this = KSelector{}; }
    void Restart() { _emaMs = 0.0; _hitchRun = 0; _holdUp = Hold{}; _holdDn = Hold{};
                     _check = Check::None; _checkSkip = 0; _checkN = 0; _checkSum = 0.0; _fresh = true; }
    Reason LastReason() const { return _reason; }
    double PresentedFps() const { return _presented; }
    double TargetFps() const { return _target; }
    double LowerFps() const { return 0.0; }       // 兼容旧日志字段
    double FrameCostMs() const { return _execMs; }
    double EmaMs() const { return _emaMs; }       // ★ P0 埋点：当前输入 EMA（ms），供事件日志
    double BackoffMs() const { return _shownBackoff; }
    const char* ReasonName() const {
        switch (_reason) {
        case Reason::Up: return "up"; case Reason::Down: return "down";
        case Reason::Probe: return "probe"; case Reason::Undo: return "undo"; default: return "-";
        }
    }

private:
    enum class Check { None, Down, Up };
    struct Hold { double since = -1.0, last = -1.0; };
    struct Step { double backoffMs = kMinBackoff, blockedUntil = 0.0, failFps = 0.0; };

    static constexpr double kMinBackoff = 3000.0, kMaxBackoff = 60000.0;
    static constexpr double kAlpha = 0.1, kHitchF = 2.5;
    static constexpr int    kHitchRun = 2;
    static constexpr double kUpThresh = 0.10, kFailThresh = 0.05, kEpsIn = 0.05;
    static constexpr double kHoldUpMs = 600.0, kHoldDownMs = 800.0;
    static constexpr double kCheckMs = 1200.0, kGraceMs = 300.0;
    static constexpr int    kSkipTicks = 3;
    static constexpr double kCapBudgetFrac = 0.92;
    static constexpr double kUpBlockMs = 20000.0;
    static constexpr int    kSteps = 9;

    bool   _fresh = true;
    int    _hitchRun = 0;
    double _emaMs = 0.0, _execMs = 0.0;
    double _t0 = 0.0;           // 起始时刻（启动稳定期内不做决策）
    Hold   _holdUp, _holdDn;
    Step   _steps[kSteps];
    Check  _check = Check::None;
    double _checkUntil = 0.0, _checkBefore = 0.0;
    int    _checkFromK = 0, _checkSkip = 0, _checkN = 0;
    double _checkSum = 0.0;
    double _upBlockedUntil = 0.0;
    double _shownBackoff = kMinBackoff;
    double _presented = 0.0, _target = 0.0;
    Reason _reason = Reason::None;

    static double Held(Hold& h, bool cond, double now);
    Step& StepK(int k) { return _steps[std::clamp(k, 0, kSteps - 1)]; }
    int Change(int count, double now, Reason r, Check chk, double out);
    void FailDown(int fromK, double now, double failFps);
};

inline double KSelector::Held(Hold& h, bool cond, double now) {
    if (!cond) { if (h.since >= 0.0 && now - h.last > kGraceMs) { h = Hold{}; } return -1.0; }
    if (h.since < 0.0 || now - h.last > kGraceMs) { h.since = now; }
    h.last = now;
    return now - h.since;
}
inline int KSelector::Change(int count, double now, Reason r, Check chk, double out) {
    _reason = r; _holdUp = Hold{}; _holdDn = Hold{};
    _check = chk; _checkUntil = now + kCheckMs; _checkBefore = out;
    _checkSkip = 0; _checkN = 0; _checkSum = 0.0;
    return count;
}
inline void KSelector::FailDown(int fromK, double now, double failFps) {
    Step& st = StepK(fromK);
    st.backoffMs = std::min(st.backoffMs * 2.0, kMaxBackoff);
    st.blockedUntil = now + st.backoffMs;
    st.failFps = failFps;
}

inline int KSelector::Update(const Sample& s) {
    _reason = Reason::None;
    const int kmin = std::clamp(s.minCount, 0, 1);
    const int kmaxc = std::max(s.maxCount, kmin);
    const int count = std::clamp(s.currentCount, kmin, kmaxc);
    if (s.targetFps <= 20.0) { return count; }
    const double now = s.nowMs;
    const double target = s.targetFps;
    // 启动稳定期：起步输入/输出未就绪，先空转 ~0.8s 再决策
    if (_fresh) { _t0 = now; _fresh = false; return count; }
    if (now - _t0 < 800.0) { return count; }
    _target = target; _execMs = s.execMs;

    // hitch 忽略 + EMA 输入帧间隔
    if (s.frameMs > 0.0 && s.frameMs < 250.0) {
        if (_emaMs > 0.0 && s.frameMs > _emaMs * kHitchF && _hitchRun < kHitchRun) {
            ++_hitchRun;
            return count;
        }
        _hitchRun = 0;
        _emaMs = (_emaMs <= 0.0) ? s.frameMs : (_emaMs + kAlpha * (s.frameMs - _emaMs));
    }
    if (!s.foreground) { return count; }
    const double in = (s.inputFps > 0.0) ? s.inputFps
                                         : ((_emaMs > 0.0) ? (1000.0 / _emaMs) : 0.0);
    if (!(in > 0.0)) { return count; }
    // ★ 即时输出估算（不要用 1s 窗的 out_meas 做决策/校验：滞后 → 启动误判 & 降档校验窗读到旧 k 值）。
    //   out = (count+1)·in；限帧器在压时 in≈C/k ⇒ out≈C；欠供时 in=原生 ⇒ out=实际输出。
    const double out = static_cast<double>(count + 1) * in;
    _presented = (s.presentedFps > 0.0) ? s.presentedFps : out;

    const int curk = count + 1;
    const int kminK = kmin + 1, kmaxK = kmaxc + 1;
    const double kd = static_cast<double>(curk);
    const bool atTop = (out >= target * 0.97);
    const bool inAtTarget = (in >= (target / kd) * (1.0 - kEpsIn));
    const bool holding = atTop && inAtTarget;
    bool consumerLimited = false;
    if (s.execMs > 0.0) {
        const double budget = 1000.0 / target;   // 每输出帧预算 ms
        if ((s.execMs / kd) > budget * kCapBudgetFrac) { consumerLimited = true; }
    }

    // 校验窗（换档后 skip kSkipTicks，再统计 out 均值）
    if (_check != Check::None) {
        if (++_checkSkip > kSkipTicks) { _checkSum += out; ++_checkN; }
        if (now >= _checkUntil && _checkN > 0) {
            const double avg = _checkSum / _checkN;
            const Check which = _check;
            _check = Check::None;
            if (which == Check::Down) {
                if (avg < target * (1.0 - kFailThresh)) {      // 降后掉太多 -> 撤销回 k_old
                    FailDown(_checkFromK, now, _checkBefore);
                    return Change(_checkFromK - 1, now, Reason::Undo, Check::None, out);
                }
            } else {                                          // Up
                if (avg < _checkBefore + 1.0) {                // 升后没改善 -> 撤销
                    // 若此刻仍明显欠供，只短阻 1s（多为切换/测量瞬态，应尽快重试）；否则长阻
                    _upBlockedUntil = now +
                        ((out < target * (1.0 - kUpThresh)) ? 1000.0 : kUpBlockMs);
                    return Change(_checkFromK - 1, now, Reason::Undo, Check::None, out);
                }
            }
        } else {
            return count;
        }
    }
    _shownBackoff = StepK(curk).backoffMs;

    // (1) 升 k：明显欠供，且能到达 target，且非消费卡受限
    const bool under = (out < target * (1.0 - kUpThresh));
    if (under) {
        const bool upBlocked = (now < _upBlockedUntil);
        // 明显欠供就升（多一张总归提升输出；不必先凑到 target，否则低输入会卡在中间档）
        if (curk < kmaxK && !consumerLimited && !upBlocked) {
            if (Held(_holdUp, true, now) >= kHoldUpMs) {
                _checkFromK = curk;
                return Change(count + 1, now, Reason::Up, Check::Up, out);
            }
        } else { _holdUp = Hold{}; }
        _holdDn = Hold{};
        return count;
    }
    _holdUp = Hold{};

    // (2) 降探针：贴顶且限帧器在压（有多余），未被退避阻塞
    if (curk > kminK && holding && now >= StepK(curk).blockedUntil) {
        if (Held(_holdDn, true, now) >= kHoldDownMs) {
            _checkFromK = curk;
            return Change(count - 1, now, Reason::Probe, Check::Down, out);
        }
    } else {
        _holdDn = Hold{};
    }
    return count;
}

}  // namespace mgpu::fg
