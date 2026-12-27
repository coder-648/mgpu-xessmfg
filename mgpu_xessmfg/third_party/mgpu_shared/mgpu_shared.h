// ============================================================================
// mgpu_shared.h  -  layout of the shared memory block used between the game
//                    process (producer) and the bridge process (consumer)
//
// Why two processes at all: ReShade's D3D12 hooks are process-global. Creating a
// second-vendor device inside the game process deadlocks (measured, see
// docs/findings/milestones/M3.2_RESULTS.md). Splitting them also means a crash on the AMD side can
// never take the game down.
//
// The block lives at offset 0 of a NAMED file mapping. Both processes wrap it as
// a D3D12 heap with ID3D12Device3::OpenExistingHeapFromFileMapping and place
// their own views of the same textures on top of it - no copies between the two
// processes, only the GPU writes and reads.
//
// Fence values stored here are NT handle values valid inside the PRODUCER
// process. The consumer duplicates them with DuplicateHandle(OpenProcess(...)).
// ============================================================================
#pragma once

#include <cstdint>
#include <cstddef>   // offsetof for the DfSync layout asserts

namespace mgpu {

inline constexpr uint32_t kSharedMagic   = 0x4446474Du;   // 'MGFD'
// Bump whenever SharedControl changes shape. Both sides refuse to talk on a
// mismatch instead of silently reading garbage (a stale add-on paired with a new
// bridge used to do exactly that).
//
// v8: SharedControl gains `generation`. The producer now *rebuilds* the stream
//     layout when the game changes its render resolution (upscaler preset or mode
//     switch) instead of keeping the first size for the whole session: it bumps
//     `generation`, publishes `magic = 0`, re-places the slots and republishes.
//     The consumer notices the change, drops its placed views and re-places them on
//     the *same* mapping/heap/fences - no reopen, no restart.
// v7: SharedControl gains `consumer_request`, the one channel that goes the other
//     way. The bridge asks for the motion-vector stream only when it will actually
//     tag it (the UI exposes that choice), so the add-on stops converting and
//     copying 14 MB/frame just in case. ProducerInfo.input_flags gains
//     kInputFlagMvActive so the consumer can tell whether it really has vectors.
// v6: SharedControl gains `producer` (which adapter renders, which upscaler fed us,
//     what the camera was) and FrameShared gains the per-frame camera + the game's
//     own present interval. Both let the consumer stop guessing: it picks the *other*
//     GPU instead of "the AMD one" and can build a real projection. See
//     docs/design/VENDOR_COMPAT_PLAN.md M6.2.
// v5: FrameShared gains `ready`, published by the producer once its GPU work for that
//     slot has actually completed (cross-adapter fences are unreadable on the consumer,
//     so the consumer had no way to know - docs/findings/HANDOFF.md 8.6).
// v4: kMaxSlots 2 -> 4, so the bridge can hold one or two captured frames
//     (--slack) without the producer overwriting the MV/depth slot that those
//     frames still have to be paired with.
// v9: **decoupling.** The stream slots are placed once at kStreamMaxW/H and never move;
//     a resolution change only rewrites StreamShared.width/height (the *content* size
//     inside those slots) + bumps `generation`. There is no handshake left: the producer
//     never invalidates the mapping, never waits for the consumer, and the consumer read
//     path is `magic ? copy(streams[i].width x height from streams[i].offset) : pause`.
//     `consumer_request` (v7) stays a one-way hint the producer may ignore.
// v10: **消息队列语义补齐**（P1 + P2，见 docs/design/VENDOR_COMPAT_PLAN.md M6.4.4）。
//      (a) `consumed[]`：消费端 ACK "我已经读完槽 k 的第 N 次发布"，生产端复用槽位前必须
//          看到它 —— 槽位覆盖从"4 槽碰运气"变成有保证；顺带能算出真实队列深度。
//      (b) `FrameShared.published`：该槽最近一次发布的 fence 值，消费端据此回 ACK（它不看
//          跨卡 fence，那在上面读不出来，HANDOFF 8.6）。
//      (c) `StreamShared.seq`：元数据 seqlock（奇=正在写），替掉消费端"读两次碰运气 + clamp"。
// v11: FrameShared gains the producer's *measured* semantics (FrameShared.semantics +
//      valid_w/h): the online probe's verdict on MV unit / MV sign / depth direction, so
//      the consumer stops guessing when an API declaration is missing or wrong
//      (docs/findings/INPUT_SEMANTICS.md). Appended at the end - offsets up to v10 are
//      unchanged.
// v12: FrameShared gains `view_to_clip` + `matrix_tick_ms`: the game's own (jitter-free)
//      view-to-clip matrix from Streamline's sl::Constants, so the consumer stops
//      synthesising a projection from an FOV guess (docs/findings/INPUT_SEMANTICS.md).
//      Appended at the end - offsets up to v11 are unchanged.
// v13: FrameShared gains the rest of the frame-generation declaration: the previous-frame
//      clip matrices, a frame key for pairing, resetHistory and the MV/depth/camera flags
//      Streamline's sl::Constants or DLSS-G's parameter block carries. This is metadata
//      only - no new texture streams. See docs/design/FG_INPUT_PLAN.md.
// v15: per-stream StreamPercent requests (consumer -> producer) + the producer's echo.
//      Lets the bridge run a slow controller (or the MV-100/depth-200 A/B mode) without
//      editing fakerFG.ini; a change only moves content inside fixed-capacity slots.
// v20: **8 slots**. The 43 fps dynamic run measured colour lag max = 6 publications,
// 332 `no_slot` and 211 `overflow` with 4 slots: the publication a colour needs was
// already overwritten. 8 slots cover lag 6 with margin. Capacity = render size x 4 B x
// 2 streams x slots (2227x1253 -> ~190 MB, 4K -> ~531 MB). Startup cost is accepted by
// the user (their slow launch was local CPU contention, not this). Both sides must be
// rebuilt together.
// v22: 16 slots. The colour path is inherently later than the MV path, so publications
// pile up; with 8 slots the 43 fps run showed colour lag max 14 and 332 `no_slot`. 16
// covers the measured p100 with margin at the current render size (~377 MB mapping).
// v23: 32 slots, and slot capacity follows the CONTENT size (see producer). The colour
// path lags the publisher; the ring is where that backlog lives. 32 x 1480x832 x 2 x 4 B
// is ~314 MB, which fits the consumer's free VRAM.
// v24: producer slots are TRANSIT ONLY (8). The colour backlog lives in the consumer's
// own ring (--input-ring, up to 256 publications), so the render card no longer pays for
// the depth of the queue.
// v20 (restored): the stable 8-slot asynchronous WGC+MV point. The consumer keeps a
// small local ring (8) so the colour/MV backlog stays bounded; dynamic rates are outside
// this design point (see docs).
// v22: the colour stream becomes a first-class member of the publication.
//       stream 0 was laid out as "reserved / WGC" until v21; from v22 the producer
//       places it at the frame's OUTPUT size and copies the game's own back buffer
//       into it (source format, no conversion). One publication therefore carries
//       colour + MV + depth + metadata with a single fence, and the consumer no
//       longer captures the window (docs/design/COLOUR_TRANSPORT_V22.md).
//       kMaxSlots 8 -> 4: the colour no longer lags the motion data, so the deep
//       transit ring (sized for WGC's one-to-two-frame colour delay) is not needed.
// dynamic_frame v26: kMaxSlots 8 -> 16 (default, user request). 30x4 measured lag
// up to 6 at 4K (colour + 4x present latency); 16 leaves a wide margin for WGC
// jitter and long frames. MV/depth only: 4K capacity is ~1.06 GB, 1440p ~472 MB.
// v29: SharedControl.ui_source. Stream 3 is no longer always a game-supplied UI
//      texture: when the title has no UI tag we send a downsampled HUDless frame
//      instead and the consumer synthesises the UI from present - hudless before
//      the unblend. Both sides must agree on what stream 3 means.
// v31: stream 3 can also carry a **full-resolution UI synthesised on the render card**
//      (kUiSourceSynth), and the colour stream is retired (WGC is the only colour path).
//      Layout is unchanged; the version bump rejects mixed binaries.
// v33: stream 3 could carry the HUDless scene under the UI support (kUiSourcePatch).
// v34: the support patch moves to stream 4 (HudlessStream); stream 3 is again the
//      title's UI plane only. Both routes (UI + patch -> mode 5, patch alone -> mode 4)
//      share the reconstructed H'. The patch flag lives on stream 4.
inline constexpr uint32_t kSharedVersion = 2;   // df-v2: dedicated DfSync block (df-v1 = mailbox only)
// Flavor tag written into fakerFG.ini / logs. A lock_frame producer and a
// dynamic_frame consumer must refuse each other even if the magic ever collides.
inline constexpr const char* kFlavor = "dynamic_frame";
inline constexpr uint32_t kFlavorId = 0x44464731u;   // '1GFD' - shared control tag
// df-v1 control/backpressure bits. `df_flags` is written by the consumer (request),
// `df_caps` by the producer (capability). The producer waits only when both bit0 are set.
inline constexpr uint32_t kDfFlagBackpressure = 1u << 0;
inline constexpr uint32_t kDfCapBackpressure  = 1u << 0;
inline constexpr uint32_t kDfPolicyCTarget    = 0;
inline constexpr uint32_t kDfPolicyQualityCap = 1;
inline constexpr uint32_t kDfPolicyNoBp       = 2;

// The mapping is created once, at a size that fits the largest stream we support
// (see kStreamMaxW/H), so a layout rebuild never has to recreate it - that would
// break the consumer's handles.
inline constexpr uint32_t kStreamMaxW = 3840;
inline constexpr uint32_t kStreamMaxH = 2160;

// ---------------------------------------------------------------- input source
// Which upscaler handed us the frame. The add-on used to only ever hook NGX (DLSS),
// which pinned the whole pipeline to an NVIDIA card running DLSS; these ids are what
// the per-vendor input sources report (docs/design/VENDOR_COMPAT_PLAN.md M6.3..M6.5).
// Nothing here is vendor specific: the same API can be used on any card.
inline constexpr uint32_t kInputApiNone  = 0;
inline constexpr uint32_t kInputApiNgx   = 1;   // DLSS-SR (NVSDK_NGX_EvaluateFeature)
inline constexpr uint32_t kInputApiFfx   = 2;   // FSR 2.2 / 3.x (ffxDispatch)
inline constexpr uint32_t kInputApiXess  = 3;   // XeSS (xessD3D12Execute)
inline constexpr uint32_t kInputApiDepth = 4;   // ReShade depth only (no upscaler)
inline constexpr uint32_t kInputApiSl    = 5;   // Streamline sl::Constants / sl::ResourceTag
inline constexpr uint32_t kInputApiNvngxFg = 6; // DLSS-G NVSDK_NGX_Parameter (DLSSG.*)
inline constexpr uint32_t kInputApiXefg  = 7;   // the game's own XeSS-FG (xefgSwapChain* tags)
inline constexpr uint32_t kInputApiFfxFg = 8;   // the game's own FSR-FG (ffxDispatchDescFrameGenerationPrepare)
// fakerFG's own record (src/faker_fg/, MgpuFgGetApi). The FG pipeline owner hands the
// frame over as an explicit record, so the capture no longer has to guess which API
// produced it; this id is the label for that lane (docs/design/FAKER_FG.md 5).
inline constexpr uint32_t kInputApiFaker = 9;

// What the frame's motion vectors / depth / camera actually are.
inline constexpr uint32_t kInputFlagInvertedDepth = 1u << 0;  // reversed/infinite Z
inline constexpr uint32_t kInputFlagMvNdc         = 1u << 1;  // MV in NDC, not UV
inline constexpr uint32_t kInputFlagMvJittered    = 1u << 2;  // game jitter still in MV
inline constexpr uint32_t kInputFlagHiResMv       = 1u << 3;  // MV at output resolution
inline constexpr uint32_t kInputFlagHasCamera     = 1u << 4;  // near/far/vfov are valid
inline constexpr uint32_t kInputFlagHdr           = 1u << 5;
inline constexpr uint32_t kInputFlagMvActive      = 1u << 6;  // the MV stream is being fed
// v12: FrameShared carries a real view-to-clip matrix (Streamline sl::Constants). With it the
// consumer uses the game's own projection instead of synthesising one from --fg-fov.
inline constexpr uint32_t kInputFlagHasMatrix     = 1u << 7;
// v13: additional declarations from the FG path. They are metadata, not new streams.
inline constexpr uint32_t kInputFlagHasPrevClip   = 1u << 8;  // clip_to_prev/prev_clip valid
inline constexpr uint32_t kInputFlagResetHistory  = 1u << 9;  // this frame invalidates FG history
inline constexpr uint32_t kInputFlagMvDilated     = 1u << 10; // MV already dilated by the game
inline constexpr uint32_t kInputFlagMv3D          = 1u << 11; // MV are 3D (not screen-space 2D)
inline constexpr uint32_t kInputFlagCameraMotion  = 1u << 12; // camera motion included in MV
inline constexpr uint32_t kInputFlagFgInput       = 1u << 13; // data came from the FG path
// The producer's own probe thinks the MV field is not usable (all-zero while the scene is
// demonstrably changing). The consumer may fall back to optical flow instead of feeding a
// dead field to XeFG. Game-agnostic on purpose: it is a statement about the DATA, not
// about which title produced it (docs/design/FG_CLAIM.md §3).
inline constexpr uint32_t kInputFlagMvSuspect     = 1u << 14;
// v22: this publication actually carries stream 0 colour. The consumer reuses the previous
// sink (and does not advance cadence) when it is missing; it must never read a stale slot.
inline constexpr uint32_t kInputFlagColourActive  = 1u << 15;
// v35: DLSS-G's InvertXAxis / InvertYAxis, transported so the consumer can apply a per-axis
// sign to the motion-vector scale it hands to XeFG. Same bit numbers as the record's
// MGPU_FG_FRAME_MV_INVERT_X / _Y, because the transport forwards `flags` unchanged. Bit 16
// is deliberately skipped: that is the record's own MGPU_FG_FRAME_CMD_OPEN, which is
// transport metadata and is stripped before publication.
inline constexpr uint32_t kInputFlagMvInvertX     = 1u << 17; // DLSSG.InvertXAxis
inline constexpr uint32_t kInputFlagMvInvertY     = 1u << 18; // DLSSG.InvertYAxis

// consumer -> producer requests (SharedControl.consumer_request / v14 request_mask)
//
// v14 turns the "produce only what the consumer will use" rule into a per-stream switch
// board. The *capacity* of every slot stays reserved (it is placed once and never moves),
// so switching a stream off costs nothing but also breaks nothing: the next switch-on
// writes the same rectangle again. That is what makes cost/quality experiments cheap -
// they change bytes on the wire, not the layout.
inline constexpr uint32_t kRequestMv    = 1u << 0;  // motion vectors
inline constexpr uint32_t kRequestDepth = 1u << 1;  // depth
inline constexpr uint32_t kRequestColor = 1u << 2;  // HUDless colour
inline constexpr uint32_t kRequestUi    = 1u << 3;  // UI colour+alpha (or its mask)
inline constexpr uint32_t kRequestMeta  = 1u << 4;  // camera/matrix/jitter metadata (else)
// v15: "dumb producer". These do not add data, they change WHO processes it: the producer
// then does a 1:1 copy at source resolution/format and the consumer resamples/converts on
// its own GPU (see docs/design/TRANSFER_V2.md section 11). Off by default, because each one
// trades main-GPU time for cross-adapter bytes: MV +51 MB/frame, depth +14.8 MB/frame.
inline constexpr uint32_t kRequestRawMv    = 1u << 5;
inline constexpr uint32_t kRequestRawDepth = 1u << 6;
inline constexpr uint32_t kRequestHudless = 1u << 7; // stream 4: patch (v34) / clean HUDless (legacy)
inline constexpr uint32_t kRequestAll   = 0x1Fu;
inline constexpr uint32_t kRequestAllV15 = 0x7Fu;

// v29: what stream 3 actually carries. Game = the title's UI-only texture (RGB+alpha);
// Hudless = a downsampled HUD-less scene, from which the consumer synthesises UI before
// unblending; **Synth (v31) = UI synthesised on the render card from (backbuffer, HUDless)
// at full resolution**, so the consumer treats stream 3 exactly like Game (unblend only);
// Off = no stream 3. The producer writes it, the consumer reads it.
// v34: kUiSourcePatch is retired as a stream-3 source. The support patch lives on stream 4
// (see kHudlessFlagPatchPayload).
inline constexpr bool kUiSynthesisGateOpen = true;   // 1.3.0: UI composition is a
                                                    // supported default (patch + mode 4)
inline constexpr uint32_t kUiSourceOff     = 0;
inline constexpr uint32_t kUiSourceGame    = 1;
inline constexpr uint32_t kUiSourceHudless = 2;
inline constexpr uint32_t kUiSourceSynth   = 3;   // v31: render-card full-res synth
inline constexpr uint32_t kUiSourcePatch   = 4;   // v33: retired stream-3 patch source

// StreamShared.ui_flags bits (stream 3).
inline constexpr uint32_t kUiFlagDerived       = 1u << 0;   // v31: render-card UI synth
inline constexpr uint32_t kUiFlagPremultiplied = 1u << 1;
inline constexpr uint32_t kUiFlagUsedAlpha     = 1u << 2;   // true game alpha was used
inline constexpr uint32_t kUiFlagLinear        = 1u << 3;   // P/U subtract in linear nits
inline constexpr uint32_t kUiFlagPatchPayload  = 1u << 4;   // v33 legacy: stream 3 patch
                                                            // (never produced since v34)

// StreamShared.ui_flags bits (stream 4 = HudlessStream).
// v34: bit0 = this stream is the support-domain H patch (scene under the UI mask), not a
// full-frame clean HUDless. Its sparse codec tile headers are the consumer's occupancy
// mask; the consumer composes H' = present outside / patch inside.
inline constexpr uint32_t kHudlessFlagPatchPayload = 1u << 0;
// v34: stream 4's source was already display-referred (e.g. CP2077 ScalingOutputColor),
// the same space as the consumer's WGC present. The consumer can skip the scene->display
// LUT/local tone field and use the patch directly.
inline constexpr uint32_t kHudlessFlagDisplayReferred = 1u << 1;

// ---- v11: measured semantics (FrameShared.semantics) --------------------------------
// Packed so the whole verdict fits in one word. `Measured` tells the consumer whether the
// field came from the online probe or is still the producer's declaration/unknown.
inline constexpr uint32_t kSemMvUnitShift   = 0;   // 0 unknown, 1 pixels, 2 uv, 3 ndc
inline constexpr uint32_t kSemMvSignShift   = 2;   // 0 unknown, 1 prev-cur, 2 cur-prev
inline constexpr uint32_t kSemDepthShift    = 4;   // 0 unknown, 1 reversed, 2 forward
inline constexpr uint32_t kSemMvQualityShift = 8;  // 8 bits, quality * 255
inline constexpr uint32_t kSemMvMeasured    = 1u << 16;
inline constexpr uint32_t kSemSignMeasured  = 1u << 17;
inline constexpr uint32_t kSemDepthMeasured = 1u << 18;
// Was the MV field usable at all? Low = the residual test found the vectors do not align,
// which is the signal to fall back to our own optical flow (--fg-of).
inline constexpr uint32_t kSemMvUsable      = 1u << 19;
// The quality byte above is a real measurement (the sign test ran). Without this bit the
// consumer must print "unknown", not "quality 0" - a missing measurement is not a bad one.
inline constexpr uint32_t kSemQualityKnown  = 1u << 20;

// LUIDs travel as one uint64 so this header stays windows.h free.
inline uint64_t pack_luid(int32_t high, uint32_t low)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(high)) << 32) | low;
}
inline void unpack_luid(uint64_t v, int32_t* high, uint32_t* low)
{
    if (high) { *high = static_cast<int32_t>(static_cast<uint32_t>(v >> 32)); }
    if (low)  { *low  = static_cast<uint32_t>(v & 0xFFFFFFFFull); }
}

