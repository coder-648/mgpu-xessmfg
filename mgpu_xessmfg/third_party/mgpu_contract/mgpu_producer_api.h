// ==== vendored ABI contract (self-owned, NOT an old-repo copy) ==============
//  Provenance: written for mgpu_xessmfg (md5 b810406e0b4a6444cf4c63acb96290ec).
//  The seam between fakerFG.dll and xess_mfg_producer.dll (12.6 方案 A).
//  Licence note: third_party/mgpu_contract/README.md.
// ============================================================================

// ============================================================================
//  mgpu_producer_api.h - the seam between fakerFG.dll and xess_mfg_producer.dll.
//
//  The producer is a plain DLL in the game directory. It is NOT a proxy, NOT a
//  ReShade add-on and it hooks nothing: fakerFG loads it, hands it the record API,
//  and calls present() from the one place every title shares (the Present detour
//  on the chain XeFG owns). Design: docs/design/XESS_MFG_PRODUCER.md.
//
//  Why present() is a separate call: the record arrives inside the upscaler's
//  Evaluate (the command list is still open, so the copies are recorded there),
//  but the fence may only be signalled after the title has submitted that list.
//  present() is that point.
// ============================================================================
#pragma once

#include <stdint.h>

#define MGPU_PRODUCER_VERSION      7u
#define MGPU_PRODUCER_DLL_NAME     L"xess_mfg_producer.dll"
#define MGPU_PRODUCER_API_EXPORT   "MgpuProducerGetApi"

#if defined(_WIN32)
#define MGPU_PRODUCER_CALL __cdecl
#else
#define MGPU_PRODUCER_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MgpuProducerApi
{
    uint32_t size;
    uint32_t version;

    // Subscribe to the fakerFG record. `fg_api` is the MgpuFgApi table
    // (src/faker_fg/mgpu_fg_api.h); the producer keeps it for the session.
    // Returns 0 on success.
    int  (*start)(const void* fg_api);

    // Called from fakerFG's Present path, after the title submitted its lists.
    // `queue` is the ID3D12CommandQueue the title presents on. Signals the
    // published slot's forward fence and advances the ring.
    void (*present)(void* queue);

    // v2: legacy CPU path (fakerFG mapped a readback and handed the bytes here).
    // Retired: kept in the table for ABI order only; the producer now sets it to
    // nullptr. Do not add new users.
    void (*marker_tile)(uint64_t seq, const void* tile, uint32_t bytes,
                        uint32_t format, uint32_t x, uint32_t y);

    // v3: retired. The marker is now a 32-bit code drawn by fakerFG in the colour
    // image (see docs/findings/PERF_ROUND_HANDOVER.md); no tile is copied.
    // Kept in the table for ABI order; the producer sets record_scar = nullptr.
    int  (*record_scar)(void* cmd_list, void* resource, uint32_t format,
                        uint32_t state, uint32_t origin_x, uint32_t origin_y);

    // Unsubscribe and drop the mapping. Called from the loader thread at exit.
    void (*shutdown)(void);

    // v4: tag-time UI synthesis. Called from slSetTag when the HUDless plane is
    // onlyValidNow, with the current chain backbuffer and the HUDless resource. The
    // producer records the synth dispatch on `cmd_list` immediately, so no full-res
    // HUDless snapshot is needed. Returns 1 when a pending UI texture is ready for the
    // next record. `backbuffer`/`hudless` are borrowed ID3D12Resource pointers.
    int  (*ui_tag)(void* cmd_list, void* backbuffer, uint32_t backbuffer_state,
                   void* hudless, uint32_t hudless_state);

    // v5: 游戏侧 FG 门控。fakerFG 在 slDLSSGSetOptions(mode=eOff) 时调用
    // set_game_fg(0)，producer 把它写进 DfSync::fg_enabled（消费者据此立刻切 1X，
    // 不必等 200 ms 的“停发”判定）；producer 每次发布时自己置 1。
    // 这是**追加**字段：老 producer 没有它（fakerFG 检查 version >= 5），消费者
    // 也不会相信一个没人写过的 fg_valid，行为退回 0.1.76。
    void (*set_game_fg)(int enabled);

    // v6: 帧首标记。fakerFG 的 ExecuteCommandLists 观察者在本帧**第一次** ECL 之前调用
    // 它一次（只提交一条只含 EndQuery 的 mini-list，不改游戏 list、不改参数、不改状态）。
    // 生产端据此把"每帧 GPU 忙时"括起来：busy = ts_end(Present 后) - ts_begin(帧首)。
    // 这个量对 credit 免疫（节流只让 GPU 在帧间空转），是能力区间的 hi 的来源。
    // 老 producer 没有它（fakerFG 检查 version >= 6），能力区间不发布。
    void (*frame_begin)(void* queue);

    // v7: Present 时 marker 盖章（盖在**最终 presented 后缓冲**上，紧挨真实 Present 之前）。
    //   为什么需要它：Evaluate / SL tag 时刻录到游戏 open list 上的 marker 会被之后的
    //   HUD/后处理/拷贝覆盖（真机 CP2077 HDR：`[wgc] marker decode ok=0`、bench 正常）。
    //   `queue` = 游戏 present 队列；`swapchain` = IDXGISwapChain*（取当前后缓冲）。
    //   生产者内部在游戏队列上提交一个只画 4×6×6 角块的小 list（PRESENT→RT→PRESENT），
    //   使用与 record 同一 `g_meta.frame_id/qpc_ms` 的 marker code。失败/未开 marker 时无操作。
    void (*present_marker)(void* queue, void* swapchain);
} MgpuProducerApi;

typedef MgpuProducerApi* (MGPU_PRODUCER_CALL* MgpuProducerGetApiFn)(uint32_t min_version,
                                                                    uint32_t max_version);

#ifdef __cplusplus
} // extern "C"
#endif