// Written once per process, right before `magic`. Changes as the game changes mode
// (render/output size follows the DLSS/FSR preset), so the consumer re-reads it.
struct ProducerInfo
{
    uint32_t input_api;      // kInputApi*
    uint32_t input_flags;    // kInputFlag*
    uint32_t render_w;       // upscaler input size (= MV/depth size)
    uint32_t render_h;
    uint32_t output_w;       // upscaler output size (the presented frame)
    uint32_t output_h;
    uint64_t device_luid;    // ID3D12Device::GetAdapterLuid() of the game's device
    // v14 (append-only): what the FG declaration says about pacing. `declared_frames` is
    // DLSSGOptions.numFramesToGenerate (0 = the game never called SetOptions), so a
    // consumer can tell "the game is already generating 2/3 frames" from "we are the only
    // generator"; `harvest_flags` is the kHarvest* bitmap the source could fill.
    uint32_t declared_frames;
    uint32_t harvest_flags;
};

inline constexpr uint32_t kMaxStreams = 5;
// v22: 4 transit slots. Colour + MV + depth share the slot, so a publication is one
// frame in every stream; 4 slots = two in flight plus two buffered. (The old 8 was
// sized for WGC's late colour, which no longer exists.)
inline constexpr uint32_t kMaxSlots   = 32;

// v22 stream roles. 0/1/2 are placed and published; 3 (UI) and 4 (scar) are reserved
// and not placed by the current producer.
inline constexpr uint32_t kStreamColour = 0;
inline constexpr uint32_t kStreamMv     = 1;
inline constexpr uint32_t kStreamDepth  = 2;
inline constexpr uint32_t kStreamUi     = 3;

// v32: stream 4 carries a clean full-resolution HUDless (R10 PQ) in legacy mode.
// v34: when the support patch is active it carries the sparse masked HUDless patch
// instead (kHudlessFlagPatchPayload); stream 3 stays the game UI plane.
inline constexpr uint32_t kStreamHudless = 4;
inline constexpr uint32_t kStreamScar    = kStreamHudless;   // legacy alias
inline constexpr uint32_t kScarSide   = 16u;

// Marker geometry: a 32-bit SHORT SNOWFLAKE code is SPLIT over FOUR 6x6 blocks, one
// per screen corner. Each block is 3x3 cells of 2x2 px: 8 data bits + 1 reference cell
// that is white unless the data bits are all white (then black), so a block always has
// both levels for the min/max decoder. The four corners together carry payload24+CRC-8.
//
// Why 6x6: 4x6x6 = 144 px total instead of 256, i.e. 44% less area to patch back, and
// 2x2-px cells keep the bits readable if the capture ever goes through a filter. The
// blocks hug the four screen corners (margin = 1/32 of the frame).
inline constexpr uint32_t kMarkerSide     = 6u;
inline constexpr uint32_t kMarkerCorners  = 4u;
inline constexpr uint32_t kMarkerCellPx   = 2u;               // cells are 2x2 px
inline constexpr uint32_t kMarkerCells    = kMarkerSide / kMarkerCellPx;  // 3
inline constexpr uint32_t kMarkerCellsPerBlock = kMarkerCells * kMarkerCells;  // 9
inline constexpr uint32_t kMarkerBits     = 8u;               // data bits per block
inline constexpr uint32_t kMarkerPayloadBits = 24u;           // seq12 | ms12
inline constexpr uint32_t kMarkerSeqBits  = 12u;              // snowflake sequence bits
inline constexpr uint32_t kMarkerCodeBits = 32u;              // payload24 + CRC-8
inline constexpr uint32_t kMarkerMargin   = 32u;              // margin = 1/32 of the frame
// Every block's 8 data bits are XORed with this before drawing and after decoding, so
// a chunk of zeros does not turn the block into a solid square (the decoder needs two
// distinct levels; the always-white cell covers the all-zero case, this covers the
// rest and makes the pattern look like noise rather than a block).
inline constexpr uint32_t kMarkerXor      = 0x5Au;
// Legacy (unused) 16x16 tile byte count kept for the shared record layout.
inline constexpr uint32_t kFrameMarkerBytes = 16u * 16u * 8u;
// Diagnostics that still refer to the top-left block.
inline uint32_t marker_origin_x(uint32_t width)  { return (width  / kMarkerMargin) & ~3u; }
inline uint32_t marker_origin_y(uint32_t height) { return (height / kMarkerMargin) & ~3u; }

// ---------------------------------------------------------------- short snowflake
// A full 64-bit snowflake is (41-bit ms | 10-bit worker | 12-bit sequence). Two thirds
// of it are useless inside a 144-px marker: the ms timestamp is already known on both
// sides, and the worker id is fixed here. What the marker needs is a value that is
// different on every frame and cheap to check, so the payload is
//     payload24 = sequence12 | low12(ms)
// and the marker carries payload24 plus a CRC-8. The consumer resolves the full frame
// id from the present ring, so 24 bits never has to be globally unique.
inline constexpr uint64_t kSnowflakeEpochMs = 1600000000000ull;   // 2020-09-13
inline constexpr uint32_t kSnowflakeWorkerMask = 0x3FFu;

inline uint64_t snowflake_id(uint64_t ms_since_epoch, uint32_t sequence,
                            uint32_t worker = 0u)
{
    const uint64_t ts = (ms_since_epoch > kSnowflakeEpochMs)
                            ? (ms_since_epoch - kSnowflakeEpochMs) : ms_since_epoch;
    return ((ts & 0x1FFFFFFFFFFull) << 22) |
           ((static_cast<uint64_t>(worker) & kSnowflakeWorkerMask) << 12) |
           (static_cast<uint64_t>(sequence) & 0xFFFu);
}

// The 24-bit payload a marker block set carries for this id.
inline uint32_t marker_payload_from_id(uint64_t id)
{
    const uint32_t seq = static_cast<uint32_t>(id & 0xFFFu);              // sequence12
    const uint32_t ms = static_cast<uint32_t>((id >> 22) & 0xFFFu);       // low12(ms)
    return seq | (ms << kMarkerSeqBits);
}

inline uint32_t marker_seq_from_payload(uint32_t payload)
{
    return payload & 0xFFFu;
}

// CRC-8 (poly 0x07) over the 24-bit payload: a misread corner must never be turned
// into a wrong pairing, and 8 bits is plenty next to the full-id comparison.
inline uint8_t marker_crc8(uint32_t payload24)
{
    uint32_t v = (payload24 & 0xFFFFFFu) << 8;
    uint8_t crc = 0u;
    for (int i = 0; i < 32; ++i) {
        const uint8_t bit = static_cast<uint8_t>(((v >> 31) & 1u) ^ (crc >> 7));
        crc = static_cast<uint8_t>(crc << 1);
        if (bit != 0u) { crc ^= 0x07u; }
        v <<= 1;
    }
    return crc;
}

inline uint32_t marker_code32(uint32_t payload24)
{
    return (payload24 & 0xFFFFFFu) |
           (static_cast<uint32_t>(marker_crc8(payload24)) << 24);
}

// i = 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right.
// Margins are a FRACTION of the frame (w/32, h/32, 4-px aligned) rather than absolute
// pixels, so the producer (chain buffer) and the consumer (WGC copy, possibly at a
// different scale) compute the same spot. At 3840x2160 that is (120, 64) from each
// edge - still literally "the corner of the picture", never a hard-coded pixel.
inline void marker_corner(uint32_t i, uint32_t w, uint32_t h, uint32_t* x, uint32_t* y)
{
    const bool right  = (i & 1u) != 0u;
    const bool bottom = (i & 2u) != 0u;
    const uint32_t mx = (w / kMarkerMargin) & ~3u;
    const uint32_t my = (h / kMarkerMargin) & ~3u;
    if (x != nullptr) {
        *x = right ? (w - mx - kMarkerSide) : mx;
    }
    if (y != nullptr) {
        *y = bottom ? (h - my - kMarkerSide) : my;
    }
}

// Fixed layout, written once by the producer before magic is set.
struct StreamShared
{
    // Content size: how much of each slot's first slot_w x slot_h pixels is live. This
    // is the ONLY thing that changes when the game switches DLSS/FSR/XeSS presets.
    uint32_t width;
    uint32_t height;
    uint32_t format;        // DXGI_FORMAT
    // v31: stream 3 only. bit0 = UI was synthesised on the render card (derived),
    // bit1 = UI RGB is premultiplied, bits 2.. = reserved. The consumer uses this to
    // decide between mode 5 and mode 4 for a derived UI.
    uint32_t ui_flags;
    uint64_t offset;        // byte offset of slot 0 inside the mapping
    uint64_t slot_size;     // bytes per slot (64 KB aligned)
    // v9: the placed resource is always this big; the live content sits in its top-left
    // corner. Both sides must place with these dims - the row pitch comes from here, so
    // a consumer that placed width x height instead would read a different layout.
    uint32_t slot_w;
    uint32_t slot_h;
    // v10: seqlock over (width, height). The producer bumps it to odd while it writes and
    // back to even when the pair is consistent; the consumer retries while it is odd or
    // changed underneath it, so it can never mix an old width with a new height.
    uint32_t seq;
    // v31: number of shared slots placed for THIS stream (0 = kMaxSlots). MV/depth keep 32;
    // UI can use a shorter ring (UiSlots, default 8) because only its content is large.
    // The publication slot is global; a stream with fewer slots uses `pub_slot % slots`.
    uint32_t slots;
    // v30: payload kind. 0 = pixels (texture slots, today's path). 1 = fr-codec bytes
    // (docs/design/LOSSLESS_TRANSPORT.md): slot_size is then the byte buffer size and
    // slot_w/slot_h stay the *content* capacity, so TileLen[]/tile counts are derivable.
    uint32_t codec;
    // v31: stream 3 only. Coverage of the render-card synth mask, in basis points
    // (1/10000 of the frame), updated at most once per second. 0xFFFFFFFF = not sampled
    // yet (mode 5 is then allowed for a forced derived UI).
    uint32_t ui_quality;
};

// Per-slot frame record, written by the producer just before it signals the
// slot's fence. The bridge needs the jitter (and the frame id, for pairing
// against WGC's one-frame-late colour).
struct FrameShared
{
    uint64_t frame_id;
    float    jitter_x;
    float    jitter_y;
    uint32_t render_w;
    uint32_t render_h;
    // Motion-vector scale the game itself hands to NGX (MV.Scale.X/Y). Multiplying a
    // motion vector by these gives the screen-space UV delta, which is what our own
    // interpolator needs. Games differ here, so it cannot be assumed.
    float    mv_scale_x;
    float    mv_scale_y;
    // Set by the producer (CPU) once it has *seen* the GPU finish the copies for this
    // slot, i.e. after polling its own forward fence. 0 = not published yet. The
    // consumer cannot read the fence itself: cross-adapter fences report UINT64_MAX
    // on the other node, which made every "wait" a no-op.
    uint64_t ready;
    // ---- v6 ----
    // Camera of the frame (0 when the source has none, e.g. DLSS-SR). FSR 3.1 exports
    // near/far/vfov, which lets the consumer build a real projection instead of the
    // --fg-fov guess. Only valid when ProducerInfo.input_flags has kInputFlagHasCamera.
    float    near_plane;
    float    far_plane;
    float    vfov_rad;
    // The game's own present interval in ms. The bridge feeds frameRenderTime from its
    // own capture cadence (docs/findings/FINAL_CONFIG.md 5.4); this is the second opinion.
    float    frame_time_ms;
    // ---- v10 ----
    // Forward-fence value of this publication, written before the signal. The consumer
    // acknowledges with it (see SharedControl.consumed): cross-adapter fences cannot be
    // queried from the consuming node, so this header field is the only way it can name
    // "which publication I am done with".
    uint64_t published;
    // ---- v23: global publication sequence ----
    // Every PUBLICATION increments this (one per publish_frame), so it is unique and
    // monotonic across slots. `published` above is a per-SLOT fence value and repeats
    // across slots (1,1,1,1,2,2,2,2...), which made a single watermark skip 3 of every 4
    // publications. The consumer orders by pub_seq; `published` stays the ACK token.
    uint64_t pub_seq;
    // ---- v11 ----
    // What the producer *measured* about its own inputs, as opposed to what the API
    // declared (that stays in ProducerInfo.input_flags). The add-on's online probe fills
    // these every ~2 s; `kSem*Measured` says which of them are real measurements.
    // See docs/findings/INPUT_SEMANTICS.md.
    uint32_t semantics;      // kSem* bits
    uint32_t valid_w;        // valid sub-rect of the MV/depth textures (0 = whole texture)
    uint32_t valid_h;
    // v35: was `_pad_v11` (never used). DLSSG.TargetFrameRate: the rate the title asks for.
    // Intent, not an observation - the consumer uses it to explain why its output target is
    // or is not reachable, never as the input-rate estimate (that stays frame_time_ms).
    uint32_t target_frame_rate;
    // ---- v12 ----
    // The game's own view-to-clip matrix, captured from Streamline's sl::Constants (which
    // is documented as jitter-free). With it the consumer stops *synthesising* a projection
    // from an FOV guess: the real aspect, the infinite-far form and reversed-Z are all in
    // here. Row major, same layout as sl::Constants::cameraViewToClip. Only meaningful when
    // ProducerInfo.input_flags has kInputFlagHasMatrix; `matrix_tick_ms` is when the
    // producer captured it, so a stale matrix (the game switched to another API) is
    // detectable the same way a stale source is.
    float    view_to_clip[16];
    uint64_t matrix_tick_ms;
    // ---- v13 ----
    // Previous-frame clip matrices from sl::Constants / DLSSG.ClipToPrevClip. They are
    // *not* handed to XeFG verbatim; the consumer may use them for its own reprojection
    // guide or for diagnostics. `frame_key` is the Streamline frame token / DLSS-G
    // BackbufferFrameID and is only a pairing key.
    float    clip_to_prev_clip[16];
    float    prev_clip_to_clip[16];
    uint64_t frame_key;
    // QPC milliseconds (same machine clock as WGC's SystemRelativeTime) when the
    // producer captured this frame. Used to pair the late WGC colour with the right
    // MV/depth slot instead of relying on slot rotation.
    uint64_t frame_qpc_ms;
    uint32_t present_id;
    // Packed FG declaration: kInputFlagResetHistory / kInputFlagMvDilated /
    // kInputFlagMv3D / kInputFlagCameraMotion / kInputFlagInvertedDepth / ...
    uint32_t fg_flags;
    float    mv_invalid_value;
    float    camera_pos[3];
    float    camera_up[3];
    float    camera_right[3];
    float    camera_fwd[3];
    float    camera_pinhole[2];
    // ---- v16/v17: pre-marker 16x16 sidecar, same frame_id and same slot as MV/depth ----
    // fakerFG records a 16x16 copy of the chain buffer (before it draws the marker)
    // into streams[kStreamScar] of THE SAME publication slot. The consumer restores
    // it after its own HDR conversion; `marker_valid` says the copy was recorded for
    // this publication. The pixels are not stored here (v17) - only the geometry.
    uint32_t marker_valid;
    uint32_t marker_format;   // DXGI_FORMAT of the tile in the scar slot
    uint32_t marker_x;
    uint32_t marker_y;
    uint8_t  marker_tile[kFrameMarkerBytes];   // legacy (v16 CPU path), unused
};

struct SharedControl
{
    uint32_t magic;
    uint32_t version;
    uint32_t producer_pid;
    uint32_t slots;
    uint32_t stream_count;
    uint32_t flavor;              // dynamic_frame: kFlavorId; foreign flavor is refused
    uint64_t mapping_size;
    uint64_t frame_published;      // diagnostics only, written by the producer
    StreamShared streams[kMaxStreams];
    uint64_t fence_forward[kMaxSlots];   // producer -> consumer, NT handle values
    uint64_t fence_back[kMaxSlots];      // consumer -> producer
    // Per-slot frame data the bridge needs to pair colour with MV/depth.
    FrameShared frames[kMaxSlots];
    // v6: appended at the end (existing field offsets unchanged). Who the producer is
    // and what its inputs mean - see ProducerInfo above.
    ProducerInfo producer;
    // v7: the consumer's ask. Written by the bridge (FILE_MAP_ALL_ACCESS), read by the
    // add-on once per captured frame. 0 = the bridge will not tag motion vectors, so
    // producing them is wasted bandwidth. One-way hint: the producer must never block on
    // it, and the bridge is free to ignore whatever the producer sends (v9).
    uint32_t consumer_request;
    // v8/v9: bumped by the producer whenever the *content* size changes. Informational
    // only - nothing is re-placed and nobody waits, so the consumer just notices it and
    // reports the new size. `magic` is only 0 while the mapping is being (re)created.
    uint32_t generation;
    // v9: was `consumer_ack` in v8 (tear-down handshake). Unused now: the producer never
    // recycles slot memory, so there is nothing to acknowledge. Kept so the struct stays
    // 8-byte friendly.
    uint32_t _reserved_ack;
    // ---- v10: credit window (P1) ----
    // Per-slot ACK: the forward-fence value the consumer has finished reading. The
    // producer may not overwrite slot k until consumed[k] >= the value it last published
    // there. 0 = nothing consumed yet (a fresh consumer, or none at all - the producer
    // then falls back to its old round-robin behaviour after a grace period).
    uint64_t consumed[kMaxSlots];
    // Producer diagnostics, so "were we ever starved?" stops being a guess.
    uint32_t producer_overrun;   // publications dropped: no free slot
    uint32_t producer_waits;     // times it had to spin for a slot (policy=wait)
    uint32_t slot_policy;        // Reserved: the producer always writes 0 (drop). A wait
                                 // policy was never implemented and producer_waits stays 0.
    uint32_t _pad_v10;
    // ---- v14: per-stream switch board ----
    // Written by the consumer at any time (no handshake, no restart): which non-essential
    // streams it wants. `active_mask` is the producer's echo of what it actually wrote in
    // the last published frame, and `stream_bytes` is what that cost, so the consumer can
    // report "mv=66.4 MB depth=14.7 MB" instead of guessing.
    uint32_t request_mask;
    uint32_t active_mask;
    uint32_t stream_bytes[kMaxStreams];
    uint32_t _pad_v14;
    // ---- v15: per-stream StreamPercent requests (consumer -> producer) ----
    // 0 = no override: the producer keeps the value read from fakerFG.ini. Values are
    // 100..400 and are applied on the producer's next record. A change bumps `generation`
    // (the content rectangles move inside fixed-capacity slots), so the consumer rebuilds
    // its local copies. `active_*` echo what the producer is actually using, which is what
    // the controller and the A/B UI read back. This is a one-way hint like v7/v14: the
    // producer never waits on it.
    uint32_t requested_percent_mv;
    uint32_t requested_percent_depth;
    uint32_t active_percent_mv;
    uint32_t active_percent_depth;
    // ---- v21: colour-driven flow control ----
    // The consumer's most recently PRESENTED publication id. The producer uses it to
    // decide which slot may be overwritten: anything at or below this id has already been
    // consumed by the colour path, anything above it is still waiting for its colour.
    // When every slot is above it, the producer SKIPS this publication instead of
    // overwriting data the colour still needs (`producer_skipped` counts that).
    uint64_t colour_seq;
    uint32_t producer_skipped;
    uint32_t _pad_v21;
    // ---- v27: connection reset ----
    // Written by the consumer immediately after it opens the mapping. The producer
    // compares it with the last value it saw and, on a change, clears colour_seq,
    // consumed[], frames[] and frame_published before publishing the new session.
    // A stale ACK from a previous consumer can otherwise be thousands of frames
    // ahead of a new producer/consumer pair and skip every publication forever.
    uint64_t consumer_session;
    // ---- v29: stream 3 semantics ----
    // kUiSourceOff / kUiSourceGame / kUiSourceHudless. The producer decides per session
    // from fakerFG.ini `UiSource` (Auto prefers the title's UI tag, then HUDless). The
    // consumer uses it to choose between the existing unblend path and the consumer-side
    // UI synthesis (present - hudless) added in 1.2.3.
    uint32_t ui_source;
    uint32_t _pad_v29;
    // ---- df-v1: dynamic_frame control / Present credit ----
    // consumer -> producer:
    uint64_t df_session;           // same token as consumer_session (high 32 = pid)
    uint32_t df_flags;             // kDfFlagBackpressure etc.
    uint32_t df_queue_target;      // max unpresented publications (1..2)
    uint64_t df_copied_seq;        // consumer copied/decoded up to this pub_seq
    uint64_t df_presented_seq;     // consumer presented/dropped up to this pub_seq (credit)
    uint64_t df_heartbeat_qpc_ms;  // consumer liveness; updated ~100 ms
    uint32_t df_target_out;        // C (Hz; 0 = panel default)
    uint32_t df_k;                 // current epoch outputs per input
    uint32_t df_m;                 // output spacing in vblanks (v1 = 1)
    uint32_t df_input_target_x100; // C/k in 0.01 Hz (diagnostic)
    uint32_t df_policy;            // kDfPolicyCTarget / QualityCap / NoBp
    // producer -> consumer:
    uint32_t df_caps;              // kDfCapBackpressure when supported
    uint32_t df_bp_timeout;        // Present credit wait deadline hits
    uint32_t df_slot_drop;         // no safe slot / skipped publication
    uint32_t _df_pad;
};

// The textures start after the control block, on a 64 KB boundary.
// The control block grew past the old hard-coded 64 KB when the frame records were
// expanded. If kDataStart stays below sizeof(SharedControl), the first slots overwrite
// the tail of the control block (observed: colour_seq/consumer_session became random
// slot data and the producer reset forever). Always derive it from the real struct.
inline constexpr uint64_t kDataStart =
    (sizeof(SharedControl) + 65535ull) & ~65535ull;
inline constexpr uint64_t align64k(uint64_t v) { return (v + 65535ull) & ~65535ull; }
static_assert(kDataStart >= sizeof(SharedControl),
              "shared data must start after the whole control block");

// Name used by both sides. "Local\\" keeps it inside the user session.
inline constexpr const char* kMappingName = "Local\\mgpu_df_mailbox_v1";
// Created and set by the consumer at startup. The producer refuses to create the mapping
// / heap / placed textures until this event exists, so launching the game WITHOUT the
// consumer costs the transport layer nothing (the old behaviour created 90-540 MB of
// cross-adapter resources during the game's black loading screen).
inline constexpr const wchar_t* kConsumerPresentEvent = L"Local\\mgpu_df_consumer_present_v1";
// df-v1: consumer -> producer "presented_seq advanced" wake-up. Auto-reset, created by the
// consumer before it opens the mapping, opened by the producer's credit wait. Without it
// the producer had to Sleep(1) on df_presented_seq *inside the title's Present*, and the
// 1-2 ms scheduler quantum landed straight on the game's frame time.
inline constexpr const wchar_t* kDfAckEvent = L"Local\\mgpu_df_ack_v1";
// df-v2：`DfSync.df_credit_flags` 的位标志 —— 消费者在 **Run** 态置位，表示
// "本态允许生产者上 credit 闸"；Measure/1X/退出时清 0（回压关）。
inline constexpr uint32_t kDfCreditPresented = 1u;

// ============================================================================
//  df-v2: dedicated synchronisation block
//
//  A second, tiny named section whose hot counters each sit on their OWN 64-byte cache
//  line. Why not another field in SharedControl:
//    * SharedControl carries frames[32] (~48 KB) that both sides stream through every
//      frame; a counter written by one side and read by the other on the same line is
//      false sharing, and it makes every credit read a multi-line walk.
//    * a tiny, fixed ABI can be read without touching the big struct, and opened
//      read-only by diagnostics tools.
//
//  Discipline: every field has exactly ONE writer. Readers only re-read monotonic
//  counters, so there is no lock; 8-byte counters are atomic on x64. The producer stamps
//  `pub_qpc`, then releases `pub_seq`; the consumer stamps `presented_qpc`, then releases
//  `presented_seq`. A reader that sees the sequence is guaranteed to see its timestamp.
// ============================================================================
inline constexpr const wchar_t* kDfSyncName = L"Local\\mgpu_df_sync_v1";
inline constexpr uint32_t kDfSyncMagic   = 0x59534644u;   // 'DFSY'
inline constexpr uint32_t kDfSyncVersion = 1u;
inline constexpr uint32_t kDfSyncBytes   = 4096u;         // one page
inline constexpr uint32_t kDfHistBins    = 64u;           // log2(us) buckets

// The three cross-boundary links that are actually measurable (see HANDOFF §9.6).
inline constexpr uint32_t kDfLinkPubSeen    = 0;   // producer published -> we noticed
inline constexpr uint32_t kDfLinkPresentAck = 1;   // consumer presented -> producer resumed
inline constexpr uint32_t kDfLinkGpuDone    = 2;   // producer's copies retired -> our wait returned
inline constexpr uint32_t kDfLinkCount      = 3;

// log2(us) bucket, shared so both sides report the same number.
inline uint32_t df_hist_bin(uint64_t us)
{
    uint32_t b = 0;
    uint64_t v = us;
    while (v > 1u && b + 1u < kDfHistBins) { v >>= 1; ++b; }
    return b;
}

struct alignas(64) DfLinkHist
{
    uint64_t count;
    uint64_t sum_us;
    uint32_t max_us;
    uint32_t _pad;
    uint32_t hist[kDfHistBins];   // bin b covers [2^b, 2^(b+1)) us
    inline void add(uint64_t us)
    {
        ++count;
        sum_us += us;
        if (us > max_us) { max_us = static_cast<uint32_t>(us > 0xFFFFFFFFull ? 0xFFFFFFFFull : us); }
        ++hist[df_hist_bin(us)];
    }
    // Percentile in us (bucket lower bound): coarse by construction, enough to tell
    // us from ms - which is the whole point.
    inline uint32_t pct(double p) const
    {
        if (count == 0) { return 0; }
        const uint64_t want = static_cast<uint64_t>(p * static_cast<double>(count));
        uint64_t acc = 0;
        for (uint32_t b = 0; b < kDfHistBins; ++b) {
            acc += hist[b];
            if (acc >= want && hist[b] != 0) { return 1u << (b < 31u ? b : 31u); }
        }
        return 1u << 31;
    }
};

inline constexpr uint32_t kDfSyncCapPubRing = 1u;   // v0.1.11: per-publication ring is live
inline constexpr uint32_t kDfPubRingSlots   = 8u;
// v0.1.99: `DfSync::cap.valid` 的 magic。生产者第一次写出能力区间时置它；
// 消费者看到它才相信 cap（老 producer 不写 -> 退回 probe/median，行为不变）。
inline constexpr uint32_t kDfSyncCapability = 0x50414344u;   // 'DCAP'
// v0.1.118：`DfSync::pace.valid` 的 magic（面板网格时钟）
inline constexpr uint32_t kDfPaceClockValid = 0x434C4350u;   // 'PCLK'
// v0.1.148：DfPaceClock::state
inline constexpr uint32_t kDfStateRun     = 0u;   // 持续态（k 已应用、反压开、不采集）
inline constexpr uint32_t kDfStateMeasure = 1u;   // 测量窗（k=1、反压关、只在此态采集 w）
inline constexpr uint32_t kDfState1x      = 2u;   // 直通（菜单/加载）

// v0.1.99：**生产端能力区间**（冻结候选，见 docs/design/CAPABILITY_INTERVAL.md）。
//
// 为什么改成区间：能力在闭环里不可无偏观测（R54）。探针要放开 credit 换样本，代价是
// 4% 占空比的节流扰动；而"每帧 GPU 忙时"对 credit 免疫（节流只让 GPU 在帧间空转，
// 帧内工作量不变）。所以：
//   lo = 1e6 / period_p50   交付率。未节流时 == 能力（限帧 / CPU 受限 / 游戏自己不变）
//   hi = 1e6 / busy_p50     每帧忙时反推的上界。GPU 满载时 hi == lo
// 两者满足 I2（busy <= period => hi >= lo），消费者据此得到档位区间
// 决策只读 **work_p50**（见 040 df_k_from_w）；lo/hi/bind 保留给 metrics 与诊断。
//
// 写入纪律：生产者写全部字段，**最后**写 gen；消费者读 gen -> 字段 -> gen 必须一致。
// 每秒最多更新一次，独占一条 cache line（alignas(64)）。
struct alignas(64) DfCapability
{
    uint32_t valid;            // kDfSyncCapability = 这个块有效
    uint32_t gen;              // 每次更新 +1（最后写）
    uint32_t qpc_ms;           // 发布时的 producer QPC 毫秒（消费者算 age）
    uint32_t bind;             // 0 未知 / 1 GPU 满载 / 2 CPU-or-engine / 3 限帧或 vsync
    uint32_t lo_hz_x100;       // 1e6 / period_p50
    uint32_t hi_hz_x100;       // 1e6 / busy_p50（0 = 无忙时样本）
    uint32_t busy_p50_us;      // 每帧 GPU 忙时中位（含我们自己的拷贝）
    uint32_t busy_p90_us;      // 稳定性（尖峰=场景变重/流送）
    uint32_t period_p50_us;    // 交付间隔中位
    uint32_t jitter_us;        // period p90-p50
    uint32_t samples;          // 本窗样本数
    uint32_t wait_frac_pct;    // credit 等待 >0.5ms 的帧占比（"我们在节流"）
    uint32_t backlog_frac_pct; // 队列有积压的帧占比（GPU 饱和的旁证）
    uint32_t conf_pct;         // 0..100 置信度（样本数 × 抖动 × 分类）
    // v0.1.137：**"自由样本环 / 自由速率"已删除**。决策只读 work_p50（每帧 GPU 工作，
    // 对 credit 免疫），下面的 k_measured/settled_ms 只表示"这个窗口是不是同一档"。
    uint32_t k_measured;       // throttled 环对应的 credit k
    uint32_t settled_ms;       // 该 k 的窗口已积累时长（0 = 无 throttled 样本）

    // ---- v0.1.116：把"等待"从"工作"里分离（3 个时间戳）-----------------------
    // 节流是我们自己插进游戏 Present 路径的阻塞，而帧尾时间戳以前落在它**之后**，
    // 于是 busy == period，`1000/busy` 只是我们自己的目标（96_cap 实测 k=4 时
    // busy=33.1 / period=33.3）。现在改成两个标记：
    //   endw    = Present 入口、任何等待**之前**  -> work = endw - begin
    //   present = 等待结束、真正 Present 之前       -> wait = present - endw
    //   outside = period - work - wait             （CPU 渲染 + flip）
    // 恒等式 work + wait + outside == period 是消费者每秒的自检项。
    // 这样 `work` 在节流下依然可测（节流只增加 wait，不增加 work）。
    uint32_t work_p50_us;      // 每帧**纯渲染工作**中位（不含我们的等待）
    uint32_t wait_p50_us;      // 每帧我们加的等待中位
    uint32_t outside_p50_us;   // 帧外时间中位（period - work - wait）
    uint32_t work_n;           // 本窗 work/wait 样本数
    // v0.1.120：决策用 mean（服务率）与 p95（余量）—— p50 在右偏分布下会低估能力。
    uint32_t work_mean_us;
    uint32_t work_p95_us;
};
inline constexpr uint32_t kDfCapBindUnknown = 0;
inline constexpr uint32_t kDfCapBindGpu     = 1;
inline constexpr uint32_t kDfCapBindCpu     = 2;
inline constexpr uint32_t kDfCapBindLimiter = 3;

// v0.1.77: `DfSync::fg_valid` 的 magic。producer 在第一次写游戏侧 FG 门控时才置它，
// 消费者看到它才相信 fg_enabled（老 producer 不写 -> 退回停发推断）。
inline constexpr uint32_t kDfFgFlagValid    = 0x4E474646u;   // 'FFGN'

// ----------------------------------------------------------------------------
// V21d / 2026-12-22：**GPU 帧忙时探针块**（fakerFG 进程内探针写；消费者读）
//   独立 cache line + 自己的 gen（避免和 producer 的 cap.gen 交叉）。
//   busy_*_us：逐提交 (before,after) timestamp 求和（= 帧 GPU 渲染耗时，不含提交间隙/限帧等待）
//   wall_p50_us：同一窗口的 Present 间隔中位（用于 GPU-bound 判定：busy_p90 ≥ 0.85·wall）
//   写入纪律：先写全部字段，最后 InterlockedIncrement(gen)。消费者 gen 双读一致才用。
// ----------------------------------------------------------------------------
struct alignas(64) DfGpuBusy
{
    uint32_t valid;            // kDfGpuBusyValid
    uint32_t gen;              // 发布计数（最后写，Interlocked）
    uint32_t qpc_ms;           // 发布时刻 GetTickCount64()
    uint32_t frames;           // 本统计窗口帧数（≤128）
    uint32_t busy_p50_us;
    uint32_t busy_p90_us;
    uint32_t wall_p50_us;
    uint32_t intercepts_p50;
    uint32_t window_ms;
    uint32_t _pad[7];
};
inline constexpr uint32_t kDfGpuBusyValid = 0x42554744u;   // 'DGUB'

// ----------------------------------------------------------------------------
// ★ 2026-12-24（渲染卡成本模型）：producer 在渲染卡上的每帧成本
//   render_cost = cpu_avg_us (rec+sub CPU busy) + enc_sum_us (MV+DP+colour GPU encode)
//   与 DfSync.gpu（仅游戏自己队列的 GPU busy）相加 = 渲染卡真实每帧成本 T_render。
//   写入纪律同 DfGpuBusy：先写字段，最后 InterlockedIncrement(gen)。
// ----------------------------------------------------------------------------
struct alignas(64) DfRenderCost
{
    uint32_t valid;            // kDfRenderCostValid
    uint32_t gen;              // 发布计数（最后写）
    uint32_t qpc_ms;           // 发布时刻 GetTickCount64 low32
    uint32_t frames;           // 本窗口样本数
    uint32_t cpu_avg_us;       // producer CPU busy（rec+sub）avg/frame
    uint32_t cpu_p95_us;       // 同窗 max CPU
    uint32_t enc_sum_us;       // MV+DP+colour GPU encode sum median/frame
    uint32_t enc_p90_us;       // encode sum p90
    uint32_t enc_wall_us;      // 三流并行 wall median（可 0）
    uint32_t enc_mv_us;
    uint32_t enc_dp_us;
    uint32_t enc_col_us;
    uint32_t _pad[4];
};
inline constexpr uint32_t kDfRenderCostValid = 0x43524552u;   // 'RERC'

// ----------------------------------------------------------------------------
// ★★ 2026-12-27：**每进程真实 GPU 忙时**（DXGK RunningTime；引擎无关）
//   fakerFG（游戏进程内）写：本进程每帧真实 GPU 时间（µs，全部 node 之和）。
//   与旧的 DfGpuBusy 区别：不看 ExecuteCommandLists 条数、不受我们的限帧等待影响；
//   自动 k 的供给/容量判据应当优先用它（旧的探针仅保留作诊断/兜底）。
//   写入纪律同前：先写字段，最后 InterlockedIncrement(gen)。
// ----------------------------------------------------------------------------
struct alignas(64) DfGpuOwn
{
    uint32_t valid;            // kDfGpuOwnValid
    uint32_t gen;              // 发布计数（最后写）
    uint32_t qpc_ms;           // 发布时刻 GetTickCount64() low32
    uint32_t frames;           // 本窗口帧数
    uint32_t p50_us;           // 本进程每帧 GPU 忙时 p50（µs）
    uint32_t p90_us;           // p90
    uint32_t last_us;          // 最近一帧
    uint32_t nodes;            // 参与的 node 数（诊断）
    uint32_t sample_hz;        // 本窗口采样数（≈游戏帧率；诊断）
    uint32_t _pad[7];
};
inline constexpr uint32_t kDfGpuOwnValid = 0x574F4744u;   // 'DGOW'

// ----------------------------------------------------------------------------
// V21e：短释放窗口测量（消费者 req=+1 → 生产者放开限帧 12 帧测原生 Present 间隔中位）
//   native_p50_us = 原生帧间隔（无我们的限帧等待）→ 消费者当 F_tail 供给证据。
// ----------------------------------------------------------------------------
struct alignas(64) DfReleaseProbe
{
    uint32_t req;              // 消费者递增请求
    uint32_t ack;              // 生产者回显
    uint32_t native_p50_us;    // 原生帧间隔中位（0=无效）
    uint32_t n;                // 样本数（<3 无效）
    uint32_t gen;              // 每次发布 Interlocked++（最后写）
    uint32_t qpc_ms;           // GetTickCount64
    uint32_t _pad[10];
};

struct alignas(64) DfSync
{
    // ---- cache line 0: header (written once per session) --------------------
    uint32_t magic;
    uint32_t version;
    uint32_t flavor;
    uint32_t generation;          // producer bumps when the transport is re-initialised
    uint32_t producer_pid;
    uint32_t consumer_pid;
    uint32_t _pad0[2];
    uint64_t producer_start_qpc;
    uint64_t _pad0b[3];           // pad line 0 to 64 bytes (member offsets are natural,
                                  // alignas(64) only aligns the struct itself)

    // ---- cache line 1: producer hot path -----------------------------------
    uint64_t pub_seq;             // release-published AFTER pub_qpc
    uint64_t pub_qpc;             // QPC ticks of that publication
    uint64_t gpu_done_qpc;        // QPC ticks when the previous copies retired
    uint64_t bp_wait_calls;
    uint64_t bp_timeout;
    uint64_t bp_pending_max;
    uint32_t bp_wait_us_ema;
    uint32_t bp_wait_us_max;
    uint64_t hb_producer_ms;

    // ---- cache line 2: consumer hot path -----------------------------------
    uint64_t presented_seq;       // release-published AFTER presented_qpc
    uint64_t presented_qpc;
    uint64_t copied_seq;
    uint64_t hb_consumer_ms;
    uint64_t _pad2[4];

    // ---- cache line 3: consumer request (~1/s, read by the producer) -------
    uint32_t flags;               // kDfFlagBackpressure
    uint32_t _reserved_queue;     // v0.1.160：queue_target 已删除（生产者不读）
    uint32_t k;
    uint32_t m;
    uint32_t target_out;
    uint32_t policy;
    // 2026-11-28（阶段 A）：发布侧**深度硬边界**。0 = 关闭（旧行为）。
    // 速率发牌允许积压 4-6 帧（实测 100-150 ms）；FSR3 的 FI swapchain 用
    // "Present 等上一帧的插值完成" 把领先量钉在 1 帧，这里用同样的结构约束。
    uint32_t kernel_depth;
    uint32_t _pad3[9];

    // ---- cache lines 4..: telemetry ---------------------------------------
    DfLinkHist link[kDfLinkCount];

    // ---- v0.1.11: per-publication samples (APPENDED; capability-gated) ------
    // 消费者用它把"自由速率"做到每帧（40-90 Hz）：f_free ≈ 1/(Δt_pub − wait)。
    // `wait_us` 是这一帧在 credit/深度门里等了多久 —— 把**我们加的等待**从发布间隔里
    // 减掉，剩下的就是游戏本来会用的帧时间。老生产者不写 caps，消费者自动退回
    // probe/median，所以这里不升 kDfSyncVersion（字段是追加的，偏移不变）。
    uint32_t pub_ring_caps;       // kDfSyncCapPubRing once the producer fills the ring
    uint32_t pub_ring_head;       // +1 per publication; producer writes it LAST (release)
    uint32_t pub_ring_slots;      // kDfPubRingSlots (forward compat)
    uint32_t _pad6;
    uint64_t pub_ring_qpc[kDfPubRingSlots];       // publication QPC ticks
    uint32_t pub_ring_wait_us[kDfPubRingSlots];   // this publication's credit/gate wait
    uint32_t pub_ring_seq_lo[kDfPubRingSlots];    // low 32 bits of the published seq

    // ---- v0.1.51: per-frame GPU completion span on the title's own queue -----
    // 生产者每次 Present 之后在同一条 D3D12 队列上落一个 timestamp(EndQuery+Resolve)，
    // GPU 执行到它时该帧的 GPU 工作已经结束。相邻两个 timestamp 之差 = **GPU 侧的帧周期**
    // （微秒，硬件计数器，与 QPC/PDH 都无关，也不经过任何窗口平均）。
    // 探针窗口（不反压）里它就是无删失的"卡能喂多少输入帧"。
    uint32_t gpu_frame_span_us;   // 相邻两次完成之差（0 = 不可用）
    uint32_t gpu_frame_gen;       // +1 per update（消费者据此判断是否是新的）
    uint32_t gpu_frame_freq_khz;  // GPU 时间戳频率（诊断）
    uint32_t gpu_frame_valid;     // 1 = 这一组字段有效

    // ---- v0.1.77: 游戏侧 FG 门控的显式广播 ----------------------------------
    // fakerFG 在 `slDLSSGSetOptions(mode=eOff)` 时调用 producer 的 set_game_fg(0)；
    // producer 在**每次发布**时把它置 1（发布本身就是“FG 在跑”的证据）。
    // `fg_valid` 是一个 magic：老 producer（v4 及以前）从不写它，消费者据此退回
    // “停发 > gate_ms”的推断 —— 行为与 0.1.76 完全一致，不升 kDfSyncVersion。
    uint32_t fg_enabled;          // 1 = 游戏 DLSS-G 打开；0 = 关闭（菜单/加载/设置）
    uint32_t fg_epoch;            // +1 per change（consumer 可据此做边沿/诊断）
    uint32_t fg_valid;            // kDfFgFlagValid once a producer actually writes it
    uint32_t _pad7;

    // ---- v0.1.99: 生产端能力区间（追加；`cap.valid` 是能力位）-----------------
    // 见上面 DfCapability 的说明。老 producer 不写 -> valid 为 0 -> 消费者退回旧路径。
    DfCapability cap;

    // ---- v0.1.118: **面板网格时钟**（消费者发布，生产者用它做绝对节拍）---------
    // 槽位信用（presented_seq）是"消费确认"事件，不是时钟：实测它既会以 145/s
    // 前进（轻档位超供）也会停在 5/s（消费者停顿）—— 速率的权威只能是面板。
    // 这里发布两个 QPC 数：一个刷新周期 + 一个 vblank 相位锚点。生产者据此算
    //     due = phase + n x k x period            （绝对网格，零漂移）
    // 只在模式/显示器变化或重同步时 gen++（生产者据此重锚）。
    struct alignas(8) DfPaceClock
    {
        uint64_t qpc_period;        // 一个刷新的 QPC 单位数（DWM qpcRefreshPeriod）
        uint64_t qpc_phase;         // 最近一次 vblank 的 QPC 时刻（锚点）
        // v0.1.134：由消费者用**自己的 Present 序列**（相邻新批次的 QPC 差，16 点中位）
        // 填好 —— 这是"网格有没有真的落到面板上"的自检，也是降档验收的输出证据。
        // 旧实现每 500 ms 采一次 presented_qpc，采到的是采样间隔本身（恒 0）。
        uint64_t measured_batch;    // 批间距中位（µs，0 = 样本不足）
        uint32_t valid;             // kDfPaceClockValid
        uint32_t gen;               // 每次重锚 +1
        uint32_t k_target;          // v0.1.120：网格用的目标倍率（0 = 用 k）；两段式升档
        // v0.1.160：`in_flight_max`（Little 定律）已删除 —— 它会成为唯一限定输入
        // 速率的东西，把 credit 网格旁路掉（真机 00:20 的双吸引子）。
        // v0.1.171：标称（最大）刷新率。生产者用它**本地推导** vblank，
        // 完全不读 DWM/VRR —— 渲染卡的供给速率只由 k 和这个常数决定。
        uint32_t refresh_hz;
        // v0.1.127：换档世代。变化一次 = 生产者必须重锚网格（不要靠"落后 2 拍"才发现）
        uint32_t shift_gen;
        // v0.1.148：**消费者唯一拥有的时态**（生产者只读）。
        //   0 = RUN     持续态：k 已应用、反压开、**不采集**
        //   1 = MEASURE 测量窗：k=1、反压关、**只在这个态采集 w**
        //   2 = 1X      直通态：k=1、反压关、不采集
        // 旧写法靠"k != 1 就采集"这种**值判断** + wait%/samples/settled 四个推断凑采样
        // 有效性，结果是 22:04 那轮 `wait` 冻结、环没清、三次窗口全失败。
        uint32_t state;
        // v0.1.173：**生效档位**与 state 同版本发布（都受 pace.gen 保护）。
        // 之前 k 在 DfSync 根上单独写，生产者读到"新 state + 旧 k"会让换档那一拍
        // 用旧倍率跑一个网格 tick。现在生产者对 (state, k) 做同一次 gen 双读。
        uint32_t k;
    } pace;

    // ---- v0.1.18x（2026-12-13）：**限帧器专用 k** 与 **全程输出上限** ------------------
    //   反压契约字段（消费者写、生产者读），见 docs/rewrite/33_ROLE_SESSION_CONTROL_PLANE.md：
    //   · df_lim_k   升 k 之前的"预限帧"目标：限帧器用它算 fg_tick/cap_tick（0 = 回退 pace.k）。
    //                消费者在 MEASURE/1X 期间只改它、不动库，避免每次开关都重建 XeFG 资源。
    //   · cap_max_hz 会话常量（面板/限帧 Hz，0 = 关）：任意状态（含 1X/菜单）输出都 ≤ 它，
    //                限帧器用它派生 cap = cap_max_hz / k，防止 k·in > cap 的超供。
    //   追加在末尾 ⇒ 已有字段偏移不变，按本文件既有约定**不升 kDfSyncVersion**。
    uint32_t df_lim_k;
    uint32_t cap_max_hz;

    // ---- v0.1.18x：**回压/信用**与**会话握手**字段（同样追加在末尾，偏移不变）--------
    //   · cred_*：credit 门的实时状态（消费者写、生产者读）—— 这就是"双卡链路回压"的
    //     观测面：flags(开/关) / inflight(在飞) / stall(被门挡住的次数) / wait_us(累计等待)。
    //   · df_presented_*：消费者已呈现的序号与 QPC（从 mailbox 挪进来，便于一次读全）。
    //   · hs_*：会话握手（消费者发 req/action/k_init，生产者回 ack）。
    uint32_t df_credit_flags;
    uint32_t df_credit_inflight;
    uint32_t df_credit_stall;
    uint32_t df_credit_wait_us;
    uint64_t df_presented_seq;
    uint64_t df_presented_qpc;
    uint32_t hs_req;
    uint32_t hs_ack;
    uint32_t hs_action;
    uint32_t hs_k_init;

    // ---- 传输协议协商（消费者写请求，生产者回 ack；追加在末尾，偏移不变）--------
    //   tp_req   = magic ^ generation（消费者每次变更 +1；0 = 未请求）
    //   tp_ack   = 生产者应用后回显 tp_req
    //   tp_state = kTpState{0=pending,1=applied,2=rejected}
    //   tp_layout_gen：生产者每次因协议重建布局 +1（消费者据此重开槽）
    uint64_t tp_req;
    uint64_t tp_ack;
    uint32_t tp_kind;
    uint32_t tp_mv_lane;
    uint32_t tp_dp_lane;
    uint32_t tp_ui_lane;
    uint32_t tp_mv_pct;
    uint32_t tp_slots;
    uint32_t tp_flags;
    uint32_t tp_crc;
    uint32_t tp_state;
    uint32_t tp_layout_gen;
    uint32_t _pad_tp[2];

    // ---- 传输计划（按流：MV / Depth / UI 各自协议+参数；消费者写、生产者回 ack）----
    //   生产者**不**预设任何传输：tp_plan_req==0 时它不创建任何槽/编解码资源。
    uint64_t tp_plan_req;         // (consumer_pid << 32) | generation
    uint64_t tp_plan_ack;
    uint32_t tp_plan_state;       // kTpState{0 pending,1 applied,2 rejected}
    uint32_t tp_plan_gen;         // 生产者每次应用 +1
    uint32_t tp_plan_count;       // = 4 (mv/dp/ui/colour)
    uint32_t tp_plan_version;     // kPlanVersion
    uint32_t tp_s_proto[4];
    uint32_t tp_s_impl[4];
    uint32_t tp_s_w[4];
    uint32_t tp_s_h[4];
    uint32_t tp_s_pct[4];
    uint32_t tp_s_slots[4];
    uint32_t tp_s_flags[4];
    uint32_t tp_plan_crc;
    // ---- 配对协议（versioned PairProtocolSpec；消费者写，生产者按它交互）----
    uint32_t tp_pair_version;     // PairProtocolSpec.version
    uint32_t tp_pair_proto;       // 1=v1(marker/timestamp) 2=v2(WGC-anchor/watermark)
    uint32_t tp_pair_flags;       // kPairFlag*
    uint32_t tp_pair_miss;        // kMissDrop / kMissReanchor
    // 2026-12-20: FG 输入车道 / 插帧模型（消费者在 TransportPlan 中选定，经 plan 下发）
    uint32_t tp_fg_lane;          // 0=auto(SL优先) 1=SL tag 2=NGX DLSSG 3=upscaler(DLSS-SR)
    uint32_t tp_fg_model;         // 0=auto 1=mfg_port(15->16) 2=keep2x

    // ★ V21e：GPU 帧忙时探针块 + 短释放窗口（追加末尾，偏移不变）
    DfGpuBusy gpu;
    DfReleaseProbe probe;

    // ---- 2026-12-23 P1.1：自适应 lead 反馈（消费者写、生产者读；追加末尾，偏移不变）----
    //   phase_pub_age_p50_us = 最近 32 帧 pub_age（publish→acquire）中位（µs）≈ Δfence+poll；
    //   producer 用 lead = p50 + margin 动态设"发布提前量"。phase_gen 代次保护（先写字段再 ++）。
    uint32_t phase_pub_age_p50_us;
    uint32_t phase_pub_age_n;
    uint32_t phase_gen;
    uint32_t phase_ready_lead_p50_us;   // 最近 32 批 (批起点 − 槽提交 readyUs) 中位（µs）：实际提交提前量
    uint32_t phase_ready_n;
    // 2026-12-23：独立 fence 探针反馈（consumer 探针线程写，无排队污染）：
    //   phase_fence_p50_us = 最近 32 帧 (槽 fence 完成 − publish qpc_us) 中位 ≈ Δfence
    uint32_t phase_fence_p50_us;
    uint32_t phase_fence_p90_us;
    uint32_t phase_fence_n;
    uint32_t phase_fence_gen;
    // ★ 2026-12-24：渲染卡 producer 成本（追加末尾，偏移不变）
    DfRenderCost render;
    // ★★ 2026-12-27：DXGK 每进程真实 GPU 忙时（追加末尾，偏移不变）
    DfGpuOwn gpu_own;
};

static_assert(sizeof(DfSync) <= kDfSyncBytes, "DfSync must fit in one 4 KiB page");
static_assert(offsetof(DfSync, pub_seq)       == 64,  "producer counters need their own line");
static_assert(offsetof(DfSync, presented_seq) == 128, "consumer counters need their own line");
static_assert(offsetof(DfSync, flags)         == 192, "consumer request needs its own line");
static_assert(offsetof(DfSync, link)          == 256, "telemetry starts after the request line");

} // namespace mgpu
