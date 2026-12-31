#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>     /* Fase 22b: std::fabs in the vtx_audit clip candidates */
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <switch.h>   /* Fase 120: appletGetOperationMode (OUTPUT RESOLUTION) */
#include <ctime>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>   /* Fase 22: __crc32d for config/vtx_audit */
#endif

extern "C" int mgs_tex_cache_small(void);   /* Fase 41: gx/texture.c, config/tex_cache_small */
extern "C" {
#include "gfx/gpu.h"
#include "gx/ab.h"   /* Fase 8: A/B phase (mgs_ab_phase) and draw-drop counters */
#include "gx/gpuv.h" /* Fase 30g-1: index generation of the per-primitive path; 30g-2: XF image layout, LIT byte */
int mgs_raster_gpu_clip_mode(void);   /* raster.c: 0 CPU clip (default), 1/2 GPU */
}
#include "host/mgs_step.h"   /* Fase 8: per-thread "where am I" for the menu watchdog */
#include <sys/stat.h>
#include <lmnx/cache_format.hpp>
#include <lmnx/cache_paquete.hpp>
#include <lmnx/native_gfx.hpp>
#include "gpu_shaders.hpp"
#include "tev_shadergen.h"
#include "mgs_saltynx.h"   /* Fase 122: overlay FPS/RES block */
#include <span>

using namespace plume;
using namespace lmnx::gfx;

/* Submission sequence helpers defined in the local LM-NX snapshot
 * (native_gfx.cpp), not declared in its header. One ordered queue: when
 * submission N has finished, every earlier one has too. */
namespace lmnx::gfx {
uint64_t envioActual();
void esperarEnvio(uint64_t secuencia);
bool envioTerminado(uint64_t secuencia);   /* FASE 197: nonblocking */
void fijarInvalidacion(uint32_t alEnviar, uint32_t porDibujo);   /* Fase 17 */
void fijarFase18(uint32_t banderas);   /* Fase 18: 1 desc_barrier, 2 desc_persist, 4 never_free (descriptor tables), 8 fix_desc_l2 (Fase 19) */
void estadoFase18(uint64_t* seis);     /* Fase 18/19: six counters, see native_gfx.cpp g_estado18 */
void fijarFase20(uint32_t banderas);   /* Fase 20: 1 dbg_prim_barrier */
void fijarIntervaloPresentacion(uint32_t n);   /* Fase 37i-b: display refreshes per picture */
void estadoFase20(uint64_t* tres);     /* Fase 20: prim barriers, draws with vertex buffers, draws with pulling */
}
namespace plume { uint64_t Deko3DRtReadSyncs(); }   /* Fase 19: plume_deko3d_commands.cpp, barriers of fix_rt_read_* */
/* Fase 22b (config/vtx_audit): plume_deko3d_commands.cpp, CRC32 of each command list's command memory at submission
 * and when the list is begun again. Stats: submissions CRC'd, checked, changed, nanoseconds spent (cumulative). */
namespace plume { void Deko3DCmdAuditSet(bool on); void Deko3DCmdAuditStats(uint64_t* four); void Deko3DRastRebindSet(bool on); }

/* PHASE 3a (22/11/2026). What changed here, and why:
 *
 *  - ONE UPLOAD RING instead of a fresh GPU buffer per batch. Every batch
 *    used to allocate a vertex buffer and a TEV uniform buffer of its own
 *    (two allocations, two frees after the fence, and the memory held by up
 *    to sixteen submissions in flight). The ring is three segments, one per
 *    frame in flight; a segment is reused only after the submission that
 *    last wrote it has finished (esperarEnvio on its recorded sequence).
 *
 *  - CONSECUTIVE BATCHES SHARE ONE RENDER PASS. Each batch was its own
 *    Paso, i.e. its own framebuffer bind and attachment barriers. Draws are
 *    now appended to the open pass while nothing else (an upload, a copy)
 *    has been recorded in between.
 *
 *  - EFB COPIES STAY ON THE GPU IN EVERY FORMAT. A conversion pass renders
 *    what the texture unit would decode from the encoded copy into an RGBA8
 *    texture that belongs to the copy's DESTINATION ADDRESS and is reused by
 *    the next copy there. Before, only RGBA8 stayed on the GPU, and it filed
 *    a brand-new texture per copy under a key that includes the copy serial:
 *    old copies lingered in the cache - the GPU memory growth.
 *
 *  - THE EXTERNAL FRAMEBUFFER IS A GPU TEXTURE, presented through the deko3d
 *    swapchain. No readback, no YUV encode, no CPU scaling.
 *
 *  - Textures are resolved (uploaded) when a batch STARTS, while the texel
 *    pointer the rasteriser handed over is still valid, not at flush time
 *    when the CPU texture cache may already have recycled it.
 *
 * Every entry point takes s_lock: the guest thread draws and copies, the
 * presenter (main) thread presents, and both record into the same device. */

namespace {
constexpr unsigned kPipeSlots = 128;  // LRU-evicted when full (Fase 5a); Fase 27: 64 -> 128 (xf_gpu x cull states)
constexpr unsigned kTextureSlots = 2048;   // Fase 41: maximum (was 256); s_tex_limit is the count in force
constexpr unsigned kTexIndex = 4096;
// Fase 41: the byte budget is s_tex_budget (384 MiB; 96 MiB with config/tex_cache_small)
constexpr unsigned kSamplerSlots = 18;
constexpr unsigned kBatchMax = 65536;
constexpr unsigned kSubmitEvery = 64;   // batches per submission inside a frame
constexpr unsigned kRingSegs = 3;
constexpr uint64_t kRingSegBytes = 16ull << 20;
constexpr unsigned kCopySlots = 48;
constexpr unsigned kXfbSlots = 6;   // Fase 7: ring, not one slot per address

struct PipeSlot { MgsGpuState state{}; RefPipeline pipe; uint64_t used = 0; };
/* Fase 10: w/h kept so a key hit on a texture of another shape is caught
 * (counted in s_tex_collisions, treated as a miss). */
struct TextureSlot { uint64_t key = 0, used = 0, bytes = 0; RefTextura texture; unsigned w = 0, h = 0; };
uint64_t s_tex_collisions = 0;
struct CopySlot { uint32_t dest = 0; uint64_t key = 0, used = 0; unsigned w = 0, h = 0; RefTextura texture; };
/* Fase 7: one entry of the XFB ring. `serial` is assigned in copy order on the
 * GX worker; 0 = not holding a finished copy (free, or being written). */
struct XfbSlot { uint32_t dest = 0; unsigned w = 0, h = 0; uint64_t used = 0; uint64_t serial = 0; RefTextura texture; };

std::recursive_mutex s_lock;
std::unique_ptr<Contexto> s_context;
RefTextura s_colour, s_depth, s_white, s_overlay;
std::array<PipeSlot, kPipeSlots> s_pipes{};
std::array<TextureSlot, kTextureSlots> s_textures{};
std::array<uint16_t, kTexIndex> s_tex_idx{};   // Fase 41: slot + 1 by key hash, 0 = empty
unsigned s_tex_limit = kTextureSlots, s_tex_free_hint = 0;
uint64_t s_tex_budget = 384ull << 20;
std::array<CopySlot, kCopySlots> s_copy_slots{};
constexpr unsigned kPalSlots = 8;   /* Fase 35 */
struct PalSlot { uint32_t dest = 0; unsigned fmt = 0, w = 0, h = 0; uint64_t key = 0, used = 0; RefTextura texture; };
std::array<PalSlot, kPalSlots> s_pal_slots{};
RefPipeline s_pal_pipe; bool s_pal_pipe_failed = false;
uint64_t s_pal_conv = 0, s_pal_fail = 0, s_pal_hits = 0, s_pal_evict = 0, s_pal_ns = 0;
std::array<XfbSlot, kXfbSlots> s_xfb_slots{};
/* Fase 7 XFB ordering state. s_xfb_mu guards the XfbSlot fields and the values
 * below; it is only ever held for a few instructions (the game thread's bind
 * takes it WITHOUT s_lock so it never waits behind a GX batch). Lock order:
 * s_lock, then s_xfb_mu. */
std::mutex s_xfb_mu;
uint64_t s_xfb_serial = 0;          // last serial handed out (GX worker)
uint64_t s_xfb_bound = 0;           // serial the game asked to display (0 = none)
uint32_t s_xfb_bound_dest = 0;
uint64_t s_xfb_shown = 0;           // serial last put on screen
int s_xfb_shown_idx = -1;           // ring index of that texture
int s_xfb_legacy = -1;              // config/xfb_legacy, read once
struct XfbStats { uint64_t shown = 0, fresh = 0, repeats = 0, backwards = 0, skipped = 0;
                  uint64_t last_ns = 0, max_gap_ns = 0, t0_ns = 0; } s_xfb_stats;
std::array<RefSampler, kSamplerSlots> s_samplers{};
RefSampler s_default_sampler, s_point_clamp;
RefPipeline s_copy_pipe;
bool s_copy_pipe_failed = false;
RefPipeline s_copy_depth_pipe;        /* Fase 13 */
bool s_copy_depth_pipe_failed = false;
Paquete s_pending;
std::vector<MgsGpuVertex> s_batch;
std::array<MgsGpuBind, MGS_GPU_TEX_UNITS> s_batch_binds{};
std::array<RefTextura, MGS_GPU_TEX_UNITS> s_batch_tex{};
std::array<RefSampler, MGS_GPU_TEX_UNITS> s_batch_smp{};
MgsGpuState s_batch_state{};
MgsGpuTev s_batch_tev{};
uint64_t s_batch_tev_key = 0;
bool s_batch_has = false, s_batch_tev_has = false;
/* Fase 14: GX scissor on the GPU path. s_sc_req is what the rasteriser asked
 * for (set before each triangle), s_batch_sc the box of the batch being
 * built, s_draw_sc the box draw_keyed applies (null = whole target).
 * s_sc_pass/s_sc_val: the pass that last got a Scissor command and its box,
 * so a run of draws with one box records it once. Values are x0,y0,x1,y1. */
int s_sc_req[4] = {0, 0, 0x7FFF, 0x7FFF};
int s_batch_sc[4] = {0, 0, 0x7FFF, 0x7FFF};
const int* s_draw_sc = nullptr;
const Paso* s_sc_pass = nullptr;
int s_sc_val[4] = {0, 0, 0, 0};
int s_sc_cfg = -1;
uint64_t s_sc_cut_batches = 0, s_sc_commands = 0;
std::atomic<bool> s_window{false};
bool s_presented_gpu = false;
unsigned s_w = 0, s_h = 0, s_since_submit = 0;
uint64_t s_frames = 0, s_readbacks = 0, s_bytes = 0, s_copies = 0;
uint64_t s_tris = 0, s_flushes = 0, s_uploads = 0, s_cache_hits = 0;
uint64_t s_ns_submit = 0, s_n_submit = 0, s_ns_fence = 0, s_n_fence = 0;
uint64_t s_passes = 0, s_texture_clock = 0, s_texture_bytes = 0, s_ns_ring_wait = 0;
const char* s_driver = "deko3d (off-screen)";

/* ==== Fase 49: render cost cuts (docs/fase49-receita-render.md). Every item is ON by default; each has an opt-out file in
 * sdmc:/switch/MGSTTS/config (and an env var), read once in init_device:
 *   no_gpuv_rec_dedup (MGS_NO_GPUV_REC_DEDUP)   A1  identical raw records of one batch share one slot
 *   no_zc_merge_eager (MGS_NO_ZC_MERGE_EAGER)   A3  zero-copy ranges merged on insertion, no std::sort of a sorted list
 *   no_gpu_lock_chunk (MGS_NO_GPU_LOCK_CHUNK)   A4  s_lock taken once per ring chunk by the render thread (display.c)
 *   no_async_submit   (MGS_NO_ASYNC_SUBMIT)     B   Contexto::ejecutar of execute_pending runs on a core-0 worker
 * (A2, the texture memo by state, lives in raster.c: no_tex_memo_state.) */
bool f49_off(const char* env, const char* file)
{
    if (std::getenv(env)) return true;
    FILE* f = std::fopen(file, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}
struct F49Cfg { bool read = false, rec_dedup = true, zc_merge = true, lock_chunk = true, async = true, zc_defer = true, lazy_seq = true; } s_f49;
struct F49Ctr { uint64_t rec_dedup = 0, zc_in = 0, zc_out = 0, lock_chunks = 0; } s_f49c;   /* s_lock held */
void f49_cfg_read()
{
    if (s_f49.read) return;
    s_f49.read = true;
    s_f49.rec_dedup  = !f49_off("MGS_NO_GPUV_REC_DEDUP", "sdmc:/switch/MGSTTS/config/no_gpuv_rec_dedup");
    s_f49.zc_merge   = !f49_off("MGS_NO_ZC_MERGE_EAGER", "sdmc:/switch/MGSTTS/config/no_zc_merge_eager");
    s_f49.lock_chunk = !f49_off("MGS_NO_GPU_LOCK_CHUNK", "sdmc:/switch/MGSTTS/config/no_gpu_lock_chunk");
    s_f49.async      = !f49_off("MGS_NO_ASYNC_SUBMIT",   "sdmc:/switch/MGSTTS/config/no_async_submit");
    s_f49.zc_defer   = !f49_off("MGS_NO_ZC_DEFER",       "sdmc:/switch/MGSTTS/config/no_zc_defer");
    s_f49.lazy_seq   = !f49_off("MGS_NO_LAZY_SEQ",       "sdmc:/switch/MGSTTS/config/no_lazy_seq");
    std::fprintf(stderr, "[fase197] lazy-seq %s (no_lazy_seq): a ring / matrix segment boundary no longer waits for the submit worker\n",
                 s_f49.lazy_seq ? "ON" : "off");
    std::fprintf(stderr, "[fase95] zc-defer %s (no_zc_defer): zero-copy cache clean once per GPU submit, not per batch\n",
                 s_f49.zc_defer ? "ON" : "off");
    std::fprintf(stderr, "[fase49] rec-dedup %s (no_gpuv_rec_dedup), zc-merge-eager %s (no_zc_merge_eager), lock-chunk %s "
                 "(no_gpu_lock_chunk), async-submit %s (no_async_submit)\n", s_f49.rec_dedup ? "ON" : "off",
                 s_f49.zc_merge ? "ON" : "off", s_f49.lock_chunk ? "ON" : "off", s_f49.async ? "ON" : "off");
}


/* The ring. */
RefBuffer s_ring;
uint8_t* s_ring_cpu = nullptr;
struct SeqTok { uint64_t seq = 0, pkt = 0; };   /* FASE 197: pkt != 0 = the sequence after async packet number pkt, not read yet */
std::array<SeqTok, kRingSegs> s_ring_seq{};
unsigned s_ring_seg = 0;
uint64_t s_ring_off = 0;

/* Fase 30g-1/30g-2: matrix versions. Entry e = an XF image (gpuv.h layout, 768 words; only the first 256 without
 * gpuv_light) at byte e * 3072 of s_mtx, bound whole as storage buffer 2 of every gpuv draw. kMtxSegs segments of kMtxSegEntries entries; a segment is
 * reused only after the submission that last read it has finished (its sequence), exactly like the upload ring:
 * leaving a segment flushes the open batch and submits first, so every draw that can name its entries is
 * covered by the recorded sequence. */
constexpr unsigned kMtxSegs = 4, kMtxSegEntries = 512, kMtxEntryBytes = 3072;   /* Fase 30g-2: 1 KiB -> 3 KiB */
constexpr uint64_t kMtxBytes = uint64_t(kMtxSegs) * kMtxSegEntries * kMtxEntryBytes;   /* 6 MiB, entries < 2048 */
static_assert(kMtxEntryBytes == GPUV_XF_WORDS * 4u, "XF entry");
static_assert(kMtxSegs * kMtxSegEntries <= 2048u, "entry index in bits 0-10 of a_idx");
RefBuffer s_mtx;
uint8_t* s_mtx_cpu = nullptr;
std::array<SeqTok, kMtxSegs> s_mtx_seq{};
unsigned s_mtx_seg = 0, s_mtx_off = 0, s_mtx_cur = 0;
uint32_t s_mtx_gen = 0;
bool s_mtx_have = false, s_mtx_failed = false;
/* Fase 30g-2: CPU copy of the last version published (dedup compares with this, never with the upload memory). */
alignas(16) uint32_t s_xf_last[GPUV_XF_WORDS] = {};
unsigned s_xf_last_words = 0;
struct GpuvStats { uint64_t batches = 0, draws = 0, lost = 0, fl_state = 0, fl_hdr = 0, fl_full = 0, fl_mtx = 0,
                   versions = 0, seg_adv = 0, mtx_wait_ns = 0, vtx_bytes = 0, idx_bytes = 0,
                   fl_map = 0, dedup = 0, xf_bytes = 0; } s_gv;   /* Fase 30g-2: the last three */
/* Fase 30g-1: the open gpuv batch's CPU staging (copied once into the ring at the flush). */
constexpr unsigned kGvMaxVerts = 65536, kGvMaxIdx = 3u * 65536u;
std::vector<uint8_t>  s_gv_vtx;    /* resize(kGvMaxVerts * 76) once (76 = largest 30g-1 stride; LIT primitives
                                    * larger than MGS_GPUV_STAGE_BYTES are lit on the CPU by raster.c) */
std::vector<uint16_t> s_gv_idx;    /* resize(kGvMaxIdx) once */
bool s_gv_open = false;            /* the open batch (s_batch_has) is a gpuv batch */
unsigned s_gv_nvtx = 0, s_gv_nidx = 0, s_gv_stride = 0;
uint64_t s_gv_vbytes = 0;
alignas(16) float s_gv_hdr[20] = {};   /* Fase 30g-2: 16 header floats + the output map word (uvec4 at 64) */
uint32_t s_gv_hdr_gen = 0;
uint32_t s_gv_map = 0;                 /* Fase 30g-2: the open LIT batch's output map (0 otherwise) */
/* Fase 30g-3: the open RAW batch's staging: stream bytes (V), array windows (A), primitive records (R). Copied into the
 * ring at the flush like s_gv_vtx. Allocated by mgs_gpu_gpuv_raw_supported (only with config/gpuv_raw). s_lock held. */
std::vector<uint8_t>  s_gr_vtx, s_gr_arr;   /* cap + 16 */
std::vector<uint32_t> s_gr_rec;             /* MGS_GPUV_RAW_RECS * GPUV_RAW_REC_WORDS */
uint32_t s_gr_vbytes = 0, s_gr_abytes = 0, s_gr_nrec = 0;
struct GrWin { uint32_t lo = 0, at = 0; uint64_t hi = 0; };   /* Fase 37: hi in uint64 (glo + bytes cannot wrap) */   /* guest [lo, hi) copied at byte `at` of A, this batch */
std::array<GrWin, 8> s_gr_win{};
unsigned s_gr_nwin = 0, s_gr_wnext = 0;
/* Fase 95: inclusive time of the render-thread parts (ns), read by the [gxw] 5s parts line. 0 prim, 1 batch flush,
 * 2 zero-copy cache clean, 3 submit, 4 draw (CPU path). */
uint64_t s_part_ns[14];   /* Fase 121: 10 mtx entry, 11 batch open/checks, 12 record+arrays/pack, 13 indices */
//   /* Fase 101: 5 pipeline, 6 upload, 7 command, 8 execute_pending, 9 gpuv_prim body */
/* Fase 123: the part timers read the system counter directly (one mrs), not steady_clock (libc clock_gettime): ~7 calls
 * per primitive, over a million primitives per 5 s in the heavy scenes. Same time base (libnx CLOCK_MONOTONIC = this tick). */
static inline uint64_t f123_ns() { return armGetSystemTick() * 625u / 12u; }
static inline void f101_add(unsigned k, uint64_t& t)
{ const uint64_t n = f123_ns(); s_part_ns[k] += n - t; t = n; }
struct PartT { unsigned i; uint64_t t;
    explicit PartT(unsigned k) : i(k), t(f123_ns()) {}
    ~PartT() { s_part_ns[i] += f123_ns() - t; } };
struct GpuvRawStats { uint64_t batches = 0, vtx_bytes = 0, arr_bytes = 0, win_copy = 0, win_reuse = 0, recs = 0,
                      fl_full = 0, upload = 0, zc_ranges = 0, zc_bytes = 0; } s_gr;
/* Fase 48 (zero-copy): the guest block (GuestMemory vmem + ram + pad, one allocation) wrapped in ONE memblock, bound whole as
 * storage buffer 6 of every RAW batch; the records hold block offsets. s_zc_rng = [lo, hi) byte offsets the open batch's
 * arrays read: cleaned out of the CPU cache (dc cvac) when the batch is recorded. s_lock held. */
extern "C" void armDCacheClean(void* addr, size_t size);   /* libnx: dc cvac (write back, keep the lines) */
RefBuffer s_zc_buf;
const uint8_t* s_zc_base = nullptr;
uint64_t s_zc_len = 0;
std::vector<std::pair<uint64_t, uint64_t>> s_zc_rng;
/* Fase 49 A3: the interval being grown per array slot (config/no_zc_merge_eager = off: every window is pushed as before). */
struct ZcCur { uint64_t lo = 0, hi = 0; bool on = false; };
std::array<ZcCur, 12> s_zc_cur{};
void zc_reset() { s_zc_rng.clear(); for (auto& c : s_zc_cur) c.on = false; }
/* One array window [lo, hi) of slot `a` (s_lock held). Touching / overlapping / within 63 bytes of the slot's current interval:
 * extend it (the final union below uses the same 63-byte rule, so the cleaned bytes are exactly the same); else push it. */
void zc_add(unsigned a, uint64_t lo, uint64_t hi)
{
    ++s_f49c.zc_in;
    if (!s_f49.zc_merge) { s_zc_rng.emplace_back(lo, hi); return; }
    ZcCur& c = s_zc_cur[a < 12u ? a : 0u];
    if (c.on && lo <= c.hi + 63u && c.lo <= hi + 63u) { c.lo = std::min(c.lo, lo); c.hi = std::max(c.hi, hi); return; }
    if (c.on) s_zc_rng.emplace_back(c.lo, c.hi);
    c.lo = lo; c.hi = hi; c.on = true;
}
/* Fase 37 (config/shadow_cache): the recorder. While a display list runs (raster.c raster_shadow_dl), every packed gpuv prim
 * is copied here: the vertex bytes and the triangle indices (0-based in the block). rec_end hands out one block, or fails
 * when the prims did not all share one format/map/matrix version, one was raw, or the block is too big. s_lock held. */
bool s_rec_on = false, s_rec_bad = false;
std::vector<uint8_t>  s_rec_vtx;
std::vector<uint16_t> s_rec_idx;
unsigned s_rec_gpuv = 0, s_rec_stride = 0, s_rec_prims = 0, s_rec_nvtx = 0;
uint32_t s_rec_entry = 0, s_rec_map = 0;
/* Fase 37c: segments. A segment is a run of prims between two commands that are not draws; entry and map are compared
 * with the first prim of the SEGMENT, gpuv and stride with the first prim of the block. Indices are segment-relative. */
MgsGpuvRecSeg s_rec_seg[MGS_GPUV_REC_SEGS];
unsigned s_rec_nseg = 0, s_rec_seg_v0 = 0, s_rec_seg_i0 = 0, s_rec_seg_p0 = 0;
uint32_t s_rec_seg_map = 0, s_rec_seg_entry = 0;
bool s_rec_seg_first = true;   /* the next prim opens a segment */

uint64_t now_ns()
{
    return armGetSystemTick() * 625u / 12u;   /* Fase 123: the counter itself (was steady_clock, same base) */
}

bool state_eq(const MgsGpuState& a, const MgsGpuState& b)
{
    return a.blend_enable == b.blend_enable && a.blend_src == b.blend_src &&
        a.blend_dst == b.blend_dst && a.blend_sub == b.blend_sub &&
        a.depth_test == b.depth_test && a.depth_write == b.depth_write &&
        a.depth_func == b.depth_func && a.colour_write == b.colour_write &&
        a.alpha_write == b.alpha_write &&
        /* Fase 27: the GPU-transform pipelines (other vertex shader, depth clip, face cull) */
        a.xf_gpu == b.xf_gpu && a.cull_mode == b.cull_mode && a.front_ccw == b.front_ccw &&
        a.gpuv == b.gpuv;   /* Fase 30g-1 */
}

bool binds_eq(const MgsGpuBind* a, const MgsGpuBind* b)
{
    for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
        if (a[i].key != b[i].key) return false;
        if (!a[i].key && a[i].texels != b[i].texels) return false;
        if (a[i].wrap_s != b[i].wrap_s || a[i].wrap_t != b[i].wrap_t ||
            a[i].bilinear != b[i].bilinear) return false;
    }
    return true;
}

RenderBlend gx_blend(unsigned id, bool source)
{
    switch (id) {
        case 0: return RenderBlend::ZERO;
        case 1: return RenderBlend::ONE;
        case 2: return source ? RenderBlend::DEST_COLOR : RenderBlend::SRC_COLOR;
        case 3: return source ? RenderBlend::INV_DEST_COLOR : RenderBlend::INV_SRC_COLOR;
        case 4: return RenderBlend::SRC_ALPHA;
        case 5: return RenderBlend::INV_SRC_ALPHA;
        case 6: return RenderBlend::DEST_ALPHA;
        default: return RenderBlend::INV_DEST_ALPHA;
    }
}

RenderComparisonFunction gx_compare(unsigned id)
{
    switch (id) {
        case 0: return RenderComparisonFunction::NEVER;
        case 1: return RenderComparisonFunction::LESS;
        case 2: return RenderComparisonFunction::EQUAL;
        case 3: return RenderComparisonFunction::LESS_EQUAL;
        case 4: return RenderComparisonFunction::GREATER;
        case 5: return RenderComparisonFunction::NOT_EQUAL;
        case 6: return RenderComparisonFunction::GREATER_EQUAL;
        default: return RenderComparisonFunction::ALWAYS;
    }
}

RenderTextureAddressMode gx_address(unsigned id)
{
    switch (id) {
        case 0: return RenderTextureAddressMode::CLAMP;
        case 2: return RenderTextureAddressMode::MIRROR;
        default: return RenderTextureAddressMode::WRAP;
    }
}

RefSampler sampler_for(const MgsGpuBind& bind)
{
    unsigned ws = bind.wrap_s > 2 ? 1 : bind.wrap_s;
    unsigned wt = bind.wrap_t > 2 ? 1 : bind.wrap_t;
    const unsigned idx = (ws * 3 + wt) * 2 + (bind.bilinear ? 1 : 0);
    if (idx >= kSamplerSlots) return s_default_sampler;
    if (!s_samplers[idx]) {
        RenderSamplerDesc d{};
        d.minFilter = d.magFilter = bind.bilinear ? RenderFilter::LINEAR : RenderFilter::NEAREST;
        d.mipmapMode = RenderMipmapMode::NEAREST;
        d.addressU = gx_address(ws); d.addressV = gx_address(wt);
        d.addressW = RenderTextureAddressMode::WRAP;
        d.maxAnisotropy = 1;
        s_samplers[idx] = s_context->crearSampler(d);
    }
    return s_samplers[idx] ? s_samplers[idx] : s_default_sampler;
}

/* ==== Fase 16 (25/11/2026): GPU debug switches, read once ==================
 * Files in sdmc:/switch/MGSTTS/config (contents ignored):
 *   dbg_no_alpha_test  every draw without its alpha test (no discard)
 *   dbg_no_depth       every draw without depth test and depth write
 *   dbg_no_blend       every draw without blending (opaque)
 *   dbg_white_tex      every ordinary texture replaced by 1x1 white
 *   dbg_copy_white     every EFB-copy texture (sphere maps, scene copies)
 *                      replaced by 1x1 white
 *   dbg_gpu_sync       wait for the GPU after every submission (no frame
 *                      overlap at all: rules races in or out)
 * They are for diagnosis only: each one makes the picture wrong in its own
 * way; the question is only whether the VANISHING stops. */
/* Fase 17 adds:
 *   dbg_inval_submit   every GPU cache, the L2 included, dropped at the start
 *                      of every submission (full barrier)
 *   dbg_inval_draw     the same before EVERY draw (slow)
 *   dbg_fresh_mem      every batch's combiner block and vertices, every
 *                      texture staging and every copy's parameters in a
 *                      buffer of their own, never the upload ring (rules ring
 *                      reuse in or out) */
/* Fase 18 adds (25/11/2026), the GPU side inside a render pass:
 *   dbg_desc_barrier   a full barrier WITHOUT any invalidation before each
 *                      per-draw descriptor-table bind: every earlier draw has
 *                      finished before the table address changes (unlike
 *                      dbg_inval_draw it drops no cache, the L2 included)
 *   dbg_desc_persist   one descriptor table for the whole run, a fixed entry
 *                      per texture and per sampler, bound once per command
 *                      list; nothing is rebound or invalidated per draw
 *   dbg_never_free     from the L3+R3 capture on, every batch's combiner block
 *                      and vertices, every texture staging, every copy's
 *                      parameters and every per-draw descriptor table come
 *                      from memory that is never freed or handed out again.
 *                      It lasts some tens of seconds (about 60 MB a second in
 *                      game), says so in the log when it runs out and goes
 *                      back to the normal path
 *   dbg_no_tev_evict   a specialised shader slot is never evicted (a draw
 *                      whose key finds no free slot uses the ubershader)
 *   fix_empty_scissor  a batch whose GX scissor, clamped to the target, is
 *                      empty is skipped (without it such a batch is drawn
 *                      with the box of the draw before it, or uncut)
 *   fix_xfb_clear      the clear of an XFB copy clears the copied rectangle
 *                      only and honours the colour/alpha/Z update enables and
 *                      the clear Z, as the texture-copy clear already does
 *                      (read through mgs_gpu_fix_xfb_clear by display.c) */
/* Fase 19 (26/11/2026): the persistent descriptor table is the DEFAULT (the
 * console test of Fase 18: far fewer vanishing objects, descriptor
 * invalidations 0 a frame, less submit time).
 *   no_desc_persist    back to a descriptor table per draw (the old path)
 *   fix_desc_l2        the draw after a write into the persistent table gets
 *                      a full barrier with the descriptor caches and the GPU
 *                      L2 dropped
 *   fix_rt_read_full / fix_rt_read_l2   read by the library (backend.cpp):
 *                      a render target that is sampled or copied next gets a
 *                      full barrier and an image-cache invalidation, and with
 *                      _l2 the GPU L2 flushed and dropped
 * dbg_desc_persist is no longer read (it is what runs without any file). */
/* Fase 20 (26/11/2026): the triangles that go missing are runs of ten (one
 * vertex-shader warp), so the vertex path is what changes.
 *   (default)          real vertex attributes: gx_deko_attr.vert, the ring
 *                      bound as a vertex buffer (stride 96) per draw
 *   vtx_pull           back to gx_deko.vert: the vertex shader pulls each
 *                      vertex from storage buffer 0 with gl_VertexID
 *   dbg_prim_barrier   DkBarrier_Primitives before every draw (library)
 *   uam_flags0         read by the library (backend.cpp): uam codegen flags
 *                      0; this file only picks another DKSH cache file
 *   holes              the [holes] detector ON (it is opt-in since Fase 20b: its
 *                      readback hitches and perturbs the frame; see
 *                      holes_after_copy). The struct field is still called
 *                      no_holes = "config/holes is absent". */
struct DbgSwitches { bool read = false, no_alpha_test = false, no_depth = false, no_blend = false,
                     white_tex = false, copy_white = false, gpu_sync = false,
                     inval_submit = false, inval_draw = false, fresh_mem = false,
                     desc_barrier = false, no_desc_persist = false, fix_desc_l2 = false, never_free = false, no_tev_evict = false,
                     fix_empty_scissor = false, fix_xfb_clear = false,
                     vtx_pull = false, prim_barrier = false, no_holes = false,
                     stats = false,   /* Fase 21: config/dbg_stats, the periodic [fase18] 5s / [fase20] 5s lines */
                     copy_clamp = false, rast_rebind = false, /* Fase 22d: config/dbg_copy_clamp, config/dbg_rast_rebind */
                     wfi_submit = false, /* Fase 22e: config/dbg_wfi_submit */
                     no_clipdist = false, clipdist_one = false, /* Fase 22f: config/dbg_no_clipdist, dbg_clipdist_one */
                     clipdist_keep = false; /* Fase 23: config/dbg_clipdist_keep */ };
DbgSwitches s_dbg;
/* Fase 20: true = pipelines are built with real vertex attributes. Starts as
 * !vtx_pull (init_device) and goes false for the rest of the run if the first
 * attribute pipeline does not compile (pipeline_for). A draw looks at its own
 * pipeline, not at this, to decide what to bind. */
std::atomic<bool> s_vtx_attribs{true};
/* Fase 21b: pipelines that were built with vertex pulling because their
 * attribute variant did not compile (see pipeline_for). Any value above 0 is
 * a MIXED run and invalidates an A/B of the vertex input. */
std::atomic<unsigned> s_attr_fallbacks{0};
/* Fase 21b (frame bench): pictures handed to the swapchain since the start. */
std::atomic<uint64_t> s_rp_presents{0};
/* Fase 22 (config/vtx_audit, replay mode only; the block is after the replay
 * counters, before draw_keyed). true = GX pipelines are built with the debug
 * variant of gx_deko_attr.vert (va_vertex_source) that stores what each vertex
 * consumed into storage buffer 1. Set only before the first GX pipeline exists
 * and only cleared afterwards (if the variant does not compile), so the
 * in-memory pipeline caches never hold both kinds for the same state without
 * it being logged; the DKSH cache is keyed by the full GLSL text. A draw looks
 * at its own pipeline (storage bit 1) to decide whether to bind the capture. */
std::atomic<bool> s_va_shader{false};
const std::string& va_vertex_source();
void va_segment_reused(unsigned seg);   /* ring_advance: the GPU has finished with that segment */
static_assert(sizeof(MgsGpuVertex) == 96, "gx_deko_attr.vert and make_request assume six vec4 per vertex");
const DbgSwitches& dbg()
{
    if (!s_dbg.read) {
        s_dbg.read = true;
        auto on = [](const char* name) {
            char p[96];
            std::snprintf(p, sizeof p, "sdmc:/switch/MGSTTS/config/%s", name);
            FILE* f = std::fopen(p, "rb");
            if (!f) return false;
            std::fclose(f);
            std::fprintf(stderr, "[fase16] debug switch ON: config/%s\n", name);
            return true;
        };
        s_dbg.no_alpha_test = on("dbg_no_alpha_test");
        s_dbg.no_depth = on("dbg_no_depth");
        s_dbg.no_blend = on("dbg_no_blend");
        s_dbg.white_tex = on("dbg_white_tex");
        s_dbg.copy_white = on("dbg_copy_white");
        s_dbg.gpu_sync = on("dbg_gpu_sync");
        s_dbg.inval_submit = on("dbg_inval_submit");   /* Fase 17 */
        s_dbg.inval_draw = on("dbg_inval_draw");
        s_dbg.fresh_mem = on("dbg_fresh_mem");
        std::fprintf(stderr, "[fase16] debug switches: no_alpha_test=%d no_depth=%d no_blend=%d white_tex=%d "
                     "copy_white=%d gpu_sync=%d inval_submit=%d inval_draw=%d fresh_mem=%d (files config/dbg_*)\n",
                     s_dbg.no_alpha_test, s_dbg.no_depth, s_dbg.no_blend, s_dbg.white_tex,
                     s_dbg.copy_white, s_dbg.gpu_sync, s_dbg.inval_submit, s_dbg.inval_draw, s_dbg.fresh_mem);
        /* Fase 18: one line per switch that is on. */
        auto on18 = [](const char* name, const char* what) {
            char p[96];
            std::snprintf(p, sizeof p, "sdmc:/switch/MGSTTS/config/%s", name);
            FILE* f = std::fopen(p, "rb");
            if (!f) return false;
            std::fclose(f);
            std::fprintf(stderr, "[fase18] switch ON: config/%s - %s\n", name, what);
            return true;
        };
        s_dbg.desc_barrier = on18("dbg_desc_barrier", "full barrier, no invalidation, before each per-draw descriptor-table bind");
        s_dbg.no_desc_persist = on18("no_desc_persist", "a descriptor table per draw again (Fase 19: the persistent table is the default)");
        s_dbg.fix_desc_l2 = on18("fix_desc_l2", "full barrier with the descriptor caches and the GPU L2 dropped after a write "
                                 "into the persistent descriptor table");
        std::fprintf(stderr, "[fase19] persistent descriptor table: %s (config/no_desc_persist = a table per draw)\n",
                     s_dbg.no_desc_persist ? "OFF" : "on, the default");
        /* Fase 21b: said in full, because the descriptor half changed with the persistent table (Fase 19). */
        s_dbg.never_free = on18("dbg_never_free", "from the L3+R3 capture on, per-batch data, texture staging and copy "
                                "parameters come from memory that is never reused (until it runs out). Descriptors: with the "
                                "persistent table (the default) its ENTRIES are never recycled; with config/no_desc_persist "
                                "every per-draw table is kept for the whole run (the Fase 18 meaning)");
        s_dbg.no_tev_evict = on18("dbg_no_tev_evict", "specialised shader slots are never evicted");
        /* Fase 22d: the clipper loses triangles after the vertex shader with the same shader outputs; the only GX vs
         * copy difference in the rasterizer state is depth clamp (GX) against depth clip (copies, menu). */
        s_dbg.copy_clamp = on18("dbg_copy_clamp", "the EFB/XFB copy and menu pipelines use depth CLAMP like the GX ones "
                                "(one rasterizer state for every pipeline)");
        s_dbg.rast_rebind = on18("dbg_rast_rebind", "the rasterizer state is bound again at every pipeline bind, never "
                                 "elided as redundant");
        plume::Deko3DRastRebindSet(s_dbg.rast_rebind);
        s_dbg.no_clipdist = on18("dbg_no_clipdist", "no effect since Fase 23 (no clip distance is the default with the "
                                 "CPU near clip)");
        s_dbg.clipdist_keep = on18("dbg_clipdist_keep", "the GX vertex shaders keep gl_ClipDistance (the pre-Fase 23 "
                                   "shader, for an A/B: triangles vanish at random)");
        s_dbg.clipdist_one = on18("dbg_clipdist_one", "gx_deko_attr.vert writes gl_ClipDistance[0] = 1.0 (never clipped)");
        s_dbg.wfi_submit = on18("dbg_wfi_submit", "the GPU waits for idle (full barrier, no cache invalidation) at the start "
                                "of every command list");
        s_dbg.fix_empty_scissor = on18("fix_empty_scissor", "a batch whose clamped scissor is empty is skipped");
        s_dbg.fix_xfb_clear = on18("fix_xfb_clear", "the XFB-copy clear clears the copied rectangle only, with the "
                                   "colour/alpha/Z update enables and the clear Z");
        /* Fase 20: one line per switch that is on. */
        auto on20 = [](const char* name, const char* what) {
            char p[96];
            std::snprintf(p, sizeof p, "sdmc:/switch/MGSTTS/config/%s", name);
            FILE* f = std::fopen(p, "rb");
            if (!f) return false;
            std::fclose(f);
            std::fprintf(stderr, "[fase20] switch ON: config/%s - %s\n", name, what);
            return true;
        };
        s_dbg.vtx_pull = on20("vtx_pull", "vertices pulled from a storage buffer by the vertex shader again (the path "
                              "before Fase 20) instead of real vertex attributes");
        s_dbg.prim_barrier = on20("dbg_prim_barrier", "DkBarrier_Primitives (wait for idle, no invalidation) before every draw");
        s_dbg.no_holes = !on20("holes", "the [holes] detector is on (one readback of the black EFB copy per second)");  // opt-in: the readback hitches and perturbs the frame
        /* Fase 21: periodic lines are off unless asked for. */
        s_dbg.stats = on20("dbg_stats", "the periodic [fase18] 5s and [fase20] 5s counter lines are printed");
        std::fprintf(stderr, "[fase20] vertex input: %s (config/vtx_pull = storage-buffer pulling, the old path)\n",
                     s_dbg.vtx_pull ? "PULLING from storage buffer 0 (gx_deko.vert)"
                                    : "real vertex attributes (gx_deko_attr.vert), the default");
    }
    return s_dbg;
}

/* ==== Fase 16: the draw list (L3 + R3) ======================================
 * From the capture until kDlFrames XFB copies later, one line per GPU batch
 * (its state, textures, combiner, screen box, depth and w range, vertex
 * colour range and a hash of its positions), one per EFB copy, clear and XFB
 * copy, plus a dictionary line the first time a combiner block or a texture
 * appears. Written to log/capture/capture-<stamp>-drawlist.txt. The XFB
 * serials match the "serial=" of the burst PPMs, so the picture of frame N
 * and the draws that made it can be put side by side: a draw that is in the
 * list with the same position hash in a frame where it is missing from the
 * picture was lost on the GPU; one that is not in the list was lost before. */
/* Fase 17: the list no longer stops after 10 frames (those never reached the
 * frames the burst showed: the main PPM write held the presenter ~2.7 s). It
 * records from the capture on, keeps only the last kDlKeep frames in memory
 * and is written at the first XFB copy after the burst has its 8 presented
 * pictures (or was closed at its deadline), so the "p" serials are inside.
 * The TEV/TEX dictionary is kept apart and never dropped. */
constexpr size_t kDlMax = 8u << 20;      // one frame's text, and the dictionary, each
constexpr int kDlFrames = 1500;          // XFB copies at most (then written anyway)
constexpr size_t kDlKeep = 48;           // frames kept
std::string s_dl, s_dl_dict;
std::deque<std::string> s_dl_old;
bool s_dl_to_dict = false;
int s_dl_xfb_left = 0;
unsigned s_dl_batch = 0, s_dl_frame = 0;
char s_dl_path[160] = {};
std::vector<uint64_t> s_dl_tev_seen, s_dl_tex_seen;
std::atomic<int> s_cap_left{0};   /* burst pictures still to collect (declared here since Fase 17) */
uint32_t s_dl_draw_u = 0, s_dl_draw_v = 0;   /* Fase 17: draw_keyed's hashes of the GPU-side bytes */
uint64_t s_dl_draw_at = 0;
/* Fase 18: where draw_keyed took the batch's memory from (0 ring, 1 a buffer
 * of its own, 2 the never-free pool, 3 batch skipped: empty scissor), whether
 * its clamped scissor was empty, and the counters of the [fase18] 5s line. */
int s_dl_draw_kind = 0;
bool s_dl_draw_empty = false;
uint64_t s_sc_empty_batches = 0, s_sc_empty_skipped = 0, s_spec_evict_refused = 0;

void dl_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void dl_printf(const char* fmt, ...)
{
    std::string& out = s_dl_to_dict ? s_dl_dict : s_dl;
    if (s_dl_xfb_left <= 0 || out.size() > kDlMax) return;
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) out.append(line, std::min<size_t>(size_t(n), sizeof line - 1));
}

/* Fase 17: a frame is complete (its XFB line printed): keep it, drop the oldest. */
void dl_frame_done()
{
    s_dl_old.push_back(std::move(s_dl));
    s_dl.clear();
    while (s_dl_old.size() > kDlKeep) s_dl_old.pop_front();
}

void dl_finish(const char* why)
{
    if (!s_dl_path[0]) return;
    size_t total = s_dl_dict.size() + s_dl.size();
    for (const auto& fr : s_dl_old) total += fr.size();
    char end[240];
    std::snprintf(end, sizeof end, "END (%s) after %u frames recorded, the last %zu kept, %zu bytes%s\n", why,
                  s_dl_frame, s_dl_old.size(), total, s_dl.size() > kDlMax ? " - last frame TRUNCATED" : "");
    if (FILE* f = std::fopen(s_dl_path, "wb")) {
        std::fwrite(s_dl_dict.data(), 1, s_dl_dict.size(), f);
        std::fprintf(f, "---- frames kept: the last %zu of %u ----\n", s_dl_old.size(), s_dl_frame);
        for (const auto& fr : s_dl_old) std::fwrite(fr.data(), 1, fr.size(), f);
        std::fwrite(s_dl.data(), 1, s_dl.size(), f);
        std::fputs(end, f);
        std::fclose(f);
        std::fprintf(stderr, "[fase17] draw list written: %s (%zu bytes, %zu frames kept of %u, %s)\n", s_dl_path, total,
                     s_dl_old.size(), s_dl_frame, why);
    } else {
        std::fprintf(stderr, "[fase16] draw list NOT written: cannot open %s\n", s_dl_path);
    }
    s_dl_xfb_left = 0;
    s_dl_path[0] = 0;
    s_dl_to_dict = false;
    std::string().swap(s_dl);
    std::string().swap(s_dl_dict);
    std::deque<std::string>().swap(s_dl_old);
    s_dl_tev_seen.clear(); s_dl_tex_seen.clear();
}

/* ---- B: asynchronous submit -------------------------------------------------------------------------------------
 * Only Contexto::ejecutar(Paquete) of execute_pending moves to the worker. The Paquete is still recorded on the render
 * thread; the worker pops them in FIFO order (the order of today's synchronous submissions). A small mutex-protected
 * ring of kAsyncSlots packets (not lock-free: one push per ~64 batches, so the lock costs nothing).
 * async_drain() = wait until every pushed packet has returned from ejecutar. It is called before anything that reads a
 * submission sequence (envioActual), waits for the GPU, or calls s_context->ejecutar itself (readbacks, present,
 * capture), and at shutdown. Rule: every use of the GPU queue outside the worker goes through async_drain() first. */
constexpr unsigned kAsyncSlots = 8;
struct AsyncQ {
    Paquete slot[kAsyncSlots];
    unsigned head = 0, tail = 0;               /* mu: next push / next pop (monotonic) */
    std::atomic<uint64_t> pushed{0}, done{0};  /* pushed: render thread (under mu); done: worker, release after ejecutar returned */
    std::atomic<uint64_t> n_drains{0}, n_full{0}, n_sync{0}, ns_worker{0}, ns_drain{0}, n_err{0};
    /* FASE 197: seq_hist[k % kSeqHist] = the queue's sequence after async packet k (1-based), stored by the worker before
     * `done` reaches k. fin = a sequence the GPU has finished (a lower bound), also from the worker. */
    static constexpr unsigned kSeqHist = 1024;
    std::atomic<uint64_t> seq_hist[kSeqHist]{};
    std::atomic<uint64_t> fin{0}, n_tok{0}, n_skip{0}, n_block{0};
    Mutex mu{};
    CondVar cv_work{}, cv_done{};
    Thread thr{};
    std::atomic<bool> stop{false};
    bool running = false;                      /* render side only */
} s_aq;

extern "C" void mgs_core_meter_register(const char*);
void async_worker(void*)
{
    mgs_core_meter_register("submit");
    AsyncQ& Q = s_aq;
    for (;;) {
        Paquete p;
        mutexLock(&Q.mu);
        while (Q.head == Q.tail && !Q.stop.load(std::memory_order_acquire)) condvarWait(&Q.cv_work, &Q.mu);
        if (Q.head == Q.tail) { mutexUnlock(&Q.mu); break; }   /* stop and nothing left */
        p = std::move(Q.slot[Q.tail % kAsyncSlots]);
        mutexUnlock(&Q.mu);
        const uint64_t t0 = now_ns();
        try {
            s_context->ejecutar(std::move(p));   /* FASE 207: p is dropped right after */
            if (dbg().gpu_sync) esperarEnvio(envioActual());   /* Fase 16: config/dbg_gpu_sync, as the synchronous path */
        } catch (const std::exception& e) {
            Q.n_err.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[async] ejecutar failed on the worker: %s\n", e.what());
        } catch (...) {
            Q.n_err.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "[async] ejecutar failed on the worker: unknown error\n");
        }
        p = Paquete{};
        {   /* FASE 197: this thread is outside ejecutar, so the library mutex is free here */
            const uint64_t k = Q.done.load(std::memory_order_relaxed) + 1u;
            Q.seq_hist[k % AsyncQ::kSeqHist].store(envioActual(), std::memory_order_relaxed);
            if (k > 12u) {
                const uint64_t old = Q.seq_hist[(k - 12u) % AsyncQ::kSeqHist].load(std::memory_order_relaxed);
                if (old > Q.fin.load(std::memory_order_relaxed) && envioTerminado(old)) Q.fin.store(old, std::memory_order_release);
            }
        }
        Q.ns_worker.fetch_add(now_ns() - t0, std::memory_order_relaxed);
        mutexLock(&Q.mu);
        ++Q.tail;
        Q.done.fetch_add(1, std::memory_order_release);
        condvarWakeAll(&Q.cv_done);
        mutexUnlock(&Q.mu);
    }
}

void async_start()
{
    f49_cfg_read();
    AsyncQ& Q = s_aq;
    if (!s_f49.async || Q.running) return;
    mutexInit(&Q.mu); condvarInit(&Q.cv_work); condvarInit(&Q.cv_done);
    Q.head = Q.tail = 0; Q.pushed.store(0); Q.done.store(0); Q.stop.store(false);
    Result rc = threadCreate(&Q.thr, async_worker, nullptr, nullptr, 0x100000, 0x2A, 0);   /* core 0, the render thread's priority */
    if (R_SUCCEEDED(rc)) rc = threadStart(&Q.thr);
    if (R_FAILED(rc)) {
        std::fprintf(stderr, "[async] submit worker NOT started (0x%X): submissions stay synchronous\n", unsigned(rc));
        return;
    }
    Q.running = true;
    std::fprintf(stderr, "[async] submit worker started on core 0, priority 0x2A, %u slots\n", kAsyncSlots);
}

/* Wait until the worker has finished every packet pushed so far. Render side, s_lock held (or single-threaded shutdown). */
void async_drain()
{
    AsyncQ& Q = s_aq;
    if (!Q.running) return;
    const uint64_t want = Q.pushed.load(std::memory_order_relaxed);
    if (Q.done.load(std::memory_order_acquire) >= want) return;
    const uint64_t t0 = now_ns();
    mutexLock(&Q.mu);
    while (Q.done.load(std::memory_order_acquire) < want) condvarWaitTimeout(&Q.cv_done, &Q.mu, 50000000ull);
    mutexUnlock(&Q.mu);
    Q.n_drains.fetch_add(1, std::memory_order_relaxed);
    Q.ns_drain.fetch_add(now_ns() - t0, std::memory_order_relaxed);
}

void async_stop()
{
    AsyncQ& Q = s_aq;
    if (!Q.running) return;
    async_drain();
    Q.stop.store(true, std::memory_order_release);
    mutexLock(&Q.mu);
    condvarWakeAll(&Q.cv_work);
    mutexUnlock(&Q.mu);
    threadWaitForExit(&Q.thr);
    threadClose(&Q.thr);
    Q.running = false;
    std::fprintf(stderr, "[async] submit worker stopped (pushed=%llu done=%llu)\n",
                 (unsigned long long)Q.pushed.load(), (unsigned long long)Q.done.load());
}

/* The synchronous queue users: everything but execute_pending's own packet goes through these. */
uint64_t envio_now() { async_drain(); return envioActual(); }
void envio_wait(uint64_t seq) { async_drain(); esperarEnvio(seq); }
/* FASE 197: THE SEGMENT BOUNDARY WITHOUT THE DRAIN.
 * ring_advance and the matrix segment advance only need the sequence "after everything pushed so far" to protect the
 * segment, and they need it several segments later. Reading it at once meant waiting for the worker to finish the packet
 * pushed a moment before (US containers, fase196: 488 waits and 329 ms of the render thread per 5 s, 237 of them matrix
 * segments). The token keeps the packet number; the worker records the sequence when it gets there. The wait for the
 * segment about to be reused is skipped when the worker has already seen that sequence finished; otherwise it is the
 * same esperarEnvio as before (the library serializes it with ejecutar). config/no_lazy_seq = the old path. */
SeqTok envio_token()
{
    AsyncQ& Q = s_aq;
    if (Q.running && s_f49.lazy_seq) {
        const uint64_t want = Q.pushed.load(std::memory_order_relaxed);
        if (Q.done.load(std::memory_order_acquire) < want) { Q.n_tok.fetch_add(1, std::memory_order_relaxed); return SeqTok{0, want}; }
    }
    return SeqTok{envio_now(), 0};
}
void envio_wait_token(SeqTok& t)
{
    AsyncQ& Q = s_aq;
    if (t.pkt) {
        const uint64_t d = Q.done.load(std::memory_order_acquire);
        if (d >= t.pkt && d - t.pkt < AsyncQ::kSeqHist - 16u) t.seq = Q.seq_hist[t.pkt % AsyncQ::kSeqHist].load(std::memory_order_relaxed);
        else t.seq = envio_now();   /* not run yet, or too old for the history: the current sequence covers it */
        t.pkt = 0;
    }
    if (!(Q.running && s_f49.lazy_seq)) { envio_wait(t.seq); return; }
    if (t.seq <= Q.fin.load(std::memory_order_acquire)) { Q.n_skip.fetch_add(1, std::memory_order_relaxed); return; }
    Q.n_block.fetch_add(1, std::memory_order_relaxed);
    esperarEnvio(t.seq);
}
void zc_flush_deferred();
void ejecutar_sync(const Paquete& pk) { zc_flush_deferred(); async_drain(); s_context->ejecutar(pk); }

void execute_pending()
{
    if (!s_context || s_pending.operaciones.empty()) return;
    zc_flush_deferred();   /* Fase 95: before the GPU can read the guest arrays */
    MGS_STEP("gpu execute_pending: ejecutar");
    const uint64_t start = now_ns();
    AsyncQ& Q = s_aq;
    bool queued = false;
    if (Q.running) {   /* Fase 49 B: hand the packet to the core-0 worker (FIFO = the same submission order as before) */
        mutexLock(&Q.mu);
        if (Q.head - Q.tail < kAsyncSlots) {
            Q.slot[Q.head % kAsyncSlots] = std::move(s_pending);
            ++Q.head;
            Q.pushed.fetch_add(1, std::memory_order_relaxed);
            condvarWakeOne(&Q.cv_work);
            queued = true;
        }
        mutexUnlock(&Q.mu);
        if (!queued) Q.n_full.fetch_add(1, std::memory_order_relaxed);
    }
    if (!queued) {   /* opt-out, no worker, or the queue is full: today's synchronous path (behind everything queued) */
        if (Q.running) { async_drain(); Q.n_sync.fetch_add(1, std::memory_order_relaxed); }
        s_context->ejecutar(std::move(s_pending));   /* FASE 207: reset below */
        if (dbg().gpu_sync) esperarEnvio(envioActual());   /* Fase 16: config/dbg_gpu_sync */
    }
    s_ns_submit += now_ns() - start; ++s_n_submit;
    s_pending = Paquete{};
    s_sc_pass = nullptr;   /* Fase 14 */
}

/* ---- the upload ring ------------------------------------------------------
 *
 * Offsets are 256-aligned (the uniform binding rule, and more than any
 * storage or copy needs). A segment boundary submits what is pending FIRST,
 * so the sequence recorded for the segment covers every command that reads
 * it; then the next segment is waited on before being overwritten. An
 * allocation never spans two segments, so one draw's vertices and uniforms
 * always sit in the segment whose sequence protects them. */
void ring_advance()
{
    execute_pending();
    s_ring_seq[s_ring_seg] = envio_token();   /* FASE 197 (was envio_now: drained the async worker) */
    s_ring_seg = (s_ring_seg + 1) % kRingSegs;
    s_ring_off = 0;
    MGS_STEP("gpu ring_advance: esperarEnvio (waits for the GPU)");
    const uint64_t t0 = now_ns();
    envio_wait_token(s_ring_seq[s_ring_seg]);
    s_ns_ring_wait += now_ns() - t0;
    va_segment_reused(s_ring_seg);   /* Fase 22: config/vtx_audit's deferred check; nothing when it is off */
}

uint64_t ring_alloc(uint64_t bytes)
{
    bytes = (bytes + 255u) & ~uint64_t(255u);
    if (!s_ring_cpu || !bytes || bytes > kRingSegBytes) return UINT64_MAX;
    if (s_ring_off + bytes > kRingSegBytes) ring_advance();
    const uint64_t at = uint64_t(s_ring_seg) * kRingSegBytes + s_ring_off;
    s_ring_off += bytes;
    return at;
}

// Publish CPU writes to the GPU: the ring (and every buffer data_alloc hands
// out, Fase 18) is CPU-cached memory.
void data_publish(const RefBuffer& mem, uint64_t at, uint64_t bytes)
{
    RenderRange r;
    r.begin = at; r.end = at + bytes;
    mem->objeto->unmap(0, &r);
}

/* Fase 17, config/dbg_fresh_mem: `bytes` in a buffer of its own instead of
 * the ring. It lives as long as the Paquete that binds it (the submission
 * slot keeps the Paquete until its fence), so nothing else ever writes it
 * while the GPU may read it. Returns the CPU pointer, or null. */
uint8_t* fresh_alloc(uint64_t bytes, RefBuffer& out)
{
    auto b = std::make_shared<Buffer>();
    b->dispositivo = s_context->dispositivo();
    const auto f = RenderBufferFlags(RenderBufferFlag::HOST_CACHED | RenderBufferFlag::STORAGE |
        RenderBufferFlag::CONSTANT | RenderBufferFlag::DEVICE_ADDRESSABLE);
    bytes = (bytes + 255u) & ~uint64_t(255u);
    b->objeto = b->dispositivo->createBuffer(RenderBufferDesc::UploadBuffer(bytes, f));
    b->bytes = bytes;
    if (!b->objeto) return nullptr;
    auto* cpu = static_cast<uint8_t*>(b->objeto->map(0, nullptr));
    if (!cpu) return nullptr;
    out = b;
    return cpu;
}

/* ==== Fase 18: config/dbg_never_free ========================================
 * dbg_fresh_mem does not give fresh ADDRESSES: its buffers are sub-allocated
 * first-fit from plume's shared 1 MiB heap chunks (plume_deko3d.cpp
 * Deko3DBuffer, dataAlloc) and freed after their fence, so the same addresses
 * come back a few frames later, exactly like the ring's. This pool does:
 * 64 MiB buffers of their own (each one a deko3d memory block), filled front
 * to back and kept until shutdown, so no GPU address is handed out twice
 * while the test runs.
 *
 * The game draws about 60 MB of vertices a second, so the pool is armed by
 * the L3+R3 capture (not at start-up, or the boot and the movies would have
 * eaten it) and lasts some tens of seconds. It stops at kNfMax, when the
 * driver refuses a block or when the host heap would be left with less than
 * kNfMargin; it says so in the log and every later allocation takes the
 * normal path again. It is never armed twice. */
constexpr uint64_t kNfChunk = 64ull << 20, kNfMax = 1408ull << 20, kNfMargin = 192ull << 20;
struct NfPool {
    std::vector<RefBuffer> chunks;
    uint8_t* cpu = nullptr;      // the newest chunk
    uint64_t off = 0, total = 0, allocs = 0, t_arm = 0;
    bool armed = false, dead = false;
};
NfPool s_nf;
uint32_t s_f18_flags = 0;   // what lmnx::gfx::fijarFase18 was last given

void nf_stop(const char* why)
{
    if (!s_nf.armed) return;
    s_nf.armed = false; s_nf.dead = true; s_nf.cpu = nullptr;
    std::fprintf(stderr, "[fase18] dbg_never_free: OUT OF DEDICATED MEMORY %.1f s after it was armed (%s): %llu MiB in "
                 "%zu blocks, %llu allocations. From here on the normal path: memory is reused again and the test is over\n",
                 double(now_ns() - s_nf.t_arm) / 1e9, why, (unsigned long long)(s_nf.total >> 20), s_nf.chunks.size(),
                 (unsigned long long)s_nf.allocs);
    s_f18_flags &= ~4u;
    lmnx::gfx::fijarFase18(s_f18_flags);
}

bool nf_grow()
{
    if ((uint64_t(s_nf.chunks.size()) + 1) * kNfChunk > kNfMax) { nf_stop("size limit of the test"); return false; }
    /* deko3d takes its blocks from the host heap: the game keeps its margin. */
    void* probe = std::malloc(size_t(kNfChunk + kNfMargin));
    if (!probe) { nf_stop("host heap margin reached"); return false; }
    std::free(probe);
    try {
        auto b = std::make_shared<Buffer>();
        b->dispositivo = s_context->dispositivo();
        const auto f = RenderBufferFlags(RenderBufferFlag::HOST_CACHED | RenderBufferFlag::STORAGE |
            RenderBufferFlag::CONSTANT | RenderBufferFlag::DEVICE_ADDRESSABLE);
        b->objeto = b->dispositivo->createBuffer(RenderBufferDesc::UploadBuffer(kNfChunk, f));
        b->bytes = kNfChunk;
        uint8_t* cpu = b->objeto ? static_cast<uint8_t*>(b->objeto->map(0, nullptr)) : nullptr;
        if (!cpu) { nf_stop("the driver gave no block"); return false; }
        s_nf.chunks.push_back(b);
        s_nf.cpu = cpu; s_nf.off = 0;
    } catch (const std::exception& e) {
        nf_stop(e.what());
        return false;
    }
    if (s_nf.chunks.size() % 4 == 0)
        std::fprintf(stderr, "[fase18] dbg_never_free: %zu MiB of blocks, %.1f s since it was armed, %llu allocations\n",
                     s_nf.chunks.size() * size_t(kNfChunk >> 20), double(now_ns() - s_nf.t_arm) / 1e9,
                     (unsigned long long)s_nf.allocs);
    return true;
}

uint8_t* nf_alloc(uint64_t bytes, RefBuffer& mem, uint64_t& at)
{
    if (!s_nf.armed) return nullptr;
    bytes = (bytes + 255u) & ~uint64_t(255u);
    if (!bytes || bytes > kNfChunk) return nullptr;
    if ((!s_nf.cpu || s_nf.off + bytes > kNfChunk) && !nf_grow()) return nullptr;
    mem = s_nf.chunks.back();
    at = s_nf.off;
    s_nf.off += bytes; s_nf.total += bytes; ++s_nf.allocs;
    return s_nf.cpu + at;
}

/* The L3+R3 capture arms it (mgs_gpu_capture_arm, under s_lock). */
void nf_arm()
{
    if (!s_context || s_nf.armed || s_nf.dead) return;
    s_nf.armed = true; s_nf.t_arm = now_ns();
    s_f18_flags |= 4u;
    lmnx::gfx::fijarFase18(s_f18_flags);
    std::fprintf(stderr, "[fase18] dbg_never_free: ARMED by the capture. Per-batch data, texture staging, copy parameters "
                 "and descriptor tables now come from memory that is never reused: up to %llu MiB in %llu MiB blocks "
                 "(the log says when it runs out)\n", (unsigned long long)(kNfMax >> 20), (unsigned long long)(kNfChunk >> 20));
}

/* Memory for one batch, one texture staging or one copy's parameters: the
 * never-free pool while it is armed (Fase 18), else a buffer of its own
 * (Fase 17, dbg_fresh_mem), else the ring. `at` is the offset inside `mem`.
 * `kind`: 0 ring, 1 own buffer, 2 never-free pool. Null if it could not. */
uint8_t* data_alloc(uint64_t bytes, RefBuffer& mem, uint64_t& at, int* kind = nullptr)
{
    if (s_nf.armed) {
        if (uint8_t* p = nf_alloc(bytes, mem, at)) { if (kind) *kind = 2; return p; }
    }
    if (dbg().fresh_mem) {
        at = 0;
        if (kind) *kind = 1;
        return fresh_alloc(bytes, mem);
    }
    at = ring_alloc(bytes);
    if (at == UINT64_MAX) return nullptr;
    mem = s_ring;
    if (kind) *kind = 0;
    return s_ring_cpu + at;
}

bool ring_create()
{
    auto b = std::make_shared<Buffer>();
    b->dispositivo = s_context->dispositivo();
    const auto f = RenderBufferFlags(RenderBufferFlag::HOST_CACHED | RenderBufferFlag::STORAGE |
        RenderBufferFlag::CONSTANT | RenderBufferFlag::DEVICE_ADDRESSABLE);
    b->objeto = b->dispositivo->createBuffer(RenderBufferDesc::UploadBuffer(kRingSegBytes * kRingSegs, f));
    b->bytes = kRingSegBytes * kRingSegs;
    if (!b->objeto) return false;
    auto* cpu = static_cast<uint8_t*>(b->objeto->map(0, nullptr));
    if (!cpu) return false;
    s_ring = b; s_ring_cpu = cpu;
    s_ring_seq.fill(SeqTok{}); s_ring_seg = 0; s_ring_off = 0;
    return true;
}

/* Fase 30g-1: the matrix-version ring (ring_create's recipe, kMtxBytes). s_lock held. */
bool mtx_create()
{
    try {
        auto b = std::make_shared<Buffer>();
        b->dispositivo = s_context->dispositivo();
        const auto f = RenderBufferFlags(RenderBufferFlag::HOST_CACHED | RenderBufferFlag::STORAGE |
            RenderBufferFlag::CONSTANT | RenderBufferFlag::DEVICE_ADDRESSABLE);
        b->objeto = b->dispositivo->createBuffer(RenderBufferDesc::UploadBuffer(kMtxBytes, f));
        b->bytes = kMtxBytes;
        if (!b->objeto) return false;
        auto* cpu = static_cast<uint8_t*>(b->objeto->map(0, nullptr));
        if (!cpu) return false;
        s_mtx = b; s_mtx_cpu = cpu;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpuv] matrix ring: %s\n", e.what());
        return false;
    }
    s_mtx_seq.fill(SeqTok{}); s_mtx_seg = 0; s_mtx_off = 0; s_mtx_cur = 0; s_mtx_gen = 0;
    s_mtx_have = false; s_xf_last_words = 0;
    return true;
}

/* ARGB rows into the ring as RGBA8 and a copy into `texture`. */
bool stage_texture(const RefTextura& texture, const uint32_t* argb,
                   unsigned width, unsigned height, unsigned stride, Paquete& into)
{
    const uint64_t bytes = uint64_t(width) * height * 4;
    RefBuffer ring;
    uint64_t at = 0;
    uint8_t* out = data_alloc(bytes, ring, at);   /* Fase 17/18: the ring, a buffer of its own or the never-free pool */
    if (!out) return false;
    for (unsigned y = 0; y < height; ++y) {
        const uint32_t* row = argb + size_t(y) * stride;
        uint8_t* o = out + size_t(y) * width * 4;
        for (unsigned x = 0; x < width; ++x) {
            const uint32_t c = row[x];
            o[x * 4 + 0] = uint8_t(c >> 16);
            o[x * 4 + 1] = uint8_t(c >> 8);
            o[x * 4 + 2] = uint8_t(c);
            o[x * 4 + 3] = uint8_t(c >> 24);
        }
    }
    data_publish(ring, at, bytes);
    into.operaciones.emplace_back(OperacionNativa{
        [texture, ring, width, height, at](RenderCommandList& cmd) {
            cmd.barriers(RenderBarrierStage::ALL,
                RenderTextureBarrier(texture->objeto.get(), RenderTextureLayout::COPY_DEST));
            const auto dst = RenderTextureCopyLocation::Subresource(texture->objeto.get());
            const auto src = RenderTextureCopyLocation::PlacedFootprint(
                ring->objeto.get(), RenderFormat::R8G8B8A8_UNORM, width, height, 1, width, at);
            cmd.copyTextureRegion(dst, src);
            cmd.barriers(RenderBarrierStage::ALL,
                RenderTextureBarrier(texture->objeto.get(), RenderTextureLayout::SHADER_READ));
        }});
    return true;
}

RefTextura upload_texture(const uint32_t* argb, unsigned width, unsigned height)
{
    if (!argb || !width || !height || uint64_t(width) * height * 4 > kRingSegBytes) return {};
    auto texture = s_context->crearTextura(RenderTextureDesc::Texture2D(
        width, height, 1, RenderFormat::R8G8B8A8_UNORM));
    if (!stage_texture(texture, argb, width, height, width, s_pending)) return {};
    ++s_uploads;
    return texture;
}

/* A texture the game samples that is really an EFB copy kept on the GPU. */
/* Fase 11: XFB-to-texture keys (see gpu.h mgs_gpu_xfb_tex_key). */
constexpr uint64_t kXfbKeyTag = 0x584642ull << 40;
uint64_t s_xfb_tex_misses = 0;
uint64_t s_depth_copies = 0;   /* Fase 12: depth EFB copies recorded on the GPU */

RefTextura copy_texture_for_key(uint64_t key)
{
    if (!key) return {};
    if ((key & ~((1ull << 40) - 1)) == kXfbKeyTag) {
        /* A draw sampling a GPU-only XFB copy: the ring entry with that
         * serial, if it has not been recycled since. s_lock is held here;
         * s_xfb_mu nests inside it (the documented order). */
        const uint64_t serial = key & ((1ull << 40) - 1);
        std::lock_guard<std::mutex> xg(s_xfb_mu);
        for (auto& s : s_xfb_slots)
            if (s.texture && s.serial == serial) return s.texture;
        ++s_xfb_tex_misses;
        return {};
    }
    for (auto& c : s_copy_slots)
        if (c.texture && c.key == key) { c.used = ++s_texture_clock; return c.texture; }
    for (auto& p : s_pal_slots)   /* Fase 35: a paletted read converted on the GPU */
        if (p.texture && p.key == key) { p.used = ++s_texture_clock; return p.texture; }
    return {};
}

/* Fase 16: what a bind key names, without touching any LRU clock.
 * 0 an ordinary texture (or nothing), 1 an EFB copy slot, 2 an XFB copy. */
int key_is_copy(uint64_t key, uint32_t* dest = nullptr, unsigned* w = nullptr, unsigned* h = nullptr)
{
    if (!key) return 0;
    if ((key & ~((1ull << 40) - 1)) == kXfbKeyTag) return 2;
    for (auto& c : s_copy_slots)
        if (c.texture && c.key == key) {
            if (dest) *dest = c.dest;
            if (w) *w = c.w;
            if (h) *h = c.h;
            return 1;
        }
    for (auto& p : s_pal_slots)   /* Fase 35 */
        if (p.texture && p.key == key) {
            if (dest) *dest = p.dest;
            if (w) *w = p.w;
            if (h) *h = p.h;
            return 1;
        }
    return 0;
}

/* Fase 41: GPU texture cache index + budget. s_textures holds up to 2048 slots
 * (256 and 96 MiB with config/tex_cache_small); lookups go through an
 * open-addressing table on the content-hash key (linear probing, backward-shift
 * deletion). LRU is a scan, but only on the miss path. */
void tex_cfg()
{
    static bool done = false;
    if (done) return;
    done = true;
    if (mgs_tex_cache_small()) { s_tex_limit = 256; s_tex_budget = 96ull << 20; }
}
unsigned tex_home(uint64_t key) { return unsigned(((key ^ (key >> 29)) * 0x9E3779B97F4A7C15ull) >> 52) & (kTexIndex - 1); }
int tex_find(uint64_t key)
{
    for (unsigned i = tex_home(key); s_tex_idx[i]; i = (i + 1) & (kTexIndex - 1)) {
        const auto& s = s_textures[s_tex_idx[i] - 1];
        if (s.texture && s.key == key) return int(s_tex_idx[i] - 1);
    }
    return -1;
}
void tex_idx_insert(unsigned slot)
{
    unsigned i = tex_home(s_textures[slot].key);
    while (s_tex_idx[i]) i = (i + 1) & (kTexIndex - 1);
    s_tex_idx[i] = uint16_t(slot + 1);
}
void tex_drop(unsigned slot)
{
    const unsigned mask = kTexIndex - 1;
    unsigned i = tex_home(s_textures[slot].key);
    while (s_tex_idx[i] && s_tex_idx[i] != slot + 1) i = (i + 1) & mask;
    if (s_tex_idx[i]) {
        unsigned j = i;
        for (;;) {
            j = (j + 1) & mask;
            if (!s_tex_idx[j]) break;
            const unsigned k = tex_home(s_textures[s_tex_idx[j] - 1].key);
            if (i <= j ? (i < k && k <= j) : (i < k || k <= j)) continue;
            s_tex_idx[i] = s_tex_idx[j];
            i = j;
        }
        s_tex_idx[i] = 0;
    }
    s_texture_bytes -= std::min(s_texture_bytes, s_textures[slot].bytes);
    s_textures[slot] = TextureSlot{};
    if (slot < s_tex_free_hint) s_tex_free_hint = slot;
}
int tex_lru()
{
    int lru = -1; uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < s_tex_limit; ++i)
        if (s_textures[i].texture && s_textures[i].used < oldest) { oldest = s_textures[i].used; lru = int(i); }
    return lru;
}

RefTextura texture_for(const MgsGpuBind& bind)
{
    if (auto c = copy_texture_for_key(bind.key)) {
        ++s_cache_hits;
        for (auto& p : s_pal_slots) if (p.texture && p.key == bind.key) { ++s_pal_hits; break; }   /* Fase 35: once per bind */
        return c;
    }
    if (!bind.texels || !bind.w || !bind.h) {
        if (!s_white) {
            const uint32_t white = 0xFFFFFFFFu;
            s_white = upload_texture(&white, 1, 1);
        }
        return s_white;
    }
    tex_cfg();
    if (bind.key) {
        const int si = tex_find(bind.key);
        if (si >= 0) {
            auto& slot = s_textures[si];
            if (slot.w != bind.w || slot.h != bind.h) {
                /* Fase 10: same key, different shape - a collision. Drop
                 * the old slot and upload this one (the old texture lives
                 * on in any submission still holding it). */
                ++s_tex_collisions;
                tex_drop(unsigned(si));
            } else {
                slot.used = ++s_texture_clock; ++s_cache_hits; return slot.texture;
            }
        }
    }
    auto texture = upload_texture(bind.texels, bind.w, bind.h);
    if (!texture || !bind.key) return texture;
    const uint64_t bytes = uint64_t(bind.w) * bind.h * 4;
    /* LRU under a byte budget and a slot count (Fase 41: 384 MiB / 2048). The
     * evicted texture lives on in any submission still holding it until that
     * submission's fence. */
    while (s_texture_bytes + bytes > s_tex_budget) {
        const int lru = tex_lru();
        if (lru < 0) return texture;
        tex_drop(unsigned(lru));
    }
    unsigned slot = s_tex_free_hint;
    while (slot < s_tex_limit && s_textures[slot].texture) ++slot;
    if (slot >= s_tex_limit) {
        const int lru = tex_lru();
        if (lru < 0) return texture;
        tex_drop(unsigned(lru));
        slot = unsigned(lru);
    }
    s_tex_free_hint = slot;
    s_textures[slot] = TextureSlot{bind.key, ++s_texture_clock, bytes, texture, bind.w, bind.h};
    s_texture_bytes += bytes;
    tex_idx_insert(slot);
    return texture;
}

/* Fase 5a: the per-pixel near-plane discard (v_zw.z < 0) disables early
 * depth on every draw, so it is no longer in the default shader. It is
 * injected (MGS_NEAR_DISCARD) only when the GPU near-clip path is on
 * (gpu_clip / gpu_clip_safe), which is the only user of it. */
const std::string& fragment_source()
{
    static std::string src;
    if (src.empty()) {
        src = MGS_GPU_DEKO_FRAGMENT_GLSL;
        if (mgs_raster_gpu_clip_mode() != 0) {
            const size_t nl = src.find('\n');   // after the #version line
            if (nl != std::string::npos) src.insert(nl + 1, "#define MGS_NEAR_DISCARD 1\n");
        }
    }
    return src;
}

/* Pipeline cache with LRU eviction (Fase 5a). When all slots were full the
 * old code returned slot 0's pipeline, i.e. the wrong blend/depth state.
 * Evicting only drops the slot's shared_ptr: every pending draw (Dibujo) and
 * every in-flight submission retains its own reference until its fence, so
 * nothing in use is freed. */
uint64_t s_pipe_clock = 0, s_pipe_evictions = 0, s_pipe_compiles = 0;
/* Ritmo (28/11/2026): DKSH cache counters (moved up) and the render thread's blocking pipeline builds, for the [pace] line. */
std::atomic<uint64_t> s_dksh_hits{0}, s_dksh_misses{0}, s_dksh_stores{0};
std::atomic<uint64_t> s_blk_n{0}, s_blk_ns{0}, s_blk_max_ns{0}, s_blk_win_max_ns{0}, s_blk_last_end_ns{0};
std::atomic<bool> s_blk_on{true};   /* false while prewarm_pipelines runs: its own compiles are not "blocked waits" */
/* Fase 33 (counter A, always on): EVERY wait of a thread on a pipeline build (blocking_compile), uam or not, of at least
 * 1 ms. pipe-waits / total / longest, plus a small ring of the latest ones for the "[pace] latch:" line, and the start of
 * the wait in progress (0 = none) for config/vi_hold_on_stall. */
std::atomic<uint64_t> s_pw_n{0}, s_pw_ns{0}, s_pw_max_ns{0}, s_pw_win_max_ns{0}, s_pw_active_since_ns{0};
constexpr unsigned kPwRing = 64;
std::atomic<uint64_t> s_pw_ring_end[kPwRing], s_pw_ring_dur[kPwRing];
std::atomic<unsigned> s_pw_ring_at{0};
std::atomic<uint64_t> s_keys_new_total{0};   /* Fase 33: new shader keys since boot (the window counter is reset by [pace]) */
/* Fase 33 (config/no_pipe_inline_dksh, preset 99): the pipeline a thread blocks on is built on that thread instead of
 * entering the queue of the single compile worker, where it could sit behind a cold specialised compile. Read once. */
bool pipe_inline_on()
{
    static int on = -1;
    if (on < 0) {
        bool off = std::getenv("MGS_NO_PIPE_INLINE_DKSH") != nullptr;
        if (FILE* f = std::fopen("sdmc:/switch/MGSTTS/config/no_pipe_inline_dksh", "rb")) { std::fclose(f); off = true; }
        on = off ? 0 : 1;
        std::fprintf(stderr, "[pace] pipe-inline-dksh: %s (config/no_pipe_inline_dksh turns it off: a blocking pipeline build "
                             "runs on the waiting thread, not behind the compile worker's queue)\n", on ? "on" : "OFF");
    }
    return on != 0;
}

/* Fase 23 (27/11/2026): the GX vertex shaders WITHOUT gl_ClipDistance while the near plane is clipped on the CPU
 * (raster.c mode 0, the default). Proven on the console with the frame bench (Fase 22, presets 65/71/72): with a
 * clip distance written - even a constant 1.0 - the clipper dropped a varying share of triangles that were wholly
 * inside the clip volume, with vertex-shader outputs equal to the CPU's; without it every pass was complete and the
 * picture identical (93/93). With the CPU clip the value is never negative, so nothing else changes.
 * Kept: GPU near clip (gpu_clip / gpu_clip_safe, which needs it), config/dbg_clipdist_keep (the old shader, for an
 * A/B) and config/dbg_clipdist_one (the Fase 22f test). Falls back to the plain text, and says so, if the expected
 * lines are not found. */
static std::string gx_strip_clipdist(const char* text, const char* write, const char* which)
{
    std::string src = text;
    const DbgSwitches& D = dbg();
    const int gpu_clip = mgs_raster_gpu_clip_mode();
    static constexpr char kDecl[] = "float gl_ClipDistance[1];";
    const size_t d = src.find(kDecl), w = src.find(write);
    if (d == std::string::npos || w == std::string::npos || d > w) {
        std::fprintf(stderr, "[fase23] %s: clip distance left as it is (the expected lines are not there)\n", which);
        return src;
    }
    if (D.clipdist_one) {
        src.replace(w, std::strlen(write), "gl_ClipDistance[0] = 1.0;");
        std::fprintf(stderr, "[fase23] %s: gl_ClipDistance[0] = 1.0 (config/dbg_clipdist_one, test only)\n", which);
    } else if (gpu_clip != 0 || D.clipdist_keep) {
        std::fprintf(stderr, "[fase23] %s: gl_ClipDistance kept (%s); the hardware clip-distance path drops whole "
                     "triangles at random (Fase 22)\n", which, gpu_clip != 0 ? "GPU near clip is on" : "config/dbg_clipdist_keep");
    } else {
        src.erase(w, std::strlen(write));
        src.erase(d, sizeof kDecl - 1);   /* d < w: the later one first */
        std::fprintf(stderr, "[fase23] %s: no gl_ClipDistance (the near plane is clipped on the CPU)\n", which);
    }
    return src;
}
const std::string& gx_attr_vertex_source()
{
    static const std::string src = gx_strip_clipdist(MGS_GPU_DEKO_VERTEX_ATTR_GLSL, "gl_ClipDistance[0] = a_extra.x;",
                                                     "gx_deko_attr.vert");
    return src;
}
/* Fase 27 (27/11/2026, config/xf_gpu): the GX vertex transform in the shader. The same six attributes as
 * gx_deko_attr.vert, but a_pos is the OBJECT-space position with w = the vertex's slot in the batch's matrix palette
 * (uniform block 4, filled by mgs_gpu_batch_tri_xf). The arithmetic is raster.c's, term for term: transform()
 * (row . (x, y, z, 1)), project() (perspective: w = -view z; orthographic: w = 1), then to_screen() and the GPU
 * vertex block in the linear-in-clip-space form of the Fase 4b homogeneous path:
 *   x = (cx * wx + (ox - bx) * w) * 2 / width - w,   y = w - (cy * wy + (oy - by) * w) * 2 / height,
 *   z = (cz * wz + oz * w) / 16777215,               w = w.
 * z is GX's 24-bit screen depth times w, and these pipelines CLIP depth (0 <= z <= w), which is GX's near plane
 * when oz == wz (raster.c checks it per triangle). No gl_ClipDistance (Fase 23). Outputs as gx_deko_attr.vert, so
 * every fragment shader (ubershader and generated) is unchanged; v_zw.x / v_zw.y is the same 0..1 depth for fog. */
constexpr char kXfVertexGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec4 a_pos;      /* object x, y, z; w = palette slot */
layout(location = 1) in vec4 a_colour;
layout(location = 2) in vec4 a_colour1;
layout(location = 3) in vec4 a_uv01;
layout(location = 4) in vec4 a_uv23;
layout(location = 5) in vec4 a_extra;
layout(std140, binding = 4) uniform XfBlock {
    vec4 proj0;          /* p0 p1 p2 p3 */
    vec4 proj1;          /* p4 p5 ortho 0 */
    vec4 vp0;            /* wx wy ox-bx oy-by */
    vec4 vp1;            /* wz oz 2/width 2/height */
    vec4 rows[3 * 128];  /* position matrices, three rows each */
} X;

out gl_PerVertex {
    vec4 gl_Position;
};

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec4 v_colour1;
layout(location = 2) out vec2 v_uv[4];
layout(location = 6) out vec3 v_zw;
layout(location = 8) out vec4 v_q;   /* Fase 99: q per texcoord, 1 = already divided */
layout(location = 9) out vec3 v_qx;  /* Fase 114: q of the extra slots (v_uvx, v_colour1.xy, v_colour1.zw) */
layout(location = 7) out vec2 v_uvx;

void main()
{
    int s = int(a_pos.w + 0.5) * 3;
    vec4 p = vec4(a_pos.xyz, 1.0);
    float vx = dot(X.rows[s], p);
    float vy = dot(X.rows[s + 1], p);
    float vz = dot(X.rows[s + 2], p);
    float cx, cy, cz, cw;
    if (X.proj1.z != 0.0) {
        cx = X.proj0.x * vx + X.proj0.y;
        cy = X.proj0.z * vy + X.proj0.w;
        cz = X.proj1.x * vz + X.proj1.y;
        cw = 1.0;
    } else {
        cx = X.proj0.x * vx + X.proj0.y * vz;
        cy = X.proj0.z * vy + X.proj0.w * vz;
        cz = X.proj1.x * vz + X.proj1.y;
        cw = -vz;
    }
    float px = (cx * X.vp0.x + X.vp0.z * cw) * X.vp1.z - cw;
    float py = cw - (cy * X.vp0.y + X.vp0.w * cw) * X.vp1.w;
    float pz = min((cz * X.vp1.x + X.vp1.y * cw) * (1.0 / 16777215.0), cw);   /* Fase 30g-0: far clamp as the CPU path (raster.c:3515) */
    gl_Position = vec4(px, py, pz, cw);
    v_colour = a_colour;
    v_colour1 = a_colour1;
    v_uv[0] = a_uv01.xy;
    v_uv[1] = a_uv01.zw;
    v_uv[2] = a_uv23.xy;
    v_uv[3] = a_uv23.zw;
    v_zw = vec3(pz, cw, cz + cw);
    v_q = vec4(1.0);
    v_qx = vec3(1.0);
    v_uvx = a_extra.yz;
}
)GLSL";
constexpr unsigned kXfPalette = 128;       /* matrices per batch; kXfVertexGLSL rows[3 * 128] */
constexpr unsigned kXfUboBinding = 4;      /* uniform block of the vertex stage */
constexpr uint64_t kXfUboBytes = 64 + uint64_t(kXfPalette) * 48;   /* header + palette, std140 */
/* Fase 27: the batch being built's uniform block (header + palette), its fill and the memo that maps an XF matrix
 * index to its palette slot. A memo entry is valid for one batch (s_xf_serial) and one XF content (mgs_gx_xf_gen). */
alignas(16) float s_xf_ubo[kXfUboBytes / 4] = {};
unsigned s_xf_used = 0;                 // palette slots filled
uint32_t s_xf_hdr_gen = 0;              // MgsGpuXfTri.hdr_gen of the header in s_xf_ubo
uint64_t s_xf_serial = 1;               // bumped at every batch start
struct XfMemo { uint64_t serial = 0; uint32_t gen = 0; unsigned slot = 0; };
std::array<XfMemo, 64> s_xf_memo{};
const float* s_draw_xf = nullptr;       // set by the flush for draw_keyed (null = no GPU transform)
unsigned s_draw_xf_used = 0;

/* Fase 30g-1 (config/gpuv_prim): the per-primitive path's vertex shader. Same arithmetic as kXfVertexGLSL
 * (raster.c transform/project/to_screen in the linear-in-clip-space form), but the position matrix comes from a
 * matrix VERSION in storage buffer 2 (a copy of xf_matrix in the first 64 of the 192 vec4 of an entry, Fase 30g-2)
 * and the header from uniform block 4 (it declares the first 64 bytes; 80 are bound).
 * Colours and texture coordinates arrive final (lighting/texgen stay on the CPU in this step). Outputs as
 * gx_deko_attr.vert, so every fragment shader is unchanged. No gl_ClipDistance (Fase 23). */
constexpr char kGpuvVertexGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec3 a_pos;
layout(location = 1) in uint a_idx;
layout(location = 2) in vec4 a_c0;
layout(location = 3) in vec4 a_c1;
#if GPUV_NUV > 0
layout(location = 4) in vec2 a_uv0;
#endif
#if GPUV_NUV > 1
layout(location = 5) in vec2 a_uv1;
#endif
#if GPUV_NUV > 2
layout(location = 6) in vec2 a_uv2;
#endif
#if GPUV_NUV > 3
layout(location = 7) in vec2 a_uv3;
#endif
#if GPUV_UVX
layout(location = 8) in vec2 a_uvx;
#endif
layout(std140, binding = 4) uniform GpuvHdr {
    vec4 proj0;   /* p0 p1 p2 p3 */
    vec4 proj1;   /* p4 p5 ortho 0 */
    vec4 vp0;     /* wx wy ox-bx oy-by */
    vec4 vp1;     /* wz oz 2/width 2/height */
} H;
layout(std430, binding = 2) readonly buffer GpuvMtx {
    vec4 m[];
} M;

out gl_PerVertex {
    vec4 gl_Position;
};

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec4 v_colour1;
layout(location = 2) out vec2 v_uv[4];
layout(location = 6) out vec3 v_zw;
layout(location = 8) out vec4 v_q;   /* Fase 99: q per texcoord, 1 = already divided */
layout(location = 9) out vec3 v_qx;  /* Fase 114: q of the extra slots (v_uvx, v_colour1.xy, v_colour1.zw) */
layout(location = 7) out vec2 v_uvx;

void main()
{
    uint b = (a_idx & 0x7FFu) * 192u + ((a_idx >> 16) & 0x3Fu);   /* 3072-byte entries (Fase 30g-2) */
    vec4 p = vec4(a_pos, 1.0);
    float vx = dot(M.m[b], p);
    float vy = dot(M.m[b + 1u], p);
    float vz = dot(M.m[b + 2u], p);
    float cx, cy, cz, cw;
    if (H.proj1.z != 0.0) {
        cx = H.proj0.x * vx + H.proj0.y;
        cy = H.proj0.z * vy + H.proj0.w;
        cz = H.proj1.x * vz + H.proj1.y;
        cw = 1.0;
    } else {
        cx = H.proj0.x * vx + H.proj0.y * vz;
        cy = H.proj0.z * vy + H.proj0.w * vz;
        cz = H.proj1.x * vz + H.proj1.y;
        cw = -vz;
    }
    float px = (cx * H.vp0.x + H.vp0.z * cw) * H.vp1.z - cw;
    float py = cw - (cy * H.vp0.y + H.vp0.w * cw) * H.vp1.w;
    float pz = (cz * H.vp1.x + H.vp1.y * cw) * (1.0 / 16777215.0);
    if (cw > 0.0) pz = min(pz, cw);   /* far clamp as the CPU path (raster.c:3515); not behind the eye */
    if (H.vp1.x > H.vp1.y && cw > 0.0 && cz + cw >= 0.0) pz = max(pz, 0.0);   /* FASE 203: depth slice, held at 0 as the CPU path; GX near plane kept */
    gl_Position = vec4(px, py, pz, cw);
    v_colour = a_c0;
    v_colour1 = a_c1;
#if GPUV_NUV > 0
    v_uv[0] = a_uv0;
#else
    v_uv[0] = vec2(0.0);
#endif
#if GPUV_NUV > 1
    v_uv[1] = a_uv1;
#else
    v_uv[1] = vec2(0.0);
#endif
#if GPUV_NUV > 2
    v_uv[2] = a_uv2;
#else
    v_uv[2] = vec2(0.0);
#endif
#if GPUV_NUV > 3
    v_uv[3] = a_uv3;
#else
    v_uv[3] = vec2(0.0);
#endif
    v_zw = vec3(pz, cw, cz + cw);
    v_q = vec4(1.0);
    v_qx = vec3(1.0);
#if GPUV_UVX
    v_uvx = a_uvx;
#else
    v_uvx = vec2(0.0);
#endif
}
)GLSL";
constexpr uint32_t kGpuvMtxBinding = 2;   /* Fase 30g-1: storage buffer of the vertex stage (matrix versions) */
constexpr uint32_t kGpuvRawVtxBinding = 5, kGpuvRawArrBinding = 6, kGpuvRawRecBinding = 7;   /* Fase 30g-3 */

/* Fase 30g-1: one source per compact vertex format (fmt & 31). s_lock held (pipeline building). */
/* Fase 113: per PIXEL by default again, now in the specialised TEV shaders too
 * (tev_shadergen.cpp); config/no_tex_proj_pixel = per vertex, as fase100-112. */
extern "C" int mgs_gx_proj_pixel_on(void)
{
    static int on = -1;
    if (on < 0) {
        FILE* f = std::fopen("sdmc:/switch/MGSTTS/config/no_tex_proj_pixel", "rb");
        on = f ? 0 : 1;
        if (f) std::fclose(f);
        std::fprintf(stderr, "[fase113] projected texcoords divided per %s (ubershader + specialised; config/no_tex_proj_pixel)\n",
                     on ? "PIXEL, as GX" : "VERTEX");
    }
    return on;
}

/* Fase 114: diagnostic switches for the upside-down background shadows (ninja CG), read once:
 * bit 0 config/proj_negq_cut = a projected texcoord with q < 0 (surface behind the projector,
 * back-projection) samples far outside the map; bit 1 config/proj_flip_t = t -> 1 - t on projected
 * texcoords (map copied with Y flipped). Specialised TEV shaders only (tev_shadergen.cpp). */
extern "C" int mgs_gx_proj_diag(void)
{
    static int v = -1;
    if (v < 0) {
        v = 0;
        FILE* f = std::fopen("sdmc:/switch/MGSTTS/config/proj_negq_cut", "rb");
        if (f) { v |= 1; std::fclose(f); }
        f = std::fopen("sdmc:/switch/MGSTTS/config/proj_flip_t", "rb");
        if (f) { v |= 2; std::fclose(f); }
        std::fprintf(stderr, "[fase114] projected texcoord diag: negq_cut=%d flip_t=%d (config/proj_negq_cut, config/proj_flip_t)\n",
                     v & 1, (v >> 1) & 1);
    }
    return v;
}

/* Fase 99: config/no_tex_proj_pixel = projected texcoords divided per vertex in the LIT/RAW shaders, as before. */
static void proj_pixel_apply(std::string& src)
{
    static int off = -1;
    if (off < 0) off = mgs_gx_proj_pixel_on() ? 0 : 1;
    if (!off) return;
    static const char kOn[] = "const bool kProjPixel = true;";
    const size_t at = src.find(kOn);
    if (at != std::string::npos) src.replace(at, sizeof kOn - 1, "const bool kProjPixel = false;");
}

const std::string& gpuv_vertex_source(unsigned fmt)
{
    static std::string cache[32];
    std::string& s = cache[fmt & 31u];
    if (s.empty()) {
        s = kGpuvVertexGLSL;
        const size_t nl = s.find('\n');
        char defs[96];
        std::snprintf(defs, sizeof defs, "#define GPUV_NUV %u\n#define GPUV_UVX %u\n",
                      MGS_GPUV_NUV(fmt), (fmt & MGS_GPUV_UVX) ? 1u : 0u);
        s.insert(nl + 1, defs);
        proj_pixel_apply(s);
    }
    return s;
}

/* Fase 30g-2 (config/gpuv_light): the LIT vertex shader. Position as kGpuvVertexGLSL; lighting and texgen are
 * vertex.c's apply_lighting/light_attn/vtx_finish line for line (their C form: gpuv.h gpuv_ref_colours/gpuv_ref_tc).
 * XF state from the vertex's XF version (storage buffer 2, 768 words per entry), the output map (Fase 25 slots) in
 * uniform block 4. Outputs as gx_deko_attr.vert: every fragment shader is unchanged. No gl_ClipDistance (Fase 23). */
constexpr char kGpuvLitVertexGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec3 a_pos;
layout(location = 1) in uint a_idx;
layout(location = 2) in uint a_c0;
layout(location = 3) in uint a_c1;
layout(location = 4) in uvec2 a_tm;
#if GPUV_NRM
layout(location = 5) in vec3 a_nrm;
#endif
#if GPUV_NBT
layout(location = 6) in vec3 a_bt0;
layout(location = 7) in vec3 a_bt1;
#endif
#if GPUV_NTIN > 0
layout(location = 8) in vec2 a_t0;
#endif
#if GPUV_NTIN > 1
layout(location = 9) in vec2 a_t1;
#endif
#if GPUV_NTIN > 2
layout(location = 10) in vec2 a_t2;
#endif
#if GPUV_NTIN > 3
layout(location = 11) in vec2 a_t3;
#endif
#if GPUV_NTIN > 4
layout(location = 12) in vec2 a_t4;
#endif
#if GPUV_NTIN > 5
layout(location = 13) in vec2 a_t5;
#endif
#if GPUV_NTIN > 6
layout(location = 14) in vec2 a_t6;
#endif
#if GPUV_NTIN > 7
layout(location = 15) in vec2 a_t7;
#endif
layout(std140, binding = 4) uniform GpuvHdr {
    vec4 proj0;   /* p0 p1 p2 p3 */
    vec4 proj1;   /* p4 p5 ortho 0 */
    vec4 vp0;     /* wx wy ox-bx oy-by */
    vec4 vp1;     /* wz oz 2/width 2/height */
    uvec4 map;    /* x: output map, 4 bits per slot = texcoord + 1 */
} H;
layout(std430, binding = 2) readonly buffer GpuvXf {
    uint w[];
} X;

out gl_PerVertex {
    vec4 gl_Position;
};

layout(location = 0) out vec4 v_colour;
layout(location = 1) out vec4 v_colour1;
layout(location = 2) out vec2 v_uv[4];
layout(location = 6) out vec3 v_zw;
layout(location = 8) out vec4 v_q;   /* Fase 99: q per texcoord, 1 = already divided */
layout(location = 9) out vec3 v_qx;  /* Fase 114: q of the extra slots (v_uvx, v_colour1.xy, v_colour1.zw) */
layout(location = 7) out vec2 v_uvx;

const uint W_MTX = 0u, W_NRM = 256u, W_POST = 352u, W_LIGHT = 608u, W_CFG = 736u;
uint g_b;

uint xu(uint i) { return X.w[g_b + i]; }
float xf(uint i) { return uintBitsToFloat(X.w[g_b + i]); }
vec4 xrow(uint i) { return vec4(xf(i), xf(i + 1u), xf(i + 2u), xf(i + 3u)); }

vec3 nrm_obj()
{
#if GPUV_NRM
    return a_nrm;
#else
    return vec3(0.0);
#endif
}
vec3 bt(uint k)
{
#if GPUV_NBT
    return k == 0u ? a_bt0 : a_bt1;
#else
    return vec3(0.0);
#endif
}
vec2 rawtex(uint k)
{
#if GPUV_NTIN > 0
    if (k == 0u) return a_t0;
#endif
#if GPUV_NTIN > 1
    if (k == 1u) return a_t1;
#endif
#if GPUV_NTIN > 2
    if (k == 2u) return a_t2;
#endif
#if GPUV_NTIN > 3
    if (k == 3u) return a_t3;
#endif
#if GPUV_NTIN > 4
    if (k == 4u) return a_t4;
#endif
#if GPUV_NTIN > 5
    if (k == 5u) return a_t5;
#endif
#if GPUV_NTIN > 6
    if (k == 6u) return a_t6;
#endif
#if GPUV_NTIN > 7
    if (k == 7u) return a_t7;
#endif
    return vec2(0.0);
}

float safe_div(float n, float d) { return d == 0.0 ? (n > 0.0 ? 1.0 : 0.0) : n / d; }
vec3 lv_norm(vec3 a) { float l = sqrt(dot(a, a)); if (l > 0.0) a = a / l; return a; }
int c255(float f) { if (!(f > 0.0)) return 0; if (f >= 255.0) return 255; return int(f); }
vec4 argb(uint c) { return vec4(float((c >> 16) & 255u), float((c >> 8) & 255u), float(c & 255u), float(c >> 24)) * (1.0 / 255.0); }

float light_attn(uint li, uint ctl, vec3 pos, vec3 nrm, out float dif)
{
    uint L = W_LIGHT + li * 16u;
    vec3 lpos = vec3(xf(L + 10u), xf(L + 11u), xf(L + 12u));
    vec3 ldirv = vec3(xf(L + 13u), xf(L + 14u), xf(L + 15u));
    vec3 ca = vec3(xf(L + 4u), xf(L + 5u), xf(L + 6u));
    vec3 da = vec3(xf(L + 7u), xf(L + 8u), xf(L + 9u));
    vec3 ld = lpos - pos;
    uint attnfunc = (ctl >> 9) & 3u, diffunc = (ctl >> 7) & 3u;
    float attn;
    if (attnfunc == 1u) {
        ld = lv_norm(ld);
        attn = dot(ld, nrm) >= 0.0 ? dot(ldirv, nrm) : 0.0;
        if (attn < 0.0) attn = 0.0;
        vec3 al = vec3(1.0, attn, attn * attn);
        if (diffunc != 0u) da = lv_norm(da);
        float c = dot(al, ca);
        attn = safe_div(c > 0.0 ? c : 0.0, dot(al, da));
    } else if (attnfunc == 3u) {
        float d2 = dot(ld, ld), d = sqrt(d2);
        if (d > 0.0) ld = ld / d;
        attn = dot(ld, ldirv);
        if (attn < 0.0) attn = 0.0;
        float c = ca.x + ca.y * attn + ca.z * attn * attn;
        float k = da.x + da.y * d + da.z * d2;
        attn = safe_div(c > 0.0 ? c : 0.0, k);
    } else {
        ld = lv_norm(ld);
        if (ld.x == 0.0 && ld.y == 0.0 && ld.z == 0.0) ld = nrm;
        attn = 1.0;
    }
    dif = dot(ld, nrm);
    if (diffunc == 0u) dif = 1.0;
    else if (diffunc == 2u && dif < 0.0) dif = 0.0;
    return attn;
}

void lighting(vec3 vpos, out uint o0, out uint o1)
{
    uint vtx[2] = uint[2](a_c0, a_c1);
    uint outc[2] = uint[2](a_c0, a_c1);
    uint nch = xu(W_CFG + 0u), chw = xu(W_CFG + 1u);
    if (chw != 0u && nch != 0u) {
        if (nch > 2u) nch = 2u;
        bool have = false;
        vec3 nrm = vec3(0.0);
        for (uint ch = 0u; ch < 2u; ++ch) {
            uint cc = xu(W_CFG + 6u + ch), ac = xu(W_CFG + 8u + ch);
            uint matr = xu(W_CFG + 4u + ch), ambr = xu(W_CFG + 2u + ch);
            if (ch >= nch) { outc[ch] = 0u; continue; }
            if ((chw & ((1u << ch) | (4u << ch))) == 0u) { outc[ch] = vtx[ch]; continue; }
            ivec4 mat, res = ivec4(0);
            if ((cc & 1u) != 0u) mat.xyz = ivec3(int((vtx[ch] >> 16) & 255u), int((vtx[ch] >> 8) & 255u), int(vtx[ch] & 255u));
            else mat.xyz = ivec3(int(matr >> 24), int((matr >> 16) & 255u), int((matr >> 8) & 255u));
            mat.w = (ac & 1u) != 0u ? int(vtx[ch] >> 24) : int(matr & 255u);
            for (uint k = 0u; k < 2u; ++k) {
                uint ctl = k != 0u ? ac : cc;
                if (((ctl >> 1) & 1u) == 0u) {
                    if (k == 0u) res.xyz = mat.xyz; else res.w = mat.w;
                    continue;
                }
                if (!have) {
                    uint q = (a_idx >> 22) & 31u;
                    vec3 n = nrm_obj();
                    if (q * 3u + 9u <= 96u) {
                        uint b = W_NRM + q * 3u;
                        nrm.x = xf(b + 0u) * n.x + xf(b + 1u) * n.y + xf(b + 2u) * n.z;
                        nrm.y = xf(b + 3u) * n.x + xf(b + 4u) * n.y + xf(b + 5u) * n.z;
                        nrm.z = xf(b + 6u) * n.x + xf(b + 7u) * n.y + xf(b + 8u) * n.z;
                    } else nrm = n;
                    nrm = lv_norm(nrm);
                    have = true;
                }
                vec3 acc;
                if (((ctl >> 6) & 1u) != 0u) {
                    acc = vec3(float((vtx[ch] >> 16) & 255u), float((vtx[ch] >> 8) & 255u), float(vtx[ch] & 255u));
                    if (k != 0u) acc.x = float(vtx[ch] >> 24);
                } else {
                    acc = vec3(float(ambr >> 24), float((ambr >> 16) & 255u), float((ambr >> 8) & 255u));
                    if (k != 0u) acc.x = float(ambr & 255u);
                }
                uint mask = ((ctl >> 2) & 15u) | (((ctl >> 11) & 15u) << 4);
                for (uint li = 0u; li < 8u; ++li) {
                    if ((mask & (1u << li)) == 0u) continue;
                    float dif;
                    float wgt = light_attn(li, ctl, vpos, nrm, dif);
                    wgt *= dif;
                    uint lc = xu(W_LIGHT + li * 16u + 3u);
                    if (k != 0u) acc.x += float(lc & 255u) * wgt;
                    else {
                        acc.x += float(lc >> 24) * wgt;
                        acc.y += float((lc >> 16) & 255u) * wgt;
                        acc.z += float((lc >> 8) & 255u) * wgt;
                    }
                }
                if (k != 0u) { int l = c255(acc.x); res.w = (mat.w * (l + (l >> 7))) >> 8; }
                else {
                    int l0 = c255(acc.x), l1 = c255(acc.y), l2 = c255(acc.z);
                    res.x = (mat.x * (l0 + (l0 >> 7))) >> 8;
                    res.y = (mat.y * (l1 + (l1 >> 7))) >> 8;
                    res.z = (mat.z * (l2 + (l2 >> 7))) >> 8;
                }
            }
            outc[ch] = (uint(res.w) << 24) | (uint(res.x) << 16) | (uint(res.y) << 8) | uint(res.z);
        }
    }
    o0 = outc[0]; o1 = outc[1];
}

/* Fase 99: (s, t, q) before the divide; the divide is per pixel (gxtev_deko.frag v_q) for v_uv. */
vec3 tcq(uint s)
{
    uint ntg = min(xu(W_CFG + 10u), 8u);
    if (s >= ntg) return vec3(rawtex(s), 1.0);
    uint cfg = xu(W_CFG + 12u + s);
    uint stq = (cfg >> 1) & 1u, abc1 = (cfg >> 2) & 1u, type = (cfg >> 4) & 7u, srow = (cfg >> 7) & 31u;
    if (type != 0u) return vec3(rawtex(s), 1.0);
    vec3 sv;
    if (srow == 0u) sv = a_pos;
    else if (srow == 1u) sv = nrm_obj();
    else if (srow == 3u || srow == 4u) sv = bt(srow - 3u);
    else if (srow >= 5u && srow <= 12u) sv = vec3(rawtex(srow - 5u), 1.0);
    else return vec3(rawtex(s), 1.0);
    if (isnan(sv.x)) sv.x = 1.0;
    if (isnan(sv.y)) sv.y = 1.0;
    if (isnan(sv.z)) sv.z = 1.0;
    uint row = ((s < 4u ? a_tm.x : a_tm.y) >> (8u * (s & 3u))) & 255u;
    vec4 m0 = vec4(1.0, 0.0, 0.0, 0.0), m1 = vec4(0.0, 1.0, 0.0, 0.0), m2 = vec4(0.0, 0.0, 1.0, 0.0);
    if (!(row >= 60u || row * 4u + (stq != 0u ? 12u : 8u) > 256u)) {
        uint b = W_MTX + row * 4u;
        m0 = xrow(b); m1 = xrow(b + 4u); m2 = xrow(b + 8u);
    }
    float s0, t0, q0;
    if (abc1 != 0u) {
        s0 = m0.x * sv.x + m0.y * sv.y + m0.z * sv.z + m0.w;
        t0 = m1.x * sv.x + m1.y * sv.y + m1.z * sv.z + m1.w;
        q0 = stq != 0u ? m2.x * sv.x + m2.y * sv.y + m2.z * sv.z + m2.w : 1.0;
    } else {
        s0 = m0.x * sv.x + m0.y * sv.y + m0.z + m0.w;
        t0 = m1.x * sv.x + m1.y * sv.y + m1.z + m1.w;
        q0 = stq != 0u ? m2.x * sv.x + m2.y * sv.y + m2.z + m2.w : 1.0;
    }
    if (xu(W_CFG + 11u) != 0u) {
        uint pi = xu(W_CFG + 20u + s), pidx = pi & 63u;
        vec4 p0 = vec4(1.0, 0.0, 0.0, 0.0), p1 = vec4(0.0, 1.0, 0.0, 0.0), p2 = vec4(0.0, 0.0, 1.0, 0.0);
        if (pidx * 4u + 12u <= 256u) {
            uint b = W_POST + pidx * 4u;
            p0 = xrow(b); p1 = xrow(b + 4u); p2 = xrow(b + 8u);
        }
        float a = s0, bb = t0, c = q0;
        if (((pi >> 8) & 1u) != 0u) {
            float len = sqrt(a * a + bb * bb + c * c);
            if (len > 0.0) { a /= len; bb /= len; c /= len; }
        }
        s0 = p0.x * a + p0.y * bb + p0.z * c + p0.w;
        t0 = p1.x * a + p1.y * bb + p1.z * c + p1.w;
        q0 = p2.x * a + p2.y * bb + p2.z * c + p2.w;
    }
    if (q0 == 0.0) {
        s0 = s0 * 0.5; t0 = t0 * 0.5;
        s0 = s0 < -1.0 ? -1.0 : (s0 > 1.0 ? 1.0 : s0);
        t0 = t0 < -1.0 ? -1.0 : (t0 > 1.0 ? 1.0 : t0);
        q0 = 1.0;
    }
    return vec3(s0, t0, q0);
}
const bool kProjPixel = true;   /* Fase 99: config/no_tex_proj_pixel makes it false (per-vertex divide, as before) */
vec2 tc(uint s)
{
    vec3 r = tcq(s);
    return r.z == 1.0 ? r.xy : r.xy / r.z;
}

void main()
{
    g_b = (a_idx & 0x7FFu) * 768u;
    uint r = W_MTX + ((a_idx >> 16) & 63u) * 4u;
    vec3 vp;
    vp.x = xf(r + 0u) * a_pos.x + xf(r + 1u) * a_pos.y + xf(r + 2u)  * a_pos.z + xf(r + 3u);
    vp.y = xf(r + 4u) * a_pos.x + xf(r + 5u) * a_pos.y + xf(r + 6u)  * a_pos.z + xf(r + 7u);
    vp.z = xf(r + 8u) * a_pos.x + xf(r + 9u) * a_pos.y + xf(r + 10u) * a_pos.z + xf(r + 11u);
    float cx, cy, cz, cw;
    if (H.proj1.z != 0.0) {
        cx = H.proj0.x * vp.x + H.proj0.y;
        cy = H.proj0.z * vp.y + H.proj0.w;
        cz = H.proj1.x * vp.z + H.proj1.y;
        cw = 1.0;
    } else {
        cx = H.proj0.x * vp.x + H.proj0.y * vp.z;
        cy = H.proj0.z * vp.y + H.proj0.w * vp.z;
        cz = H.proj1.x * vp.z + H.proj1.y;
        cw = -vp.z;
    }
    float px = (cx * H.vp0.x + H.vp0.z * cw) * H.vp1.z - cw;
    float py = cw - (cy * H.vp0.y + H.vp0.w * cw) * H.vp1.w;
    float pz = (cz * H.vp1.x + H.vp1.y * cw) * (1.0 / 16777215.0);
    if (cw > 0.0) pz = min(pz, cw);   /* far clamp as the CPU path (raster.c:3515); not behind the eye */
    if (H.vp1.x > H.vp1.y && cw > 0.0 && cz + cw >= 0.0) pz = max(pz, 0.0);   /* FASE 203: depth slice, held at 0 as the CPU path; GX near plane kept */
    gl_Position = vec4(px, py, pz, cw);
    v_zw = vec3(pz, cw, cz + cw);
    v_q = vec4(1.0);
    v_qx = vec3(1.0);

    uint o0, o1;
    lighting(vp, o0, o1);
    v_colour = argb(o0);
    vec4 c1 = argb(o1);
    uint mp = H.map.x;
    for (uint u = 0u; u < 4u; ++u) {
        uint sl = (mp >> (4u * u)) & 15u;
        if (sl != 0u) {
            vec3 r = tcq(sl - 1u);
            if (kProjPixel) { v_uv[u] = r.xy; v_q[u] = r.z; }
            else v_uv[u] = r.z == 1.0 ? r.xy : r.xy / r.z;
        } else v_uv[u] = vec2(0.0);
    }
    uint sx = (mp >> 16) & 15u, s1 = (mp >> 20) & 15u, s2 = (mp >> 24) & 15u;
    /* Fase 114: the extra slots are divided per pixel too (they were still per vertex) */
    if (sx != 0u) { vec3 r = tcq(sx - 1u);
        if (kProjPixel) { v_uvx = r.xy; v_qx.x = r.z; } else v_uvx = r.z == 1.0 ? r.xy : r.xy / r.z; }
    else v_uvx = vec2(0.0);
    if (s1 != 0u) { vec3 r = tcq(s1 - 1u);
        if (kProjPixel) { c1.xy = r.xy; v_qx.y = r.z; } else c1.xy = r.z == 1.0 ? r.xy : r.xy / r.z; }
    if (s2 != 0u) { vec3 r = tcq(s2 - 1u);
        if (kProjPixel) { c1.zw = r.xy; v_qx.z = r.z; } else c1.zw = r.z == 1.0 ? r.xy : r.xy / r.z; }
    v_colour1 = c1;
}
)GLSL";

/* Fase 30g-2: one source per LIT format (fmt & 0x3F). s_lock held (pipeline building). */
const std::string& gpuv_lit_vertex_source(unsigned fmt)
{
    static std::string cache[64];
    std::string& s = cache[fmt & 63u];
    if (s.empty()) {
        s = kGpuvLitVertexGLSL;
        const size_t nl = s.find('\n');
        char defs[128];
        std::snprintf(defs, sizeof defs, "#define GPUV_NTIN %u\n#define GPUV_NRM %u\n#define GPUV_NBT %u\n",
                      MGS_GPUV_L_NTIN(fmt), (fmt & MGS_GPUV_L_NRM) ? 1u : 0u, (fmt & MGS_GPUV_L_NBT) ? 1u : 0u);
        s.insert(nl + 1, defs);
        proj_pixel_apply(s);
    }
    return s;
}

/* Fase 30g-3 (config/gpuv_raw): the RAW vertex shader's head. The LIT shader's vertex inputs become globals decoded from
 * the raw GX stream (storage buffer 5), the indexed array windows (6) and the primitive record (7); gpuv.h gpuv_raw_ref is
 * the C form of gpuv_raw_decode(). The rest of the shader is kGpuvLitVertexGLSL from its storage buffer 2 on. */
constexpr char kGpuvRawHeadGLSL[] = R"GLSL(#version 460
#define GPUV_NTIN 8
#define GPUV_NRM 1
#define GPUV_NBT 1
layout(location = 0) in uint a_rec;
layout(std140, binding = 4) uniform GpuvHdr {
    vec4 proj0;   /* p0 p1 p2 p3 */
    vec4 proj1;   /* p4 p5 ortho 0 */
    vec4 vp0;     /* wx wy ox-bx oy-by */
    vec4 vp1;     /* wz oz 2/width 2/height */
    uvec4 map;    /* x: output map, 4 bits per slot = texcoord + 1 */
} H;
layout(std430, binding = 5) readonly buffer GpuvRawVtx { uint V[]; } RV;
layout(std430, binding = 6) readonly buffer GpuvRawArr { uint A[]; } RA;
layout(std430, binding = 7) readonly buffer GpuvRawRec { uint W[]; } RR;

vec3 a_pos; uint a_idx; uint a_c0; uint a_c1; uvec2 a_tm;
vec3 a_nrm; vec3 a_bt0; vec3 a_bt1;
vec2 g_t[8];
#define a_t0 g_t[0]
#define a_t1 g_t[1]
#define a_t2 g_t[2]
#define a_t3 g_t[3]
#define a_t4 g_t[4]
#define a_t5 g_t[5]
#define a_t6 g_t[6]
#define a_t7 g_t[7]

uint g_r, g_vb;
uint rw(uint k) { return RR.W[g_r + k]; }
uint le_v(uint b) { uint w = b >> 2u, s = (b & 3u) << 3u; uint x = RV.V[w]; return s == 0u ? x : (x >> s) | (RV.V[w + 1u] << (32u - s)); }
uint le_a(uint b) { uint w = b >> 2u, s = (b & 3u) << 3u; uint x = RA.A[w]; return s == 0u ? x : (x >> s) | (RA.A[w + 1u] << (32u - s)); }
uint rld(bool ar, uint b) { return ar ? le_a(b) : le_v(b); }
uint be16(uint x) { return ((x & 255u) << 8u) | ((x >> 8u) & 255u); }
uint be32(uint x) { return (x << 24u) | ((x & 0xFF00u) << 8u) | ((x >> 8u) & 0xFF00u) | (x >> 24u); }
float sc_of(uint sh) { return uintBitsToFloat((127u - (sh & 31u)) << 23u); }
uint cs_of(uint fmt) { return fmt == 4u ? 4u : (fmt >= 2u ? 2u : 1u); }
float comp(uint x, uint fmt, float s)
{
    if (fmt == 0u) return float(x & 255u) * s;
    if (fmt == 1u) return float(int(x << 24u) >> 24) * s;
    if (fmt == 2u) return float(be16(x)) * s;
    if (fmt == 3u) return float(int(be16(x) << 16u) >> 16) * s;
    return uintBitsToFloat(be32(x));
}
uint gx_expand(uint v, uint bits) { uint o = v << (8u - bits); return o | (o >> bits); }
uint colour(uint x, uint fmt)
{
    uint p0 = x & 255u, p1 = (x >> 8u) & 255u, p2 = (x >> 16u) & 255u, p3 = x >> 24u;
    if (fmt == 0u) { uint c = (p0 << 8u) | p1;
        return 0xFF000000u | (gx_expand((c >> 11u) & 31u, 5u) << 16u) | (gx_expand((c >> 5u) & 63u, 6u) << 8u) | gx_expand(c & 31u, 5u); }
    if (fmt == 1u || fmt == 2u) return 0xFF000000u | (p0 << 16u) | (p1 << 8u) | p2;
    if (fmt == 3u) { uint c = (p0 << 8u) | p1;
        return (gx_expand(c & 15u, 4u) << 24u) | (gx_expand((c >> 12u) & 15u, 4u) << 16u) | (gx_expand((c >> 8u) & 15u, 4u) << 8u) | gx_expand((c >> 4u) & 15u, 4u); }
    if (fmt == 4u) { uint c = (p0 << 16u) | (p1 << 8u) | p2;
        return (gx_expand(c & 63u, 6u) << 24u) | (gx_expand((c >> 18u) & 63u, 6u) << 16u) | (gx_expand((c >> 12u) & 63u, 6u) << 8u) | gx_expand((c >> 6u) & 63u, 6u); }
    return (p3 << 24u) | (p0 << 16u) | (p1 << 8u) | p2;
}
uint idx_at(uint d, uint j) { uint kind = (d >> 8u) & 3u, o = g_vb + (d & 255u); uint x = le_v(o + (kind == 3u ? 2u * j : j)); return kind == 3u ? be16(x) : (x & 255u); }
uint elem(uint a, uint i) { return rw(20u + 2u * a) + i * rw(21u + 2u * a); }

void gpuv_raw_decode()
{
    g_r = a_rec * 48u;
    uint d0 = rw(0u), vsize = d0 & 255u, cpa = rw(17u), cpb = rw(18u), pn = (d0 >> 8u) & 255u;
    g_vb = rw(19u) + uint(gl_VertexID) * vsize;
    uint pm = pn != 255u ? (le_v(g_vb + pn) & 255u) : (cpa & 63u);
    uint tm[8];
    for (uint i = 0u; i < 4u; ++i) tm[i] = (cpa >> (6u + 6u * i)) & 63u;
    for (uint i = 4u; i < 8u; ++i) tm[i] = (cpb >> (6u * (i - 4u))) & 63u;
    for (uint i = 0u; i < 8u; ++i) {
        uint o = (rw(1u + (i >> 2u)) >> (8u * (i & 3u))) & 255u;
        if (o != 255u) tm[i] = le_v(g_vb + o) & 255u;
    }
    uint id = pm & 63u;
    if (id * 4u + 12u > 256u) id = 0u;
    a_idx = rw(16u) | (id << 16u) | ((pm & 31u) << 22u);
    a_tm = uvec2(tm[0] | (tm[1] << 8u) | (tm[2] << 16u) | (tm[3] << 24u), tm[4] | (tm[5] << 8u) | (tm[6] << 16u) | (tm[7] << 24u));
    a_pos = vec3(0.0); a_nrm = vec3(0.0); a_bt0 = vec3(0.0); a_bt1 = vec3(0.0);
    a_c0 = 0xFFFFFFFFu; a_c1 = 0xFFFFFFFFu;
    for (uint k = 0u; k < 8u; ++k) g_t[k] = vec2(0.0);
    uint d = rw(3u), kind = (d >> 8u) & 3u;                       /* position */
    if (kind != 0u) {
        uint fmt = (d >> 10u) & 7u, cs = cs_of(fmt);
        float s = sc_of((d >> 14u) & 31u);
        bool ar = kind >= 2u;
        uint b = ar ? elem(0u, idx_at(d, 0u)) : g_vb + (d & 255u);
        a_pos.x = comp(rld(ar, b), fmt, s);
        a_pos.y = comp(rld(ar, b + cs), fmt, s);
        if (((d >> 13u) & 1u) != 0u) a_pos.z = comp(rld(ar, b + 2u * cs), fmt, s);
    }
    d = rw(4u); kind = (d >> 8u) & 3u;                             /* normal / NBT */
    if (kind != 0u) {
        uint fmt = (d >> 10u) & 7u, cs = cs_of(fmt);
        float s = sc_of(fmt == 4u ? 0u : (fmt == 0u ? 7u : (fmt == 1u ? 6u : (fmt == 2u ? 15u : 14u))));
        uint vecs = ((d >> 13u) & 1u) != 0u ? 3u : 1u;
        bool ar = kind >= 2u;
        vec3 nv[3] = vec3[3](vec3(0.0), vec3(0.0), vec3(0.0));
        for (uint j = 0u; j < vecs; ++j) {
            uint b;
            if (!ar) b = g_vb + (d & 255u) + j * 3u * cs;
            else if (((d >> 14u) & 1u) != 0u) b = elem(1u, idx_at(d, j)) + cs * 3u * j;
            else b = elem(1u, idx_at(d, 0u)) + j * 3u * cs;
            nv[j] = vec3(comp(rld(ar, b), fmt, s), comp(rld(ar, b + cs), fmt, s), comp(rld(ar, b + 2u * cs), fmt, s));
        }
        a_nrm = nv[0]; a_bt0 = nv[1]; a_bt1 = nv[2];
    }
    for (uint c = 0u; c < 2u; ++c) {                               /* colours */
        d = rw(5u + c); kind = (d >> 8u) & 3u;
        if (kind == 0u) continue;
        bool ar = kind >= 2u;
        uint b = ar ? elem(2u + c, idx_at(d, 0u)) : g_vb + (d & 255u);
        uint col = colour(rld(ar, b), (d >> 10u) & 7u);
        if (c == 0u) a_c0 = col; else a_c1 = col;
    }
    for (uint t = 0u; t < 8u; ++t) {                               /* texture coordinates */
        d = rw(7u + t); kind = (d >> 8u) & 3u;
        if (kind == 0u) continue;
        uint fmt = (d >> 10u) & 7u, cs = cs_of(fmt);
        float s = sc_of((d >> 14u) & 31u);
        bool ar = kind >= 2u;
        uint b = ar ? elem(4u + t, idx_at(d, 0u)) : g_vb + (d & 255u);
        g_t[t].x = comp(rld(ar, b), fmt, s);
        if (((d >> 13u) & 1u) != 0u) g_t[t].y = comp(rld(ar, b + cs), fmt, s);
    }
}
)GLSL";

/* Fase 30g-3: RAW = kGpuvRawHeadGLSL + kGpuvLitVertexGLSL from its XF storage buffer on, with gpuv_raw_decode() as the
 * first statement of main. Missing anchors give a source that fails to compile (the pipeline_for catch then marks the
 * raw path broken) instead of an exception here. s_lock held (pipeline building). */
const std::string& gpuv_raw_vertex_source()
{
    static std::string s;
    if (s.empty()) {
        static const char kBody[] = "layout(std430, binding = 2) readonly buffer GpuvXf {";
        static const char kMain[] = "void main()";   /* Fase 37: anchor on the name, then the next '{' (tolerates CRLF / spacing) */
        const std::string lit = kGpuvLitVertexGLSL;
        const size_t b = lit.find(kBody), m = lit.find(kMain);
        const size_t br = m == std::string::npos ? std::string::npos : lit.find('{', m + sizeof kMain - 1);
        if (b == std::string::npos || m == std::string::npos || br == std::string::npos || m < b ||
            lit.find(kBody, b + 1) != std::string::npos || lit.find(kMain, m + 1) != std::string::npos) {
            s = "#version 460\n#error gpuv raw: LIT shader anchors not found\nvoid main() {}\n";
        } else {
            size_t mb = br + 1;   /* just after the {, and after the line break that follows it (text identical to before for LF) */
            if (lit.compare(mb, 2, "\r\n") == 0) mb += 2; else if (lit.compare(mb, 1, "\n") == 0) mb += 1;
            s = std::string(kGpuvRawHeadGLSL) + lit.substr(b, mb - b) + "    gpuv_raw_decode();\n" + lit.substr(mb);
            proj_pixel_apply(s);
        }
    }
    return s;
}

const std::string& gx_pull_vertex_source()
{
    static const std::string src = gx_strip_clipdist(MGS_GPU_DEKO_VERTEX_GLSL, "gl_ClipDistance[0] = v.extra.x;",
                                                     "gx_deko.vert");
    return src;
}

SolicitudPipeline make_request(const MgsGpuState& st, std::string fragment)
{
    SolicitudPipeline req{};
    req.fragmento = std::move(fragment);
    if (st.gpuv == MGS_GPUV_RAW) {
        /* Fase 30g-3: the raw GX stream decoded in the vertex shader. One attribute (the record index); stream bytes,
         * array windows and records in storage buffers 5/6/7, XF versions in 2, header + output map in uniform block 4. */
        req.vertice = gpuv_raw_vertex_source();
        req.uboVertice = 1u << kXfUboBinding;
        req.ssboVertice = (1u << kGpuvMtxBinding) | (1u << kGpuvRawVtxBinding) | (1u << kGpuvRawArrBinding) |
                          (1u << kGpuvRawRecBinding);
        req.slots.emplace_back(0u, 4u, RenderInputSlotClassification::PER_VERTEX_DATA);
        req.atributos.emplace_back("ATTR", 0, 0, RenderFormat::R32_UINT, 0u, 0u);
    } else
    if (st.gpuv & MGS_GPUV_LIT) {
        /* Fase 30g-2: LIT compact vertex (gpuv.h gpuv_lit_pack_one), XF versions in storage buffer 2, header + output
         * map in uniform block 4; lighting and texgen in the vertex shader. */
        const unsigned f = st.gpuv, stride = mgs_gpuv_stride(f);
        req.vertice = gpuv_lit_vertex_source(f);
        req.uboVertice = 1u << kXfUboBinding;
        req.ssboVertice = 1u << kGpuvMtxBinding;
        req.slots.emplace_back(0u, uint32_t(stride), RenderInputSlotClassification::PER_VERTEX_DATA);
        req.atributos.emplace_back("ATTR", 0, 0, RenderFormat::R32G32B32_FLOAT, 0u, 0u);
        req.atributos.emplace_back("ATTR", 1, 1, RenderFormat::R32_UINT, 0u, 12u);
        req.atributos.emplace_back("ATTR", 2, 2, RenderFormat::R32_UINT, 0u, 16u);
        req.atributos.emplace_back("ATTR", 3, 3, RenderFormat::R32_UINT, 0u, 20u);
        req.atributos.emplace_back("ATTR", 4, 4, RenderFormat::R32G32_UINT, 0u, 24u);
        uint32_t off = 32u;
        if (f & MGS_GPUV_L_NRM) { req.atributos.emplace_back("ATTR", 5, 5, RenderFormat::R32G32B32_FLOAT, 0u, off); off += 12u; }
        if (f & MGS_GPUV_L_NBT) {
            req.atributos.emplace_back("ATTR", 6, 6, RenderFormat::R32G32B32_FLOAT, 0u, off);
            req.atributos.emplace_back("ATTR", 7, 7, RenderFormat::R32G32B32_FLOAT, 0u, off + 12u);
            off += 24u;
        }
        for (uint32_t k = 0; k < MGS_GPUV_L_NTIN(f); ++k, off += 8u)
            req.atributos.emplace_back("ATTR", 8 + k, 8 + k, RenderFormat::R32G32_FLOAT, 0u, off);
    } else if (st.gpuv) {
        /* Fase 30g-1: compact vertex, matrix versions in storage buffer 2, header in uniform block 4. */
        const unsigned f = st.gpuv, stride = mgs_gpuv_stride(f);
        req.vertice = gpuv_vertex_source(f);
        req.uboVertice = 1u << kXfUboBinding;          /* 4 */
        req.ssboVertice = 1u << kGpuvMtxBinding;       /* 2 */
        req.slots.emplace_back(0u, uint32_t(stride), RenderInputSlotClassification::PER_VERTEX_DATA);
        uint32_t off = 0, loc = 0;
        req.atributos.emplace_back("ATTR", 0, 0, RenderFormat::R32G32B32_FLOAT, 0u, 0u);
        req.atributos.emplace_back("ATTR", 1, 1, RenderFormat::R32_UINT, 0u, 12u);
        req.atributos.emplace_back("ATTR", 2, 2, RenderFormat::R8G8B8A8_UNORM, 0u, 16u);
        req.atributos.emplace_back("ATTR", 3, 3, (f & MGS_GPUV_C1F) ? RenderFormat::R32G32B32A32_FLOAT
                                                                     : RenderFormat::R8G8B8A8_UNORM, 0u, 20u);
        off = (f & MGS_GPUV_C1F) ? 36u : 24u;
        for (loc = 0; loc < MGS_GPUV_NUV(f); ++loc, off += 8u)
            req.atributos.emplace_back("ATTR", 4 + loc, 4 + loc, RenderFormat::R32G32_FLOAT, 0u, off);
        if (f & MGS_GPUV_UVX) req.atributos.emplace_back("ATTR", 8u, 8u, RenderFormat::R32G32_FLOAT, 0u, off);
    } else if (st.xf_gpu) {
        /* Fase 27: the GPU-transform vertex shader, always with real attributes (same layout as below) and the
         * matrix palette in uniform block 4 of the vertex stage. Never the vtx_audit debug shader nor pulling. */
        req.vertice = kXfVertexGLSL;
        req.uboVertice = 1u << kXfUboBinding;
        req.slots.emplace_back(0u, uint32_t(sizeof(MgsGpuVertex)), RenderInputSlotClassification::PER_VERTEX_DATA);
        for (uint32_t k = 0; k < 6; ++k)
            req.atributos.emplace_back("ATTR", k, k, RenderFormat::R32G32B32A32_FLOAT, 0u, k * 16u);
    } else if (s_vtx_attribs) {
        /* Fase 20: hardware vertex fetch. One input slot (the ring, stride
         * 96) and six vec4 attributes at locations 0..5: pos, colour,
         * colour1, uv0|uv1, uv2|uv3, extra (MgsGpuVertex, gpu.h). */
        req.vertice = gx_attr_vertex_source();   /* Fase 22f */
        if (s_va_shader) {   /* Fase 22, config/vtx_audit: the same shader plus the capture stores (storage buffer 1) */
            req.vertice = va_vertex_source();
            req.ssboVertice = 1u << 1;
        }
        req.slots.emplace_back(0u, uint32_t(sizeof(MgsGpuVertex)), RenderInputSlotClassification::PER_VERTEX_DATA);
        for (uint32_t k = 0; k < 6; ++k)
            req.atributos.emplace_back("ATTR", k, k, RenderFormat::R32G32B32A32_FLOAT, 0u, k * 16u);
    } else {
        req.vertice = gx_pull_vertex_source();   /* Fase 23 */
        req.ssboVertice = 1u;
    }
    req.uboFragmento = 1u << 3;
    req.texturasFragmento = (1u << MGS_GPU_TEX_UNITS) - 1u;
    auto& d = req.estado;
    d.renderTargetCount = 1;
    d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
    d.depthTargetFormat = RenderFormat::D32_FLOAT;
    d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    d.cullMode = RenderCullMode::NONE;
    d.frontFace = RenderFrontFace::CLOCKWISE;
    /* Fase 4b: depth CLAMPED, not clipped, as GX does (no far clip). The CPU
     * path already clamps z to 0..1, so it is unaffected; triangles the GPU
     * clips against the near plane (gl_ClipDistance) need it. */
    d.depthClipEnabled = false;
    if (st.xf_gpu || st.gpuv) {   /* Fase 30g-1: the gpuv pipelines too */
        /* Fase 27: the near plane (and the far plane, as Dolphin and the console) is clipped by the hardware: the
         * vertex shader's z is GX screen depth times w (see kXfVertexGLSL). Face culling as raster.c decided it:
         * cull_mode 1 front / 2 back, front_ccw the front-face winding (deko3d, origin upper left). */
        d.depthClipEnabled = true;
        d.cullMode = st.cull_mode == 1 ? RenderCullMode::FRONT : st.cull_mode == 2 ? RenderCullMode::BACK
                                                                                 : RenderCullMode::NONE;
        d.frontFace = st.front_ccw ? RenderFrontFace::COUNTER_CLOCKWISE : RenderFrontFace::CLOCKWISE;
    }
    d.depthEnabled = st.depth_test != 0;
    d.depthWriteEnabled = st.depth_write != 0;
    d.depthFunction = gx_compare(st.depth_func);
    auto& b = d.renderTargetBlend[0];
    b.blendEnabled = st.blend_enable != 0;
    b.srcBlend = b.srcBlendAlpha = gx_blend(st.blend_src, true);
    b.dstBlend = b.dstBlendAlpha = gx_blend(st.blend_dst, false);
    b.blendOp = b.blendOpAlpha = st.blend_sub
        ? RenderBlendOperation::REV_SUBTRACT : RenderBlendOperation::ADD;
    b.renderTargetWriteMask = uint8_t(0);
    if (st.colour_write) b.renderTargetWriteMask |= uint8_t(RenderColorWriteEnable::RED) |
        uint8_t(RenderColorWriteEnable::GREEN) | uint8_t(RenderColorWriteEnable::BLUE);
    if (st.alpha_write) b.renderTargetWriteMask |= uint8_t(RenderColorWriteEnable::ALPHA);

    return req;
}

/* ---- Fase 31c: every shader state the game has needed, kept across sessions and builds ------------------------------
 * cache/tev/keys-mgs7.bin = KeysHeader + N x KeyEntry, append-only between compactions (N from the file size, <= kKeysMax).
 * kind 0 = (MgsGpuState, TevSpecKey) of a specialised TEV pipeline; kind 1 = MgsGpuState of a pipeline_for() pipeline
 * (ubershader / xf / gpuv); kind 2 = an EFB copy pipeline (aux 0 colour, 1 depth). Each entry carries a CRC32 of its bytes
 * (crc and bad zero while summing; padding zeroed), and the fields GenerateTevShader indexes stack arrays with (ctl[0],
 * indctl, unit[s][0]) are range checked at load, so a corrupt file can only lose entries.
 * BUMP kKeysVersion whenever MgsGpuState or TevSpecKey change layout OR meaning. A header that does not match is ignored and
 * deleted; a size that is not a whole number of entries is truncated to the last whole entry.
 * keys_note() only records in memory (no I/O: it runs on the render thread under s_lock); keys_flush() appends the batch to
 * the file, from spec_tick() at most every 10 s and never in the 20 s after the prewarm, and finally at shutdown. */
struct KeyEntry {
    uint32_t crc, kind, aux, bad;   /* bad: runtime only (a prewarm compile failed), always written as 0 */
    MgsGpuState st;
    TevSpecKey key;
};
struct KeysHeader { char magic[8]; uint32_t version, key_size, state_size, entry_size; };
constexpr char kKeysDir0[] = "sdmc:/switch/MGSTTS/cache";
constexpr char kKeysDir[] = "sdmc:/switch/MGSTTS/cache/tev";
constexpr char kKeysFile[] = "sdmc:/switch/MGSTTS/cache/tev/keys-mgs7.bin";
constexpr char kKeysTmp[] = "sdmc:/switch/MGSTTS/cache/tev/keys-mgs7.tmp";
constexpr unsigned kKeysMax = 4096;
constexpr uint32_t kKeysVersion = 1;
std::vector<KeyEntry> s_keys;                 /* every known entry (loaded + new) */
std::vector<KeyEntry> s_keys_pend;            /* new, not yet on disk */
std::unordered_set<uint64_t> s_keys_ids;      /* key_id of everything in s_keys */
std::mutex s_keys_mu;
bool s_keys_loaded = false, s_keys_need_compact = false, s_keys_file_ok = false, s_keys_rewrite = false;
uint64_t s_keys_ready_ns = 0, s_keys_last_flush_ns = 0;
std::atomic<uint64_t> s_keys_new_win{0};      /* new keys since the last [pace] line */
uint64_t s_keys_raw = 0, s_keys_dropped_invalid = 0, s_keys_dropped_failed = 0;

uint32_t crc32_bytes(const void* data, size_t n)
{
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 255u] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* CRC over an explicit byte image: crc and bad are zero, padding is zero, whatever the struct copy carried. */
uint32_t key_entry_crc(const KeyEntry& e)
{
    unsigned char buf[sizeof(KeyEntry)];
    std::memset(buf, 0, sizeof buf);
    std::memcpy(buf + offsetof(KeyEntry, kind), &e.kind, sizeof e.kind);
    std::memcpy(buf + offsetof(KeyEntry, aux), &e.aux, sizeof e.aux);
    std::memcpy(buf + offsetof(KeyEntry, st), &e.st, sizeof e.st);
    std::memcpy(buf + offsetof(KeyEntry, key), &e.key, sizeof e.key);
    return crc32_bytes(buf, sizeof buf);
}

/* Identity used to dedupe: kind, aux, the state's bytes and (kind 0) the spec key's hash. 64-bit FNV; a collision only
 * means one key is not recorded. */
uint64_t key_id(uint32_t kind, uint32_t aux, const MgsGpuState& st, uint64_t keyhash)
{
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](const void* d, size_t n) {
        const unsigned char* p = static_cast<const unsigned char*>(d);
        for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001b3ull; }
    };
    mix(&kind, sizeof kind); mix(&aux, sizeof aux); mix(&st, sizeof st); mix(&keyhash, sizeof keyhash);
    return h;
}

uint64_t key_id_of(const KeyEntry& e) { return key_id(e.kind, e.aux, e.st, e.kind == 0 ? TevSpecHash(e.key) : 0); }

/* gpuv = 0, MGS_GPUV_ON | NUV(<=4) | UVX | C1F (Fase 30g-1), or MGS_GPUV_ON | MGS_GPUV_LIT | NTIN(<=8) | NRM | NBT
 * with NBT only together with NRM (Fase 30g-2): gpuv.h gpuv_byte_valid. kKeysVersion is unchanged (no existing
 * value changes meaning; the LIT byte only extends). */
static_assert(MGS_GPUV_ON == GPUV_F_ON && MGS_GPUV_LIT == GPUV_F_LIT && MGS_GPUV_L_NRM == GPUV_F_NRM &&
              MGS_GPUV_L_NBT == GPUV_F_NBT, "gpu.h and gpuv.h LIT bits");

bool key_entry_valid(const KeyEntry& e)
{
    if (e.crc != key_entry_crc(e)) return false;
    if (e.kind > 2u || e.aux > 1u) return false;
    if (e.kind != 2u && !gpuv_byte_valid(e.st.gpuv)) return false;
    if (e.kind == 0u) {
        const TevSpecKey& k = e.key;
        if (k.ctl[0] < 0 || k.ctl[0] > 16 || k.indctl < 0 || k.indctl > 4) return false;
        for (int s = 0; s < 16; ++s) if (k.unit[s][0] < 0 || k.unit[s][0] > 3) return false;
    }
    return true;
}

KeysHeader keys_header()
{
    KeysHeader h;
    std::memset(&h, 0, sizeof h);
    std::memcpy(h.magic, "MGSKEY7", 8);
    h.version = kKeysVersion; h.key_size = uint32_t(sizeof(TevSpecKey)); h.state_size = uint32_t(sizeof(MgsGpuState));
    h.entry_size = uint32_t(sizeof(KeyEntry));
    return h;
}

/* Write every entry of s_keys to the temporary file, then replace the main file (remove + rename). Only when that worked
 * are the pending entries (all of them are in s_keys) forgotten. s_keys_mu NOT held. */
bool keys_write_all()
{
    std::vector<KeyEntry> all;
    {
        std::lock_guard<std::mutex> lk(s_keys_mu);
        all = s_keys;
    }
    mkdir(kKeysDir0, 0777); mkdir(kKeysDir, 0777);
    FILE* f = std::fopen(kKeysTmp, "wb");
    if (!f) return false;
    const KeysHeader h = keys_header();
    bool ok = std::fwrite(&h, sizeof h, 1, f) == 1;
    for (const auto& e : all) {
        KeyEntry w = e; w.bad = 0;
        ok = ok && std::fwrite(&w, sizeof w, 1, f) == 1;
    }
    ok = (std::fclose(f) == 0) && ok;
    if (!ok) { std::remove(kKeysTmp); return false; }
    std::remove(kKeysFile);
    if (std::rename(kKeysTmp, kKeysFile) != 0) {   /* the .tmp is complete: keys_load picks it up if the main file is missing */
        std::fprintf(stderr, "[prewarm] could not replace %s (the complete %s stays; %zu keys)\n", kKeysFile, kKeysTmp, all.size());
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(s_keys_mu);
        s_keys_pend.clear();
    }
    s_keys_file_ok = true; s_keys_rewrite = false;
    return true;
}

/* Reads one keys file into s_keys (s_keys_mu held). Returns false when the header does not match. */
static bool keys_read_file(const char* path, bool& torn)
{
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    const KeysHeader want = keys_header();
    KeysHeader h;
    bool ok = std::fread(&h, sizeof h, 1, f) == 1 && std::memcmp(&h, &want, sizeof h) == 0 && !std::fseek(f, 0, SEEK_END);
    if (ok) {
        const long sz = std::ftell(f);
        ok = sz >= long(sizeof h) && !std::fseek(f, long(sizeof h), SEEK_SET);
        if (ok) {
            size_t n = (size_t(sz) - sizeof h) / sizeof(KeyEntry);
            if ((size_t(sz) - sizeof h) % sizeof(KeyEntry)) torn = true;
            s_keys_raw = n;
            if (n > kKeysMax) { s_keys_dropped_invalid += n - kKeysMax; n = kKeysMax; torn = true; }
            KeyEntry e;
            for (size_t i = 0; i < n; ++i) {
                if (std::fread(&e, sizeof e, 1, f) != 1) { torn = true; break; }
                if (!key_entry_valid(e)) { ++s_keys_dropped_invalid; continue; }
                e.bad = 0;
                if (s_keys_ids.insert(key_id_of(e)).second) s_keys.push_back(e);
                else ++s_keys_dropped_invalid;   /* a duplicate */
            }
        }
    }
    std::fclose(f);
    return ok;
}

/* Boot, before the prewarm (s_lock held). Drops invalid entries (counted). A torn tail is cut off at once (the file is
 * rewritten), so later appends stay aligned. If the main file is missing but a complete .tmp exists (a compaction that
 * stopped between remove and rename), the .tmp is used and becomes the main file. */
void keys_load()
{
    bool torn = false, from_tmp = false, have_main = false;
    {
        std::lock_guard<std::mutex> lk(s_keys_mu);
        s_keys.clear(); s_keys_pend.clear(); s_keys_ids.clear();
        s_keys_loaded = true; s_keys_need_compact = false; s_keys_file_ok = false; s_keys_rewrite = false;
        s_keys_raw = s_keys_dropped_invalid = s_keys_dropped_failed = 0;
        FILE* probe = std::fopen(kKeysFile, "rb");
        have_main = probe != nullptr;
        if (probe) std::fclose(probe);
        if (have_main) {
            s_keys_file_ok = keys_read_file(kKeysFile, torn);
            if (!s_keys_file_ok) {
                s_keys.clear(); s_keys_ids.clear();
                std::remove(kKeysFile);
                std::fprintf(stderr, "[prewarm] %s did not match this build (version/layout): ignored and deleted\n", kKeysFile);
            }
        } else {
            from_tmp = keys_read_file(kKeysTmp, torn);
            if (from_tmp) std::fprintf(stderr, "[prewarm] %s was missing: using the complete %s\n", kKeysFile, kKeysTmp);
            else { s_keys.clear(); s_keys_ids.clear(); }
        }
    }
    if (from_tmp) {
        if (std::rename(kKeysTmp, kKeysFile) == 0) s_keys_file_ok = true;
        else s_keys_rewrite = true;   /* the next flush rewrites everything */
    } else if (!have_main) {
        s_keys_rewrite = true;        /* no main file: the first flush writes all, not only the pending batch */
    }
    if (torn || s_keys_dropped_invalid) s_keys_need_compact = true;
    if (torn) { if (!keys_write_all()) s_keys_rewrite = true; }   /* cut the tail now (also with no_shader_prewarm) */
}

/* A key was needed (s_lock held; no I/O). kind 0 passes the spec key and its hash; others pass key == nullptr. */
void keys_note(uint32_t kind, uint32_t aux, const MgsGpuState& st, const TevSpecKey* key, uint64_t keyhash)
{
    if (!s_keys_loaded) return;
    const uint64_t id = key_id(kind, aux, st, keyhash);
    std::lock_guard<std::mutex> lk(s_keys_mu);
    if (s_keys.size() >= kKeysMax || s_keys_ids.count(id)) return;
    KeyEntry e;
    std::memset(&e, 0, sizeof e);
    e.kind = kind; e.aux = aux; e.st = st;
    if (key) e.key = *key;
    e.crc = key_entry_crc(e);
    s_keys_ids.insert(id);
    s_keys.push_back(e);
    s_keys_pend.push_back(e);
    s_keys_new_win.fetch_add(1, std::memory_order_relaxed);
    s_keys_new_total.fetch_add(1, std::memory_order_relaxed);   /* Fase 33 */
}

void keys_flush(bool force)
{
    if (!s_keys_loaded) return;
    const uint64_t now = now_ns();
    if (!force && (!s_keys_ready_ns || now - s_keys_ready_ns < 20000000000ull ||
                   now - s_keys_last_flush_ns < 10000000000ull)) return;
    std::vector<KeyEntry> batch;
    {
        std::lock_guard<std::mutex> lk(s_keys_mu);
        if (s_keys_pend.empty() && !s_keys_rewrite) return;
        if (!s_keys_rewrite && s_keys_file_ok) batch = s_keys_pend;   /* copied: forgotten only after the write worked */
    }
    s_keys_last_flush_ns = now;
    if (s_keys_rewrite || !s_keys_file_ok) { keys_write_all(); return; }   /* main file lost/new: everything, not the batch */
    FILE* f = std::fopen(kKeysFile, "ab");
    if (!f) { s_keys_file_ok = false; s_keys_rewrite = true; return; }    /* the next flush rewrites it all */
    const bool ok = std::fwrite(batch.data(), sizeof(KeyEntry), batch.size(), f) == batch.size();
    if (std::fclose(f) != 0 || !ok) { s_keys_rewrite = true; return; }   /* a short write: rewrite it all next time */
    std::lock_guard<std::mutex> lk(s_keys_mu);
    s_keys_pend.erase(s_keys_pend.begin(), s_keys_pend.begin() + std::min(batch.size(), s_keys_pend.size()));
}

/* Rewrite the file from s_keys (no duplicates, no failed entries). */
void keys_compact() { keys_write_all(); }


/* Ritmo: a compile the calling thread blocks on. It goes to the FRONT of the compile worker's queue (not behind the
 * <=4 queued specialised compiles) and counts as a "blocked wait" when plume really ran uam (GetDeko3DStats().shaderCompiles
 * moved; a DKSH cache hit does not move it, and neither does it depend on the cache being open). */
RefPipeline blocking_compile(SolicitudPipeline req)
{
    req.prioridad = true;
    const bool counted = s_blk_on.load(std::memory_order_relaxed);   /* false during prewarm */
    if (counted && pipe_inline_on()) req.enLinea = true;   /* Fase 33: built on this thread (see native_gfx.cpp compilar) */
    auto& stt = GetDeko3DStats();
    const uint64_t t0 = now_ns(), c0 = stt.shaderCompiles.load(std::memory_order_relaxed);
    if (counted) s_pw_active_since_ns.store(t0, std::memory_order_relaxed);
    RefPipeline p;
    try { p = s_context->compilar(std::move(req)).get(); }
    catch (...) { s_pw_active_since_ns.store(0, std::memory_order_relaxed); throw; }
    if (counted) {   /* Fase 33 counter A: every wait of >= 1 ms */
        const uint64_t te = now_ns(), d = te - t0;
        s_pw_active_since_ns.store(0, std::memory_order_relaxed);
        if (d >= 1000000ull) {
            const unsigned k = s_pw_ring_at.fetch_add(1, std::memory_order_relaxed) % kPwRing;
            s_pw_ring_end[k].store(te, std::memory_order_relaxed);
            s_pw_ring_dur[k].store(d, std::memory_order_relaxed);
            s_pw_n.fetch_add(1, std::memory_order_relaxed);
            s_pw_ns.fetch_add(d, std::memory_order_relaxed);
            if (d > s_pw_max_ns.load(std::memory_order_relaxed)) s_pw_max_ns.store(d, std::memory_order_relaxed);
            if (d > s_pw_win_max_ns.load(std::memory_order_relaxed)) s_pw_win_max_ns.store(d, std::memory_order_relaxed);
        }
    }
    if (s_blk_on.load(std::memory_order_relaxed) && stt.shaderCompiles.load(std::memory_order_relaxed) != c0) {
        const uint64_t t1 = now_ns(), dt = t1 - t0;
        s_blk_n.fetch_add(1, std::memory_order_relaxed);
        s_blk_ns.fetch_add(dt, std::memory_order_relaxed);
        if (dt > s_blk_max_ns.load(std::memory_order_relaxed)) s_blk_max_ns.store(dt, std::memory_order_relaxed);
        if (dt > s_blk_win_max_ns.load(std::memory_order_relaxed)) s_blk_win_max_ns.store(dt, std::memory_order_relaxed);
        s_blk_last_end_ns.store(t1, std::memory_order_relaxed);
    }
    return p;
}

RefPipeline pipeline_for(const MgsGpuState& st)
{
    unsigned victim = kPipeSlots, lru = kPipeSlots;
    uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < kPipeSlots; ++i) {
        if (s_pipes[i].pipe && state_eq(s_pipes[i].state, st)) {
            s_pipes[i].used = ++s_pipe_clock;
            return s_pipes[i].pipe;
        }
        if (!s_pipes[i].pipe) { if (victim == kPipeSlots) victim = i; }
        else if (s_pipes[i].used < oldest) { oldest = s_pipes[i].used; lru = i; }
    }
    if (victim == kPipeSlots) {
        victim = lru; ++s_pipe_evictions;
        static uint64_t last_log = 0, last_count = 0;
        const uint64_t t = now_ns();
        if (t - last_log >= 5000000000ull) {
            std::fprintf(stderr, "[pipe] %llu evictions in last interval (%llu total), %llu compiles, %u slots\n",
                (unsigned long long)(s_pipe_evictions - last_count),
                (unsigned long long)s_pipe_evictions, (unsigned long long)s_pipe_compiles, kPipeSlots);
            last_log = t; last_count = s_pipe_evictions;
        }
    }

    auto req = make_request(st, fragment_source());
    MGS_STEP("gpu pipeline_for: compilar().get() (blocks on the compile worker)");
    RefPipeline pipe;
    try {
        pipe = blocking_compile(std::move(req));
    } catch (const std::exception& e) {
        /* Fase 27: an xf_gpu pipeline has no other vertex input to fall back to. This batch is lost (counted as a
         * GPU exception by draw_keyed) and raster.c keeps every later triangle on the CPU transform. */
        if (st.gpuv == MGS_GPUV_RAW) {   /* Fase 30g-3: back to the CPU decode (LIT vertex); the GPU lighting stays */
            if (!mgs_raster_gpuv_raw_broken)
                std::fprintf(stderr, "[gpuv] the RAW pipeline did not build (%s): CPU vertex decode from here on\n", e.what());
            mgs_raster_gpuv_raw_broken = 1;
            throw;
        }
        if (st.gpuv & MGS_GPUV_LIT) {   /* Fase 30g-2: the CPU lights from here on; the gpuv path itself stays */
            if (!mgs_raster_gpuv_light_broken)
                std::fprintf(stderr, "[gpuv] a LIT pipeline did not build (%s): CPU lighting from here on\n", e.what());
            mgs_raster_gpuv_light_broken = 1;
            throw;
        }
        if (st.gpuv) {   /* Fase 30g-1: same, for the per-primitive path */
            if (!mgs_raster_gpuv_broken)
                std::fprintf(stderr, "[gpuv] a per-primitive pipeline did not build (%s): the triangle path from here on\n", e.what());
            mgs_raster_gpuv_broken = 1;
            throw;
        }
        if (st.xf_gpu) {
            if (!mgs_raster_xf_gpu_broken)
                std::fprintf(stderr, "[fase27] the GPU-transform pipeline did not build (%s): CPU transform from here "
                             "on (config/xf_gpu has no effect for the rest of the run)\n", e.what());
            mgs_raster_xf_gpu_broken = 1;
            throw;
        }
        /* Fase 20: if the attribute pipeline cannot be built, the draw goes on
         * with vertex pulling instead of drawing nothing.
         * Fase 21b: ONLY when the attribute variant itself is what failed.
         * The same state is built with the pulling vertex shader: if that
         * fails too, the cause is elsewhere (the fragment shader, the device)
         * and the first error goes up unchanged. The fallback is for THIS
         * pipeline only - the next state tries attributes again - and every
         * occurrence is logged, because a run that mixes the two vertex inputs
         * says nothing in an A/B. s_lock is held: nobody builds a request
         * while s_vtx_attribs is flipped. */
        /* Fase 22: with config/vtx_audit the attribute variant is the debug
         * one. If it fails, the debug shader is dropped for the rest of the
         * run and the plain attribute shader is tried first, so a failure of
         * the audit never turns into vertex pulling. */
        /* Fase 22b: the failing stage is found by building the same state with the plain vertex shader. If that
         * fails too, the debug shader is not the cause: it stays on and the Fase 20 path below handles the error. */
        RefPipeline va_plain;
        if (s_vtx_attribs && s_va_shader) {
            s_va_shader = false;
            std::string plain_err;
            try { va_plain = blocking_compile(make_request(st, fragment_source())); }
            catch (const std::exception& e2) { va_plain.reset(); plain_err = e2.what(); }
            catch (...) { va_plain.reset(); plain_err = "unknown error"; }
            if (va_plain) {
                std::fprintf(stderr, "[vaudit] a pipeline did not build with the debug vertex shader (%s) and did with the "
                             "plain gx_deko_attr.vert: the failing stage is the VERTEX shader (the debug variant). Part "
                             "(b) is OFF from here on; pipelines built before keep it, so the run is MIXED (see "
                             "draws-debug/draws-plain in [vaudit] 5s); new pipelines are plain and their batches are "
                             "audited with (a), (c) and (d) only\n", e.what());
            } else {
                s_va_shader = true;
                std::fprintf(stderr, "[vaudit] a pipeline did not build with the debug vertex shader (%s) nor with the "
                             "plain one (%s): the failing stage is NOT the debug vertex shader (the fragment shader or "
                             "the device); part (b) stays on\n", e.what(), plain_err.c_str());
            }
        }
        if (va_plain) pipe = va_plain;
        else {
        if (!s_vtx_attribs) throw;
        const std::exception_ptr first = std::current_exception();
        const std::string why = e.what();
        RefPipeline alt;
        s_vtx_attribs = false;
        try {
            alt = blocking_compile(make_request(st, fragment_source()));
        } catch (...) {
            s_vtx_attribs = true;
            std::rethrow_exception(first);
        }
        s_vtx_attribs = true;
        const unsigned nth = s_attr_fallbacks.fetch_add(1) + 1;
        std::fprintf(stderr, "[fase20] vertex attributes: a pipeline did not compile with attributes (%s) but did with "
                     "vertex pulling; THIS pipeline draws with PULLING (fallback #%u of this run: the run is MIXED and "
                     "an A/B of the vertex input is not valid)\n", why.c_str(), nth);
        pipe = alt;
        }   /* Fase 22: end of the "no plain-attribute retry" branch */
    }
    ++s_pipe_compiles;
    keys_note(1, 0, st, nullptr, 0);   /* Fase 31c */
    s_pipes[victim] = PipeSlot{st, pipe, ++s_pipe_clock};
    return pipe;
}

/* ---- Fase 6: specialised TEV pipelines ---------------------------------------
 *
 * tev_shadergen.cpp emits a fragment shader per combiner configuration; the
 * ubershader stays as the fallback. A draw whose (MgsGpuState, TevSpecKey) has
 * no ready specialised pipeline is drawn with the ubershader pipeline of its
 * state, and its compile is started on the library's worker WITHOUT waiting
 * (no .get() on the draw path). Later draws poll the future with a zero wait
 * and switch over once it is ready.
 *
 * Ownership: a slot only holds shared_ptrs. Every Dibujo and every in-flight
 * submission keeps its own RefPipeline until its fence, so evicting a slot (LRU)
 * can never free a pipeline a pending draw still references. A slot with a
 * compile in flight is never evicted. A slot whose compile failed stays (marked
 * failed, so it is not retried every draw) and falls back to the ubershader.
 *
 * At most kSpecInflightMax compiles are queued. The library has ONE worker, so
 * more in flight would not finish sooner; it would only make an ubershader
 * pipeline_for() miss (which still blocks) wait behind them. */
constexpr unsigned kSpecSlots = 256;
constexpr unsigned kSpecInflightMax = 4;
constexpr unsigned kSpecMemo = 4;

struct SpecSlot {
    bool in_use = false, pending = false, failed = false;
    MgsGpuState state{};
    TevSpecKey key{};
    uint64_t hash = 0, used = 0, gen = 0, t_start = 0;
    RefPipeline pipe;
    std::future<RefPipeline> fut;
};
/* A small memo in front of the key build + hash + search: most flushes only
 * change the texture, not the combiner block. Validated by a full memcmp of
 * the block and the state, and by the slot's generation. */
struct SpecMemo { bool valid = false; MgsGpuTev tev{}; MgsGpuState state{}; unsigned slot = 0; uint64_t gen = 0; };

std::array<SpecSlot, kSpecSlots> s_spec{};
std::array<SpecMemo, kSpecMemo> s_spec_memo{};
unsigned s_spec_memo_next = 0;
std::array<unsigned, kSpecInflightMax> s_spec_flight{};
unsigned s_spec_inflight = 0;
bool s_spec_on = false, s_spec_cache_open = false;
/* Persistent DKSH cache (one file, lmnx::PaqueteCache), hooked straight into
 * plume's shader-cache callbacks. The library's own lmnx::abrirCacheShaders is
 * not used: it reads legacy entries through std::ifstream, which drags
 * basic_ifstream's construction vtable and VTT into .rodata and the PIE link
 * then fails ("read-only segment has dynamic relocations"). Entries carry the
 * full GLSL and CRCs (cache_format.hpp), so a key collision or a corrupt file
 * is only a miss. Bump kDkshCacheFile when the uam build or flags change. */
constexpr char kDkshCacheDir[] = "sdmc:/switch/MGSTTS/cache/tev";
constexpr char kDkshCacheFile[] = "sdmc:/switch/MGSTTS/cache/tev/dksh-f447-mgs6.lmp";
/* Fase 20: config/uam_flags0 compiles with other codegen flags, so its DKSH
 * go to a file of their own and the normal cache is never mixed with them.
 * (The two vertex shaders, attributes and pulling, need nothing: an entry is
 * keyed by the hash of the full GLSL text and checked against it.) */
constexpr char kDkshCacheFileFlags0[] = "sdmc:/switch/MGSTTS/cache/tev/dksh-f0-mgs6.lmp";
const char* s_dksh_cache_file = kDkshCacheFile;
lmnx::PaqueteCache s_dksh_cache;
/* (s_dksh_hits/misses/stores now defined near s_pipe_compiles: Ritmo) */
uint64_t dksh_key(uint32_t stage, uint64_t hash) { return hash ^ (uint64_t(stage) << 59); }

void dksh_cache_open(const char* file)
{
    ::mkdir("sdmc:/switch/MGSTTS/cache", 0777);   // existing is fine
    ::mkdir(kDkshCacheDir, 0777);
    s_dksh_cache_file = file;
    s_dksh_cache.abrir(file);
    SetDeko3DShaderCache(
        [](uint32_t stage, uint64_t hash, const std::string& source, std::vector<uint8_t>& dksh) {
            std::vector<uint8_t> blob;
            if (s_dksh_cache.buscar(dksh_key(stage, hash), blob) &&
                lmnx::desempaquetarCache(stage, source, blob, dksh)) { ++s_dksh_hits; return true; }
            ++s_dksh_misses;
            return false;
        },
        [](uint32_t stage, uint64_t hash, const std::string& source, const std::vector<uint8_t>& dksh) {
            const auto blob = lmnx::empaquetarCache(stage, source, dksh);
            if (blob.empty()) return;
            s_dksh_cache.guardar(dksh_key(stage, hash), blob);
            ++s_dksh_stores;
        });
    s_spec_cache_open = true;
}
void dksh_cache_close()
{
    if (!s_spec_cache_open) return;
    SetDeko3DShaderCache({}, {});
    s_dksh_cache.cerrar();
    s_spec_cache_open = false;
}
uint64_t s_spec_clock = 0, s_spec_gen = 0;
uint64_t s_spec_draws = 0, s_uber_draws = 0;                 // this 5 s interval
uint64_t s_spec_compiles = 0, s_spec_failures = 0, s_spec_evictions = 0, s_spec_compile_ns = 0;
uint64_t s_spec_last_log = 0;

bool file_exists(const char* path)
{
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

/* A compile that has finished, successfully or not. */
void spec_finish(SpecSlot& s)
{
    s.pending = false;
    try {
        s.pipe = s.fut.get();
        ++s_spec_compiles;
        s_spec_compile_ns += now_ns() - s.t_start;
    } catch (const std::exception& e) {
        s.failed = true; s.pipe.reset(); ++s_spec_failures;
        if (s_spec_failures <= 8)
            std::fprintf(stderr, "[tevgen] specialised compile failed (%s); that key stays on the ubershader\n", e.what());
    }
}

void spec_unflight(const SpecSlot& s)
{
    for (unsigned i = 0; i < s_spec_inflight; ++i)
        if (&s_spec[s_spec_flight[i]] == &s) { s_spec_flight[i] = s_spec_flight[--s_spec_inflight]; break; }
}

/* Non-blocking: retire every in-flight compile that is ready. */
void spec_poll()
{
    for (unsigned i = 0; i < s_spec_inflight;) {
        SpecSlot& s = s_spec[s_spec_flight[i]];
        if (s.fut.valid() && s.fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            spec_finish(s);
            s_spec_flight[i] = s_spec_flight[--s_spec_inflight];
        } else {
            ++i;
        }
    }
}

/* The specialised pipeline for this draw, or null (use the ubershader). */
RefPipeline spec_pipeline_for(const MgsGpuState& st, const MgsGpuTev& tev)
{
    auto use = [](SpecSlot& s) -> RefPipeline {
        s.used = ++s_spec_clock;
        if (s.pipe) return s.pipe;
        if (s.pending && s.fut.valid() && s.fut.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            spec_finish(s);
            spec_unflight(s);
        }
        return s.pipe;   // null while pending or failed
    };

    for (auto& m : s_spec_memo)
        if (m.valid && s_spec[m.slot].in_use && s_spec[m.slot].gen == m.gen &&
            std::memcmp(&m.state, &st, sizeof st) == 0 && std::memcmp(&m.tev, &tev, sizeof tev) == 0)
            return use(s_spec[m.slot]);

    TevSpecKey key;
    TevSpecKeyFromBlock(tev, key);
    const uint64_t hash = TevSpecHash(key);
    int found = -1, free_slot = -1, lru = -1;
    for (unsigned i = 0; i < kSpecSlots; ++i) {
        SpecSlot& s = s_spec[i];
        if (!s.in_use) { if (free_slot < 0) free_slot = int(i); continue; }
        if (s.hash == hash && state_eq(s.state, st) && TevSpecEqual(s.key, key)) { found = int(i); break; }
        if (!s.pending && (lru < 0 || s.used < s_spec[lru].used)) lru = int(i);
    }
    auto remember = [&](unsigned slot) {
        SpecMemo& m = s_spec_memo[s_spec_memo_next++ % kSpecMemo];
        m.valid = true; m.tev = tev; m.state = st; m.slot = slot; m.gen = s_spec[slot].gen;
    };
    if (found >= 0) { remember(unsigned(found)); return use(s_spec[found]); }

    keys_note(0, 0, st, &key, hash);   /* Fase 31c: recorded before any early return below */
    /* A new key: start its compile, draw with the ubershader meanwhile. */
    if (s_spec_inflight >= kSpecInflightMax) spec_poll();
    if (s_spec_inflight >= kSpecInflightMax) return {};
    int victim = free_slot;
    if (victim < 0) {
        if (lru < 0) return {};
        /* Fase 18, config/dbg_no_tev_evict: this key stays on the ubershader. */
        if (dbg().no_tev_evict) { ++s_spec_evict_refused; return {}; }
        victim = lru; ++s_spec_evictions;
    }
    SpecSlot& s = s_spec[victim];
    s = SpecSlot{};
    s.in_use = true; s.state = st; s.key = key; s.hash = hash;
    s.used = ++s_spec_clock; s.gen = ++s_spec_gen; s.t_start = now_ns();
    try {
        s.fut = s_context->compilar(make_request(st, GenerateTevShader(key, mgs_raster_gpu_clip_mode() != 0)));
        s.pending = true;
        s_spec_flight[s_spec_inflight++] = unsigned(victim);
    } catch (const std::exception& e) {
        s.failed = true; ++s_spec_failures;
        if (s_spec_failures <= 8) std::fprintf(stderr, "[tevgen] could not start a compile: %s\n", e.what());
    }
    remember(unsigned(victim));
    return {};
}

/* Every frame: retire finished compiles and, every 5 s, log. */
void spec_tick()
{
    keys_flush(false);   /* Fase 31c: batched, at most every 10 s, never in the 20 s after the prewarm */
    if (!s_spec_on) return;
    spec_poll();
    const uint64_t t = now_ns();
    if (!s_spec_last_log) { s_spec_last_log = t; return; }
    if (t - s_spec_last_log < 5000000000ull) return;
    s_spec_last_log = t;
    unsigned cached = 0;
    for (const auto& s : s_spec) if (s.in_use && s.pipe) ++cached;
    const unsigned long hits = (unsigned long)s_dksh_hits.load(), stores = (unsigned long)s_dksh_stores.load();
    std::fprintf(stderr, "[tevgen] 5s spec-draws=%llu uber-draws=%llu compiles=%llu (avg %.1f ms) pending=%u "
                 "cached=%u evictions=%llu failed=%llu dksh-cache hits=%lu stores=%lu\n",
                 (unsigned long long)s_spec_draws, (unsigned long long)s_uber_draws,
                 (unsigned long long)s_spec_compiles,
                 s_spec_compiles ? double(s_spec_compile_ns) / double(s_spec_compiles) / 1e6 : 0.0,
                 s_spec_inflight, cached, (unsigned long long)s_spec_evictions,
                 (unsigned long long)s_spec_failures, hits, stores);
    s_spec_draws = s_uber_draws = 0;
}

/* ---- EFB copy conversion ---------------------------------------------------
 *
 * A full-target triangle; the varying runs 0..1 across the TARGET, and the
 * pixel it names is box origin + floor(uv * size). That is independent of
 * which way gl_FragCoord counts: the only convention it relies on is the
 * one every draw here already relies on (clip y = +1 is image row 0, see
 * raster.c), so row 0 of the copy is row `box.y` of the EFB.
 *
 * The output is what the texture unit would decode from the bytes the
 * encoder (efb.c) would have written, with the copy format's channel
 * meaning as Dolphin's EFB-to-texture shader has it: intensity formats take
 * the BT.601 luma (+16), the R/G/B/A formats replicate one channel, RG8/GB8
 * read as IA8, 565/5A3 are quantised. Half scale is a 2x2 box average. */
constexpr char kCopyVertexGLSL[] = R"GLSL(#version 460
layout(location = 0) out vec2 v_uv;
void main()
{
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? -3.0 : 1.0);
    v_uv = vec2(gl_VertexID == 1 ? 2.0 : 0.0, gl_VertexID == 2 ? 2.0 : 0.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
)GLSL";

constexpr char kCopyFragmentGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
layout(std140, binding = 3) uniform CopyParams {
    ivec4 box;    /* source x, source y, output width, output height */
    ivec4 mode;   /* copy format, half scale, intensity, unused */
} P;

ivec4 fetch(ivec2 p)
{
    ivec2 lim = textureSize(s_src, 0) - ivec2(1);
    return ivec4(round(texelFetch(s_src, clamp(p, ivec2(0), lim), 0) * 255.0));
}

int x5(int v) { return (v << 3) | (v >> 2); }
int x4(int v) { return (v << 4) | v; }
int x3(int v) { return (v << 5) | (v << 2) | (v >> 1); }

void main()
{
    ivec2 o = clamp(ivec2(floor(v_uv * vec2(P.box.zw))), ivec2(0), P.box.zw - ivec2(1));
    ivec4 c;
    if (P.mode.y != 0) {
        ivec2 s = P.box.xy + o * 2;
        c = (fetch(s) + fetch(s + ivec2(1, 0)) + fetch(s + ivec2(0, 1)) +
             fetch(s + ivec2(1, 1)) + ivec4(2)) / 4;
    } else {
        c = fetch(P.box.xy + o);
    }
    /* Fase 11: mode.w = the EFB pixel format has no alpha (RGB8_Z24 or
     * RGB565_Z16): the copy reads alpha as 255, as the hardware does. */
    if (P.mode.w != 0) c.a = 255;
    int r = c.r, g = c.g, b = c.b, a = c.a;
    int i = (P.mode.z != 0) ? clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 0, 255) : r;
    ivec4 t;
    switch (P.mode.x) {
        case 0:  t = ivec4(x4(i >> 4)); break;                            /* I4 / R4 */
        case 1:  t = ivec4(i); break;                                      /* I8 / R8 */
        case 2:  t = ivec4(ivec3(x4(i >> 4)), x4(a >> 4)); break;          /* IA4 */
        case 3:  t = ivec4(i, i, i, a); break;                             /* IA8 */
        case 4:  t = ivec4(x5(r >> 3), (g & 0xFC) | (g >> 6), x5(b >> 3), 255); break;
        case 5:
            if (a >= 0xE0) t = ivec4(x5(r >> 3), x5(g >> 3), x5(b >> 3), 255);
            else t = ivec4(x4(r >> 4), x4(g >> 4), x4(b >> 4), x3(a >> 5));
            break;
        case 7:  t = ivec4(a); break;                                      /* A8 */
        case 8:  t = ivec4(r); break;                                      /* R8 */
        case 9:  t = ivec4(g); break;                                      /* G8 */
        case 10: t = ivec4(b); break;                                      /* B8 */
        case 11: t = ivec4(g, g, g, r); break;                             /* RG8 as IA8 */
        case 12: t = ivec4(b, b, b, g); break;                             /* GB8 as IA8 */
        default: t = c; break;                                             /* RGBA8 */
    }
    out_colour = vec4(t) / 255.0;
}
)GLSL";

/* Fase 13: DEPTH copies (EFB pixel format Z24) get their own shader and
 * pipeline, so the colour copy shader stays byte-identical to Fase 11.
 * s_src is the depth target (D32F), which holds GX's 24-bit z as
 * z24 / 16777215 in [0,1] (deko3d DepthZeroToOne, same orientation as the
 * clear and the TEV shader: no inversion). The 24-bit z is split as
 * hi = bits 16-23, mid = 8-15, lo = 0-7 (Dolphin SampleEFB) and each copy
 * format takes the bytes the port's own encoder (efb.c) would store, laid out
 * as the texture decoder reads them back:
 *   Z16 (RG8, 0xB): 16-bit (hi << 8) | mid -> as IA8: A = hi, I = mid
 *   Z16L (GB8, 0xC): (mid << 8) | lo        -> as IA8: A = mid, I = lo
 *   Z8 / Z8M / Z8L (R8/G8/B8): hi / mid / lo;  Z24X8 (RGBA8): hi, mid, lo, 255. */
constexpr char kCopyDepthFragmentGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
layout(std140, binding = 3) uniform CopyParams {
    ivec4 box;    /* source x, source y, output width, output height */
    ivec4 mode;   /* copy format, half scale, unused, unused */
} P;

int fetchz(ivec2 p)
{
    ivec2 lim = textureSize(s_src, 0) - ivec2(1);
    float d = clamp(texelFetch(s_src, clamp(p, ivec2(0), lim), 0).r, 0.0, 1.0);
    return min(int(d * 16777216.0), 16777215);
}

void main()
{
    ivec2 o = clamp(ivec2(floor(v_uv * vec2(P.box.zw))), ivec2(0), P.box.zw - ivec2(1));
    int z;
    if (P.mode.y != 0) {
        ivec2 s = P.box.xy + o * 2;
        z = (fetchz(s) + fetchz(s + ivec2(1, 0)) + fetchz(s + ivec2(0, 1)) +
             fetchz(s + ivec2(1, 1)) + 2) / 4;
    } else {
        z = fetchz(P.box.xy + o);
    }
    int hi = (z >> 16) & 255, mid = (z >> 8) & 255, lo = z & 255;
    ivec4 t;
    switch (P.mode.x) {
        case 0:  t = ivec4((hi & 0xF0) | (hi >> 4)); break;               /* Z4 */
        case 1: case 8: t = ivec4(hi); break;                              /* Z8 */
        case 2:  t = ivec4(ivec3((hi & 0xF0) | (hi >> 4)), 255); break;
        case 3:  t = ivec4(hi, hi, hi, 255); break;
        case 7:  t = ivec4(255); break;
        case 9:  t = ivec4(mid); break;                                    /* Z8M */
        case 10: t = ivec4(lo); break;                                     /* Z8L */
        case 11: t = ivec4(mid, mid, mid, hi); break;                      /* Z16 */
        case 12: t = ivec4(lo, lo, lo, mid); break;                        /* Z16L */
        default: t = ivec4(hi, mid, lo, 255); break;                       /* Z24X8 */
    }
    out_colour = vec4(t) / 255.0;
}
)GLSL";

struct CopyParams { int32_t box[4]; int32_t mode[4]; };

/* Fase 35: a GPU-only EFB copy read as C4/C8. s_src = the copy's slot texture (the byte the encoder would have
 * written, see kCopyFragmentGLSL); the palette is already decoded on the CPU (RGBA8 packed, r in the low byte). */
constexpr char kPalFragmentGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
layout(std140, binding = 3) uniform PalParams {
    ivec4 mode;      /* x: copy format, y: 4 = C4 / 8 = C8, z: width, w: height */
    uvec4 pal[64];   /* 256 colours, 4 per vec4 */
} P;
void main()
{
    ivec2 sz = P.mode.zw;
    ivec2 o = clamp(ivec2(floor(v_uv * vec2(sz))), ivec2(0), sz - ivec2(1));
    ivec2 lim = textureSize(s_src, 0) - ivec2(1);
    ivec4 c = ivec4(round(texelFetch(s_src, clamp(o, ivec2(0), lim), 0) * 255.0));
    int b = (P.mode.x == 2) ? (((c.a >> 4) << 4) | (c.r >> 4)) : c.r;   /* IA4 = AAAAIIII; the rest in .r */
    int idx = (P.mode.y == 4) ? (b >> 4) : b;
    out_colour = unpackUnorm4x8(P.pal[idx >> 2][idx & 3]);
}
)GLSL";
struct PalParams { int32_t mode[4]; uint32_t pal[256]; };

RefPipeline copy_pipeline(bool depth = false)
{
    RefPipeline& pipe = depth ? s_copy_depth_pipe : s_copy_pipe;
    bool& failed = depth ? s_copy_depth_pipe_failed : s_copy_pipe_failed;
    if (pipe || failed) return pipe;
    try {
        SolicitudPipeline req{};
        req.vertice = kCopyVertexGLSL;
        req.fragmento = depth ? kCopyDepthFragmentGLSL : kCopyFragmentGLSL;
        req.uboFragmento = 1u << 3;
        req.texturasFragmento = 1u;
        auto& d = req.estado;
        d.renderTargetCount = 1;
        d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
        d.depthTargetFormat = RenderFormat::UNKNOWN;
        d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
        d.cullMode = RenderCullMode::NONE;
        d.frontFace = RenderFrontFace::CLOCKWISE;
        d.depthClipEnabled = !dbg().copy_clamp;   /* Fase 22d */
        d.depthEnabled = false;
        d.depthWriteEnabled = false;
        auto& b = d.renderTargetBlend[0];
        b.blendEnabled = false;
        b.renderTargetWriteMask = uint8_t(uint8_t(RenderColorWriteEnable::RED) |
            uint8_t(RenderColorWriteEnable::GREEN) | uint8_t(RenderColorWriteEnable::BLUE) |
            uint8_t(RenderColorWriteEnable::ALPHA));
        MGS_STEP("gpu copy_pipeline: compilar().get()");
        pipe = blocking_compile(std::move(req));
        { MgsGpuState z; std::memset(&z, 0, sizeof z); keys_note(2, depth ? 1u : 0u, z, nullptr, 0); }   /* Fase 31c */
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] EFB %scopy pipeline: %s (copies fall back to readback)\n",
                     depth ? "depth " : "", e.what());
        failed = true;
    }
    return pipe;
}

/* Fase 35: the palette conversion pass (same state as the copy pipeline; no keys_note: the keys file is unchanged). */
RefPipeline pal_pipeline()
{
    if (s_pal_pipe || s_pal_pipe_failed) return s_pal_pipe;
    try {
        SolicitudPipeline req{};
        req.vertice = kCopyVertexGLSL;
        req.fragmento = kPalFragmentGLSL;
        req.uboFragmento = 1u << 3;
        req.texturasFragmento = 1u;
        auto& d = req.estado;
        d.renderTargetCount = 1;
        d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
        d.depthTargetFormat = RenderFormat::UNKNOWN;
        d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
        d.cullMode = RenderCullMode::NONE;
        d.frontFace = RenderFrontFace::CLOCKWISE;
        d.depthClipEnabled = !dbg().copy_clamp;
        d.depthEnabled = false;
        d.depthWriteEnabled = false;
        auto& b = d.renderTargetBlend[0];
        b.blendEnabled = false;
        b.renderTargetWriteMask = uint8_t(uint8_t(RenderColorWriteEnable::RED) |
            uint8_t(RenderColorWriteEnable::GREEN) | uint8_t(RenderColorWriteEnable::BLUE) |
            uint8_t(RenderColorWriteEnable::ALPHA));
        MGS_STEP("gpu pal_pipeline: compilar().get()");
        s_pal_pipe = blocking_compile(std::move(req));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[efbpal] palette pipeline: %s (paletted copy reads fall back to RAM)\n", e.what());
        s_pal_pipe_failed = true;
    }
    return s_pal_pipe;
}

/* ==== Fase 21: the frame bench (host/replay.c) ==============================
 * Only in replay mode (mgs_gpu_replay_track). s_lock held wherever touched.
 *
 * BLACK COPIES. The black EFB copies the [holes] detector recognises are
 * remembered (by destination, at most four) so the replayer reads them back
 * with the presented picture once the frame is complete.
 *
 * BATCHES. Every call of draw_keyed in a replayed frame is a "batch" with an
 * index (0 at mgs_gpu_replay_frame_begin): its triangle count and its screen
 * box, cut to its scissor. The replayer uses the boxes to say which batches
 * lie over the pixels that differ between two replays.
 *
 * COUNTERS (config/replay_stats). GPU pipeline counters are reported into a
 * buffer with dkCmdBufReportCounter around the draws: one set right before
 * the first batch of a measured group (the base) and one right after its
 * last batch; the difference is what those batches did on the GPU. With a
 * group of 1 that is exact per batch. A base is only recorded where it is
 * needed (frame start, after an EFB-copy pass or a whole-target clear, after
 * batches outside the measured range), otherwise the previous group's set is
 * the base. WHAT THIS CHANGES IN THE COMMAND STREAM: batches are never split
 * or merged and no state changes, but each report is one extra command
 * (four register writes) after the draw call, times the counters enabled,
 * and plume's pending barriers are flushed before it. The defect looked for
 * is sensitive to the layout of the stream, so the group size, the batch
 * range and the counter mask are all in the config file: a coarse run first
 * (few reports), then narrower ones. */
extern "C" void armDCacheFlush(void* addr, size_t size);   /* libnx */
std::atomic<bool> s_rp_track{false};
struct RpBlack { uint32_t dest = 0; RefTextura tex; unsigned w = 0, h = 0; };
std::array<RpBlack, 4> s_rp_black{};
unsigned s_rp_black_n = 0;

constexpr unsigned kRsMaxBatches = 8192, kRsMaxPoints = 4096;   // 4096 report sets of 7 x 16 bytes = 448 KiB
/* Order of MgsGpuReplayMeasure.v[] and of the mask bits; the DkCounter of each. */
constexpr unsigned kRsDk[MGS_GPU_RS_COUNTERS] = {4, 5, 6, 13, 14, 10, 2};
constexpr const char* kRsName[MGS_GPU_RS_COUNTERS] = {"input-vertices", "input-primitives", "vs-invocations",
    "clipper-in", "clipper-out", "fs-invocations", "samples-passed"};
struct RsPoint { bool base = false, taint = false; uint32_t b0 = 0, b1 = 0, tris = 0; };
void rs_close_group();
struct RsState {
    bool on = false;
    unsigned group = 1, first = 0, last = ~0u;
    uint32_t dk_mask = 0;                 // bit = DkCounter number
    unsigned ncount = 0;                  // counters per report set
    int slot_of[MGS_GPU_RS_COUNTERS] = {};   // position of counter i inside a set, -1 = not enabled
    RefBuffer buf; uint8_t* cpu = nullptr;
    std::vector<MgsGpuReplayBatch> batch;
    std::vector<RsPoint> point;
    bool need_base = true;
    unsigned group_n = 0; uint32_t g_b0 = 0, g_b1 = 0, g_tris = 0; bool g_taint = false;
    uint64_t dirty = 0;                   // bytes of the buffer written since it was last zeroed
};
RsState s_rs;

/* A draw that is not a GX batch (an EFB-copy pass, a whole-target clear) is about to be recorded.
 * Fase 21b: an open group is closed HERE, before that draw, so no measure ever contains it. */
void rs_foreign()
{
    if (!s_rs.on) return;
    rs_close_group();
    s_rs.need_base = true;
}

/* Fase 21b: ends the open group with a report-only command (nothing is drawn) at this point of the stream: before
 * a draw that is not part of the group, before a batch outside the measured range, and at the end of the frame, so
 * the batches after the last full group are measured too. The command goes into the open EFB pass, or a pass of
 * its own on the EFB when something else was recorded last. */
void rs_close_group()
{
    RsState& R = s_rs;
    if (!R.on || !R.cpu || !R.group_n) return;
    if (R.point.size() + 1 > kRsMaxPoints) { R.group_n = 0; R.need_base = true; return; }
    Dibujo d{};
    d.soloInforme = true; d.informeDespues = true;
    d.informe = R.buf; d.mascaraInforme = R.dk_mask;
    d.offsetInforme = uint64_t(R.point.size()) * R.ncount * 16;
    RsPoint p; p.b0 = R.g_b0; p.b1 = R.g_b1; p.tris = R.g_tris;
    R.point.push_back(p);
    R.dirty = std::max(R.dirty, d.offsetInforme + uint64_t(R.ncount) * 16);
    R.group_n = 0;
    Paso* open = s_pending.operaciones.empty() ? nullptr : std::get_if<Paso>(&s_pending.operaciones.back());
    if (open && open->colores.size() == 1 && open->colores[0] == s_colour && open->profundidad == s_depth) {
        open->comandos.emplace_back(std::move(d));
    } else {
        Paso pass{};
        pass.colores.push_back(s_colour);
        pass.profundidad = s_depth;
        pass.comandos.emplace_back(std::move(d));
        s_pending.operaciones.emplace_back(std::move(pass));
        s_sc_pass = nullptr;   // a new pass starts with the whole target as its scissor: the next draw sets its box again
        ++s_passes;
    }
}

/* A batch enters draw_keyed: index, triangles, screen box. Returns its index or -1. */
int rp_batch_begin(const MgsGpuVertex* v, unsigned count, const int* sc)
{
    if (!s_rp_track.load(std::memory_order_relaxed) || s_rs.batch.size() >= kRsMaxBatches) return -1;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    /* Fase 27: a GPU-transform batch has object-space positions; its box is the scissor box. */
    bool behind = s_draw_xf != nullptr;
    for (unsigned k = 0; k < count && !behind; ++k) {
        if (v[k].w <= 0.0f) { behind = true; continue; }
        const float px = (v[k].x / v[k].w + 1.0f) * 0.5f * float(s_w), py = (1.0f - v[k].y / v[k].w) * 0.5f * float(s_h);
        x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
    }
    MgsGpuReplayBatch b{};
    b.tris = count / 3;
    b.measure = 0xFFFFFFFFu;
    if (behind || x1 < x0) { x0 = float(sc[0]); y0 = float(sc[1]); x1 = float(sc[2]); y1 = float(sc[3]); }
    else { x1 += 1.0f; y1 += 1.0f; }
    b.box[0] = int16_t(std::max(float(sc[0]), std::min(x0, float(sc[2]))));
    b.box[1] = int16_t(std::max(float(sc[1]), std::min(y0, float(sc[3]))));
    b.box[2] = int16_t(std::max(float(sc[0]), std::min(x1, float(sc[2]))));
    b.box[3] = int16_t(std::max(float(sc[1]), std::min(y1, float(sc[3]))));
    s_rs.batch.push_back(b);
    return int(s_rs.batch.size()) - 1;
}

/* The batch's draw is about to be recorded: attach the counter reports it carries, if any. */
void rp_batch_draw(int idx, Dibujo& d)
{
    if (idx < 0) return;
    MgsGpuReplayBatch& b = s_rs.batch[size_t(idx)];
    b.flags |= 1u;
    RsState& R = s_rs;
    if (!R.on || !R.cpu) return;
    const bool in_range = unsigned(idx) >= R.first && unsigned(idx) <= R.last;
    if (!in_range || R.point.size() + 2 > kRsMaxPoints) {
        rs_close_group();                    // Fase 21b: the group so far is measured, before this draw
        R.need_base = true; R.group_n = 0;
        return;
    }
    unsigned sets = 0;
    const uint64_t at = uint64_t(R.point.size()) * R.ncount * 16;
    if (!R.group_n) {
        R.g_b0 = uint32_t(idx); R.g_tris = 0; R.g_taint = false;
        if (R.need_base) {
            RsPoint p; p.base = true; p.b0 = p.b1 = uint32_t(idx);
            R.point.push_back(p);
            d.informeAntes = true; ++sets;
            R.need_base = false;
        }
    }
    R.g_tris += b.tris; ++R.group_n; R.g_b1 = uint32_t(idx);
    if (R.group_n >= R.group || unsigned(idx) == R.last) {
        RsPoint p; p.b0 = R.g_b0; p.b1 = uint32_t(idx); p.tris = R.g_tris; p.taint = R.g_taint;
        R.point.push_back(p);
        d.informeDespues = true; ++sets;
        R.group_n = 0;
    }
    if (sets) {
        d.informe = R.buf; d.offsetInforme = at; d.mascaraInforme = R.dk_mask;
        R.dirty = std::max(R.dirty, at + uint64_t(sets) * R.ncount * 16);
    }
}

/* ==== Fase 22: config/vtx_audit (replay mode only) ===========================
 * The bench proved that the same command stream loses primitives AT THE
 * CLIPPER on some passes (clipper-in constant, clipper-out lower). The vertex
 * shader only passes on the position and a clip distance the CPU computed, so
 * the GPU either consumed other vertex bytes, ran another draw, or clipped
 * with other state. This audit says which, per batch first..last:
 *  (a) CRC32 of the vertex bytes right after data_publish (the cache clean),
 *      and again, from memory (the CPU lines are dropped first), once the GPU
 *      has finished the submission that drew them;
 *  (b) mode `full`: every GX pipeline is built with a debug variant of
 *      gx_deko_attr.vert (va_vertex_source) that stores, per vertex
 *      (gl_VertexID; the draws start at vertex 0), the fetched position,
 *      gl_Position, the fetched and the written clip distance, the index and
 *      an XOR of the 24 input words into storage buffer 1. An audited batch
 *      binds a region of its own (a 16-byte head whose x is the number of
 *      records it may write: its count plus kVaSlack, so extra vertices show);
 *      every other draw binds a 256-byte region whose x is 0 (no store). The
 *      region is filled with 0xFF before use, so a vertex never shaded stays
 *      0xFFFFFFFF. Regions are handed out circularly over 16 MiB, so the GPU
 *      L2 cannot hold a stale copy of a region from the pass before;
 *  (c) the draw as recorded: vertex buffer GPU address, size, stride 96,
 *      first vertex 0, count (the library draws drawInstanced(count, 1, 0, 0));
 *  (d) the replay_stats measure of the batch (clipper in/out, and input
 *      vertices/primitives when the mask has them), and per batch of each
 *      recorded frame the most common clipper-out value.
 * Checks run after a GPU wait at the end of every frame (modes full and
 * noshader), or, in mode deferred, in ring_advance when the upload ring comes
 * back to the segment (the ring waits there anyway: no wait of its own). */
constexpr uint32_t kVaSlack = 32;                    // records past the batch's count the shader may write
constexpr uint64_t kVaCapBytes = 16ull << 20;        // the capture buffer
constexpr uint64_t kVaDummy = 256;                   // [0, 256): the region of every draw that is not audited
constexpr uint32_t kVaRecBytes = 48;                 // vec4 fetched position, vec4 gl_Position, uvec4 misc
constexpr size_t kVaMaxPending = 8192;
constexpr unsigned kVaSlots = 8;
constexpr unsigned kVaLinesPer5s = 24;
constexpr uint32_t kVaUnwritten = 0xFFFFFFFFu;

struct VaCpuVert { uint32_t p[4]; uint32_t clip; uint32_t xr; };   // bits of x,y,z,w, extra[0], XOR of 24 words
struct VaRec {
    unsigned slot = 0; uint64_t pass = 0, frame = 0; bool steady = false;
    uint32_t batch = 0, tris = 0, count = 0;
    unsigned seg = 0; int kind = 0;                  // upload-ring segment current at the draw; 0 ring 1 own 2 pool
    RefBuffer mem; uint8_t* vcpu = nullptr;          // the vertex bytes (kept alive until checked)
    uint64_t at = 0, vbytes = 0, va = 0;             // offset in `mem`, size, GPU address
    uint32_t crc_pub = 0;
    bool pub_differs = false;                        // not the bytes/count this batch had in its first steady pass
    bool shader = false;                             // drawn with the debug shader
    uint64_t cap_off = 0; uint32_t cap_n = 0;        // (b) region; cap_n = 0: none
    std::vector<VaCpuVert> cpu;                      // (b) what the CPU handed over
    bool has_clip = false, clip_varying = false;
    int64_t clip_in = -1, clip_out = -1, in_verts = -1, in_prims = -1, vs_inv = -1, clip_mode = -1;
    uint32_t m_b0 = 0, m_b1 = 0;
    /* Fase 22b: at publish, the triangles the clipper may legitimately cut or drop: crossing GX's near plane (a
     * vertex with clip distance < 0) and outside the view volume in x or y (a vertex with |x| > w or |y| > w). */
    uint32_t tris_near = 0, tris_outside = 0;
    /* Fase 22d: z outside [0, w] (only a depth CLIP drops these; GX pipelines clamp) and w <= 0. */
    uint32_t tris_z = 0, tris_wneg = 0;
};
struct VaHist {   // per recorded frame (slot) and batch
    uint64_t val[6] = {}; uint32_t n[6] = {}; unsigned used = 0;
    uint32_t samples = 0;                            // Fase 22b: steady clipper-out samples so far
    bool ref = false; uint32_t crc_ref = 0, count_ref = 0;
};
constexpr uint32_t kVaMinSamples = 5;                // Fase 22b: no clip-varies before this many steady samples
struct VaCounts { uint64_t audited = 0, checked = 0, crc_changed = 0, gpu_bad = 0, clip_var = 0, both = 0,
                  pub_diff = 0, count_diff = 0, unshaded = 0, extra = 0, no_capture = 0, dropped = 0,
                  lines = 0, suppressed = 0,
                  draws_debug = 0, draws_plain = 0, refilled = 0; };   /* Fase 22b */
struct VaState {
    bool on = false;
    int mode = 0;                                    // 1 full, 2 noshader, 3 deferred
    unsigned first = 0, last = ~0u;
    unsigned slot = 0; uint64_t pass = 0, frame = 0; bool steady = false;
    uint64_t cap_off = kVaDummy, cap_frame = 0;      // next region; bytes handed out in this frame
    uint64_t cmd_base[4] = {}, cmd_last[4] = {};     // Fase 22b: plume's command-memory CRC counters at start / last line
    std::deque<VaRec> pending;
    std::vector<VaHist> hist[kVaSlots];
    VaCounts now, total;
    unsigned lines_window = 0;
};
VaState s_va;
RefBuffer s_va_cap;                                  // never freed once made: debug pipelines bind it on every draw
uint8_t* s_va_cap_cpu = nullptr;

uint32_t va_crc(const uint8_t* p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
#if defined(__ARM_FEATURE_CRC32)
    for (; n >= 8; p += 8, n -= 8) { uint64_t v; std::memcpy(&v, p, 8); c = __crc32d(c, v); }
    for (; n; ++p, --n) c = __crc32b(c, *p);
#else
    for (; n; ++p, --n) { c ^= *p; for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); }
#endif
    return ~c;
}

/* gx_deko_attr.vert with its main() renamed and a new main() that calls it and stores the capture. Empty if the
 * text does not have exactly one "void main()". Built once; the DKSH cache keys it by its own full text. */
const std::string& va_vertex_source()
{
    static std::string src;
    static bool made = false;
    if (made) return src;
    made = true;
    std::string s = gx_attr_vertex_source();   /* Fase 23: the shader the run really uses */
    static constexpr char kMain[] = "void main()";
    const size_t at = s.find(kMain);
    if (at == std::string::npos || s.find(kMain, at + 1) != std::string::npos) return src;
    static constexpr char kDecl[] =
        "/* Fase 22 (config/vtx_audit): what the vertex shader really consumed, per vertex. */\n"
        "struct MgsVaRec { vec4 pos_in; vec4 pos_out; uvec4 misc; };\n"
        "layout(std430, binding = 1) buffer MgsVauditCapture {\n"
        "    uvec4 mgs_va_head;   /* x = records this draw may write (0 = not audited) */\n"
        "    MgsVaRec mgs_va_rec[];\n"
        "};\n";
    static constexpr char kTail[] =
        "\n"
        "void main()\n"
        "{\n"
        "    mgs_va_shade();\n"
        "    uint i = uint(gl_VertexID);\n"
        "    if (i < mgs_va_head.x) {\n"
        "        uvec4 x = floatBitsToUint(a_pos) ^ floatBitsToUint(a_colour) ^ floatBitsToUint(a_colour1) ^\n"
        "                  floatBitsToUint(a_uv01) ^ floatBitsToUint(a_uv23) ^ floatBitsToUint(a_extra);\n"
        "        mgs_va_rec[i].pos_in = a_pos;\n"
        "        mgs_va_rec[i].pos_out = gl_Position;\n"
        "        mgs_va_rec[i].misc = uvec4(floatBitsToUint(gl_ClipDistance[0]), floatBitsToUint(a_extra.x), i,\n"
        "                                   x.x ^ x.y ^ x.z ^ x.w);\n"
        "    }\n"
        "}\n";
    s.replace(at, sizeof kMain - 1, std::string(kDecl) + "void mgs_va_shade()");
    std::string tail = kTail;
    if (s.find("gl_ClipDistance") == std::string::npos) {   /* Fase 23: no clip distance written: record the input */
        const size_t c = tail.find("floatBitsToUint(gl_ClipDistance[0])");
        if (c != std::string::npos) tail.replace(c, std::strlen("floatBitsToUint(gl_ClipDistance[0])"), "floatBitsToUint(a_extra.x)");
    }
    s += tail;
    src = std::move(s);
    return src;
}

VaHist& va_hist(unsigned slot, uint32_t batch)
{
    std::vector<VaHist>& v = s_va.hist[slot % kVaSlots];
    const size_t i = batch >= s_va.first ? size_t(batch - s_va.first) : 0;
    if (v.size() <= i) v.resize(i + 1);
    return v[i];
}

/* draw_keyed, right after data_publish: one record per audited batch. `v` = the CPU's vertices, `vcpu` = the same
 * bytes in `mem` at `at`. `shader` = the batch's pipeline is the debug variant. Returns the record, or null. */
VaRec* va_batch_published(int idx, const MgsGpuVertex* v, unsigned count, const RefBuffer& mem, uint8_t* vcpu,
                          uint64_t at, uint64_t vbytes, int kind, bool shader)
{
    VaState& A = s_va;
    if (!A.on || idx < 0 || unsigned(idx) < A.first || unsigned(idx) > A.last || !mem || !mem->objeto) return nullptr;
    if (A.pending.size() >= kVaMaxPending) { ++A.now.dropped; ++A.total.dropped; return nullptr; }
    A.pending.emplace_back();
    VaRec& r = A.pending.back();
    r.slot = A.slot; r.pass = A.pass; r.frame = A.frame; r.steady = A.steady;
    r.batch = uint32_t(idx); r.tris = count / 3; r.count = count;
    r.seg = s_ring_seg; r.kind = kind;
    r.mem = mem; r.vcpu = vcpu; r.at = at; r.vbytes = vbytes;
    r.va = mem->objeto->getDeviceAddress() + at;
    r.crc_pub = va_crc(vcpu, size_t(vbytes));
    for (unsigned t = 0; t + 2 < count; t += 3) {   /* Fase 22b: triangles the clipper may legitimately cut or drop */
        bool near = false, out = false, zo = false, wn = false;
        for (unsigned q = t; q < t + 3; ++q) {
            const MgsGpuVertex& p = v[q];
            if (p.extra[0] < 0.0f) near = true;
            if (std::fabs(p.x) > p.w || std::fabs(p.y) > p.w) out = true;
            if (p.z < 0.0f || p.z > p.w) zo = true;
            if (!(p.w > 0.0f)) wn = true;
        }
        r.tris_near += near; r.tris_outside += out; r.tris_z += zo; r.tris_wneg += wn;
    }
    ++A.now.audited; ++A.total.audited;
    if (r.steady) {   /* the same batch of the same recorded frame publishes the same bytes in every pass */
        VaHist& h = va_hist(r.slot, r.batch);
        if (!h.ref) { h.ref = true; h.crc_ref = r.crc_pub; h.count_ref = count; }
        else if (h.crc_ref != r.crc_pub || h.count_ref != count) r.pub_differs = true;
    }
    r.shader = shader;
    if (shader && s_va_cap_cpu) {
        const uint64_t bytes = (16 + uint64_t(count + kVaSlack) * kVaRecBytes + 255u) & ~uint64_t(255u);
        /* One frame never takes more than the buffer (the tail skipped at a wrap counts), so a region still waiting
         * for its check is never handed out again: mode full checks everything at the end of the frame, and the
         * count restarts only at a frame begin with nothing pending. */
        uint64_t pos = A.cap_off, need = bytes;
        if (pos + bytes > kVaCapBytes) { need += kVaCapBytes - pos; pos = kVaDummy; }
        if (A.cap_frame + need <= kVaCapBytes - kVaDummy) {
            r.cap_off = pos; r.cap_n = count + kVaSlack;
            A.cap_off = pos + bytes; A.cap_frame += need;
            const uint32_t head[4] = {r.cap_n, r.batch, uint32_t(r.pass), 0x56415544u};   // "DUAV"
            std::memcpy(s_va_cap_cpu + r.cap_off, head, sizeof head);
            data_publish(s_va_cap, r.cap_off, sizeof head);
            r.cpu.resize(count);
            for (unsigned k = 0; k < count; ++k) {
                uint32_t w[24];
                std::memcpy(w, &v[k], sizeof w);
                VaCpuVert& c = r.cpu[k];
                std::memcpy(c.p, w, sizeof c.p);
                c.clip = w[20];
                c.xr = 0;
                for (uint32_t x : w) c.xr ^= x;
            }
        } else {
            ++A.now.no_capture; ++A.total.no_capture;
        }
    }
    return &r;
}

/* What an audit pipeline binds at storage slot 1 for this draw. */
EnlaceBuffer va_binding(const VaRec* r)
{
    if (r && r->cap_n) return EnlaceBuffer{s_va_cap, 1u, r->cap_off, uint32_t(16 + uint64_t(r->cap_n) * kVaRecBytes)};
    return EnlaceBuffer{s_va_cap, 1u, 0u, uint32_t(kVaDummy)};
}

/* The frame's replay_stats measures into its records, and the clipper-out histogram. */
void va_attach_counters(const MgsGpuReplayMeasure* m, unsigned nm)
{
    VaState& A = s_va;
    if (!m || !nm) return;
    for (VaRec& r : A.pending) {
        if (r.has_clip || r.frame != A.frame || r.batch >= s_rs.batch.size()) continue;
        const uint32_t mi = s_rs.batch[r.batch].measure;
        if (mi == 0xFFFFFFFFu || mi >= nm || !(m[mi].flags & 1u)) continue;
        const MgsGpuReplayMeasure& x = m[mi];
        r.has_clip = true; r.m_b0 = x.b0; r.m_b1 = x.b1;
        if (x.enabled & 1u) r.in_verts = int64_t(x.v[0]);
        if (x.enabled & 2u) r.in_prims = int64_t(x.v[1]);
        if (x.enabled & 4u) r.vs_inv = int64_t(x.v[2]);
        if (x.enabled & 8u) r.clip_in = int64_t(x.v[3]);
        if (x.enabled & 16u) r.clip_out = int64_t(x.v[4]);
        if (r.clip_out < 0 || !r.steady) continue;
        VaHist& h = va_hist(r.slot, r.batch);
        unsigned k = 0;
        while (k < h.used && h.val[k] != uint64_t(r.clip_out)) ++k;
        if (k == h.used && h.used < 6) { h.val[k] = uint64_t(r.clip_out); h.n[k] = 0; ++h.used; }
        if (k < h.used) ++h.n[k];
        ++h.samples;
        unsigned best = 0;
        for (unsigned q = 1; q < h.used; ++q) if (h.n[q] > h.n[best]) best = q;
        r.clip_mode = h.used ? int64_t(h.val[best]) : -1;
        /* Fase 22b: the most common value means nothing in the first samples (ties) */
        r.clip_varying = h.used && h.samples >= kVaMinSamples && uint64_t(r.clip_out) != h.val[best];
    }
}

std::string va_num(int64_t v) { return v < 0 ? std::string("-") : std::to_string(v); }
float va_f(uint32_t bits) { float f; std::memcpy(&f, &bits, 4); return f; }

/* The GPU has finished with the record's submission: (a) and (b), counters, and the line. */
void va_check(VaRec& r)
{
    VaState& A = s_va;
    ++A.now.checked; ++A.total.checked;
    bool have_after = false;
    uint32_t crc_after = 0;
    if (r.vcpu && r.vbytes) {
        armDCacheFlush(r.vcpu, size_t(r.vbytes));   // the CPU's lines go: what is read is what memory holds
        crc_after = va_crc(r.vcpu, size_t(r.vbytes));
        have_after = true;
    }
    unsigned bad = 0, unshaded = 0, extra = 0;
    int first_bad = -1;
    const char* why = "";
    uint32_t g0[12] = {};
    if (r.cap_n && s_va_cap_cpu) {
        uint8_t* base = s_va_cap_cpu + r.cap_off;
        const size_t bytes = 16 + size_t(r.cap_n) * kVaRecBytes;
        armDCacheFlush(base, bytes);
        for (uint32_t i = 0; i < r.cap_n; ++i) {
            uint32_t g[12];
            std::memcpy(g, base + 16 + size_t(i) * kVaRecBytes, sizeof g);
            if (i >= r.count) { if (g[10] != kVaUnwritten) ++extra; continue; }
            const VaCpuVert& c = r.cpu[i];
            const char* w = nullptr;
            if (g[10] == kVaUnwritten) { w = "unshaded"; ++unshaded; }
            else if (g[10] != i) w = "vertex-id";
            else if (std::memcmp(g, c.p, 16) != 0) w = "fetched-position";
            else if (g[9] != c.clip) w = "fetched-clip";
            else if (g[11] != c.xr) w = "other-attributes";
            else if (std::memcmp(g + 4, g, 16) != 0) w = "gl_Position";
            else if (g[8] != g[9]) w = "written-clip";
            if (w) {
                ++bad;
                if (first_bad < 0) { first_bad = int(i); why = w; std::memcpy(g0, g, sizeof g0); }
            }
        }
        std::memset(base, 0xFF, bytes);             // ready for the next lap of the circular capture buffer
        data_publish(s_va_cap, r.cap_off, bytes);
    }
    const bool crc_changed = have_after && crc_after != r.crc_pub;
    const bool gpu_bad = bad != 0 || extra != 0;
    /* Fase 22b: only a measure of this batch alone says what draw it was (a group's counters are the group's). */
    const bool count_differs = r.has_clip && r.m_b0 == r.m_b1 && r.in_verts >= 0 && uint64_t(r.in_verts) != r.count;
    auto add = [](VaCounts& c, bool cc, bool gb, bool cv, bool pd, bool cd, unsigned us, unsigned ex) {
        c.crc_changed += cc; c.gpu_bad += gb; c.clip_var += cv; c.both += (cc || gb) && cv;
        c.pub_diff += pd; c.count_diff += cd; c.unshaded += us; c.extra += ex;
    };
    add(A.now, crc_changed, gpu_bad, r.clip_varying, r.pub_differs, count_differs, unshaded, extra);
    add(A.total, crc_changed, gpu_bad, r.clip_varying, r.pub_differs, count_differs, unshaded, extra);
    if (!(crc_changed || gpu_bad || r.clip_varying || r.pub_differs || count_differs)) return;
    if (A.lines_window >= kVaLinesPer5s) { ++A.now.suppressed; ++A.total.suppressed; return; }
    ++A.lines_window; ++A.now.lines; ++A.total.lines;
    char after[16], gpu[48], fb[320] = "", grp[40] = "";
    if (have_after) std::snprintf(after, sizeof after, "%08X", crc_after); else std::snprintf(after, sizeof after, "n/a");
    if (r.cap_n) std::snprintf(gpu, sizeof gpu, "%u", bad);
    else std::snprintf(gpu, sizeof gpu, "n/a(%s)", !r.shader ? "no-debug-shader" : "capture-buffer-full");
    if (first_bad >= 0) {
        const VaCpuVert& c = r.cpu[size_t(first_bad)];
        int n = std::snprintf(fb, sizeof fb, " first-bad=%d(%s) cpu(%.9g,%.9g,%.9g,%.9g %.9g) gpu(%.9g,%.9g,%.9g,%.9g %.9g)",
                              first_bad, why, va_f(c.p[0]), va_f(c.p[1]), va_f(c.p[2]), va_f(c.p[3]), va_f(c.clip),
                              va_f(g0[4]), va_f(g0[5]), va_f(g0[6]), va_f(g0[7]), va_f(g0[8]));
        if (n > 0 && size_t(n) < sizeof fb && (std::memcmp(g0, g0 + 4, 16) != 0 || g0[8] != g0[9]))
            std::snprintf(fb + n, sizeof fb - size_t(n), " fetched(%.9g,%.9g,%.9g,%.9g %.9g)",
                          va_f(g0[0]), va_f(g0[1]), va_f(g0[2]), va_f(g0[3]), va_f(g0[9]));
    } else if (r.cap_n) {
        std::snprintf(fb, sizeof fb, " first-bad=-");
    }
    if (r.has_clip && r.m_b0 != r.m_b1) std::snprintf(grp, sizeof grp, " (measure of batches %u-%u)", r.m_b0, r.m_b1);
    std::string flags;
    auto flag = [&flags](bool on, const char* f) { if (on) { if (!flags.empty()) flags += ','; flags += f; } };
    flag(crc_changed, "crc-changed"); flag(gpu_bad, "gpu-mismatch"); flag(r.clip_varying, "clip-varies");
    flag(r.pub_differs, "pub-differs"); flag(count_differs, "draw-count-differs");
    static constexpr const char* kKind[3] = {"ring", "own-buffer", "never-free-pool"};
    /* Fase 22b: deficit = most common clipper-out minus this one. More than tris-near + tris-outside cannot come from
     * the near-plane clip distance or the x/y view-volume clip of this batch's own triangles. */
    char deficit[64];
    if (r.clip_mode >= 0 && r.clip_out >= 0) {
        const int64_t d = r.clip_mode - r.clip_out;
        std::snprintf(deficit, sizeof deficit, "%lld%s", (long long)d,
                      d > int64_t(r.tris_near) + int64_t(r.tris_outside) ? "(more-than-clip-candidates)" : "");
    } else {
        std::snprintf(deficit, sizeof deficit, "-");
    }
    std::fprintf(stderr, "[vaudit] frame-slot %u pass %llu batch %u tris %u va=0x%010llX size=%llu first=0 count=%u "
                 "stride=96 mem=%s seg=%u crc-pub=%08X crc-after=%s gpu-mismatch-verts=%s%s unshaded=%u extra=%u "
                 "in-verts=%s in-prims=%s vs-inv=%s clip-in=%s clip-out=%s most-common-clip-out=%s deficit=%s "
                 "tris-near=%u tris-outside=%u tris-z=%u tris-wneg=%u%s flags=%s%s\n",
                 r.slot, (unsigned long long)r.pass, r.batch, r.tris, (unsigned long long)r.va,
                 (unsigned long long)r.vbytes, r.count, kKind[r.kind >= 0 && r.kind < 3 ? r.kind : 0], r.seg,
                 r.crc_pub, after, gpu, fb, unshaded, extra, va_num(r.in_verts).c_str(), va_num(r.in_prims).c_str(),
                 va_num(r.vs_inv).c_str(), va_num(r.clip_in).c_str(), va_num(r.clip_out).c_str(),
                 va_num(r.clip_mode).c_str(), deficit, r.tris_near, r.tris_outside, r.tris_z, r.tris_wneg, grp,
                 flags.c_str(), r.steady ? "" : " (warm-up pass)");
}

/* ring_advance has just waited for `seg`'s sequence: every record drawn while `seg` was current is complete. */
void va_segment_reused(unsigned seg)
{
    VaState& A = s_va;
    if (!A.on || A.pending.empty()) return;
    for (auto it = A.pending.begin(); it != A.pending.end();) {
        if (it->seg == seg) { va_check(*it); it = A.pending.erase(it); }
        else ++it;
    }
}

/* Modes full/noshader, the end of a frame, and the final report: wait for the GPU, check everything pending. */
void va_check_all()
{
    VaState& A = s_va;
    if (A.pending.empty()) return;
    try {
        mgs_gpu_submit();
        envio_wait(envio_now());   /* Fase 49 B */
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[vaudit] GPU wait: %s (the pending batches are dropped unchecked; their capture regions "
                     "are filled with 0xFF again)\n", e.what());
        A.now.dropped += A.pending.size(); A.total.dropped += A.pending.size();
        /* Fase 22b: a region handed out again must never show an old capture as this pass's. */
        for (const VaRec& r : A.pending) {
            if (!r.cap_n || !s_va_cap_cpu) continue;
            const size_t bytes = 16 + size_t(r.cap_n) * kVaRecBytes;
            std::memset(s_va_cap_cpu + r.cap_off, 0xFF, bytes);
            data_publish(s_va_cap, r.cap_off, bytes);
            ++A.now.refilled; ++A.total.refilled;
        }
        A.pending.clear();
        return;
    }
    while (!A.pending.empty()) { va_check(A.pending.front()); A.pending.pop_front(); }
}

int draw_keyed(const MgsGpuVertex* vertices, unsigned count,
               const RefTextura* textures, const RefSampler* samplers,
               const MgsGpuState& state_in, const MgsGpuTev* tev)
{
    if (!s_context || !vertices || count < 3) { MGS_DROP_ADD(GPU_NO_CONTEXT, count / 3); return 0; }
    /* Fase 16 debug switches (config/dbg_*), applied to every draw. */
    MgsGpuState state = state_in;
    MgsGpuTev tev_dbg;
    {
        const DbgSwitches& D = dbg();
        if (D.no_depth) { state.depth_test = 0; state.depth_write = 0; }
        if (D.no_blend) state.blend_enable = 0;
        if (D.no_alpha_test && tev && tev->atest2[1] != 0) {
            tev_dbg = *tev; tev_dbg.atest2[1] = 0; tev = &tev_dbg;
        }
    }
    /* Fase 14: the box this draw is cut to, clamped to the target. A pass
     * starts with the whole target as its scissor (native_gfx).
     * Fase 18: computed up here, because the clamped box can be EMPTY (the GX
     * box lies outside the target, or is inverted). Such a batch draws
     * nothing on the hardware; here no Scissor command was ever recorded for
     * it, so it ran with the box of the draw before it in the pass, or with
     * the whole target when it opened the pass. Counted always; skipped with
     * config/fix_empty_scissor. */
    int sc[4] = {0, 0, int(s_w), int(s_h)};
    if (s_draw_sc) {
        sc[0] = std::max(0, std::min(s_draw_sc[0], int(s_w)));
        sc[1] = std::max(0, std::min(s_draw_sc[1], int(s_h)));
        sc[2] = std::max(sc[0], std::min(s_draw_sc[2], int(s_w)));
        sc[3] = std::max(sc[1], std::min(s_draw_sc[3], int(s_h)));
    }
    const int rp_idx = rp_batch_begin(vertices, count, sc);   /* Fase 21: -1 outside replay mode */
    s_dl_draw_empty = !(sc[2] > sc[0] && sc[3] > sc[1]);
    if (s_dl_draw_empty) {
        ++s_sc_empty_batches;
        if (dbg().fix_empty_scissor) {
            ++s_sc_empty_skipped;
            s_dl_draw_kind = 3; s_dl_draw_u = s_dl_draw_v = 0;
            return 1;   /* handled: nothing of it is inside the target */
        }
    }
    try {
        /* Fase 6: the specialised pipeline when one is ready, else the
         * ubershader's (see spec_pipeline_for). Fase 8: A/B phase 2 = uber only. */
        RefPipeline pipe;
        if (s_spec_on && tev && mgs_ab_phase != 2) pipe = spec_pipeline_for(state, *tev);
        if (pipe) { ++s_spec_draws; }
        else { pipe = pipeline_for(state); ++s_uber_draws; }
        if (!pipe) { MGS_DROP_ADD(GPU_NO_PIPELINE, count / 3); return 0; }
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i)
            if (!textures[i] || !samplers[i]) { MGS_DROP_ADD(GPU_TEX_MISSING, count / 3); return 0; }
        static const MgsGpuTev zeroTev{};
        const auto* block = tev ? tev : &zeroTev;
        const uint64_t tevBytes = (sizeof(*block) + 255u) & ~uint64_t(255u);
        /* Fase 27: a GPU-transform batch also carries its uniform block (header + matrix palette) between the
         * combiner block and the vertices; vOff is where the vertices start. */
        const bool xf = state.xf_gpu != 0;
        if (xf && !s_draw_xf) { MGS_DROP_ADD(GPU_EXCEPTION, count / 3); return 0; }
        const uint64_t xfBytes = xf ? ((kXfUboBytes + 255u) & ~uint64_t(255u)) : 0u;
        const uint64_t vOff = tevBytes + xfBytes;
        const uint64_t vbytes = uint64_t(count) * sizeof(MgsGpuVertex);
        // ONE allocation for both, so they are in the same ring segment.
        /* Fase 17/18: the ring, a buffer of its own (dbg_fresh_mem) or the
         * never-free pool (dbg_never_free, armed by the capture). */
        RefBuffer mem;
        uint64_t at = 0;
        int mem_kind = 0;
        uint8_t* cpu = data_alloc(vOff + vbytes, mem, at, &mem_kind);
        if (!cpu) { MGS_DROP_ADD(GPU_RING_ALLOC, count / 3); return 0; }
        std::memcpy(cpu, block, sizeof(*block));
        if (xf)   /* only the slots in use: the shader never reads past them */
            std::memcpy(cpu + tevBytes, s_draw_xf, size_t(64u + uint64_t(s_draw_xf_used) * 48u));
        std::memcpy(cpu + vOff, vertices, size_t(vbytes));
        data_publish(mem, at, vOff + vbytes);
        /* Fase 22: config/vtx_audit (replay mode) - the record of an audited batch: CRC as published, the draw. */
        VaRec* va_rec = (rp_idx >= 0 && s_va.on)
            ? va_batch_published(rp_idx, vertices, count, mem, cpu + vOff, at + vOff, vbytes, mem_kind,
                                 (pipe->almacenamiento & 2u) != 0)
            : nullptr;
        s_dl_draw_kind = mem_kind;
        if (s_dl_xfb_left > 0) {   /* Fase 17: hashes of the bytes exactly as handed to the GPU */
            uint32_t hu = 2166136261u, hv = 2166136261u;
            for (size_t k = 0; k < sizeof(*block); ++k) hu = (hu ^ cpu[k]) * 16777619u;
            const uint8_t* vb = cpu + vOff;   /* Fase 27: after the xf block when there is one */
            for (uint64_t k = 0; k < vbytes; ++k) hv = (hv ^ vb[k]) * 16777619u;
            s_dl_draw_u = hu; s_dl_draw_v = hv;
            /* Fase 18: the pool's offset counts across its blocks. */
            s_dl_draw_at = mem_kind == 0 ? at
                         : mem_kind == 2 ? (uint64_t(s_nf.chunks.size()) - 1) * kNfChunk + at : UINT64_MAX;
        }

        Dibujo draw{};
        draw.pipeline = pipe;
        draw.cantidad = count;
        /* Fase 20: what this pipeline reads its vertices from. */
        if (pipe->ranurasVertice & 1u)
            draw.vertices.push_back(EnlaceBuffer{mem, 0, at + vOff, uint32_t(vbytes)});
        else
            draw.almacenamiento.push_back(EnlaceBuffer{mem, 0, at + vOff, uint32_t(vbytes)});
        /* Fase 27: the matrix palette for the GPU-transform vertex shader (the full declared block is bound; only
         * the slots in use were written, and only those are indexed). */
        if (xf) draw.uniformes.push_back(EnlaceBuffer{mem, kXfUboBinding, at + tevBytes, uint32_t(kXfUboBytes)});
        /* Fase 22: a pipeline built with the debug vertex shader stores into storage buffer 1 on every draw: the
         * batch's own capture region when it is audited, else the 256-byte region with a count of 0. */
        if ((pipe->almacenamiento & 2u) && s_va_cap) draw.almacenamiento.push_back(va_binding(va_rec));
        if (s_va.on && (pipe->ranurasVertice & 1u)) {   /* Fase 22b: a run that mixes debug and plain pipelines shows */
            if (pipe->almacenamiento & 2u) { ++s_va.now.draws_debug; ++s_va.total.draws_debug; }
            else { ++s_va.now.draws_plain; ++s_va.total.draws_plain; }
        }
        draw.uniformes.push_back(EnlaceBuffer{mem, 3, at, uint32_t(sizeof(*block))});
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i)
            draw.texturas[i] = Muestreo{textures[i], samplers[i]};
        rp_batch_draw(rp_idx, draw);   /* Fase 21: counter reports, config/replay_stats only */

        /* Into the open pass when the last thing recorded is a pass on the
         * EFB; a fresh one otherwise (an upload or a copy came between). */
        Paso* open = s_pending.operaciones.empty() ? nullptr
                   : std::get_if<Paso>(&s_pending.operaciones.back());
        /* Fase 14: `sc`, the clamped box, was computed at the top (Fase 18). */
        const bool full = sc[0] == 0 && sc[1] == 0 && sc[2] == int(s_w) && sc[3] == int(s_h);
        if (!full) ++s_sc_cut_batches;
        if (open && open->colores.size() == 1 && open->colores[0] == s_colour &&
            open->profundidad == s_depth) {
            if (open != s_sc_pass || std::memcmp(s_sc_val, sc, sizeof sc) != 0) {
                if (sc[2] > sc[0] && sc[3] > sc[1]) {
                    open->comandos.emplace_back(Scissor{sc[0], sc[1], sc[2] - sc[0], sc[3] - sc[1]});
                    ++s_sc_commands;
                }
                s_sc_pass = open; std::memcpy(s_sc_val, sc, sizeof sc);
            }
            open->comandos.emplace_back(std::move(draw));
        } else {
            Paso pass{};
            pass.comandos.reserve(kSubmitEvery / 2);   /* FASE 207: ~1 KB each, no 1-2-4-8-16 regrowth */
            pass.colores.push_back(s_colour);
            pass.profundidad = s_depth;
            if (!full && sc[2] > sc[0] && sc[3] > sc[1]) {
                pass.comandos.emplace_back(Scissor{sc[0], sc[1], sc[2] - sc[0], sc[3] - sc[1]});
                ++s_sc_commands;
            }
            pass.comandos.emplace_back(std::move(draw));
            s_pending.operaciones.emplace_back(std::move(pass));
            s_sc_pass = std::get_if<Paso>(&s_pending.operaciones.back());
            std::memcpy(s_sc_val, sc, sizeof sc);
            ++s_passes;
        }
        ++s_frames;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] draw/pipeline: %s\n", e.what());
        MGS_DROP_ADD(GPU_EXCEPTION, count / 3);
        return 0;
    }
}

}  // namespace (Fase 122)
extern "C" { uint64_t mgs_mtx_ns[3]; }   /* Fase 122: gpuv_mtx_entry compare / copy / publish, ns ([xfg] line) */
namespace {
/* Fase 30g-1/30g-2: the version of (img, gen). s_lock held. May flush the open batch (segment change). A new generation
 * whose content equals the last version published reuses it (dedup): no entry, no copy. */
uint32_t gpuv_mtx_entry(const uint32_t* img, unsigned words, uint32_t gen)
{
    if (s_mtx_have && gen == s_mtx_gen) return s_mtx_cur;
    /* Fase 121: compared with the current entry itself (same bytes as the old s_xf_last copy, one 3 KiB copy less per version) */
    const uint64_t tc0 = now_ns();   /* Fase 122: [xfg] cmp / cpy / pub */
    if (s_mtx_have && words == s_xf_last_words &&
        std::memcmp(s_mtx_cpu + uint64_t(s_mtx_cur) * kMtxEntryBytes, img, size_t(words) * 4u) == 0) {
        s_mtx_gen = gen; ++s_gv.dedup;
        mgs_mtx_ns[0] += now_ns() - tc0;
        return s_mtx_cur;
    }
    mgs_mtx_ns[0] += now_ns() - tc0;
    if (s_mtx_off == kMtxSegEntries) {
        ++s_gv.seg_adv;
        if (s_gv_open) ++s_gv.fl_mtx;
        mgs_gpu_batch_flush();
        execute_pending();
        s_mtx_seq[s_mtx_seg] = envio_token();   /* FASE 197 (was envio_now: drained the async worker) */
        s_mtx_seg = (s_mtx_seg + 1) % kMtxSegs;
        s_mtx_off = 0;
        MGS_STEP("gpu gpuv_mtx_entry: esperarEnvio (waits for the GPU)");
        const uint64_t t0 = now_ns();
        envio_wait_token(s_mtx_seq[s_mtx_seg]);
        s_gv.mtx_wait_ns += now_ns() - t0;
    }
    const unsigned e = s_mtx_seg * kMtxSegEntries + s_mtx_off++;
    const uint64_t tc1 = now_ns();
    std::memcpy(s_mtx_cpu + uint64_t(e) * kMtxEntryBytes, img, size_t(words) * 4u);
    const uint64_t tc2 = now_ns();
    data_publish(s_mtx, uint64_t(e) * kMtxEntryBytes, uint64_t(words) * 4u);
    mgs_mtx_ns[1] += tc2 - tc1; mgs_mtx_ns[2] += now_ns() - tc2;
    s_xf_last_words = words;
    s_mtx_cur = e; s_mtx_gen = gen; s_mtx_have = true;
    ++s_gv.versions; s_gv.xf_bytes += uint64_t(words) * 4u;
    return e;
}

/* Fase 48: the arrays of the batch being recorded are read by the GPU from guest RAM. The guest wrote them through the CPU
 * cache: write the lines back (dc cvac, the lines stay valid) for the union of the ranges, adjacent / overlapping / within one
 * cache line merged. Counted in the "[gpuv] 5s raw" line (zc ranges, flushKiB). s_lock held. */
/* Fase 95: the union of every RAW batch's guest ranges since the last submit. The GPU reads them only after
 * execute_pending hands the packet over, so one clean of the union there is as good as one per batch (fase94: the
 * per-batch cleans moved ~145 MB/s through dc cvac in the heaviest scenes, the same ranges over and over). s_lock held. */
std::vector<std::pair<uint64_t, uint64_t>> s_zc_def;
void zc_flush_deferred()
{
    if (s_zc_def.empty() || !s_zc_base) { s_zc_def.clear(); return; }
    PartT _pt(2);
    auto& v = s_zc_def;
    std::sort(v.begin(), v.end());
    uint64_t lo = v[0].first, hi = v[0].second, n = 0, bytes = 0;
    auto emit = [&]() {
        hi = std::min(hi, s_zc_len);
        if (hi > lo) { armDCacheClean(const_cast<uint8_t*>(s_zc_base) + lo, size_t(hi - lo)); ++n; bytes += hi - lo; }
    };
    for (size_t i = 1; i < v.size(); ++i) {
        if (v[i].first <= hi + 63u) hi = std::max(hi, v[i].second);
        else { emit(); lo = v[i].first; hi = v[i].second; }
    }
    emit();
    v.clear();
    s_gr.zc_ranges += n; s_gr.zc_bytes += bytes;
}
void zc_clean_ranges()
{
    PartT _pt(2);
    auto& v = s_zc_rng;
    if (s_f49.zc_merge) {   /* Fase 49 A3: the intervals still being grown join the list; sort only when it is not sorted */
        for (auto& c : s_zc_cur) if (c.on) { v.emplace_back(c.lo, c.hi); c.on = false; }
        s_f49c.zc_out += v.size();
        if (v.empty() || !s_zc_base) return;
        if (!std::is_sorted(v.begin(), v.end())) {
            if (v.size() <= 32u) {
                for (size_t i = 1; i < v.size(); ++i) {   /* insertion sort: same order as std::sort on pairs */
                    const auto key = v[i]; size_t j = i;
                    while (j > 0 && key < v[j - 1]) { v[j] = v[j - 1]; --j; }
                    v[j] = key;
                }
            } else std::sort(v.begin(), v.end());
        }
    } else {
        if (v.empty() || !s_zc_base) return;
        s_f49c.zc_out += v.size();
        std::sort(v.begin(), v.end());
    }
    uint64_t lo = v[0].first, hi = v[0].second, n = 0, bytes = 0;
    auto emit = [&]() {
        hi = std::min(hi, s_zc_len);
        if (hi > lo && s_f49.zc_defer) { s_zc_def.emplace_back(lo, hi); return; }   /* Fase 95: cleaned in zc_flush_deferred */
        if (hi > lo) { armDCacheClean(const_cast<uint8_t*>(s_zc_base) + lo, size_t(hi - lo)); ++n; bytes += hi - lo; }
    };
    for (size_t i = 1; i < v.size(); ++i) {
        if (v[i].first <= hi + 63u) hi = std::max(hi, v[i].second);
        else { emit(); lo = v[i].first; hi = v[i].second; }
    }
    emit();
    s_gr.zc_ranges += n; s_gr.zc_bytes += bytes;
}

/* Fase 30g-1: draw_keyed for the open gpuv batch (compact vertices + uint16 indices, header in uniform block 4,
 * matrix versions in storage buffer 2). No replay/vtx_audit/holes hooks: the path is not enabled with those on.
 * s_lock held. */
int draw_gpuv()
{
    const unsigned ntri = s_gv_nidx / 3;
    if (!s_context || !s_mtx || !s_gv_nidx || !s_gv_nvtx) { MGS_DROP_ADD(GPU_NO_CONTEXT, ntri); return 0; }
    const RefTextura* textures = s_batch_tex.data();
    const RefSampler* samplers = s_batch_smp.data();
    const MgsGpuTev* tev = s_batch_tev_has ? &s_batch_tev : nullptr;
    /* Fase 16 debug switches (config/dbg_*), applied to every draw. */
    MgsGpuState state = s_batch_state;
    MgsGpuTev tev_dbg;
    {
        const DbgSwitches& D = dbg();
        if (D.no_depth) { state.depth_test = 0; state.depth_write = 0; }
        if (D.no_blend) state.blend_enable = 0;
        if (D.no_alpha_test && tev && tev->atest2[1] != 0) {
            tev_dbg = *tev; tev_dbg.atest2[1] = 0; tev = &tev_dbg;
        }
    }
    int sc[4] = {0, 0, int(s_w), int(s_h)};
    if (s_draw_sc) {
        sc[0] = std::max(0, std::min(s_draw_sc[0], int(s_w)));
        sc[1] = std::max(0, std::min(s_draw_sc[1], int(s_h)));
        sc[2] = std::max(sc[0], std::min(s_draw_sc[2], int(s_w)));
        sc[3] = std::max(sc[1], std::min(s_draw_sc[3], int(s_h)));
    }
    s_dl_draw_empty = !(sc[2] > sc[0] && sc[3] > sc[1]);
    if (s_dl_draw_empty) {
        ++s_sc_empty_batches;
        if (dbg().fix_empty_scissor) {
            ++s_sc_empty_skipped;
            s_dl_draw_kind = 3; s_dl_draw_u = s_dl_draw_v = 0;
            return 1;   /* handled: nothing of it is inside the target */
        }
    }
    try {
        uint64_t f101t = f123_ns();   /* Fase 101 */
        RefPipeline pipe;
        if (s_spec_on && tev && mgs_ab_phase != 2) pipe = spec_pipeline_for(state, *tev);
        if (pipe) { ++s_spec_draws; }
        else { pipe = pipeline_for(state); ++s_uber_draws; }
        if (!pipe) { MGS_DROP_ADD(GPU_NO_PIPELINE, ntri); return 0; }
        f101_add(5, f101t);
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i)
            if (!textures[i] || !samplers[i]) { MGS_DROP_ADD(GPU_TEX_MISSING, ntri); return 0; }
        static const MgsGpuTev zeroTev{};
        const auto* block = tev ? tev : &zeroTev;
        const uint64_t tevBytes = (sizeof(*block) + 255u) & ~uint64_t(255u);
        /* ONE allocation: combiner block | header (256-aligned uniform) | vertices (256-aligned) | indices. */
        const uint64_t hOff = tevBytes, vOff = tevBytes + 256u;
        const uint64_t vbytes = s_gv_vbytes, iOff = vOff + ((vbytes + 255u) & ~uint64_t(255u));
        const uint64_t ibytes = uint64_t(s_gv_nidx) * 2u;
        /* Fase 30g-3: RAW batch = + stream bytes (V), array windows (A) and primitive records (R), 256-aligned */
        const bool rawb = s_batch_state.gpuv == MGS_GPUV_RAW;
        const uint64_t a256 = 255u;
        const uint64_t rvOff = (iOff + ibytes + a256) & ~a256, rvBytes = uint64_t(s_gr_vbytes) + 16u;
        const uint64_t raOff = (rvOff + rvBytes + a256) & ~a256, raBytes = uint64_t(s_gr_abytes) + 16u;
        const uint64_t rrOff = (raOff + raBytes + a256) & ~a256, rrBytes = uint64_t(std::max(1u, s_gr_nrec)) * GPUV_RAW_REC_WORDS * 4u;
        const uint64_t total = rawb ? rrOff + rrBytes : iOff + ibytes;
        RefBuffer mem;
        uint64_t at = 0;
        int mem_kind = 0;
        uint8_t* cpu = data_alloc(total, mem, at, &mem_kind);
        if (!cpu) { MGS_DROP_ADD(GPU_RING_ALLOC, ntri); return 0; }
        std::memcpy(cpu, block, sizeof(*block));
        std::memcpy(cpu + hOff, s_gv_hdr, 80);   /* Fase 30g-2: + the output map (uvec4 at 64) */
        std::memcpy(cpu + vOff, s_gv_vtx.data(), size_t(vbytes));
        std::memcpy(cpu + iOff, s_gv_idx.data(), size_t(ibytes));
        if (rawb) {
            std::memcpy(cpu + rvOff, s_gr_vtx.data(), s_gr_vbytes); std::memset(cpu + rvOff + s_gr_vbytes, 0, 16);
            if (!s_zc_base) { std::memcpy(cpu + raOff, s_gr_arr.data(), s_gr_abytes); std::memset(cpu + raOff + s_gr_abytes, 0, 16); }
            else zc_clean_ranges();   /* Fase 48: the guest arrays themselves are read by the GPU */
            std::memcpy(cpu + rrOff, s_gr_rec.data(), size_t(s_gr_nrec) * GPUV_RAW_REC_WORDS * 4u);
            s_gr.upload += total - (iOff + ibytes); ++s_gr.batches;
        }
        data_publish(mem, at, total);
        f101_add(6, f101t);
        s_gv.vtx_bytes += vbytes; s_gv.idx_bytes += ibytes;
        s_dl_draw_kind = mem_kind;
        if (s_dl_xfb_left > 0) {   /* the drawlist's at= field, as draw_keyed */
            s_dl_draw_u = s_dl_draw_v = 0;
            s_dl_draw_at = mem_kind == 0 ? at
                         : mem_kind == 2 ? (uint64_t(s_nf.chunks.size()) - 1) * kNfChunk + at : UINT64_MAX;
        }

        /* Into the open pass when the last thing recorded is a pass on the
         * EFB; a fresh one otherwise (an upload or a copy came between).
         * Fase 124: the Dibujo (~1.1 KB, ~20 shared_ptr) is built IN PLACE in the
         * pass's command list: it was value-initialised on the stack, filled,
         * moved into the variant and the moved-from copy destroyed, per batch
         * (part 7 "cmd" ~3.6 us / batch in fase123). config/no_draw_inplace = old. */
        static int s_f124_inplace = -1;
        if (s_f124_inplace < 0) {
            s_f124_inplace = !f49_off("MGS_NO_DRAW_INPLACE", "sdmc:/switch/MGSTTS/config/no_draw_inplace");
            std::fprintf(stderr, "[fase124] draw built in place: %s\n", s_f124_inplace ? "ON" : "off");
        }
        Paso* open = s_pending.operaciones.empty() ? nullptr
                   : std::get_if<Paso>(&s_pending.operaciones.back());
        const bool full = sc[0] == 0 && sc[1] == 0 && sc[2] == int(s_w) && sc[3] == int(s_h);
        if (!full) ++s_sc_cut_batches;
        if (!(open && open->colores.size() == 1 && open->colores[0] == s_colour &&
              open->profundidad == s_depth)) {
            Paso pass{};
            pass.comandos.reserve(kSubmitEvery / 2);   /* FASE 207: ~1 KB each, no 1-2-4-8-16 regrowth */
            pass.colores.push_back(s_colour);
            pass.profundidad = s_depth;
            s_pending.operaciones.emplace_back(std::move(pass));
            open = std::get_if<Paso>(&s_pending.operaciones.back());
            ++s_passes;
            if (!full && sc[2] > sc[0] && sc[3] > sc[1]) {
                open->comandos.emplace_back(Scissor{sc[0], sc[1], sc[2] - sc[0], sc[3] - sc[1]});
                ++s_sc_commands;
            }
            s_sc_pass = open; std::memcpy(s_sc_val, sc, sizeof sc);
        } else if (open != s_sc_pass || std::memcmp(s_sc_val, sc, sizeof sc) != 0) {
            if (sc[2] > sc[0] && sc[3] > sc[1]) {
                open->comandos.emplace_back(Scissor{sc[0], sc[1], sc[2] - sc[0], sc[3] - sc[1]});
                ++s_sc_commands;
            }
            s_sc_pass = open; std::memcpy(s_sc_val, sc, sizeof sc);
        }
        auto fill_draw = [&](Dibujo& draw) {
            draw.pipeline = pipe;
            draw.cantidad = s_gv_nidx;
            draw.indices = mem;
            draw.offsetIndices = uint32_t(at + iOff);
            draw.baseVertice = 0;
            draw.vertices.push_back(EnlaceBuffer{mem, 0, at + vOff, uint32_t(vbytes)});
            draw.uniformes.push_back(EnlaceBuffer{mem, kXfUboBinding, at + hOff, 80u});   /* the non-LIT shader reads 64 */
            draw.uniformes.push_back(EnlaceBuffer{mem, 3, at, uint32_t(sizeof(*block))});
            draw.almacenamiento.push_back(EnlaceBuffer{s_mtx, kGpuvMtxBinding, 0, uint32_t(kMtxBytes)});
            if (rawb) {   /* Fase 30g-3 */
                draw.almacenamiento.push_back(EnlaceBuffer{mem, kGpuvRawVtxBinding, at + rvOff, uint32_t(rvBytes)});
                if (s_zc_base) draw.almacenamiento.push_back(EnlaceBuffer{s_zc_buf, kGpuvRawArrBinding, 0, uint32_t(s_zc_len)});   /* Fase 48 */
                else draw.almacenamiento.push_back(EnlaceBuffer{mem, kGpuvRawArrBinding, at + raOff, uint32_t(raBytes)});
                draw.almacenamiento.push_back(EnlaceBuffer{mem, kGpuvRawRecBinding, at + rrOff, uint32_t(rrBytes)});
            }
            for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i)
                draw.texturas[i] = Muestreo{textures[i], samplers[i]};
        };
        if (s_f124_inplace) {
            fill_draw(std::get<Dibujo>(open->comandos.emplace_back(std::in_place_type<Dibujo>)));
        } else {
            Dibujo draw{};
            fill_draw(draw);
            open->comandos.emplace_back(std::move(draw));
        }
        f101_add(7, f101t);
        ++s_frames;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] draw/pipeline: %s\n", e.what());
        MGS_DROP_ADD(GPU_EXCEPTION, ntri);
        return 0;
    }
}

void readback(uint32_t* argb, unsigned rx, unsigned ry,
              unsigned width, unsigned height, unsigned stride)
{
    s_pending.operaciones.emplace_back(Lectura{s_colour, rx, ry, width, height,
        [=](std::span<const uint8_t> rgba) {
            if (rgba.size() < size_t(width) * height * 4) return;
            for (unsigned y = 0; y < height; ++y) {
                uint32_t* out = argb + size_t(ry + y) * stride + rx;
                const uint8_t* in = rgba.data() + size_t(y) * width * 4;
                for (unsigned x = 0; x < width; ++x)
                    out[x] = uint32_t(in[x * 4 + 3]) << 24 |
                        uint32_t(in[x * 4 + 0]) << 16 |
                        uint32_t(in[x * 4 + 1]) << 8 | in[x * 4 + 2];
            }
        }, FormatoLectura::Lineal});
    const uint64_t start = now_ns();
    ejecutar_sync(s_pending);
    s_ns_fence += now_ns() - start; ++s_n_fence;
    s_pending = Paquete{};
    s_sc_pass = nullptr;   /* Fase 14 */
    ++s_readbacks;
    s_bytes += uint64_t(width) * height * 4;
}

/* ==== Fase 20: the [holes] detector =========================================
 * The game draws three 64x64 sphere maps a frame into EFB x=512..575 and
 * copies each to a texture. One of them (dest 0x81785C00 in the scenes
 * tested) is drawn by a 2048-triangle mesh whose combiner outputs constant
 * black with blending off, on top of a quad of the clear colour: every pixel
 * of that copy that is not black is a triangle of the mesh that was not
 * drawn. The capture dumps showed 9 such pixels (persistent descriptor
 * table) or 147 (a table per draw) in EVERY capture, in runs of ten
 * triangles - one vertex-shader warp.
 *
 * Here: the batch flushed right before an EFB copy is remembered when it is
 * such a batch (one combiner stage, colour a=b=c=d=ZERO with no bias, no
 * alpha test, blending off, colour written, depth test off or ALWAYS, at
 * least 256 triangles) and its scissor is exactly the copy's source box.
 * Once a second the copy just recorded is read back (a 64x64 readback, one
 * wait for the GPU) and its non-black pixels are counted. [holes] 5s prints
 * min/max/last; 0 is what a correct renderer gives. It only runs with the
 * file config/holes (opt-in). s_lock held everywhere. */
struct HolesState {
    bool cand = false;               // the last flushed batch qualifies
    int cand_sc[4] = {0, 0, 0, 0};
    unsigned cand_tris = 0;
    bool announced = false;
    uint64_t last_read_ns = 0, last_log_ns = 0;
    uint32_t dest = 0; unsigned w = 0, h = 0;
    uint64_t seen = 0;               // qualifying copies (all of them, sampled or not)
    uint64_t n5 = 0; unsigned min5 = 0, max5 = 0, last = 0;       // this 5 s interval
    uint64_t total = 0, total_bad = 0; unsigned max_all = 0;       // since start
    uint64_t failures = 0;
};
HolesState s_holes;
/* What mgs_gpu_holes_stats hands the capture writer (the watchdog thread, which must never wait for s_lock). */
std::atomic<uint64_t> s_holes_pub_total{0}, s_holes_pub_bad{0};
std::atomic<uint32_t> s_holes_pub_last{0}, s_holes_pub_max{0}, s_holes_pub_dest{0};

/* The batch about to be flushed (s_batch_* still describe it). */
bool holes_black_batch()
{
    if (!s_batch_tev_has || s_batch.size() < 3u * 256u) return false;
    const MgsGpuTev& T = s_batch_tev;
    const MgsGpuState& st = s_batch_state;
    if (T.ctl[0] != 1) return false;                              // one combiner stage
    if ((T.env[0][0] & 0x3FFFFu) != 0x0FFFFu) return false;       // a=b=c=d=ZERO, bias 0: colour 0
    if (T.atest2[1] != 0) return false;                           // alpha test could discard
    if (st.blend_enable || !st.colour_write) return false;
    if (st.depth_test && st.depth_func != 7) return false;        // 7 = ALWAYS
    /* Fase 21: fog is applied after the combiner, so with fog on the batch only stays constant black when the fog
     * colour is black too. Without this test a fogged scene read "4096 non-black pixels" (every pixel fog-tinted). */
    if (T.fog[0] != 0 && (T.fogc[0] | T.fogc[1] | T.fogc[2]) != 0) return false;
    return true;
}

void holes_after_copy(const RefTextura& tex, unsigned x, unsigned y, unsigned w, unsigned h,
                      unsigned fmt, int half, uint32_t dest)
{
    HolesState& H = s_holes;
    const bool cand = H.cand;
    H.cand = false;
    const bool track = s_rp_track.load(std::memory_order_relaxed);   /* Fase 21 */
    if (!cand || !tex || (dbg().no_holes && !track)) return;
    if ((fmt & MGS_GPU_COPY_DEPTH) || half || (fmt & 0xFu) != 6u) return;   // an RGBA8 colour copy, full size
    if (int(x) != H.cand_sc[0] || int(y) != H.cand_sc[1] ||
        int(x + w) != H.cand_sc[2] || int(y + h) != H.cand_sc[3]) return;
    const unsigned tw = tex->descripcion.width, th = tex->descripcion.height;
    if (tw != w || th != h || !tw || !th || tw > 256u || th > 256u) return;
    if (track) {   /* Fase 21: the replayer reads it at the end of the frame, not here */
        unsigned k = 0;
        while (k < s_rp_black_n && s_rp_black[k].dest != dest) ++k;
        if (k < s_rp_black.size()) {
            s_rp_black[k] = RpBlack{dest, tex, tw, th};
            if (k == s_rp_black_n) ++s_rp_black_n;
        }
        if (dbg().no_holes) return;
    }
    ++H.seen;
    if (!H.announced) {
        H.announced = true;
        std::fprintf(stderr, "[holes] detector: the EFB copy to 0x%08X (%ux%u from %u,%u) is drawn by a %u-triangle batch "
                     "whose combiner outputs constant black; it is read back once a second and its non-black pixels are "
                     "counted (triangles that were not drawn; 0 expected). config/holes turns this on\n",
                     unsigned(dest), tw, th, x, y, H.cand_tris);
    }
    const uint64_t t = now_ns();
    if (H.last_read_ns && t - H.last_read_ns < 1000000000ull) return;
    H.last_read_ns = t;
    try {
        execute_pending();   // the copy pass (and the batch before it) first
        auto result = std::make_shared<std::pair<unsigned, bool>>(0u, false);
        Paquete pk;
        pk.operaciones.emplace_back(Lectura{tex, 0, 0, tw, th,
            [result, tw, th](std::span<const uint8_t> rgba) {
                if (rgba.size() < size_t(tw) * th * 4) return;
                unsigned n = 0;
                for (size_t k = 0; k < size_t(tw) * th; ++k)
                    if (rgba[k * 4 + 0] | rgba[k * 4 + 1] | rgba[k * 4 + 2]) ++n;
                result->first = n; result->second = true;
            }, FormatoLectura::Lineal});
        ejecutar_sync(pk);
        if (!result->second) { ++H.failures; return; }
        const unsigned n = result->first;
        if (!H.n5) { H.min5 = H.max5 = n; }
        else { H.min5 = std::min(H.min5, n); H.max5 = std::max(H.max5, n); }
        ++H.n5; H.last = n;
        ++H.total; if (n) ++H.total_bad;
        H.max_all = std::max(H.max_all, n);
        H.dest = dest; H.w = tw; H.h = th;
        s_holes_pub_total.store(H.total, std::memory_order_relaxed);
        s_holes_pub_bad.store(H.total_bad, std::memory_order_relaxed);
        s_holes_pub_last.store(n, std::memory_order_relaxed);
        s_holes_pub_max.store(H.max_all, std::memory_order_relaxed);
        s_holes_pub_dest.store(dest, std::memory_order_relaxed);
    } catch (const std::exception& e) {
        if (!H.failures++) std::fprintf(stderr, "[holes] readback failed: %s\n", e.what());
    }
}

void holes_tick()
{
    HolesState& H = s_holes;
    const uint64_t t = now_ns();
    if (t - H.last_log_ns < 5000000000ull) return;
    H.last_log_ns = t;
    uint64_t e[3] = {};
    lmnx::gfx::estadoFase20(e);
    if (dbg().stats)   /* Fase 21: only with config/dbg_stats */
    std::fprintf(stderr, "[fase20] 5s draws with vertex buffers=%llu, with vertex pulling=%llu, primitive barriers=%llu "
                 "(all totals); vertex input now: %s\n", (unsigned long long)e[1], (unsigned long long)e[2],
                 (unsigned long long)e[0], s_vtx_attribs.load() ? "attributes" : "pulling");
    if (!H.n5) return;
    std::fprintf(stderr, "[holes] 5s samples=%llu non-black pixels min=%u max=%u last=%u of %u (copy to 0x%08X %ux%u; 0 "
                 "expected) | since start: samples=%llu with holes=%llu max=%u | black copies seen=%llu readback "
                 "failures=%llu\n", (unsigned long long)H.n5, H.min5, H.max5, H.last, H.w * H.h, unsigned(H.dest), H.w, H.h,
                 (unsigned long long)H.total, (unsigned long long)H.total_bad, H.max_all,
                 (unsigned long long)H.seen, (unsigned long long)H.failures);
    H.n5 = 0;
}

bool create_targets(unsigned width, unsigned height)
{
    s_w = width; s_h = height;
    s_colour = s_context->crearTextura(RenderTextureDesc::ColorTarget(
        width, height, RenderFormat::R8G8B8A8_UNORM));
    s_depth = s_context->crearTextura(RenderTextureDesc::DepthTarget(
        width, height, RenderFormat::D32_FLOAT));
    RenderSamplerDesc d{};
    d.minFilter = d.magFilter = RenderFilter::NEAREST;
    d.mipmapMode = RenderMipmapMode::NEAREST;
    d.addressU = d.addressV = d.addressW = RenderTextureAddressMode::WRAP;
    d.maxAnisotropy = 1;
    s_default_sampler = s_context->crearSampler(d);
    d.addressU = d.addressV = d.addressW = RenderTextureAddressMode::CLAMP;
    s_point_clamp = s_context->crearSampler(d);
    s_batch.reserve(kBatchMax);
    return s_colour && s_depth && s_default_sampler && s_point_clamp && ring_create();
}

/* Fase 31c: build every shader state recorded by earlier sessions BEFORE the guest starts (the ritmo prewarm, extended), so
 * the game only compiles what it has never needed. Default on; config/no_shader_prewarm turns it off (keys are still
 * recorded). s_lock is held (init_device). Never aborts the boot; 30 s limit, checked before every pipeline.
 * Order: EFB copies (kind 2) -> pipeline_for of every distinct MgsGpuState (kind 1, and the states of kind 0; xf/gpuv states
 * only when their config is on) -> specialised TEV pipelines (kind 0) in batches of 16, queued with priority. Only the first
 * kSpecSlots specs are placed in s_spec; the rest just warm the DKSH cache. A compile that fails is dropped from the keys
 * (and from the file at the next compaction). The compiles done here are not counted as blocked waits (s_blk_on). */
void prewarm_pipelines()
{
    try { keys_load(); }
    catch (...) {   /* e.g. bad_alloc: no prewarm and no recording this session */
        s_keys_loaded = false;
        std::fprintf(stderr, "[prewarm] could not load the key list (prewarm and key recording off)\n");
        return;
    }
    if (file_exists("sdmc:/switch/MGSTTS/config/no_shader_prewarm")) {
        std::fprintf(stderr, "[prewarm] off (config/no_shader_prewarm present); %zu keys known, new ones are still recorded\n",
                     s_keys.size());
        s_keys_ready_ns = now_ns();
        return;
    }
    s_blk_on.store(false);
    const uint64_t t0 = now_ns();
    auto over = [&]() { return now_ns() - t0 > 30000000000ull; };
    auto& stt = GetDeko3DStats();
    const uint64_t hits0 = s_dksh_hits.load(), comp0 = stt.shaderCompiles.load();
    unsigned n_copy = 0, n_pipe = 0, n_spec = 0, n_failed = 0, n_skipped = 0;
    std::unordered_set<uint64_t> failed_ids;
    try {
        const char* xe = std::getenv("MGS_XF_GPU");
        const bool xf_on = (xe && *xe && *xe != '0') || file_exists("sdmc:/switch/MGSTTS/config/xf_gpu");
        /* Fase 30g-2: the gpuv path is the default (config/gpuv_off), the LIT states only with config/gpuv_light */
        /* Fase 37: for the three flags below "env var set = on", the same test as raster.c config_flag (the value is not read) */
        const char* ge = std::getenv("MGS_GPUV_OFF");
        const bool gpuv_on = !((ge != nullptr) || file_exists("sdmc:/switch/MGSTTS/config/gpuv_off"));
        /* Fase 36: the GPU lighting is the default; config/no_gpuv_light turns it off */
        const char* le = std::getenv("MGS_NO_GPUV_LIGHT");
        const bool light_on = gpuv_on && !((le != nullptr) || file_exists("sdmc:/switch/MGSTTS/config/no_gpuv_light"));
        /* Fase 30g-3b: the raw path is the default with the GPU lighting; config/no_gpuv_raw turns it off */
        const char* re = std::getenv("MGS_NO_GPUV_RAW");
        const bool raw_on = light_on && !((re != nullptr) || file_exists("sdmc:/switch/MGSTTS/config/no_gpuv_raw"));
        auto enabled = [&](const MgsGpuState& s) {
            if (s.gpuv == MGS_GPUV_RAW) return raw_on && (!s.xf_gpu || xf_on);
            if (s.gpuv && !gpuv_on) return false;
            if ((s.gpuv & MGS_GPUV_LIT) && !light_on) return false;
            if (s.gpuv && !(s.gpuv & MGS_GPUV_LIT) && light_on) return false;   /* only the rare CPU-lit fallback uses them */
            return !s.xf_gpu || xf_on;
        };
        const std::vector<KeyEntry> snap = s_keys;   /* pipeline_for below may append to s_keys */
        std::unordered_set<uint64_t> seen;

        /* 1. EFB copies, then the two base vertex variants */
        try { if (copy_pipeline(false)) ++n_copy; if (copy_pipeline(true)) ++n_copy; if (pal_pipeline()) ++n_copy; }
        catch (...) { std::fprintf(stderr, "[prewarm] EFB copy pipelines: error (ignored)\n"); }
        MgsGpuState base;
        std::memset(&base, 0, sizeof base);
        seen.insert(key_id(1, 0, base, 0));
        try { pipeline_for(base); ++n_pipe; }
        catch (const std::exception& e) { std::fprintf(stderr, "[prewarm] attribute pipeline: %s (ignored)\n", e.what()); }
        catch (...) { std::fprintf(stderr, "[prewarm] attribute pipeline: unknown error (ignored)\n"); }
        if (xf_on) {
            MgsGpuState sx = base;
            sx.xf_gpu = 1;
            seen.insert(key_id(1, 0, sx, 0));
            try { pipeline_for(sx); ++n_pipe; }
            catch (const std::exception& e) { std::fprintf(stderr, "[prewarm] xf pipeline: %s (ignored)\n", e.what()); }
            catch (...) { std::fprintf(stderr, "[prewarm] xf pipeline: unknown error (ignored)\n"); }
        }

        /* 2. every distinct recorded state */
        for (const KeyEntry& e : snap) {
            if (over()) break;
            if (e.kind == 2u || (e.kind == 0u && !s_spec_on)) continue;
            if (!enabled(e.st)) { ++n_skipped; continue; }
            if (!seen.insert(key_id(1, 0, e.st, 0)).second) continue;
            try { pipeline_for(e.st); ++n_pipe; }
            catch (...) { ++n_failed; if (e.kind == 1u) failed_ids.insert(key_id_of(e)); }
        }

        /* 3. specialised TEV pipelines, batches of 16 */
        if (s_spec_on) {
            const bool clip = mgs_raster_gpu_clip_mode() != 0;
            std::vector<const KeyEntry*> specs;
            for (const KeyEntry& e : snap) if (e.kind == 0u && enabled(e.st)) specs.push_back(&e);
            size_t i = 0;
            unsigned placed = 0;
            while (i < specs.size() && !over()) {
                const size_t end = std::min<size_t>(i + 16u, specs.size());
                std::vector<std::future<RefPipeline>> futs(end - i);
                std::vector<char> sub(end - i, 0);   /* 0 not submitted (over budget), 1 submitted, 2 submit failed */
                for (size_t j = i; j < end; ++j) {
                    if (over()) break;   /* no new submissions past the budget; the ones in flight are still collected */
                    try {
                        auto req = make_request(specs[j]->st, GenerateTevShader(specs[j]->key, clip));
                        req.prioridad = true;
                        futs[j - i] = s_context->compilar(std::move(req));
                        sub[j - i] = 1;
                    } catch (...) { sub[j - i] = 2; }
                }
                for (size_t j = i; j < end; ++j) {
                    RefPipeline p;
                    if (sub[j - i] == 0) continue;
                    try {
                        if (!futs[j - i].valid()) throw std::runtime_error("no future");
                        p = futs[j - i].get();
                    } catch (...) { ++n_failed; failed_ids.insert(key_id_of(*specs[j])); continue; }
                    ++n_spec;
                    if (placed >= kSpecSlots) continue;   /* only warms the DKSH cache */
                    SpecSlot& s = s_spec[placed++];
                    s = SpecSlot{};
                    s.in_use = true; s.state = specs[j]->st; s.key = specs[j]->key; s.hash = TevSpecHash(s.key);
                    s.used = ++s_spec_clock; s.gen = ++s_spec_gen; s.t_start = now_ns(); s.pipe = std::move(p);
                }
                i = end;
            }
        }
    } catch (...) {
        std::fprintf(stderr, "[prewarm] unexpected error (ignored)\n");
    }
    try {   /* failed entries leave the key list (their ids stay, so they are not re-recorded this session) */
        std::lock_guard<std::mutex> lk(s_keys_mu);
        const size_t before = s_keys.size();
        s_keys.erase(std::remove_if(s_keys.begin(), s_keys.end(),
                                    [&](const KeyEntry& e) { return failed_ids.count(key_id_of(e)) != 0; }), s_keys.end());
        s_keys_dropped_failed = before - s_keys.size();
    } catch (...) { std::fprintf(stderr, "[prewarm] key list update failed (ignored)\n"); }
    try {
        if (s_keys_need_compact || s_keys_dropped_failed || (s_keys_dropped_invalid + s_keys_dropped_failed) * 10u > s_keys_raw) keys_compact();
    } catch (...) { std::fprintf(stderr, "[prewarm] key file compaction failed (ignored)\n"); }
    s_keys_ready_ns = now_ns();
    s_keys_new_win.store(0);
    s_blk_on.store(true);
    std::fprintf(stderr, "[prewarm] kinds copy=%u pipe=%u spec=%u in %.1f ms (dksh hits %llu, compiles %llu, failed %u, "
                 "dropped-invalid %llu, skipped-by-config %u; %zu keys); config/no_shader_prewarm turns this off\n",
                 n_copy, n_pipe, n_spec, double(now_ns() - t0) / 1e6, (unsigned long long)(s_dksh_hits.load() - hits0),
                 (unsigned long long)(stt.shaderCompiles.load() - comp0), n_failed,
                 (unsigned long long)s_keys_dropped_invalid, n_skipped, s_keys.size());
}

int init_device(unsigned width, unsigned height, bool window)
{
    if (s_context) return 1;
    f49_cfg_read();   /* Fase 49 */
    if (!width || !height || width > 4096 || height > 4096 || std::getenv("MGS_NO_GPU")) return 0;
    /* Fase 6: specialised TEV shaders unless sdmc:/switch/MGSTTS/config/no_tev_spec
     * exists (read once). The DKSH cache (sdmc:/switch/MGSTTS/cache/tev) keeps the
     * compiled shaders across boots; config/no_tev_cache turns just that off. */
    s_spec_on = !file_exists("sdmc:/switch/MGSTTS/config/no_tev_spec");
    std::fprintf(stderr, "[tevgen] specialised TEV shaders: %s (%u slots, <=%u compiles in flight, async; "
                 "kill switch = config/no_tev_spec)\n", s_spec_on ? "on" : "off (no_tev_spec present)",
                 kSpecSlots, kSpecInflightMax);
    if (s_spec_on && !file_exists("sdmc:/switch/MGSTTS/config/no_tev_cache")) {
        try {
            /* Fase 20: another file with config/uam_flags0 (backend.cpp reads the switch and logs it). */
            dksh_cache_open(file_exists("sdmc:/switch/MGSTTS/config/uam_flags0") ? kDkshCacheFileFlags0 : kDkshCacheFile);
            std::fprintf(stderr, "[tevgen] DKSH cache: %s, %zu entries at open\n", s_dksh_cache_file,
                         s_dksh_cache.entradasIniciales());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[tevgen] DKSH cache not opened: %s\n", e.what());
        }
    }
    try {
        s_context = std::make_unique<Contexto>(window);
        s_window = window;
        s_driver = window ? "deko3d (swapchain)" : "deko3d (off-screen)";
        if (!create_targets(width, height)) {
            std::fprintf(stderr, "[gpu/deko3d] incomplete render target initialization\n");
            mgs_gpu_shutdown();
            return 0;
        }
        std::fprintf(stderr, "[gpu] %s, %ux%u color + depth, ring %ux%llu MiB\n", s_driver,
                     width, height, kRingSegs, (unsigned long long)(kRingSegBytes >> 20));
        {   /* Fase 17: DkInvalidateFlags Image|Shader|Descriptors|L2Cache = 0x17 */
            const DbgSwitches& D = dbg();
            lmnx::gfx::fijarInvalidacion(D.inval_submit ? 0x17u : D.wfi_submit ? 0x80000000u : 0u,   /* Fase 22e */
                                         D.inval_draw ? 0x17u : 0u);
            if (D.inval_submit || D.inval_draw || D.fresh_mem)
                std::fprintf(stderr, "[fase17] GPU cache invalidation: per submission %s, per draw %s; fresh memory per "
                             "batch %s\n", D.inval_submit ? "ON" : "off", D.inval_draw ? "ON" : "off",
                             D.fresh_mem ? "ON" : "off");
            /* Fase 18: bit 4 (never-free descriptor tables) goes on when the capture arms the pool. */
            s_f18_flags = (D.desc_barrier ? 1u : 0u) | (D.no_desc_persist ? 0u : 2u) | (D.fix_desc_l2 ? 8u : 0u);   /* Fase 19 */
            lmnx::gfx::fijarFase18(s_f18_flags);
            /* Fase 20 */
            s_vtx_attribs = !D.vtx_pull;
            lmnx::gfx::fijarFase20(D.prim_barrier ? 1u : 0u);
        }
        if (window)
            std::fprintf(stderr, "[gpu] presenting through the deko3d swapchain %ux%u\n",
                         s_context->ancho(), s_context->alto());
        async_start();   /* Fase 49 B (nothing when config/no_async_submit) */
        prewarm_pipelines();   /* Ritmo: before the guest starts */
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] init: %s\n", e.what());
        mgs_gpu_shutdown();
        return 0;
    } catch (...) {
        std::fprintf(stderr, "[gpu/deko3d] init: unknown error\n");
        mgs_gpu_shutdown();
        return 0;
    }
}

/* Fase 120: OUTPUT RESOLUTION + UPSCALER (modelo-menu-port 6.1). The picture (EFB/XFB, 640x528 or less) is drawn into a
 * swapchain-sized target by a full-screen pass: 1 = CAS (sharpening on the bilinear resample), 2 = FSR1 EASU. Shaders taken
 * from the Budokai 3 port's deko output pass (rexglue-nx.patch, destinos.cpp), changed to read the sizes from the texture and
 * from constants baked per (mode, sharpness, output size) instead of its uniform block. 0 = LINEAR = the old blit. Live. */
std::atomic<int> s_up_mode{0}, s_up_sharp{50};
struct UpPipe { int mode, sharp; unsigned w, h; RefPipeline pipe; };
std::vector<UpPipe> s_up_pipes;
RefTextura s_up_target;
RefSampler s_up_linear;
bool s_up_failed = false;

std::string up_fragment(int mode, int sharp, unsigned W, unsigned H)
{
    std::string s = "#version 460\n#define UPSCALER " + std::to_string(mode) + "\n#define SHARP " +
                    std::to_string(double(sharp) / 100.0) + "\nconst vec2 kOut = vec2(" + std::to_string(W) + ".0, " +
                    std::to_string(H) + ".0);\n";
    s += R"GLSL(layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
#if UPSCALER == 1
vec3 Cas(vec2 uv) {
  vec2 paso = 1.0 / vec2(textureSize(s_src, 0));
  vec3 e = textureLod(s_src, uv, 0.0).rgb;
  vec3 b = textureLod(s_src, uv + vec2(0.0, -paso.y), 0.0).rgb;
  vec3 d = textureLod(s_src, uv + vec2(-paso.x, 0.0), 0.0).rgb;
  vec3 f = textureLod(s_src, uv + vec2(paso.x, 0.0), 0.0).rgb;
  vec3 h = textureLod(s_src, uv + vec2(0.0, paso.y), 0.0).rgb;
  vec3 mn = min(min(min(d, e), min(f, b)), h);
  vec3 mx = max(max(max(d, e), max(f, b)), h);
  vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1.0 / 1024.0)), 0.0, 1.0));
  vec3 w = amp * (-1.0 / mix(8.0, 5.0, clamp(SHARP, 0.0, 1.0)));
  return clamp((b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w), 0.0, 1.0);
}
#endif
#if UPSCALER == 2
vec3 EasuTexel(ivec2 p) { return texelFetch(s_src, clamp(p, ivec2(0), textureSize(s_src, 0) - ivec2(1)), 0).rgb; }
float EasuLuma(vec3 c) { return 0.5 * (c.b + c.r) + c.g; }
void EasuTap(inout vec3 acc_c, inout float acc_w, vec2 off, vec2 dir, vec2 len, float lob, float clp, vec3 c) {
  vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * (-dir.y) + off.y * dir.x) * len;
  float d2 = min(v.x * v.x + v.y * v.y, clp);
  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;
  wb *= wb; wa *= wa;
  wb = 25.0 / 16.0 * wb - (25.0 / 16.0 - 1.0);
  float w = wb * wa;
  acc_c += c * w; acc_w += w;
}
void EasuSet(inout vec2 dir, inout float len, float w, float la, float lb, float lc, float ld, float le) {
  float len_x = max(abs(ld - lc), abs(lc - lb)), dir_x = ld - lb;
  dir.x += dir_x * w;
  len_x = clamp(abs(dir_x) / max(len_x, 1.0 / 65536.0), 0.0, 1.0); len += len_x * len_x * w;
  float len_y = max(abs(le - lc), abs(lc - la)), dir_y = le - la;
  dir.y += dir_y * w;
  len_y = clamp(abs(dir_y) / max(len_y, 1.0 / 65536.0), 0.0, 1.0); len += len_y * len_y * w;
}
vec3 Easu(vec2 uv) {
  vec2 pp = uv * vec2(textureSize(s_src, 0)) - 0.5;
  vec2 fp = floor(pp); pp -= fp; ivec2 ip = ivec2(fp);
  vec3 b = EasuTexel(ip + ivec2(0, -1)), c = EasuTexel(ip + ivec2(1, -1));
  vec3 e = EasuTexel(ip + ivec2(-1, 0)), f = EasuTexel(ip), g = EasuTexel(ip + ivec2(1, 0)), h = EasuTexel(ip + ivec2(2, 0));
  vec3 i = EasuTexel(ip + ivec2(-1, 1)), j = EasuTexel(ip + ivec2(0, 1)), k = EasuTexel(ip + ivec2(1, 1)), l = EasuTexel(ip + ivec2(2, 1));
  vec3 n = EasuTexel(ip + ivec2(0, 2)), o = EasuTexel(ip + ivec2(1, 2));
  float lb = EasuLuma(b), lc = EasuLuma(c), le = EasuLuma(e), lf = EasuLuma(f), lg = EasuLuma(g), lh = EasuLuma(h);
  float li = EasuLuma(i), lj = EasuLuma(j), lk = EasuLuma(k), ll = EasuLuma(l), ln = EasuLuma(n), lo = EasuLuma(o);
  vec2 dir = vec2(0.0); float len = 0.0;
  EasuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), lb, le, lf, lg, lj);
  EasuSet(dir, len, pp.x * (1.0 - pp.y), lc, lf, lg, lh, lk);
  EasuSet(dir, len, (1.0 - pp.x) * pp.y, lf, li, lj, lk, ln);
  EasuSet(dir, len, pp.x * pp.y, lg, lj, lk, ll, lo);
  vec2 dir2 = dir * dir; float dir_r = dir2.x + dir2.y;
  bool cero = dir_r < (1.0 / 32768.0);
  dir_r = cero ? 1.0 : inversesqrt(max(dir_r, 1.0 / 32768.0));
  dir.x = cero ? 1.0 : dir.x;
  dir *= vec2(dir_r);
  len = len * 0.5; len *= len;
  float est = (dir.x * dir.x + dir.y * dir.y) / max(abs(dir.x), abs(dir.y));
  vec2 len2 = vec2(1.0 + (est - 1.0) * len, 1.0 - 0.5 * len);
  float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len, clp = 1.0 / lob;
  vec3 min4 = min(min(f, g), min(j, k)), max4 = max(max(f, g), max(j, k));
  vec3 acc_c = vec3(0.0); float acc_w = 0.0;
  EasuTap(acc_c, acc_w, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
  EasuTap(acc_c, acc_w, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
  EasuTap(acc_c, acc_w, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, i);
  EasuTap(acc_c, acc_w, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
  EasuTap(acc_c, acc_w, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);
  EasuTap(acc_c, acc_w, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
  EasuTap(acc_c, acc_w, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
  EasuTap(acc_c, acc_w, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
  EasuTap(acc_c, acc_w, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
  EasuTap(acc_c, acc_w, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
  EasuTap(acc_c, acc_w, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, o);
  EasuTap(acc_c, acc_w, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
  return clamp(min(max4, max(min4, acc_c / acc_w)), 0.0, 1.0);
}
#endif
#if UPSCALER == 3
/* Fase 122: BICUBIC, Catmull-Rom in five bilinear samples (Lost Planet 2 port, ui_upscale_bicubic_ps.hlsl). */
vec3 Bicubic(vec2 uv) {
  vec2 ts = vec2(textureSize(s_src, 0));
  vec2 sc = 1.0 / ts;
  vec2 sp = uv * ts;
  vec2 t1 = floor(sp - 0.5) + 0.5;
  vec2 f = sp - t1;
  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  vec2 w3 = f * f * (-0.5 + 0.5 * f);
  vec2 w12 = w1 + w2;
  vec2 t0 = (t1 - 1.0) * sc, t3 = (t1 + 2.0) * sc, t12 = (t1 + w2 / w12) * sc;
  vec3 r = textureLod(s_src, vec2(t12.x, t0.y), 0.0).rgb * (w12.x * w0.y);
  r += textureLod(s_src, vec2(t0.x, t12.y), 0.0).rgb * (w0.x * w12.y);
  r += textureLod(s_src, t12, 0.0).rgb * (w12.x * w12.y);
  r += textureLod(s_src, vec2(t3.x, t12.y), 0.0).rgb * (w3.x * w12.y);
  r += textureLod(s_src, vec2(t12.x, t3.y), 0.0).rgb * (w12.x * w3.y);
  float wt = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
  return clamp(r / wt, 0.0, 1.0);
}
#endif
void main() {
  /* v_uv: 0..1 over the viewport (the copy pass's triangle); the pixel centre of the output, mapped to the source. */
  vec2 uv = (floor(v_uv * kOut) + 0.5) / kOut;
#if UPSCALER == 2
  out_colour = vec4(Easu(uv), 1.0);
#elif UPSCALER == 3
  out_colour = vec4(Bicubic(uv), 1.0);
#else
  out_colour = vec4(Cas(uv), 1.0);
#endif
}
)GLSL";
    return s;
}

RefPipeline up_pipeline(int mode, int sharp, unsigned W, unsigned H)
{
    if (mode == 2 || mode == 3) sharp = 0;   /* EASU has no sharpness (RCAS not ported, as in B3); Fase 122: nor BICUBIC */
    for (const UpPipe& p : s_up_pipes)
        if (p.mode == mode && p.sharp == sharp && p.w == W && p.h == H) return p.pipe;
    if (s_up_failed) return {};
    try {
        SolicitudPipeline req{};
        req.vertice = kCopyVertexGLSL;
        const std::string fs = up_fragment(mode, sharp, W, H);
        req.fragmento = fs.c_str();
        req.texturasFragmento = 1u;
        auto& d = req.estado;
        d.renderTargetCount = 1;
        d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
        d.depthTargetFormat = RenderFormat::UNKNOWN;
        d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
        d.cullMode = RenderCullMode::NONE;
        d.frontFace = RenderFrontFace::CLOCKWISE;
        d.depthEnabled = false;
        d.depthWriteEnabled = false;
        auto& b = d.renderTargetBlend[0];
        b.blendEnabled = false;
        b.renderTargetWriteMask = uint8_t(uint8_t(RenderColorWriteEnable::RED) | uint8_t(RenderColorWriteEnable::GREEN) |
                                          uint8_t(RenderColorWriteEnable::BLUE) | uint8_t(RenderColorWriteEnable::ALPHA));
        MGS_STEP("gpu up_pipeline: compilar().get()");
        const uint64_t t0 = now_ns();
        RefPipeline p = s_context->compilar(std::move(req)).get();
        std::fprintf(stderr, "[upscaler] pipeline %s sharp %d for %ux%u built in %.1f ms\n",
                     mode == 2 ? "FSR1" : "CAS", sharp, W, H, double(now_ns() - t0) / 1e6);
        if (!s_up_linear) {
            RenderSamplerDesc sd{};
            sd.minFilter = sd.magFilter = RenderFilter::LINEAR;
            sd.mipmapMode = RenderMipmapMode::NEAREST;
            sd.addressU = sd.addressV = sd.addressW = RenderTextureAddressMode::CLAMP;
            sd.maxAnisotropy = 1;
            s_up_linear = s_context->crearSampler(sd);
        }
        s_up_pipes.push_back({mode, sharp, W, H, p});
        return p;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[upscaler] pipeline failed: %s (LINEAR from now on)\n", e.what());
        s_up_failed = true;
        return {};
    }
}

/* Returns the texture to present: the upscaled target (pass appended to pk) or the input (LINEAR, same size, failure). */
RefTextura up_apply(const RefTextura& tex, Paquete& pk)
{
    const int mode = s_up_mode.load(std::memory_order_relaxed);
    if (mode <= 0 || !tex || !s_context || !s_window) return tex;
    const unsigned W = s_context->ancho(), H = s_context->alto();
    if (!W || !H || (tex->descripcion.width == W && tex->descripcion.height == H)) return tex;
    const RefPipeline pipe = up_pipeline(mode, s_up_sharp.load(std::memory_order_relaxed), W, H);
    if (!pipe || !s_up_linear) return tex;
    if (!s_up_target || s_up_target->descripcion.width != W || s_up_target->descripcion.height != H)
        s_up_target = s_context->crearTextura(RenderTextureDesc::ColorTarget(W, H, RenderFormat::R8G8B8A8_UNORM));
    Paso pass{};
    pass.colores.push_back(s_up_target);
    pass.comandos.emplace_back(RenderViewport(0.0f, 0.0f, float(W), float(H)));
    pass.comandos.emplace_back(Scissor{0, 0, int32_t(W), int32_t(H)});
    Dibujo dr{};
    dr.pipeline = pipe;
    dr.cantidad = 3;
    dr.texturas[0] = Muestreo{tex, s_up_linear};
    pass.comandos.emplace_back(std::move(dr));
    pk.operaciones.emplace_back(std::move(pass));
    return s_up_target;
}

constexpr const char* kSaidaEnsaio = "sdmc:/switch/MGSTTS/config/saida_ensaio";
std::atomic<int> s_saida_ensaio_presents{-1};   /* >= 0 while an experimental size is on trial */
std::atomic<bool> s_saida_recusada{false};
std::atomic<uint32_t> s_saida_wh{0};            /* swapchain size for the overlay (SaltyNX block) */
/* Fase 122: called on every present (presenter thread). Ends the experimental output's trial after 120 presents, and feeds the
 * SaltyNX block that Status Monitor / HOC Monitor read (FPS and resolution; mgs_saltynx.cpp, from the Wolverine port). */
void saida_present_hook()
{
    const int t = s_saida_ensaio_presents.load(std::memory_order_relaxed);
    if (t >= 0) {
        if (t + 1 >= 120) {
            s_saida_ensaio_presents.store(-1);
            std::remove(kSaidaEnsaio);
            std::fprintf(stderr, "[video] experimental output passed its trial (120 presents)\n");
        } else s_saida_ensaio_presents.store(t + 1, std::memory_order_relaxed);
    }
    static bool started = false;
    static uint64_t sec_t0 = 0, frames = 0, sec_n = 0, secs = 0;
    static double fps_sum = 0;
    const uint32_t wh = s_saida_wh.load(std::memory_order_relaxed);
    if (!started) { started = true; rex::ui::switch_saltynx::Iniciar(); sec_t0 = now_ns(); }
    rex::ui::switch_saltynx::Latir(wh >> 16, wh & 0xFFFF);
    ++frames; ++sec_n;
    const uint64_t t1 = now_ns();
    if (t1 - sec_t0 >= 1000000000ull) {
        const double fps = double(sec_n) * 1e9 / double(t1 - sec_t0);
        fps_sum += fps; ++secs;
        rex::ui::switch_saltynx::Actualizar(fps, fps_sum / double(secs), wh >> 16, wh & 0xFFFF, frames);
        sec_t0 = t1; sec_n = 0;
    }
}

std::atomic<int> s_shape_43{0};   /* FASE 194: menu "Image shape", 1 = 4:3 with bars on the sides */
void present_texture(const RefTextura& texture, Paquete&& pk, bool fitted = false)
{
    pk.presentar = up_apply(texture, pk);   /* Fase 120: CAS / FSR1 when chosen */
    if (!fitted && s_shape_43.load(std::memory_order_relaxed)) pk.proporcion = 4.f / 3.f;
    pk.estirar = true;   // the 4:3 picture over 16:9, as the libnx path did
    s_rp_presents.fetch_add(1, std::memory_order_relaxed);   /* Fase 21b */
    saida_present_hook();   /* Fase 122: experimental output trial + SaltyNX block (overlay FPS/RES) */
    /* Not added to the submit counters: those are the guest thread's GX
     * time (the [prof] split), and this runs on the presenter, whose time
     * is the `present` bucket. */
    ejecutar_sync(pk);
}
}

extern "C" void mgs_gpu_set_image_shape(int four_three)
{
    if (s_shape_43.exchange(four_three ? 1 : 0) != (four_three ? 1 : 0)) std::fprintf(stderr, "[video] image shape %s\n", four_three ? "4:3" : "16:9 stretched");
}

extern "C" {
/* Ritmo: blocked waits (a thread blocked on a real uam compile), for the [pace] lines (display.c). max_ns = longest
 * since boot; win_max_ns (if given) = longest since the last call that passed it, and is reset by that call;
 * last_end_ns = now_ns() at the end of the latest one (0 if none); *now = now_ns() so the caller can age it. */
void mgs_gpu_block_stats(uint64_t* n, uint64_t* ns, uint64_t* max_ns, uint64_t* win_max_ns, uint64_t* last_end_ns, uint64_t* now);
void mgs_gpu_block_stats(uint64_t* n, uint64_t* ns, uint64_t* max_ns, uint64_t* win_max_ns, uint64_t* last_end_ns, uint64_t* now)
{
    if (n) *n = s_blk_n.load(std::memory_order_relaxed);
    if (ns) *ns = s_blk_ns.load(std::memory_order_relaxed);
    if (max_ns) *max_ns = s_blk_max_ns.load(std::memory_order_relaxed);
    if (win_max_ns) *win_max_ns = s_blk_win_max_ns.exchange(0, std::memory_order_relaxed);
    if (last_end_ns) *last_end_ns = s_blk_last_end_ns.load(std::memory_order_relaxed);
    if (now) *now = now_ns();
}

/* Fase 33 (counter A): waits on a pipeline build of >= 1 ms: count, total ns, longest since the last call that passed
 * win_max_ns (reset by it). */
void mgs_gpu_pipe_wait_stats(uint64_t* n, uint64_t* ns, uint64_t* win_max_ns);
void mgs_gpu_pipe_wait_stats(uint64_t* n, uint64_t* ns, uint64_t* win_max_ns)
{
    if (n) *n = s_pw_n.load(std::memory_order_relaxed);
    if (ns) *ns = s_pw_ns.load(std::memory_order_relaxed);
    if (win_max_ns) *win_max_ns = s_pw_win_max_ns.exchange(0, std::memory_order_relaxed);
}
/* Fase 33: the pipeline waits that ended in the last window_ns: how many and the longest (ns). */
void mgs_gpu_pipe_wait_recent(uint64_t window_ns, uint64_t* n, uint64_t* max_ns);
void mgs_gpu_pipe_wait_recent(uint64_t window_ns, uint64_t* n, uint64_t* max_ns)
{
    const uint64_t now = now_ns();
    uint64_t c = 0, mx = 0;
    for (unsigned k = 0; k < kPwRing; ++k) {
        const uint64_t e = s_pw_ring_end[k].load(std::memory_order_relaxed);
        if (e && now - e <= window_ns) { ++c; const uint64_t d = s_pw_ring_dur[k].load(std::memory_order_relaxed); if (d > mx) mx = d; }
    }
    if (n) *n = c;
    if (max_ns) *max_ns = mx;
}
/* Fase 33: how long (ns) a thread has been waiting on a pipeline build right now; 0 = none. */
uint64_t mgs_gpu_pipe_waiting_ns(void);
uint64_t mgs_gpu_pipe_waiting_ns(void)
{
    const uint64_t t = s_pw_active_since_ns.load(std::memory_order_relaxed);
    if (!t) return 0;
    const uint64_t now = now_ns();
    return now > t ? now - t : 0;
}
/* Fase 33: new shader keys since boot, and the specialised compiles in flight (read racily from another thread: a
 * diagnostic, not a decision). */
uint64_t mgs_gpu_new_keys_total(void);
uint64_t mgs_gpu_new_keys_total(void) { return s_keys_new_total.load(std::memory_order_relaxed); }
unsigned mgs_gpu_spec_inflight(void);
unsigned mgs_gpu_spec_inflight(void) { return __atomic_load_n(&s_spec_inflight, __ATOMIC_RELAXED); }

/* Fase 31c: new shader keys since the last call that asked (reset by it) and the specs dropped at boot (invalid + failed). */
void mgs_gpu_key_stats(uint64_t* new_keys_win, uint64_t* dropped);
void mgs_gpu_key_stats(uint64_t* new_keys_win, uint64_t* dropped)
{
    if (new_keys_win) *new_keys_win = s_keys_new_win.exchange(0, std::memory_order_relaxed);
    if (dropped) *dropped = s_keys_dropped_invalid + s_keys_dropped_failed;
}

int mgs_gpu_init(unsigned width, unsigned height)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    return init_device(width, height, false);
}

int mgs_gpu_init_present(unsigned width, unsigned height)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (s_context) return s_window ? 1 : 0;
    return init_device(width, height, true);
}

/* Fase 37i-b: swap interval (display refreshes per picture), applied at the next present. */
void mgs_gpu_set_swap_interval(unsigned n);
void mgs_gpu_set_swap_interval(unsigned n) { lmnx::gfx::fijarIntervaloPresentacion(n); }

int mgs_gpu_can_present(void)
{
    // No lock: asked on every copy, set once at init, and the presenter may
    // be holding s_lock across a swapchain acquire.
    return s_window ? 1 : 0;
}

void mgs_gpu_shutdown(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    try { keys_flush(true); } catch (...) { }   /* Fase 31c: final batch of new keys */
    if (s_context) {
        try { mgs_gpu_submit(); } catch (...) { }
    }
    try { async_stop(); } catch (...) { }   /* Fase 49 B: drain and join the submit worker before anything it uses goes away */
    s_batch.clear();
    s_xf_used = 0; ++s_xf_serial;   /* Fase 27: the palette goes with the batch */
    s_pending = Paquete{};
    s_sc_pass = nullptr;   /* Fase 14 */
    for (auto& p : s_pipes) p = PipeSlot{};
    for (auto& sp : s_spec) sp = SpecSlot{};
    s_spec_memo = {}; s_spec_inflight = 0; s_spec_last_log = 0;
    for (auto& t : s_textures) t = TextureSlot{};
    s_tex_idx.fill(0); s_tex_free_hint = 0;   /* Fase 41 */
    for (auto& c : s_copy_slots) c = CopySlot{};
    for (auto& p : s_pal_slots) p = PalSlot{};   /* Fase 35 */
    {   std::lock_guard<std::mutex> xg(s_xfb_mu);
        for (auto& x : s_xfb_slots) x = XfbSlot{};
        s_xfb_bound = 0; s_xfb_bound_dest = 0; s_xfb_shown = 0; s_xfb_shown_idx = -1; }
    for (auto& s : s_samplers) s.reset();
    s_batch_tex = {}; s_batch_smp = {};
    s_copy_pipe.reset(); s_copy_pipe_failed = false;
    s_copy_depth_pipe.reset(); s_copy_depth_pipe_failed = false;
    s_pal_pipe.reset(); s_pal_pipe_failed = false;   /* Fase 35 */
    s_default_sampler.reset(); s_point_clamp.reset(); s_white.reset(); s_overlay.reset();
    s_colour.reset(); s_depth.reset();
    s_ring.reset(); s_ring_cpu = nullptr; s_texture_bytes = 0;
    s_nf = NfPool{};   /* Fase 18 */
    s_holes = HolesState{};   /* Fase 20 */
    s_mtx.reset(); s_mtx_cpu = nullptr; s_mtx_have = false; s_mtx_failed = false;   /* Fase 30g-1 */
    s_xf_last_words = 0; s_gv_map = 0;                                              /* Fase 30g-2 */
    s_gv_open = false; s_gv_nvtx = s_gv_nidx = 0; s_gv_vbytes = 0;
    s_gr_vbytes = s_gr_abytes = s_gr_nrec = 0; s_gr_nwin = s_gr_wnext = 0; zc_reset(); s_zc_buf.reset(); s_zc_base = nullptr; s_zc_len = 0;                    /* Fase 30g-3, 48 */
    std::vector<uint8_t>().swap(s_gr_vtx); std::vector<uint8_t>().swap(s_gr_arr); std::vector<uint32_t>().swap(s_gr_rec);
    s_context.reset(); s_w = s_h = s_since_submit = 0; s_batch_has = s_batch_tev_has = false;
    dksh_cache_close();   // after the device: its worker may still be storing
    s_window = false;
}

const char* mgs_gpu_driver(void) { return s_context ? s_driver : nullptr; }
int mgs_gpu_ready(void) { return s_context && s_colour && s_depth && s_default_sampler && s_ring_cpu; }

void mgs_gpu_clear(uint32_t argb)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context) return;
    mgs_gpu_batch_flush();
    s_holes.cand = false;   /* Fase 20 */
    rs_foreign();           /* Fase 21 */
    Paso p{}; p.colores.push_back(s_colour); p.profundidad = s_depth;
    p.limpiarColores.emplace_back(
        float((argb >> 16) & 255) / 255.f,
        float((argb >> 8) & 255) / 255.f,
        float(argb & 255) / 255.f,
        float((argb >> 24) & 255) / 255.f);
    p.limpiarProfundidad = true; p.z = 1.f;
    s_pending.operaciones.emplace_back(std::move(p));
    ++s_passes;
    if (s_dl_xfb_left > 0) dl_printf("CLEAR colour=%08X depth=1.0\n", unsigned(argb));   /* Fase 16 */
}

int mgs_gpu_draw(const MgsGpuVertex* verts, unsigned count,
                 const uint32_t* tex, unsigned tw, unsigned th)
{
    PartT _pt(4);
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context) return 0;
    MgsGpuState state{}; state.depth_test = state.depth_write = 1;
    state.depth_func = 3; state.colour_write = state.alpha_write = 1;
    MgsGpuBind binds[MGS_GPU_TEX_UNITS]{};
    binds[0].texels = tex; binds[0].w = tw; binds[0].h = th;
    std::array<RefTextura, MGS_GPU_TEX_UNITS> t{};
    std::array<RefSampler, MGS_GPU_TEX_UNITS> s{};
    try {
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
            t[i] = texture_for(binds[i]);
            s[i] = binds[i].texels ? sampler_for(binds[i]) : s_default_sampler;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] texture: %s\n", e.what());
        return 0;
    }
    return draw_keyed(verts, count, t.data(), s.data(), state, nullptr);
}

static void batch_open(const MgsGpuBind* binds, const MgsGpuState* state, const MgsGpuTev* tev, uint64_t key);

void mgs_gpu_batch_tri(const MgsGpuVertex* a, const MgsGpuVertex* b,
                       const MgsGpuVertex* c, const MgsGpuBind* binds,
                       const MgsGpuState* state, const MgsGpuTev* tev,
                       uint64_t tev_key)
{
    MGS_STEP("gpu batch_tri: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !a || !b || !c || !binds || !state) { MGS_DROP(GPU_NO_CONTEXT); return; }
    MGS_STEP("gpu batch_tri");
    const uint64_t key = tev ? tev_key : 0;
    batch_open(binds, state, tev, key);
    s_batch.push_back(*a); s_batch.push_back(*b); s_batch.push_back(*c);
}

/* mgs_gpu_batch_tri's batch test and batch start, also used by mgs_gpu_batch_tri_xf (Fase 27). s_lock held. */
static void batch_open(const MgsGpuBind* binds, const MgsGpuState* state, const MgsGpuTev* tev, uint64_t key)
{
    /* Fase 5a: cheapest tests first (integer key, size, 9-byte state), the
     * eight-unit bind compare last, so an unchanged run of triangles pays
     * almost nothing. MgsGpuState has no padding, so memcmp is exact. */
    if (s_batch_has &&
        (key != s_batch_tev_key || s_batch.size() + 3 > kBatchMax ||
         std::memcmp(&s_batch_state, state, sizeof(MgsGpuState)) != 0 ||
         std::memcmp(s_batch_sc, s_sc_req, sizeof s_batch_sc) != 0 ||   /* Fase 14 */
         !binds_eq(s_batch_binds.data(), binds)))
        mgs_gpu_batch_flush();
    if (s_batch.capacity() < kBatchMax) s_batch.reserve(kBatchMax);   // never reallocate mid-batch
    if (!s_batch_has) {
        std::memcpy(s_batch_binds.data(), binds, sizeof(s_batch_binds));
        s_batch_state = *state;
        std::memcpy(s_batch_sc, s_sc_req, sizeof s_batch_sc);   /* Fase 14 */
        /* Resolve the textures NOW, while `texels` is the rasteriser's
         * live pointer: by the flush the CPU cache may have reused it. */
        try {
            const DbgSwitches& D = dbg();
            for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
                s_batch_tex[i] = texture_for(binds[i]);
                s_batch_smp[i] = (binds[i].texels || copy_texture_for_key(binds[i].key))
                    ? sampler_for(binds[i]) : s_default_sampler;
                /* Fase 16: config/dbg_white_tex, config/dbg_copy_white. */
                if (D.white_tex || D.copy_white) {
                    const bool is_copy = key_is_copy(binds[i].key) != 0;
                    if ((is_copy && D.copy_white) || (!is_copy && D.white_tex && binds[i].texels))
                        s_batch_tex[i] = texture_for(MgsGpuBind{});
                }
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[gpu/deko3d] texture: %s\n", e.what());
            s_batch_tex = {};
            MGS_DROP(GPU_BATCH_EXC);   /* Fase 8: every triangle of this batch is lost (tex missing) */
        }
        s_batch_has = true;
        if (tev) { s_batch_tev = *tev; s_batch_tev_has = true; }
        else s_batch_tev_has = false;
        s_batch_tev_key = key;
    }
}

/* Fase 27 (config/xf_gpu): a triangle whose vertices carry OBJECT-space positions, for kXfVertexGLSL. Each vertex's
 * position matrix gets a slot in the batch's palette (one copy per XF matrix index and XF content, mgs_gx_xf_gen);
 * the slot number goes in the vertex's w. The batch is cut when the palette is full or the header (projection,
 * viewport, target size) differs from the one the batch started with. */
void mgs_gpu_batch_tri_xf(const MgsGpuVertex* a, const MgsGpuVertex* b,
                          const MgsGpuVertex* c, const MgsGpuBind* binds,
                          const MgsGpuState* state, const MgsGpuTev* tev,
                          uint64_t tev_key, const MgsGpuXfTri* xf)
{
    MGS_STEP("gpu batch_tri_xf: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !a || !b || !c || !binds || !state || !xf || !xf->hdr) { MGS_DROP(GPU_NO_CONTEXT); return; }
    MGS_STEP("gpu batch_tri_xf");
    const uint64_t key = tev ? tev_key : 0;
    batch_open(binds, state, tev, key);
    /* The header, compared only when raster.c says it may have changed. */
    if (!s_batch.empty() && xf->hdr_gen != s_xf_hdr_gen) {
        if (std::memcmp(s_xf_ubo, xf->hdr, 64) != 0) {
            ++mgs_raster_xf_hdr_flushes;
            mgs_gpu_batch_flush();
            batch_open(binds, state, tev, key);
        } else {
            s_xf_hdr_gen = xf->hdr_gen;
        }
    }
    auto hit = [&](unsigned id) -> bool {
        const XfMemo& m = s_xf_memo[id & 63u];
        return m.serial == s_xf_serial && m.gen == xf->gen;
    };
    /* Room for the matrices this triangle adds (distinct indices not yet in the palette)? */
    unsigned need = 0;
    for (unsigned q = 0; q < 3; ++q) {
        bool dup = false;
        for (unsigned p = 0; p < q; ++p) dup = dup || (xf->mtx_id[p] & 63u) == (xf->mtx_id[q] & 63u);
        if (!dup && !hit(xf->mtx_id[q])) ++need;
    }
    if (!s_batch.empty() && s_xf_used + need > kXfPalette) {
        ++mgs_raster_xf_pal_flushes;
        mgs_gpu_batch_flush();
        batch_open(binds, state, tev, key);
    }
    if (s_batch.empty()) {   /* a new batch: its header */
        std::memcpy(s_xf_ubo, xf->hdr, 64);
        s_xf_hdr_gen = xf->hdr_gen;
    }
    const MgsGpuVertex* in[3] = {a, b, c};
    for (unsigned q = 0; q < 3; ++q) {
        const unsigned id = xf->mtx_id[q] & 63u;
        if (!hit(id)) {
            const unsigned slot = s_xf_used++;
            std::memcpy(&s_xf_ubo[16u + slot * 12u], xf->mtx[q], 48);
            s_xf_memo[id] = XfMemo{s_xf_serial, xf->gen, slot};
        }
        MgsGpuVertex v = *in[q];
        v.w = float(s_xf_memo[id].slot);
        s_batch.push_back(v);
    }
}

/* Fase 16: one draw-list line for the batch about to be cleared (s_lock). */
static void dl_batch(int drawn, bool spec)
{
    const size_t n = s_batch.size();
    const MgsGpuState& st = s_batch_state;
    const MgsGpuTev* T = s_batch_tev_has ? &s_batch_tev : nullptr;
    const uint64_t tkey = s_batch_tev_has ? s_batch_tev_key : 0;

    /* The combiner block, once per capture (into the dictionary, Fase 17). */
    s_dl_to_dict = true;
    if (T && std::find(s_dl_tev_seen.begin(), s_dl_tev_seen.end(), tkey) == s_dl_tev_seen.end()) {
        s_dl_tev_seen.push_back(tkey);
        std::string sl;
        char b[256];
        const int ns = std::max(0, std::min(16, int(T->ctl[0])));
        for (int s = 0; s < ns; ++s) {
            std::snprintf(b, sizeof b, " | s%d ce=%06X ae=%06X dst=c%u/a%u unit=%d ras=%d texen=%d k=%d,%d,%d,%d",
                          s, unsigned(T->env[s][0] & 0xFFFFFFu), unsigned(T->env[s][1] & 0xFFFFFFu),
                          unsigned((T->env[s][0] >> 22) & 3u), unsigned((T->env[s][1] >> 22) & 3u),
                          int(T->unit[s][0]), int(T->unit[s][1]), int(T->unit[s][2]),
                          int(T->konst[s][0]), int(T->konst[s][1]), int(T->konst[s][2]), int(T->konst[s][3]));
            sl += b;
        }
        dl_printf("TEV %016llX stages=%d cfg=%d hastex=%d swapset=%d atest=en%d logic%d op%d/%d ref%d/%d "
                  "fixflags=%d fog=%d ind=%d reg=(%d,%d,%d,%d)(%d,%d,%d,%d)(%d,%d,%d,%d)(%d,%d,%d,%d) "
                  "laststage_dst=c%u/a%u%s\n",
                  (unsigned long long)tkey, int(T->ctl[0]), int(T->ctl[1]), int(T->ctl[2]), int(T->ctl[3]),
                  int(T->atest2[1]), int(T->atest2[0]), int(T->atest[2]), int(T->atest[3]),
                  int(T->atest[0]), int(T->atest[1]), int(T->atest2[2]), int(T->fog[0]), int(T->indctl[0]),
                  int(T->reg[0][0]), int(T->reg[0][1]), int(T->reg[0][2]), int(T->reg[0][3]),
                  int(T->reg[1][0]), int(T->reg[1][1]), int(T->reg[1][2]), int(T->reg[1][3]),
                  int(T->reg[2][0]), int(T->reg[2][1]), int(T->reg[2][2]), int(T->reg[2][3]),
                  int(T->reg[3][0]), int(T->reg[3][1]), int(T->reg[3][2]), int(T->reg[3][3]),
                  ns ? unsigned((T->env[ns - 1][0] >> 22) & 3u) : 0u,
                  ns ? unsigned((T->env[ns - 1][1] >> 22) & 3u) : 0u, sl.c_str());
    }
    /* Textures, once per capture each. */
    char tx[MGS_GPU_TEX_UNITS][48];
    for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
        const MgsGpuBind& bd = s_batch_binds[i];
        uint32_t dest = 0; unsigned cw = 0, ch = 0;
        const int kind = key_is_copy(bd.key, &dest, &cw, &ch);
        if (!bd.key && !bd.texels) { std::snprintf(tx[i], sizeof tx[i], "-"); continue; }
        std::snprintf(tx[i], sizeof tx[i], "%s%llX/w%u%u%u", kind == 1 ? "C" : kind == 2 ? "X" : "T",
                      (unsigned long long)(bd.key & 0xFFFFFFFFFFull), unsigned(bd.wrap_s), unsigned(bd.wrap_t),
                      unsigned(bd.bilinear));
        if (std::find(s_dl_tex_seen.begin(), s_dl_tex_seen.end(), bd.key) == s_dl_tex_seen.end()) {
            s_dl_tex_seen.push_back(bd.key);
            if (kind == 1)
                dl_printf("TEX %llX efb-copy dest=0x%08X %ux%u (bind says %ux%u)\n",
                          (unsigned long long)(bd.key & 0xFFFFFFFFFFull), unsigned(dest), cw, ch, bd.w, bd.h);
            else if (kind == 2)
                dl_printf("TEX %llX xfb-copy serial=%llu\n", (unsigned long long)(bd.key & 0xFFFFFFFFFFull),
                          (unsigned long long)(bd.key & ((1ull << 40) - 1)));
            else
                dl_printf("TEX %llX upload %ux%u texels=%s\n", (unsigned long long)(bd.key & 0xFFFFFFFFFFull),
                          bd.w, bd.h, bd.texels ? "yes" : "NO (white)");
        }
    }
    s_dl_to_dict = false;
    /* Vertex ranges. */
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f, z0 = 1e30f, z1 = -1e30f, w0 = 1e30f, w1 = -1e30f;
    float a0 = 1e30f, a1 = -1e30f, b0 = 1e30f, b1 = -1e30f, c0 = 1e30f, c1 = -1e30f;
    float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
    unsigned negw = 0;
    uint32_t hp = 2166136261u, ha = 2166136261u;
    auto mix = [](uint32_t& h, float f) { uint32_t u; std::memcpy(&u, &f, 4); h = (h ^ u) * 16777619u; };
    for (size_t k = 0; k < n; ++k) {
        const MgsGpuVertex& v = s_batch[k];
        mix(hp, v.x); mix(hp, v.y); mix(hp, v.z); mix(hp, v.w);
        mix(ha, v.r); mix(ha, v.g); mix(ha, v.b); mix(ha, v.a); mix(ha, v.uv[0][0]); mix(ha, v.uv[0][1]);
        w0 = std::min(w0, v.w); w1 = std::max(w1, v.w);
        if (v.w <= 0.0f) { ++negw; continue; }
        const float px = (v.x / v.w + 1.0f) * 0.5f * float(s_w), py = (1.0f - v.y / v.w) * 0.5f * float(s_h);
        x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
        z0 = std::min(z0, v.z / v.w); z1 = std::max(z1, v.z / v.w);
        a0 = std::min(a0, v.a); a1 = std::max(a1, v.a);
        b0 = std::min(b0, v.a1); b1 = std::max(b1, v.a1);
        const float lum = std::max(v.r, std::max(v.g, v.b));
        c0 = std::min(c0, lum); c1 = std::max(c1, lum);
        u0 = std::min(u0, v.uv[0][0]); u1 = std::max(u1, v.uv[0][0]);
        v0 = std::min(v0, v.uv[0][1]); v1 = std::max(v1, v.uv[0][1]);
    }
    /* Fase 17: ring offset (segment = at / 16 MiB) or "fresh" for dbg_fresh_mem. */
    char at_txt[24];
    if (!drawn) std::snprintf(at_txt, sizeof at_txt, "-");
    else if (s_dl_draw_kind == 3) std::snprintf(at_txt, sizeof at_txt, "skipped");   /* Fase 18 */
    else if (s_dl_draw_kind == 2) std::snprintf(at_txt, sizeof at_txt, "nf%llX", (unsigned long long)s_dl_draw_at);
    else if (s_dl_draw_at == UINT64_MAX) std::snprintf(at_txt, sizeof at_txt, "fresh");
    else std::snprintf(at_txt, sizeof at_txt, "%llX", (unsigned long long)s_dl_draw_at);
    dl_printf("B %u tris=%zu %s%s z=t%dw%df%d bl=%d:%d>%d%s cw=%d aw=%d tev=%016llX tex=%s,%s,%s,%s "
              "sc=%d,%d,%d,%d box=%.0f,%.0f-%.0f,%.0f zw=%.4f..%.4f w=%.3g..%.3g negw=%u "
              "a=%.0f..%.0f a1=%.0f..%.0f rgbmax=%.0f..%.0f uv0=%.3f..%.3f,%.3f..%.3f pos=%08X attr=%08X "
              "u=%08X v=%08X at=%s%s\n",
              s_dl_batch++, n / 3, drawn ? (spec ? "S" : "U") : "LOST",
              st.xf_gpu ? " XFGPU(object-space pos)" : "",   /* Fase 27 */
              int(st.depth_test), int(st.depth_write), int(st.depth_func),
              int(st.blend_enable), int(st.blend_src), int(st.blend_dst), st.blend_sub ? "sub" : "",
              int(st.colour_write), int(st.alpha_write), (unsigned long long)tkey,
              tx[0], tx[1], tx[2], tx[3],
              s_batch_sc[0], s_batch_sc[1], s_batch_sc[2], s_batch_sc[3],
              double(x0), double(y0), double(x1), double(y1), double(z0), double(z1), double(w0), double(w1),
              negw, double(a0 * 255.f), double(a1 * 255.f), double(b0 * 255.f), double(b1 * 255.f),
              double(c0 * 255.f), double(c1 * 255.f),
              double(u0), double(u1), double(v0), double(v1), unsigned(hp), unsigned(ha),
              drawn ? unsigned(s_dl_draw_u) : 0u, drawn ? unsigned(s_dl_draw_v) : 0u, at_txt,
              /* Fase 18: the clamped scissor of this batch was empty */
              !s_dl_draw_empty ? "" : s_dl_draw_kind == 3 ? " EMPTYSC=skipped" : " EMPTYSC=drawn-uncut");
}

/* Fase 30g-1: dl_batch for a gpuv batch (s_lock). The TEV and texture dictionary parts are dl_batch's; the B line
 * keeps dl_batch's field order up to sc= (scripts\drawlist), without the vertex ranges (no box/zw/uv: the positions
 * are object space). */
static void dl_batch_gpuv(int drawn, bool spec)
{
    const MgsGpuState& st = s_batch_state;
    const MgsGpuTev* T = s_batch_tev_has ? &s_batch_tev : nullptr;
    const uint64_t tkey = s_batch_tev_has ? s_batch_tev_key : 0;

    s_dl_to_dict = true;
    if (T && std::find(s_dl_tev_seen.begin(), s_dl_tev_seen.end(), tkey) == s_dl_tev_seen.end()) {
        s_dl_tev_seen.push_back(tkey);
        std::string sl;
        char b[256];
        const int ns = std::max(0, std::min(16, int(T->ctl[0])));
        for (int s = 0; s < ns; ++s) {
            std::snprintf(b, sizeof b, " | s%d ce=%06X ae=%06X dst=c%u/a%u unit=%d ras=%d texen=%d k=%d,%d,%d,%d",
                          s, unsigned(T->env[s][0] & 0xFFFFFFu), unsigned(T->env[s][1] & 0xFFFFFFu),
                          unsigned((T->env[s][0] >> 22) & 3u), unsigned((T->env[s][1] >> 22) & 3u),
                          int(T->unit[s][0]), int(T->unit[s][1]), int(T->unit[s][2]),
                          int(T->konst[s][0]), int(T->konst[s][1]), int(T->konst[s][2]), int(T->konst[s][3]));
            sl += b;
        }
        dl_printf("TEV %016llX stages=%d cfg=%d hastex=%d swapset=%d atest=en%d logic%d op%d/%d ref%d/%d "
                  "fixflags=%d fog=%d ind=%d reg=(%d,%d,%d,%d)(%d,%d,%d,%d)(%d,%d,%d,%d)(%d,%d,%d,%d) "
                  "laststage_dst=c%u/a%u%s\n",
                  (unsigned long long)tkey, int(T->ctl[0]), int(T->ctl[1]), int(T->ctl[2]), int(T->ctl[3]),
                  int(T->atest2[1]), int(T->atest2[0]), int(T->atest[2]), int(T->atest[3]),
                  int(T->atest[0]), int(T->atest[1]), int(T->atest2[2]), int(T->fog[0]), int(T->indctl[0]),
                  int(T->reg[0][0]), int(T->reg[0][1]), int(T->reg[0][2]), int(T->reg[0][3]),
                  int(T->reg[1][0]), int(T->reg[1][1]), int(T->reg[1][2]), int(T->reg[1][3]),
                  int(T->reg[2][0]), int(T->reg[2][1]), int(T->reg[2][2]), int(T->reg[2][3]),
                  int(T->reg[3][0]), int(T->reg[3][1]), int(T->reg[3][2]), int(T->reg[3][3]),
                  ns ? unsigned((T->env[ns - 1][0] >> 22) & 3u) : 0u,
                  ns ? unsigned((T->env[ns - 1][1] >> 22) & 3u) : 0u, sl.c_str());
    }
    char tx[MGS_GPU_TEX_UNITS][48];
    for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
        const MgsGpuBind& bd = s_batch_binds[i];
        uint32_t dest = 0; unsigned cw = 0, ch = 0;
        const int kind = key_is_copy(bd.key, &dest, &cw, &ch);
        if (!bd.key && !bd.texels) { std::snprintf(tx[i], sizeof tx[i], "-"); continue; }
        std::snprintf(tx[i], sizeof tx[i], "%s%llX/w%u%u%u", kind == 1 ? "C" : kind == 2 ? "X" : "T",
                      (unsigned long long)(bd.key & 0xFFFFFFFFFFull), unsigned(bd.wrap_s), unsigned(bd.wrap_t),
                      unsigned(bd.bilinear));
        if (std::find(s_dl_tex_seen.begin(), s_dl_tex_seen.end(), bd.key) == s_dl_tex_seen.end()) {
            s_dl_tex_seen.push_back(bd.key);
            if (kind == 1)
                dl_printf("TEX %llX efb-copy dest=0x%08X %ux%u (bind says %ux%u)\n",
                          (unsigned long long)(bd.key & 0xFFFFFFFFFFull), unsigned(dest), cw, ch, bd.w, bd.h);
            else if (kind == 2)
                dl_printf("TEX %llX xfb-copy serial=%llu\n", (unsigned long long)(bd.key & 0xFFFFFFFFFFull),
                          (unsigned long long)(bd.key & ((1ull << 40) - 1)));
            else
                dl_printf("TEX %llX upload %ux%u texels=%s\n", (unsigned long long)(bd.key & 0xFFFFFFFFFFull),
                          bd.w, bd.h, bd.texels ? "yes" : "NO (white)");
        }
    }
    s_dl_to_dict = false;
    char at_txt[24];
    if (!drawn) std::snprintf(at_txt, sizeof at_txt, "-");
    else if (s_dl_draw_kind == 3) std::snprintf(at_txt, sizeof at_txt, "skipped");
    else if (s_dl_draw_kind == 2) std::snprintf(at_txt, sizeof at_txt, "nf%llX", (unsigned long long)s_dl_draw_at);
    else if (s_dl_draw_at == UINT64_MAX) std::snprintf(at_txt, sizeof at_txt, "fresh");
    else std::snprintf(at_txt, sizeof at_txt, "%llX", (unsigned long long)s_dl_draw_at);
    dl_printf("B %u tris=%u %s GPUV(fmt=%02X verts=%u stride=%u cull=%u ccw=%u) z=t%dw%df%d bl=%d:%d>%d%s cw=%d aw=%d "
              "tev=%016llX tex=%s,%s,%s,%s sc=%d,%d,%d,%d at=%s%s\n",
              s_dl_batch++, s_gv_nidx / 3, drawn ? (spec ? "S" : "U") : "LOST",
              unsigned(st.gpuv), s_gv_nvtx, s_gv_stride, unsigned(st.cull_mode), unsigned(st.front_ccw),
              int(st.depth_test), int(st.depth_write), int(st.depth_func),
              int(st.blend_enable), int(st.blend_src), int(st.blend_dst), st.blend_sub ? "sub" : "",
              int(st.colour_write), int(st.alpha_write), (unsigned long long)tkey,
              tx[0], tx[1], tx[2], tx[3],
              s_batch_sc[0], s_batch_sc[1], s_batch_sc[2], s_batch_sc[3], at_txt,
              !s_dl_draw_empty ? "" : s_dl_draw_kind == 3 ? " EMPTYSC=skipped" : " EMPTYSC=drawn-uncut");
}

/* Fase 30g-1: draw the open gpuv batch and close it (mgs_gpu_batch_flush's job for this kind). s_lock held. */
static void gpuv_flush()
{
    MGS_STEP("gpu gpuv_flush: draw_gpuv");
    s_draw_sc = s_batch_sc;
    const uint64_t spec_before = s_spec_draws;
    const int drawn = s_gv_nidx ? draw_gpuv() : 0;
    s_draw_sc = nullptr;
    s_holes.cand = false;   /* the [holes] detector is off with this path */
    if (s_dl_xfb_left > 0 && s_gv_nidx) {
        dl_batch_gpuv(drawn, s_spec_draws != spec_before);
        if (s_dl_dict.size() > kDlMax) dl_finish("dictionary size limit");
    }
    if (drawn) { s_tris += s_gv_nidx / 3; ++s_flushes; ++s_gv.draws; }
    else if (s_gv_nidx) { MGS_DROP_ADD(GPU_BATCH_TRIS, s_gv_nidx / 3); ++s_gv.lost; }
    ++s_gv.batches; ++s_gv.fl_state;
    s_gv_open = false; s_gv_nvtx = 0; s_gv_nidx = 0; s_gv_vbytes = 0;
    s_gr_vbytes = s_gr_abytes = s_gr_nrec = 0; s_gr_nwin = s_gr_wnext = 0; zc_reset();   /* Fase 30g-3, 48, 49 */
    s_batch.clear(); s_batch_has = false;
    s_batch_tex = {}; s_batch_smp = {};
    s_xf_used = 0; ++s_xf_serial;
    if (++s_since_submit >= kSubmitEvery) { s_since_submit = 0; PartT _p8(8); execute_pending(); }
}

int mgs_gpu_gpuv_supported(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    const char* no = nullptr;
    if (!s_context) no = "no GPU context";
    else if (!s_vtx_attribs) no = "vertex pulling (config/vtx_pull)";
    else if (s_va.on) no = "config/vtx_audit is on";
    else if (!dbg().no_holes) no = "the [holes] detector is on (config/holes)";
    else if (s_mtx_failed) no = "the matrix ring could not be created";
    if (!no && !s_mtx && !mtx_create()) {
        s_mtx_failed = true;
        no = "the matrix ring could not be created";
    }
    if (no) {
        std::fprintf(stderr, "[gpuv] backend: per-primitive path not available (%s): triangle path\n", no);
        return 0;
    }
    try {
        if (s_gv_vtx.size() < size_t(kGvMaxVerts) * 76u) s_gv_vtx.resize(size_t(kGvMaxVerts) * 76u);
        if (s_gv_idx.size() < kGvMaxIdx) s_gv_idx.resize(kGvMaxIdx);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpuv] backend: staging (%s): triangle path\n", e.what());
        return 0;
    }
    return 1;
}

int mgs_gpu_gpuv_raw_supported(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_mtx || s_gv_vtx.empty()) {
        std::fprintf(stderr, "[gpuv] backend: raw stream not available (the per-primitive path is off)\n");
        return 0;
    }
    try {
        s_gr_vtx.assign(size_t(MGS_GPUV_RAW_VTX_BYTES) + 16u, 0);
        s_gr_arr.assign(size_t(MGS_GPUV_RAW_ARR_BYTES) + 16u, 0);
        s_gr_rec.assign(size_t(MGS_GPUV_RAW_RECS) * GPUV_RAW_REC_WORDS, 0u);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpuv] backend: raw staging (%s): CPU vertex decode\n", e.what());
        std::vector<uint8_t>().swap(s_gr_vtx); std::vector<uint8_t>().swap(s_gr_arr); std::vector<uint32_t>().swap(s_gr_rec);
        return 0;
    }
    std::fprintf(stderr, "[gpuv] backend: raw staging %u KiB\n",
                 unsigned((s_gr_vtx.size() + s_gr_arr.size() + s_gr_rec.size() * 4u) >> 10));
    return 1;
}

void mgs_gpu_parts(uint64_t* o) { for (unsigned i = 0; i < 14u; ++i) o[i] = s_part_ns[i]; }   /* Fase 95 */
void mgs_gpu_gpuv_raw_stats(uint64_t* o)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    o[0] = s_gr.batches; o[1] = s_gr.vtx_bytes; o[2] = s_gr.arr_bytes; o[3] = s_gr.win_copy;
    o[4] = s_gr.win_reuse; o[5] = s_gr.recs; o[6] = s_gr.fl_full; o[7] = s_gr.upload;
    o[8] = s_gr.zc_ranges; o[9] = s_gr.zc_bytes;   /* Fase 48 */
}

/* Fase 49: counters for the [gpuv] 5s raw line (raster.c). o[0] raw records shared (A1), o[1] zc windows added, o[2] zc ranges
 * after the eager merge (A3), o[3..9] async submit: pushed, done, drains that waited, queue full, synchronous fallbacks,
 * worker ns in ejecutar, render-thread ns waiting in drains; o[10] s_lock chunk holds (A4), o[11] worker errors;
 * o[12] flags: 1 rec-dedup, 2 zc-merge, 4 lock-chunk, 8 async worker running. */
void mgs_gpu_f49_stats(uint64_t* o)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    for (unsigned i = 0; i < 16u; ++i) o[i] = 0;
    o[0] = s_f49c.rec_dedup; o[1] = s_f49c.zc_in; o[2] = s_f49c.zc_out;
    o[3] = s_aq.pushed.load(); o[4] = s_aq.done.load(); o[5] = s_aq.n_drains.load(); o[6] = s_aq.n_full.load();
    o[7] = s_aq.n_sync.load(); o[8] = s_aq.ns_worker.load(); o[9] = s_aq.ns_drain.load();
    o[10] = s_f49c.lock_chunks; o[11] = s_aq.n_err.load();
    o[13] = s_aq.n_tok.load(); o[14] = s_aq.n_skip.load(); o[15] = s_aq.n_block.load();   /* FASE 197 */
    o[12] = (s_f49.rec_dedup ? 1u : 0u) | (s_f49.zc_merge ? 2u : 0u) | (s_f49.lock_chunk ? 4u : 0u) | (s_aq.running ? 8u : 0u);
}

/* Fase 49 A4: the render thread (display.c gx_thread_main) takes s_lock once around one ring chunk instead of once per
 * primitive / batch; the inner locks become cheap re-entries. hold returns 1 when it locked (pass it to release). */
int mgs_gpu_lock_hold(void)
{
    if (!s_f49.lock_chunk) return 0;
    s_lock.lock();
    ++s_f49c.lock_chunks;
    return 1;
}
void mgs_gpu_lock_release(int held) { if (held) s_lock.unlock(); }

/* Fase 48: the guest block as ONE memblock (plume RenderBufferDesc.externalStorage -> dkMemBlockCreate with storage, CpuCached |
 * GpuCached). The guest never moves it. Bound whole as the RAW arrays buffer (storage 6). Needs the raw staging first. */
int mgs_gpu_gpuv_zc_init(void* base, size_t bytes)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (s_zc_base) return 1;
    if (!s_context || s_gr_vtx.empty() || !base || !bytes || (uintptr_t(base) & 0xFFFu) || (bytes & 0xFFFu) || bytes > 0x7FFFFFFFu) {
        std::fprintf(stderr, "[gpuv] zerocopy: refused (context=%d staging=%d base=%p bytes=%zu)\n", s_context ? 1 : 0,
                     s_gr_vtx.empty() ? 0 : 1, base, bytes);
        return 0;
    }
    try {
        auto b = std::make_shared<Buffer>();
        b->dispositivo = s_context->dispositivo();
        RenderBufferDesc d = RenderBufferDesc::DefaultBuffer(bytes, RenderBufferFlags(RenderBufferFlag::STORAGE | RenderBufferFlag::DEVICE_ADDRESSABLE));
        d.externalStorage = base;
        b->objeto = b->dispositivo->createBuffer(d);
        b->bytes = bytes;
        if (!b->objeto) { std::fprintf(stderr, "[gpuv] zerocopy: memblock creation failed\n"); return 0; }
        const uint64_t gpu = b->objeto->getDeviceAddress();
        if (!gpu || b->objeto->map(0, nullptr) != base) { std::fprintf(stderr, "[gpuv] zerocopy: memblock does not alias the guest block\n"); return 0; }
        s_zc_buf = b; s_zc_base = static_cast<const uint8_t*>(base); s_zc_len = bytes; zc_reset(); s_zc_rng.reserve(256);
        {   /* Fase 48 review (Opus): the GPU L2 may keep guest-RAM lines from an earlier frame; the CPU writes new data to
             * DRAM (dc cvac) without snooping it. Invalidate the GPU L2 (DkInvalidateFlags_L2Cache = 0x10) once per
             * submission unless a stronger debug invalidation is already on. */
            const DbgSwitches& D = dbg();
            if (!D.inval_submit && !D.wfi_submit) lmnx::gfx::fijarInvalidacion(0x10u, D.inval_draw ? 0x17u : 0u);
        }
        std::fprintf(stderr, "[gpuv] zerocopy: guest block memblock GPU 0x%llX CPU %p size %zu KiB (CpuCached|GpuCached, dc cvac per batch)\n",
                     (unsigned long long)gpu, base, bytes >> 10);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpuv] zerocopy: %s\n", e.what());
        return 0;
    }
    return 1;
}

int mgs_gpu_gpuv_zc_active(void) { return s_zc_base != nullptr; }

/* Fase 37: explicit triangle indices of a replayed block, `base` (the vertices already in the batch) added to each. */
static unsigned copy_idx_block(const uint16_t* idx, unsigned n_idx, unsigned base, uint16_t* o)
{
    for (unsigned i = 0; i < n_idx; ++i) o[i] = uint16_t(base + idx[i]);
    return n_idx;
}

void mgs_gpu_gpuv_rec_begin(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    s_rec_on = true; s_rec_bad = false;
    s_rec_vtx.clear(); s_rec_idx.clear();
    s_rec_gpuv = 0; s_rec_stride = 0; s_rec_prims = 0; s_rec_nvtx = 0; s_rec_entry = 0; s_rec_map = 0;
    s_rec_nseg = 0; s_rec_seg_first = true; s_rec_seg_v0 = s_rec_seg_i0 = s_rec_seg_p0 = 0;   /* Fase 37c */
}

/* Fase 37c: close the open segment (if it has draws); the next prim opens a new one. */
static void rec_close_seg_locked()
{
    if (s_rec_seg_first) return;
    if (s_rec_nseg < MGS_GPUV_REC_SEGS)
        s_rec_seg[s_rec_nseg++] = MgsGpuvRecSeg{s_rec_seg_v0, s_rec_nvtx - s_rec_seg_v0, s_rec_seg_i0,
                                                unsigned(s_rec_idx.size()) - s_rec_seg_i0, s_rec_prims - s_rec_seg_p0, s_rec_seg_map};
    else s_rec_bad = true;
    s_rec_seg_first = true;
}

void mgs_gpu_gpuv_rec_cut(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (s_rec_on && !s_rec_bad) rec_close_seg_locked();
}

/* 1 = one consistent block (vtx/idx are malloc'd, the caller frees them), 0 = not usable. Always ends the recording. */
int mgs_gpu_gpuv_rec_end(uint8_t** vtx, unsigned* nvtx, unsigned* stride, uint16_t** idx, unsigned* nidx,
                         unsigned* gpuv_byte, uint32_t* entry, unsigned* prims, uint32_t* map,
                         MgsGpuvRecSeg* segs, unsigned* nseg)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    int ok = 0;
    const bool was_on = s_rec_on;
    s_rec_on = false;
    *vtx = nullptr; *idx = nullptr; *nvtx = *nidx = 0; *stride = 0; *gpuv_byte = 0; *entry = 0; *prims = 0; *map = 0; *nseg = 0;
    if (was_on && !s_rec_bad) rec_close_seg_locked();
    if (was_on && !s_rec_bad && s_rec_nseg && s_rec_prims && s_rec_nvtx && !s_rec_idx.empty() && s_rec_idx.size() % 3u == 0u) {
        uint8_t* v = static_cast<uint8_t*>(std::malloc(s_rec_vtx.size()));
        uint16_t* ix = static_cast<uint16_t*>(std::malloc(s_rec_idx.size() * sizeof(uint16_t)));
        if (v && ix) {
            std::memcpy(v, s_rec_vtx.data(), s_rec_vtx.size());
            std::memcpy(ix, s_rec_idx.data(), s_rec_idx.size() * sizeof(uint16_t));
            *vtx = v; *idx = ix; *nvtx = s_rec_nvtx; *nidx = unsigned(s_rec_idx.size()); *stride = s_rec_stride;
            *gpuv_byte = s_rec_gpuv; *entry = s_rec_entry; *prims = s_rec_prims; *map = s_rec_map;
            std::memcpy(segs, s_rec_seg, s_rec_nseg * sizeof(MgsGpuvRecSeg)); *nseg = s_rec_nseg;
            ok = 1;
        } else { std::free(v); std::free(ix); }
    }
    s_rec_vtx.clear(); s_rec_idx.clear(); s_rec_prims = 0; s_rec_nvtx = 0; s_rec_nseg = 0; s_rec_seg_first = true;
    return ok;
}

int mgs_gpu_gpuv_prim(const MgsGpuvPrim* p)
{
    PartT _pt(0);
    MGS_STEP("gpu gpuv_prim: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    /* Fase 37: with explicit indices (a replayed shadow block, p->idx) the triangle count is n_idx / 3 */
    const unsigned ntris = !p ? 0u : p->idx ? ((p->n_idx >= 3u && p->n_idx % 3u == 0u && p->n_idx <= kGvMaxIdx) ? p->n_idx / 3u : 0u)
                                            : gpuv_tri_count(p->prim, p->n);
    const bool rawp = p && p->raw != nullptr;   /* Fase 30g-3 */
    if (rawp && s_gr_vtx.empty() && !mgs_raster_gpuv_raw_broken) {   /* Fase 37: no RAW staging: later primitives take the CPU decode */
        std::fprintf(stderr, "[gpuv] the RAW staging is empty: CPU vertex decode from here on\n");
        mgs_raster_gpuv_raw_broken = 1;
    }
    if (!p || !s_context || !s_mtx || !p->state || !p->state->gpuv || !p->binds || !p->hdr ||
        !p->xf_img || (p->xf_words != 256u && p->xf_words != GPUV_XF_WORDS) ||
        (!p->pack && !rawp) || !ntris || p->n > kGvMaxVerts || s_gv_vtx.empty() || s_gv_idx.empty() ||
        (rawp && (p->state->gpuv != MGS_GPUV_RAW || s_gr_vtx.empty() || !p->raw->desc || !p->raw->vsize ||
                  uint64_t(p->n) * p->raw->vsize > MGS_GPUV_RAW_VTX_BYTES)) ||
        uint64_t(p->n) * mgs_gpuv_stride(p->state->gpuv) > s_gv_vtx.size()) {
        MGS_DROP_ADD(GPU_NO_CONTEXT, ntris);
        return 0;
    }
    MGS_STEP("gpu gpuv_prim");
    uint64_t _t121 = f123_ns();   /* Fase 121: split of the gpuv_prim time */
    const uint64_t key = p->tev ? p->tev_key : 0;
    const uint32_t entry = gpuv_mtx_entry(p->xf_img, p->xf_words, p->xf_gen);   /* FIRST: may flush */
    f101_add(10, _t121);
    const bool lit = rawp || (p->state->gpuv & MGS_GPUV_LIT) != 0;   /* Fase 30g-3: the RAW output map is per batch too */
    const unsigned stride = mgs_gpuv_stride(p->state->gpuv);
    /* batch_open closes any different batch (an MgsGpuVertex one too: the gpuv byte differs in the state compare);
     * a gpuv batch it has just started is the one with s_gv_open == false. */
    batch_open(p->binds, p->state, p->tev, key);
    if (s_gv_open && p->hdr_gen != s_gv_hdr_gen) {
        if (std::memcmp(s_gv_hdr, p->hdr, 64) != 0) {
            ++s_gv.fl_hdr; mgs_gpu_batch_flush(); batch_open(p->binds, p->state, p->tev, key);
        } else s_gv_hdr_gen = p->hdr_gen;
    }
    if (s_gv_open && lit && p->map != s_gv_map) {   /* Fase 30g-2: the output map is per batch (uniform block 4) */
        ++s_gv.fl_map; mgs_gpu_batch_flush(); batch_open(p->binds, p->state, p->tev, key);
    }
    if (s_gv_open && (s_gv_nvtx + p->n > kGvMaxVerts || s_gv_vbytes + uint64_t(p->n) * stride > s_gv_vtx.size() ||
                      s_gv_nidx + (p->idx ? p->n_idx : 3u * p->n) > kGvMaxIdx)) {   /* Fase 37: the index space too */
        ++s_gv.fl_full; mgs_gpu_batch_flush(); batch_open(p->binds, p->state, p->tev, key);
    }
    uint64_t aneed = 0;
    if (rawp) {
        for (unsigned a = 0; a < 12u; ++a)
            if (p->raw->arr_mask & (1u << a)) {
                const MgsGpuvRawArr& Z = p->raw->arr[a];
                aneed += (uint64_t(Z.bytes) + 15u) & ~uint64_t(15u);
                /* Fase 48: a window outside the wrapped block (cannot happen with guest_ptr) is refused BEFORE anything is staged */
                if (s_zc_base && (Z.src < s_zc_base || uint64_t(Z.src - s_zc_base) + Z.bytes + 16u > s_zc_len)) {
                    MGS_DROP_ADD(GPU_NO_CONTEXT, ntris); return 0;
                }
            }
        if (s_zc_base) aneed = 0;   /* Fase 48: nothing is copied, the window limit stays in raster.c */
        if (aneed > MGS_GPUV_RAW_ARR_BYTES) { MGS_DROP_ADD(GPU_NO_CONTEXT, ntris); return 0; }
        if (s_gv_open && (uint64_t(s_gr_vbytes) + uint64_t(p->n) * p->raw->vsize > MGS_GPUV_RAW_VTX_BYTES ||
                          s_gr_abytes + aneed > MGS_GPUV_RAW_ARR_BYTES || s_gr_nrec >= MGS_GPUV_RAW_RECS)) {
            ++s_gv.fl_full; ++s_gr.fl_full; mgs_gpu_batch_flush(); batch_open(p->binds, p->state, p->tev, key);
        }
    }
    if (!s_gv_open) {   /* a new gpuv batch (batch_open just started it) */
        s_gr_vbytes = s_gr_abytes = s_gr_nrec = 0; s_gr_nwin = s_gr_wnext = 0; zc_reset();   /* Fase 30g-3, 48, 49 */
        s_gv_open = true; s_gv_nvtx = 0; s_gv_nidx = 0; s_gv_vbytes = 0;
        s_gv_stride = stride;
        std::memcpy(s_gv_hdr, p->hdr, 64); s_gv_hdr_gen = p->hdr_gen;
        s_gv_map = lit ? p->map : 0u;   /* Fase 30g-2 */
        std::memcpy(&s_gv_hdr[16], &s_gv_map, 4); s_gv_hdr[17] = s_gv_hdr[18] = s_gv_hdr[19] = 0.0f;
    }
    f101_add(11, _t121);
    if (rawp) {   /* Fase 30g-3: record, stream bytes, array windows; one record index per vertex in the vertex staging */
        const MgsGpuvRaw* R = p->raw;
        /* Fase 49 A1: the record is built on the stack; when it equals the previous one of this batch the slot is shared
         * (config/no_gpuv_rec_dedup: build it in its own slot, as before). */
        const bool dedup = s_f49.rec_dedup;
        uint32_t tmp[GPUV_RAW_REC_WORDS];
        uint32_t* w = dedup ? tmp : s_gr_rec.data() + size_t(s_gr_nrec) * GPUV_RAW_REC_WORDS;
        uint32_t rec = 0;
        gpuv_raw_rec_fill(w, R->desc, entry, R->cpa, R->cpb, s_gr_vbytes - s_gv_nvtx * R->vsize);
        std::memcpy(s_gr_vtx.data() + s_gr_vbytes, R->vtx, size_t(p->n) * R->vsize);
        s_gr_vbytes += p->n * R->vsize;
        for (unsigned a = 0; a < 12u; ++a) {
            if (!(R->arr_mask & (1u << a))) continue;
            const MgsGpuvRawArr& A = R->arr[a];
            if (s_zc_base) {   /* Fase 48: the record points straight into the guest block; the range is cleaned at the flush */
                const uint64_t off = uint64_t(A.src - s_zc_base);   /* inside the block: checked before the record was made */
                gpuv_raw_rec_arr(w, a, uint32_t(off), A.rel_lo, A.stride);
                zc_add(a, off, off + A.bytes + 4u);   /* +4: the shader reads whole words; Fase 49 A3: merged on insertion */
                continue;
            }
            const uint32_t lo = A.glo; const uint64_t hi = uint64_t(A.glo) + A.bytes;   /* Fase 37: no uint32 wrap */
            uint32_t at = UINT32_MAX;
            for (unsigned k = 0; k < s_gr_nwin; ++k)
                if (lo >= s_gr_win[k].lo && hi <= s_gr_win[k].hi) { at = s_gr_win[k].at + (lo - s_gr_win[k].lo); break; }
            if (at != UINT32_MAX) ++s_gr.win_reuse;
            else {
                at = s_gr_abytes;
                std::memcpy(s_gr_arr.data() + at, A.src, A.bytes);
                s_gr_abytes = (at + A.bytes + 15u) & ~15u;
                s_gr_win[s_gr_wnext] = GrWin{lo, at, hi};
                s_gr_wnext = (s_gr_wnext + 1u) & 7u;
                if (s_gr_nwin < 8u) ++s_gr_nwin;
                ++s_gr.win_copy; s_gr.arr_bytes += A.bytes;
            }
            gpuv_raw_rec_arr(w, a, at, A.rel_lo, A.stride);
        }
        if (!dedup) rec = s_gr_nrec++;
        else if (s_gr_nrec > 0 && std::memcmp(tmp, s_gr_rec.data() + size_t(s_gr_nrec - 1u) * GPUV_RAW_REC_WORDS,
                                              GPUV_RAW_REC_WORDS * 4u) == 0) { rec = s_gr_nrec - 1u; ++s_f49c.rec_dedup; }
        else {
            rec = s_gr_nrec++;
            std::memcpy(s_gr_rec.data() + size_t(rec) * GPUV_RAW_REC_WORDS, tmp, GPUV_RAW_REC_WORDS * 4u);
        }
        uint8_t* side = s_gv_vtx.data() + s_gv_vbytes;
        for (unsigned i = 0; i < p->n; ++i) std::memcpy(side + 4u * i, &rec, 4);
        ++s_gr.recs; s_gr.vtx_bytes += uint64_t(p->n) * R->vsize;
    } else p->pack(p->user, s_gv_vtx.data() + s_gv_vbytes, entry, s_gv_stride);
    f101_add(12, _t121);
    if (s_rec_on && !s_rec_bad) {   /* Fase 37: copy this prim's packed bytes and indices (config/shadow_cache) */
        if (rawp || p->idx || !(p->state->gpuv & MGS_GPUV_LIT)) s_rec_bad = true;
        else if (s_rec_prims == 0u) {
            s_rec_gpuv = p->state->gpuv; s_rec_entry = entry; s_rec_stride = s_gv_stride; s_rec_map = p->map;
        } else if (s_rec_gpuv != p->state->gpuv || s_rec_stride != s_gv_stride)
            s_rec_bad = true;
        if (!s_rec_bad) {   /* Fase 37c: entry and map are compared with the first prim of the SEGMENT */
            if (s_rec_seg_first) {
                s_rec_seg_v0 = s_rec_nvtx; s_rec_seg_i0 = unsigned(s_rec_idx.size()); s_rec_seg_p0 = s_rec_prims;
                s_rec_seg_map = p->map; s_rec_seg_entry = entry; s_rec_seg_first = false;
                if (s_rec_nseg >= MGS_GPUV_REC_SEGS) s_rec_bad = true;
            } else if (s_rec_seg_entry != entry || s_rec_seg_map != p->map) s_rec_bad = true;
        }
        if (!s_rec_bad && (uint64_t(s_rec_nvtx - s_rec_seg_v0) + p->n > 65535u ||
                           s_rec_vtx.size() + uint64_t(p->n) * s_gv_stride > (4u << 20)))
            s_rec_bad = true;
        if (!s_rec_bad) {
            try {
                const size_t o = s_rec_idx.size(), v0 = s_rec_vtx.size();
                s_rec_vtx.resize(v0 + size_t(p->n) * s_gv_stride);
                std::memcpy(s_rec_vtx.data() + v0, s_gv_vtx.data() + s_gv_vbytes, size_t(p->n) * s_gv_stride);
                s_rec_idx.resize(o + size_t(3u) * p->n);
                s_rec_idx.resize(o + gpuv_indices(p->prim, p->n, s_rec_nvtx - s_rec_seg_v0, s_rec_idx.data() + o));
                s_rec_nvtx += p->n; ++s_rec_prims;
            } catch (...) { s_rec_bad = true; }
        }
    }
    s_gv_nidx += p->idx ? copy_idx_block(p->idx, p->n_idx, s_gv_nvtx, s_gv_idx.data() + s_gv_nidx)
                        : gpuv_indices(p->prim, p->n, s_gv_nvtx, s_gv_idx.data() + s_gv_nidx);
    s_gv_nvtx += p->n;
    s_gv_vbytes += uint64_t(p->n) * s_gv_stride;
    f101_add(13, _t121);
    return 1;
}

void mgs_gpu_gpuv_stats(uint64_t* o)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    for (unsigned i = 0; i < 16u; ++i) o[i] = 0;
    o[0] = s_gv.batches; o[1] = s_gv.draws; o[2] = s_gv.lost; o[3] = s_gv.fl_state; o[4] = s_gv.fl_hdr;
    o[5] = s_gv.fl_full; o[6] = s_gv.fl_mtx; o[7] = s_gv.versions; o[8] = s_gv.seg_adv;
    o[9] = s_gv.mtx_wait_ns; o[10] = s_gv.vtx_bytes; o[11] = s_gv.idx_bytes;
    o[12] = s_gv.fl_map; o[13] = s_gv.dedup; o[14] = s_gv.xf_bytes;   /* Fase 30g-2 */
}

void mgs_gpu_batch_flush(void)
{
    PartT _pt(1);
    MGS_STEP("gpu batch_flush: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (s_gv_open) { gpuv_flush(); return; }   /* Fase 30g-1 */
    if (!s_context || s_batch.empty()) {
        s_batch.clear(); s_batch_has = false;
        s_xf_used = 0; ++s_xf_serial;   /* Fase 27 */
        return;
    }
    MGS_STEP("gpu batch_flush: draw_keyed");
    s_draw_sc = s_batch_sc;   /* Fase 14 */
    /* Fase 27: a GPU-transform batch hands its uniform block (header + palette) to draw_keyed. */
    const bool xf_batch = s_batch_state.xf_gpu != 0;
    s_draw_xf = xf_batch ? s_xf_ubo : nullptr;
    s_draw_xf_used = s_xf_used;
    if (xf_batch) ++mgs_raster_xf_batches_gpu; else ++mgs_raster_xf_batches_cpu;
    const uint64_t spec_before = s_spec_draws;
    const int drawn = draw_keyed(s_batch.data(), unsigned(s_batch.size()), s_batch_tex.data(),
                   s_batch_smp.data(), s_batch_state,
                   s_batch_tev_has ? &s_batch_tev : nullptr);
    s_draw_sc = nullptr;
    s_draw_xf = nullptr;
    s_xf_used = 0; ++s_xf_serial;   /* Fase 27: the next batch starts an empty palette */
    /* Fase 20: is this the constant-black batch the [holes] detector looks for? */
    s_holes.cand = drawn && !s_dl_draw_empty && holes_black_batch();
    if (s_holes.cand) {
        std::memcpy(s_holes.cand_sc, s_batch_sc, sizeof s_holes.cand_sc);
        s_holes.cand_tris = unsigned(s_batch.size() / 3);
    }
    if (s_dl_xfb_left > 0) {   /* Fase 16 */
        dl_batch(drawn, s_spec_draws != spec_before);
        if (s_dl_dict.size() > kDlMax) dl_finish("dictionary size limit");
    }
    if (drawn) {
        s_tris += s_batch.size() / 3; ++s_flushes;
    } else {
        MGS_DROP_ADD(GPU_BATCH_TRIS, s_batch.size() / 3);   /* Fase 8: whole batch lost */
    }
    s_batch.clear(); s_batch_has = false;
    s_batch_tex = {}; s_batch_smp = {};
    if (++s_since_submit >= kSubmitEvery) {
        s_since_submit = 0;
        execute_pending();
    }
}

void mgs_gpu_submit(void)
{
    PartT _pt(3);
    std::lock_guard<std::recursive_mutex> g(s_lock);
    mgs_gpu_batch_flush(); s_since_submit = 0; execute_pending();
}

/* Fase 18: every 5 s while one of its switches is on, or when a batch with an
 * empty clamped scissor turned up (that one is worth a line in any run). */
static void f18_tick()
{
    static uint64_t last = 0, last_empty = 0;
    const DbgSwitches& D = dbg();
    (void)last_empty;   /* Fase 19: every 5 s in every run, the persistent table is the default */
    if (!D.stats) return;   /* Fase 21: the line is printed only with config/dbg_stats */
    const uint64_t t = now_ns();
    if (t - last < 5000000000ull) return;
    last = t; last_empty = s_sc_empty_batches;
    uint64_t e[6] = {};
    lmnx::gfx::estadoFase18(e);
    std::fprintf(stderr, "[fase18] 5s empty-scissor batches=%llu skipped=%llu | descriptors: persistent images=%llu "
                 "entries written=%llu draws on a table of their own=%llu barriers before a bind=%llu | never-free: %s "
                 "%llu MiB %llu allocations, tables kept=%llu | tev evictions refused=%llu | fase19: barriers after a table write=%llu "
                 "render-target read barriers=%llu (all totals)\n",
                 (unsigned long long)s_sc_empty_batches, (unsigned long long)s_sc_empty_skipped,
                 (unsigned long long)e[0], (unsigned long long)e[1], (unsigned long long)e[2], (unsigned long long)e[4],
                 s_nf.armed ? "ARMED" : s_nf.dead ? "exhausted" : D.never_free ? "waiting for the capture" : "off",
                 (unsigned long long)(s_nf.total >> 20), (unsigned long long)s_nf.allocs, (unsigned long long)e[3],
                 (unsigned long long)s_spec_evict_refused, (unsigned long long)e[5],
                 (unsigned long long)plume::Deko3DRtReadSyncs());
}

void mgs_gpu_begin_frame(uint32_t clear_argb, int do_clear)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context) return;
    spec_tick();
    f18_tick();
    holes_tick();   /* Fase 20 */
    mgs_gpu_batch_flush();
    if (do_clear) mgs_gpu_clear(clear_argb);
    mgs_gpu_submit();
    /* A frame boundary: the next frame writes the next ring segment, after
     * the frame that used it two frames ago has finished on the GPU. */
    try { ring_advance(); }
    catch (const std::exception& e) { std::fprintf(stderr, "[gpu/deko3d] frame: %s\n", e.what()); }
}

int mgs_gpu_read_back(uint32_t* argb, unsigned width, unsigned height, unsigned stride)
{ return mgs_gpu_read_back_rect(argb, 0, 0, width, height, stride); }

int mgs_gpu_read_back_rect(uint32_t* argb, unsigned x, unsigned y,
                           unsigned width, unsigned height, unsigned stride)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !argb || x >= s_w || y >= s_h) return 0;
    width = std::min(width, s_w - x); height = std::min(height, s_h - y);
    if (!width || !height) return 0;
    mgs_gpu_batch_flush();
    try { readback(argb, x, y, width, height, stride); return 1; }
    catch (const std::exception& e) { std::fprintf(stderr, "[gpu/deko3d] readback: %s\n", e.what()); return 0; }
}

int mgs_gpu_copy_efb(unsigned x, unsigned y, unsigned w, unsigned h,
                     unsigned fmt, int half, int intensity,
                     uint32_t dest, uint64_t key)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !key || !dest || x >= s_w || y >= s_h || !w || !h) return 0;
    w = std::min(w, s_w - x); h = std::min(h, s_h - y);
    const unsigned ow = half ? std::max(1u, w / 2) : w;
    const unsigned oh = half ? std::max(1u, h / 2) : h;
    RefPipeline pipe = copy_pipeline((fmt & MGS_GPU_COPY_DEPTH) != 0);   /* Fase 13 */
    if (!pipe) return 0;
    mgs_gpu_batch_flush();
    try {
        /* The destination's own texture, reused while the size holds. */
        CopySlot* slot = nullptr;
        for (auto& c : s_copy_slots) if (c.texture && c.dest == dest) { slot = &c; break; }
        if (!slot) {
            for (auto& c : s_copy_slots) if (!c.texture) { slot = &c; break; }
            if (!slot) {
                slot = &s_copy_slots[0];
                for (auto& c : s_copy_slots) if (c.used < slot->used) slot = &c;
            }
            *slot = CopySlot{};
        }
        if (!slot->texture || slot->w != ow || slot->h != oh) {
            slot->texture = s_context->crearTextura(RenderTextureDesc::ColorTarget(
                ow, oh, RenderFormat::R8G8B8A8_UNORM));
            slot->w = ow; slot->h = oh;
        }
        slot->dest = dest; slot->key = key; slot->used = ++s_texture_clock;

        CopyParams params{};
        params.box[0] = int32_t(x); params.box[1] = int32_t(y);
        params.box[2] = int32_t(ow); params.box[3] = int32_t(oh);
        params.mode[0] = int32_t(fmt & 0xFu); params.mode[1] = half ? 1 : 0;
        params.mode[2] = intensity ? 1 : 0;
        params.mode[3] = (fmt & MGS_GPU_COPY_NO_ALPHA) ? 1 : 0;   /* Fase 11 */
        RefBuffer mem;
        uint64_t at = 0;
        {   /* Fase 17/18: the ring, a buffer of its own or the never-free pool */
            uint8_t* cpu = data_alloc(sizeof params, mem, at);
            if (!cpu) return 0;
            std::memcpy(cpu, &params, sizeof params);
            data_publish(mem, at, sizeof params);
        }

        Dibujo draw{};
        draw.pipeline = pipe;
        draw.cantidad = 3;
        draw.uniformes.push_back(EnlaceBuffer{mem, 3, at, uint32_t(sizeof params)});
        /* Fase 12: a depth copy samples the depth target (D32F) instead. */
        draw.texturas[0] = Muestreo{(fmt & MGS_GPU_COPY_DEPTH) ? s_depth : s_colour,
                                    s_point_clamp};
        if (fmt & MGS_GPU_COPY_DEPTH) ++s_depth_copies;
        rs_foreign();   /* Fase 21: the copy pass is a draw of its own */
        Paso pass{};
        pass.colores.push_back(slot->texture);
        pass.comandos.emplace_back(std::move(draw));
        s_pending.operaciones.emplace_back(std::move(pass));
        ++s_passes; ++s_copies;
        if (s_dl_xfb_left > 0)   /* Fase 16 */
            dl_printf("COPY dest=0x%08X fmt=%u box=%u,%u %ux%u -> %ux%u half=%d depth=%d noalpha=%d key=%llX\n",
                      unsigned(dest), unsigned(fmt & 0xFu), x, y, w, h, ow, oh, half ? 1 : 0,
                      (fmt & MGS_GPU_COPY_DEPTH) ? 1 : 0, (fmt & MGS_GPU_COPY_NO_ALPHA) ? 1 : 0,
                      (unsigned long long)(key & 0xFFFFFFFFFFull));
        holes_after_copy(slot->texture, x, y, w, h, fmt, half, dest);   /* Fase 20 */
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] EFB copy: %s\n", e.what()); return 0;
    }
}

int mgs_gpu_copy_to_texture(unsigned x, unsigned y, unsigned width,
                            unsigned height, uint64_t key)
{
    /* The old RGBA8-only entry, kept for its callers: an RGBA8 copy
     * filed by key alone. */
    return mgs_gpu_copy_efb(x, y, width, height, 0x6u, 0, 0,
                            uint32_t(key ^ (key >> 32)) | 1u, key);
}

/* Fase 35: palette conversion of a GPU-only EFB copy (gpu.h). */
int mgs_gpu_efb_palette(uint64_t src_key, uint64_t out_key, unsigned copy_fmt, unsigned tex_fmt,
                        unsigned w, unsigned h, const uint32_t* pal_argb, unsigned entries)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    struct NsAdd { uint64_t t0 = now_ns(); ~NsAdd() { s_pal_ns += now_ns() - t0; } } ns_add;
    if (!s_context || !src_key || !out_key || !pal_argb || !w || !h || entries > 256u) { ++s_pal_fail; return 0; }
    CopySlot* src = nullptr;
    for (auto& c : s_copy_slots) if (c.texture && c.key == src_key) { src = &c; break; }
    if (!src || src->w != w || src->h != h) { ++s_pal_fail; return 0; }
    RefPipeline pipe = pal_pipeline();
    if (!pipe) { ++s_pal_fail; return 0; }
    mgs_gpu_batch_flush();   /* same as a copy: the pass goes before the batch that samples it */
    try {
        PalSlot* slot = nullptr;
        for (auto& p : s_pal_slots) if (p.texture && p.key == out_key) { slot = &p; break; }   /* same copy + palette */
        if (!slot) {
            for (auto& p : s_pal_slots) if (!p.texture) { slot = &p; break; }
            if (!slot) {
                slot = &s_pal_slots[0];
                for (auto& p : s_pal_slots) if (p.used < slot->used) slot = &p;   /* LRU by key */
                ++s_pal_evict;
            }
            slot->key = 0;   /* not claimed until the pass is queued */
        }
        if (!slot->texture || slot->w != w || slot->h != h) {
            slot->texture = s_context->crearTextura(RenderTextureDesc::ColorTarget(w, h, RenderFormat::R8G8B8A8_UNORM));
            slot->w = w; slot->h = h;
            slot->key = 0;
        }
        PalParams pp{};
        pp.mode[0] = int32_t(copy_fmt & 0xFu); pp.mode[1] = (tex_fmt == 0x8u) ? 4 : 8;
        pp.mode[2] = int32_t(w); pp.mode[3] = int32_t(h);
        for (unsigned i = 0; i < entries; ++i) {
            const uint32_t c = pal_argb[i];   /* 0xAARRGGBB -> r | g<<8 | b<<16 | a<<24 (as stage_texture) */
            pp.pal[i] = ((c >> 16) & 0xFFu) | (c & 0xFF00u) | ((c & 0xFFu) << 16) | (c & 0xFF000000u);
        }
        RefBuffer mem;
        uint64_t at = 0;
        uint8_t* cpu = data_alloc(sizeof pp, mem, at);
        if (!cpu) { ++s_pal_fail; return 0; }
        std::memcpy(cpu, &pp, sizeof pp);
        data_publish(mem, at, sizeof pp);
        Dibujo draw{};
        draw.pipeline = pipe;
        draw.cantidad = 3;
        draw.uniformes.push_back(EnlaceBuffer{mem, 3, at, uint32_t(sizeof pp)});
        draw.texturas[0] = Muestreo{src->texture, s_point_clamp};
        rs_foreign();
        Paso pass{};
        pass.colores.push_back(slot->texture);
        pass.comandos.emplace_back(std::move(draw));
        s_pending.operaciones.emplace_back(std::move(pass));
        slot->dest = src->dest; slot->fmt = tex_fmt; slot->key = out_key; slot->used = ++s_texture_clock;   /* commit */
        ++s_passes; ++s_pal_conv;
        if (s_dl_xfb_left > 0)
            dl_printf("PALCONV dest=0x%08X copy-fmt=%u as fmt=0x%X %ux%u entries=%u src=%llX -> key=%llX\n",
                      unsigned(src->dest), copy_fmt, tex_fmt, w, h, entries,
                      (unsigned long long)(src_key & 0xFFFFFFFFFFull), (unsigned long long)(out_key & 0xFFFFFFFFFFull));
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[efbpal] GPU conversion: %s\n", e.what());
        ++s_pal_fail;
        return 0;
    }
}

void mgs_gpu_efbpal_stats(uint64_t* c, uint64_t* f, uint64_t* h, uint64_t* e, uint64_t* ns)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (c) *c = s_pal_conv;
    if (f) *f = s_pal_fail;
    if (h) *h = s_pal_hits;
    if (e) *e = s_pal_evict;
    if (ns) *ns = s_pal_ns;
}

uint64_t mgs_gpu_copies(void) { return s_copies; }

/* Fase 7: newest finished ring entry for `dest`, -1 if none. s_xfb_mu held. */
static int xfb_latest_for(uint32_t dest)
{
    int best = -1;
    for (unsigned i = 0; i < kXfbSlots; ++i) {
        const XfbSlot& s = s_xfb_slots[i];
        if (s.texture && s.serial && s.dest == dest && (best < 0 || s.serial > s_xfb_slots[best].serial))
            best = int(i);
    }
    return best;
}

/* config/xfb_legacy (or MGS_XFB_LEGACY): the old "latest slot for the current
 * VI address, overwritten in place" behaviour, for A/B. Read once. */
static bool xfb_legacy_mode()
{
    if (s_xfb_legacy < 0) {
        s_xfb_legacy = (file_exists("sdmc:/switch/MGSTTS/config/xfb_legacy") ||
                        std::getenv("MGS_XFB_LEGACY")) ? 1 : 0;
        std::fprintf(stderr, "[present] XFB ordering: %s (config/xfb_legacy = old latest-slot-for-VI-address)\n",
                     s_xfb_legacy ? "LEGACY" : "serial ring");
    }
    return s_xfb_legacy == 1;
}

/* FASE 137: mini video window GIF/LOW modes. The window's rectangle of the EFB is copied into a small texture on the frames
 * the game draws it, and copied back over the EFB on the frames its channel is skipped, right before the XFB copy. Two
 * GPU copies of ~126x110 pixels each; no extra draw, no CPU work. GX worker thread (the same one that runs the copies). */
static constexpr unsigned kCwSlots = 16;   // FASE 140: back to 16
static RefTextura s_cw_tex[kCwSlots];

extern "C" int mgs_gpu_cw_capture(unsigned slot, unsigned x, unsigned y, unsigned w, unsigned h)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || slot >= kCwSlots || x >= s_w || y >= s_h || !w || !h) return 0;
    w = std::min(w, s_w - x); h = std::min(h, s_h - y);
    mgs_gpu_batch_flush();
    try {
        RefTextura& t = s_cw_tex[slot];
        if (!t || t->descripcion.width != w || t->descripcion.height != h)
            t = s_context->crearTextura(RenderTextureDesc::Texture2D(w, h, 1, RenderFormat::R8G8B8A8_UNORM));
        s_pending.operaciones.emplace_back(Copia{s_colour, t, x, y, w, h, 0, 0});
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] cw capture: %s\n", e.what()); return 0;
    }
}

extern "C" int mgs_gpu_cw_replay(unsigned slot, unsigned x, unsigned y, unsigned w, unsigned h)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || slot >= kCwSlots || x >= s_w || y >= s_h || !w || !h) return 0;
    w = std::min(w, s_w - x); h = std::min(h, s_h - y);
    RefTextura& t = s_cw_tex[slot];
    if (!t || t->descripcion.width != w || t->descripcion.height != h) return 0;
    mgs_gpu_batch_flush();
    try {
        s_pending.operaciones.emplace_back(Copia{t, s_colour, 0, 0, w, h, x, y});
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] cw replay: %s\n", e.what()); return 0;
    }
}

int mgs_gpu_copy_xfb(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t dest)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window || !dest || x >= s_w || y >= s_h || !w || !h) return 0;
    w = std::min(w, s_w - x); h = std::min(h, s_h - y);
    dest &= ~0xFFFu;
    mgs_gpu_batch_flush();
    try {
        const bool legacy = xfb_legacy_mode();
        int idx = -1;
        RefTextura tex;
        {   /* Pick the entry. It gets serial 0 while it is written, so the
             * presenter can never show it half-updated. */
            std::lock_guard<std::mutex> xg(s_xfb_mu);
            if (legacy) {
                for (unsigned i = 0; i < kXfbSlots; ++i)
                    if (s_xfb_slots[i].texture && s_xfb_slots[i].dest == dest) { idx = int(i); break; }
            }
            if (idx < 0)
                for (unsigned i = 0; i < kXfbSlots; ++i) if (!s_xfb_slots[i].texture) { idx = int(i); break; }
            if (idx < 0) {
                /* Oldest entry that is neither on screen nor the one the game bound. */
                for (unsigned i = 0; i < kXfbSlots; ++i) {
                    const XfbSlot& c = s_xfb_slots[i];
                    if (!legacy && (int(i) == s_xfb_shown_idx ||
                                    (s_xfb_bound && c.serial == s_xfb_bound))) continue;
                    if (idx < 0 || c.used < s_xfb_slots[idx].used) idx = int(i);
                }
                if (idx < 0) idx = 0;
            }
            XfbSlot& s = s_xfb_slots[idx];
            if (s_xfb_bound && s.serial == s_xfb_bound) s_xfb_bound = 0;
            s.serial = 0;
            tex = s.texture;
        }
        if (!tex || tex->descripcion.width != w || tex->descripcion.height != h)
            tex = s_context->crearTextura(RenderTextureDesc::Texture2D(
                w, h, 1, RenderFormat::R8G8B8A8_UNORM));
        s_pending.operaciones.emplace_back(Copia{s_colour, tex, x, y, w, h, 0, 0});
        ++s_copies;
        /* Submitted now: the presenter thread queues its present after it. */
        s_since_submit = 0;
        execute_pending();
        {   /* Submitted: the copy is complete and gets the next serial. */
            std::lock_guard<std::mutex> xg(s_xfb_mu);
            XfbSlot& s = s_xfb_slots[idx];
            s.texture = tex; s.w = w; s.h = h; s.dest = dest;
            s.used = ++s_texture_clock;
            s.serial = ++s_xfb_serial;
        }
        if (s_dl_xfb_left > 0) {   /* Fase 16: a frame of the draw list ends here */
            dl_printf("XFB serial=%llu dest=0x%08X box=%u,%u %ux%u (frame %u of the list, %u batches so far)\n",
                      (unsigned long long)s_xfb_serial, unsigned(dest), x, y, w, h, s_dl_frame, s_dl_batch);
            ++s_dl_frame;
            dl_frame_done();   /* Fase 17: rolling */
            /* Fase 17: written once the burst has its presented pictures (or
             * was closed); the frames they show are among the kept ones. */
            if (s_cap_left.load() <= 0) { s_dl_xfb_left = 1; dl_finish("burst collected"); }
            else if (--s_dl_xfb_left == 0) { s_dl_xfb_left = 1; dl_finish("frame limit"); }
            else dl_printf("FRAME %u begins\n", s_dl_frame);
        }
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] XFB copy: %s\n", e.what()); return 0;
    }
}

/* Fase 7: the game pointed VI at `dest` (game thread when the flip is seen,
 * or the GX worker at a retrace mark). Binds the newest finished copy into
 * that address as "what to show". Takes only s_xfb_mu, never s_lock. */
void mgs_gpu_xfb_bind(uint32_t dest)
{
    std::lock_guard<std::mutex> xg(s_xfb_mu);
    dest &= ~0xFFFu;
    int i = xfb_latest_for(dest);
    s_xfb_bound = i < 0 ? 0 : s_xfb_slots[i].serial;
    s_xfb_bound_dest = dest;
}

/* Fase 11: the key a draw binds to sample the newest finished XFB copy into
 * `dest` (GX worker, texture path). Only s_xfb_mu, like the bind above. The
 * copy is the EFB picture as RGBA8, so only a lookup of the copy's own
 * width x height is answered. */
uint64_t mgs_gpu_xfb_tex_key(uint32_t dest, unsigned w, unsigned h)
{
    std::lock_guard<std::mutex> xg(s_xfb_mu);
    int i = xfb_latest_for(dest & ~0xFFFu);
    if (i < 0) return 0;
    const XfbSlot& s = s_xfb_slots[i];
    if (s.w != w || s.h != h || s.serial >= (1ull << 40)) return 0;
    return kXfbKeyTag | s.serial;
}

uint64_t mgs_gpu_xfb_tex_misses(void) { return s_xfb_tex_misses; }
uint64_t mgs_gpu_depth_copies(void) { return s_depth_copies; }

/* Fase 14: see gpu.h. Called by the rasteriser (render thread) before each
 * triangle; batch_tri compares it under s_lock on the same thread. */
int mgs_gpu_scissor_on(void)
{
    if (s_sc_cfg < 0) {
        int off = std::getenv("MGS_NO_GPU_SCISSOR") != nullptr;
        if (FILE* f = std::fopen("sdmc:/switch/MGSTTS/config/no_gpu_scissor", "rb")) { std::fclose(f); off = 1; }
        s_sc_cfg = !off;
        std::fprintf(stderr, "[scissor] GX scissor on the GPU path: %s (config/no_gpu_scissor or MGS_NO_GPU_SCISSOR = off; "
                             "off = only triangles wholly outside the box are dropped, the rest are drawn uncut)\n",
                     s_sc_cfg ? "on" : "OFF");
    }
    return s_sc_cfg;
}

void mgs_gpu_set_scissor(int x0, int y0, int x1, int y1)
{
    if (!mgs_gpu_scissor_on()) { x0 = y0 = 0; x1 = y1 = 0x7FFF; }
    s_sc_req[0] = x0; s_sc_req[1] = y0; s_sc_req[2] = x1; s_sc_req[3] = y1;
}

void mgs_gpu_scissor_stats(uint64_t* cut_batches, uint64_t* commands)
{
    if (cut_batches) *cut_batches = s_sc_cut_batches;
    if (commands) *commands = s_sc_commands;
}

/* ==== Fase 7b: burst capture (L3 + R3). Guarded by s_lock. ================= */
struct CapItem { std::vector<uint32_t> px; unsigned w = 0, h = 0; uint64_t serial = 0; uint32_t dest = 0;
                 int kind = 0; char tag[12] = {}; };
/* Fase 8: the items are guarded by s_cap_mu (a leaf lock, never held with anything else), so the watchdog thread can collect
 * them without s_lock and nothing ever waits for presents on the presenter's own thread. */
static std::vector<CapItem> s_cap_items;
static std::mutex s_cap_mu;

static bool cap_read(const RefTextura& t, CapItem& it)
{
    if (!t) return false;
    const unsigned tw = t->descripcion.width, th = t->descripcion.height;
    if (!tw || !th) return false;
    it.px.assign(size_t(tw) * th, 0u);
    uint32_t* argb = it.px.data();
    try {
        Paquete pk;
        pk.operaciones.emplace_back(Lectura{t, 0, 0, tw, th,
            [=](std::span<const uint8_t> rgba) {
                if (rgba.size() < size_t(tw) * th * 4) return;
                for (size_t k = 0; k < size_t(tw) * th; ++k)
                    argb[k] = 0xFF000000u | uint32_t(rgba[k * 4 + 0]) << 16 |
                              uint32_t(rgba[k * 4 + 1]) << 8 | rgba[k * 4 + 2];
            }, FormatoLectura::Lineal});
        ejecutar_sync(pk);
        it.w = tw; it.h = th;
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] burst capture: %s\n", e.what()); return false;
    }
}

/* Fase 16: one texture read back twice over, colour (alpha forced opaque) and
 * alpha alone as grey, for the EFB-copy textures the game samples. */
static bool cap_read_alpha(const RefTextura& t, CapItem& rgb, CapItem& alpha)
{
    if (!t) return false;
    const unsigned tw = t->descripcion.width, th = t->descripcion.height;
    if (!tw || !th) return false;
    rgb.px.assign(size_t(tw) * th, 0u);
    alpha.px.assign(size_t(tw) * th, 0u);
    uint32_t* c = rgb.px.data();
    uint32_t* a = alpha.px.data();
    try {
        Paquete pk;
        pk.operaciones.emplace_back(Lectura{t, 0, 0, tw, th,
            [=](std::span<const uint8_t> rgba) {
                if (rgba.size() < size_t(tw) * th * 4) return;
                for (size_t k = 0; k < size_t(tw) * th; ++k) {
                    c[k] = 0xFF000000u | uint32_t(rgba[k * 4 + 0]) << 16 |
                           uint32_t(rgba[k * 4 + 1]) << 8 | rgba[k * 4 + 2];
                    const uint32_t al = rgba[k * 4 + 3];
                    a[k] = 0xFF000000u | al << 16 | al << 8 | al;
                }
            }, FormatoLectura::Lineal});
        ejecutar_sync(pk);
        rgb.w = alpha.w = tw; rgb.h = alpha.h = th;
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] copy-texture capture: %s\n", e.what()); return false;
    }
}

/* Arms the burst: the next 8 presented textures are read back, and the last 2
 * ring slots of every distinct dest are read back now. */
extern "C" volatile int mgs_dropframe_left;   /* Fase 15, gx/raster.c: per-frame [dropframe] lines */
void mgs_gpu_capture_arm(void)
{
    mgs_dropframe_left = 8;   /* Fase 15: the next 8 game frames log their drops and depth state */
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context) return;
    if (dbg().never_free) nf_arm();   /* Fase 18: the never-free pool starts with the capture */
    { std::lock_guard<std::mutex> cg(s_cap_mu); s_cap_left.store(0); s_cap_items.clear(); }
    struct R { RefTextura t; uint64_t serial; uint32_t dest; };
    std::vector<R> ring;
    {
        std::lock_guard<std::mutex> xg(s_xfb_mu);
        for (unsigned i = 0; i < kXfbSlots; ++i) {
            const XfbSlot& s = s_xfb_slots[i];
            if (s.texture && s.serial) ring.push_back({s.texture, s.serial, s.dest});
        }
    }
    std::sort(ring.begin(), ring.end(), [](const R& a, const R& b) {
        return a.dest != b.dest ? a.dest < b.dest : a.serial > b.serial; });
    uint32_t last_dest = 0; int per = 0;
    for (const R& r : ring) {
        if (r.dest != last_dest) { last_dest = r.dest; per = 0; }
        if (per++ >= 2) continue;
        CapItem it; it.serial = r.serial; it.dest = r.dest; it.kind = 0;
        std::snprintf(it.tag, sizeof it.tag, "r%08X-%d", unsigned(r.dest), per - 1);
        if (cap_read(r.t, it)) { std::lock_guard<std::mutex> cg(s_cap_mu); s_cap_items.push_back(std::move(it)); }
    }
    /* Fase 16: the EFB-copy textures as they are now (the sphere maps are
     * 64x64), colour as c<dest> and alpha as a<dest>. Up to 256x256 and at
     * most 16 of them, so the SD write stays small. */
    {
        mgs_gpu_batch_flush();
        execute_pending();
        unsigned taken = 0;
        for (const CopySlot& cs : s_copy_slots) {
            if (!cs.texture || cs.w * cs.h > 256u * 256u || taken >= 16u) continue;
            CapItem rgb, alpha;
            rgb.dest = alpha.dest = cs.dest; rgb.kind = alpha.kind = 0;
            rgb.serial = alpha.serial = cs.key & 0xFFFFFFFFFFull;
            std::snprintf(rgb.tag, sizeof rgb.tag, "c%08X", unsigned(cs.dest));
            std::snprintf(alpha.tag, sizeof alpha.tag, "a%08X", unsigned(cs.dest));
            if (cap_read_alpha(cs.texture, rgb, alpha)) {
                std::lock_guard<std::mutex> cg(s_cap_mu);
                s_cap_items.push_back(std::move(rgb));
                s_cap_items.push_back(std::move(alpha));
                ++taken;
            }
        }
    }
    /* Fase 16: the draw list from now until kDlFrames XFB copies later. */
    {
        if (s_dl_path[0]) { s_dl_xfb_left = std::max(s_dl_xfb_left, 1); dl_finish("re-armed"); }
        char stamp[32] = "unknown";
        const std::time_t now_time = std::time(nullptr);
        if (const std::tm* tm = std::localtime(&now_time)) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", tm);
        std::snprintf(s_dl_path, sizeof s_dl_path, "sdmc:/switch/MGSTTS/log/capture/capture-%s-drawlist.txt", stamp);
        s_dl.clear(); s_dl.reserve(1u << 18);
        s_dl_dict.clear(); s_dl_old.clear();
        s_dl_tev_seen.clear(); s_dl_tex_seen.clear();
        s_dl_batch = 0; s_dl_frame = 0;
        s_dl_xfb_left = kDlFrames;
        const DbgSwitches& D = dbg();
        s_dl_to_dict = true;   /* Fase 17: the header is never dropped */
        dl_printf("MGSTTS Fase 17 draw list, armed by L3 + R3 at %s. EFB %ux%u. Rolling: the frames up to the first "
                  "XFB copy after the burst collected its presented pictures (the p* serials). Extra B fields: u = "
                  "hash of the combiner block and v = hash of all vertex bytes, as written to GPU memory; at = upload "
                  "ring offset (16 MiB per segment) or fresh. inval_submit=%d inval_draw=%d fresh_mem=%d safe_barriers"
                  "=see log.\nDebug switches: no_alpha_test=%d "
                  "no_depth=%d no_blend=%d white_tex=%d copy_white=%d gpu_sync=%d\n"
                  "Line kinds: TEV <hash> = combiner block (first use); TEX <key> = texture (first use; C = EFB copy, "
                  "X = XFB copy, T = upload); B <n> = one GPU batch (S specialised / U ubershader / LOST); COPY = EFB "
                  "copy; CLEAR; XFB serial=<n> = end of a frame (matches the burst PPM serials).\n"
                  "B fields: z=t<test>w<write>f<func 1 less 3 lequal 7 always>, bl=<on>:<src>><dst>, cw/aw colour/alpha "
                  "write, sc = scissor x0,y0,x1,y1, box = screen box in EFB pixels, zw = depth range, w = clip w range, "
                  "a/a1 = vertex alpha ranges, pos = hash of the positions (same hash = same geometry), attr = hash of "
                  "colours and uv0.\n",
                  stamp, s_w, s_h, int(D.inval_submit), int(D.inval_draw), int(D.fresh_mem),
                  D.no_alpha_test, D.no_depth, D.no_blend, D.white_tex, D.copy_white, D.gpu_sync);
        s_dl_to_dict = false;
        dl_printf("FRAME 0 begins (partial: the capture came mid-frame)\n");
    }
    s_cap_left.store(8);
}

int mgs_gpu_capture_pending(void) { return s_cap_left.load(); }

/* Stops collecting (after this nothing is added: the items can be read without the lock). */
void mgs_gpu_capture_close(void)
{
    std::lock_guard<std::mutex> cg(s_cap_mu);
    s_cap_left.store(0);
}

/* i-th collected item; pixels valid until the next arm. 0 past the end. Call after mgs_gpu_capture_close(). */
int mgs_gpu_capture_get(unsigned i, const uint32_t** px, unsigned* w, unsigned* h,
                        uint64_t* serial, uint32_t* dest, int* kind, const char** tag)
{
    std::lock_guard<std::mutex> cg(s_cap_mu);
    if (i >= s_cap_items.size()) return 0;
    const CapItem& c = s_cap_items[i];
    *px = c.px.data(); *w = c.w; *h = c.h; *serial = c.serial; *dest = c.dest; *kind = c.kind; *tag = c.tag;
    return 1;
}

/* Fase 15: one presented picture into the burst (s_lock held by the caller).
 * Before Fase 15 only mgs_gpu_present_xfb did this, but while the FPS counter
 * or the menu box is on screen (mgs_contador_fps = true in every test so far)
 * menu_nx.cpp's __wrap_mgs_gpu_present_xfb sends every game frame through
 * mgs_gpu_menu_present instead and the real present_xfb is never reached:
 * that is why every capture said "only 0 of 8 presented textures arrived".
 * kind 1 new, 2 repeat, 3 backwards-blocked (direct path), 4 menu/HUD path. */
static void cap_presented(const RefTextura& tex, uint64_t serial, uint32_t dest, int kind)
{
    if (s_cap_left.load() <= 0 || !tex) return;
    CapItem it; it.serial = serial; it.dest = dest; it.kind = kind;
    const int n = 8 - s_cap_left.load();
    std::snprintf(it.tag, sizeof it.tag, "p%d", n);
    const bool ok = cap_read(tex, it);
    std::lock_guard<std::mutex> cg(s_cap_mu);
    if (s_cap_left.load() > 0) {   // not closed in the meantime
        if (ok) s_cap_items.push_back(std::move(it));
        s_cap_left.fetch_sub(1);
    }
}

int mgs_gpu_present_xfb(uint32_t dest)
{
    MGS_STEP("gpu present_xfb: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window) return 0;
    dest &= ~0xFFFu;
    MGS_STEP("gpu present_xfb: choosing the texture");
    RefTextura tex;
    uint64_t serial = 0;
    int idx = -1;
    int kind = 0;   // 1 new, 2 repeat, 3 backwards-blocked (re-presented the shown one)
    uint32_t slot_dest = 0;
    {
        std::lock_guard<std::mutex> xg(s_xfb_mu);
        if (xfb_legacy_mode()) {
            idx = xfb_latest_for(dest);
            if (idx >= 0) { serial = s_xfb_slots[idx].serial; kind = serial > s_xfb_shown ? 1 : 2; }
        } else {
            int want = -1;
            if (s_xfb_bound) {
                for (unsigned i = 0; i < kXfbSlots; ++i)
                    if (s_xfb_slots[i].texture && s_xfb_slots[i].serial == s_xfb_bound) { want = int(i); break; }
            } else {
                want = xfb_latest_for(dest);   // nothing bound (inline path): newest copy there
            }
            if (want >= 0 && s_xfb_slots[want].serial > s_xfb_shown) {
                idx = want; serial = s_xfb_slots[want].serial; kind = 1;
            } else if (s_xfb_shown_idx >= 0 && s_xfb_slots[s_xfb_shown_idx].texture &&
                       s_xfb_slots[s_xfb_shown_idx].serial == s_xfb_shown) {
                /* Nothing newer than what is on screen: show it again, never an older one. */
                idx = s_xfb_shown_idx; serial = s_xfb_shown;
                kind = (want >= 0 && s_xfb_slots[want].serial < s_xfb_shown) ? 3 : 2;
            } else if (want >= 0) {
                idx = want; serial = s_xfb_slots[want].serial; kind = 2;
            }
        }
        if (idx < 0) return 0;
        tex = s_xfb_slots[idx].texture;
        slot_dest = s_xfb_slots[idx].dest;
    }
    cap_presented(tex, serial, slot_dest, kind);   /* Fase 7b burst capture: exactly what is handed to present_texture */
    try {
        MGS_STEP("gpu present_xfb: present_texture (swapchain)");
        present_texture(tex, Paquete{});
        s_presented_gpu = true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] present: %s\n", e.what()); return 0;
    }
    {
        std::lock_guard<std::mutex> xg(s_xfb_mu);
        XfbStats& st = s_xfb_stats;
        timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
        if (!st.t0_ns) st.t0_ns = now;
        if (st.last_ns && now - st.last_ns > st.max_gap_ns) st.max_gap_ns = now - st.last_ns;
        st.last_ns = now;
        ++st.shown;
        if (kind == 1) {
            ++st.fresh;
            if (s_xfb_shown && serial > s_xfb_shown + 1) st.skipped += serial - s_xfb_shown - 1;
            s_xfb_shown = serial; s_xfb_shown_idx = idx;
        } else if (kind == 3) ++st.backwards;
        else ++st.repeats;
        if (now - st.t0_ns >= 5000000000ull) {
            std::fprintf(stderr, "[present] 5s shown=%llu new=%llu repeats=%llu backwards-blocked=%llu "
                                 "skipped-serials=%llu max-gap-ms=%.1f\n",
                         (unsigned long long)st.shown, (unsigned long long)st.fresh,
                         (unsigned long long)st.repeats, (unsigned long long)st.backwards,
                         (unsigned long long)st.skipped, double(st.max_gap_ns) / 1e6);
            st = XfbStats{}; st.last_ns = now; st.t0_ns = now;
        }
    }
    return 1;
}

int mgs_gpu_present_argb(const uint32_t* argb, unsigned w, unsigned h, unsigned stride)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window || !argb || !w || !h) return 0;
    try {
        if (!s_overlay || s_overlay->descripcion.width != w || s_overlay->descripcion.height != h)
            s_overlay = s_context->crearTextura(RenderTextureDesc::Texture2D(
                w, h, 1, RenderFormat::R8G8B8A8_UNORM));
        Paquete pk;
        if (!stage_texture(s_overlay, argb, w, h, stride, pk)) return 0;
        present_texture(s_overlay, std::move(pk));
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] present: %s\n", e.what()); return 0;
    }
}

uint64_t mgs_gpu_ring_wait_ns(void) { return s_ns_ring_wait; }

int mgs_gpu_take_presented(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    const bool was = s_presented_gpu;
    s_presented_gpu = false;
    return was ? 1 : 0;
}

void mgs_gpu_mem_stats(uint64_t* live_kib, uint64_t* peak_kib,
                       uint64_t* passes, uint64_t* submits)
{
    auto& st = GetDeko3DStats();
    if (live_kib) *live_kib = st.bloquesVivosBytes.load() >> 10;
    if (peak_kib) *peak_kib = st.bloquesPicoBytes.load() >> 10;
    if (passes) *passes = s_passes;
    if (submits) *submits = s_n_submit;
}

void mgs_gpu_clear_rect(unsigned x, unsigned y, unsigned width, unsigned height,
                        uint32_t argb, uint32_t z24, int colour, int alpha, int depth)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !width || !height || (!colour && !alpha && !depth)) return;
    s_holes.cand = false;   /* Fase 20 */
    const float x0 = float(x) / s_w * 2.f - 1.f;
    const float x1 = float(x + width) / s_w * 2.f - 1.f;
    const float y0 = 1.f - float(y) / s_h * 2.f;
    const float y1 = 1.f - float(y + height) / s_h * 2.f;
    const float z = float(z24 & 0xFFFFFFu) / 16777215.f;
    const float r = float((argb >> 16) & 255) / 255.f;
    const float g2 = float((argb >> 8) & 255) / 255.f;
    const float b = float(argb & 255) / 255.f;
    const float a = float((argb >> 24) & 255) / 255.f;
    MgsGpuVertex q[6]{};
    const float xy[6][2]={{x0,y0},{x1,y0},{x0,y1},{x1,y0},{x1,y1},{x0,y1}};
    for(unsigned i=0;i<6;++i){q[i].x=xy[i][0];q[i].y=xy[i][1];q[i].z=z;q[i].w=1;
        q[i].r=r;q[i].g=g2;q[i].b=b;q[i].a=a;q[i].extra[0]=1.f;}
    MgsGpuBind binds[MGS_GPU_TEX_UNITS]{}; MgsGpuState st{}; MgsGpuTev tev{};
    st.depth_test=1;st.depth_func=7;st.depth_write=depth?1:0;
    st.colour_write=colour?1:0;st.alpha_write=alpha?1:0;
    /* Fase 15: the clear quad gets the whole target as its scissor. Since
     * Fase 14 s_sc_req held the GX scissor of the LAST triangle drawn, so a
     * copy clear was cut to whatever box that triangle had (the clear rect
     * itself already bounds the quad). The request is restored afterwards. */
    int saved_sc[4] = {s_sc_req[0], s_sc_req[1], s_sc_req[2], s_sc_req[3]};
    s_sc_req[0] = 0; s_sc_req[1] = 0; s_sc_req[2] = 0x7FFF; s_sc_req[3] = 0x7FFF;
    mgs_gpu_batch_tri(&q[0],&q[1],&q[2],binds,&st,&tev,0xC1EA5ull);
    mgs_gpu_batch_tri(&q[3],&q[4],&q[5],binds,&st,&tev,0xC1EA5ull);
    mgs_gpu_batch_flush();
    s_sc_req[0] = saved_sc[0]; s_sc_req[1] = saved_sc[1]; s_sc_req[2] = saved_sc[2]; s_sc_req[3] = saved_sc[3];
}

/* Fase 18, config/fix_xfb_clear (see gpu.h). Asked by display.c at each XFB
 * copy that clears, on the GX worker. */
int mgs_gpu_fix_xfb_clear(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    return dbg().fix_xfb_clear ? 1 : 0;
}

void mgs_gpu_stats(uint64_t* frames,uint64_t* readbacks,uint64_t* bytes)
{ if(frames)*frames=s_frames;if(readbacks)*readbacks=s_readbacks;if(bytes)*bytes=s_bytes; }
void mgs_gpu_batch_stats(uint64_t* tris,uint64_t* flushes,uint64_t* uploads,uint64_t* hits)
{ if(tris)*tris=s_tris;if(flushes)*flushes=s_flushes;if(uploads)*uploads=s_uploads;if(hits)*hits=s_cache_hits; }
extern "C" uint64_t mgs_gpu_tex_collisions(void) { return s_tex_collisions; }   /* Fase 10 */
extern "C" uint64_t mgs_gpu_tex_bytes(void) { return s_texture_bytes; }   /* Fase 41 */
/* Fase 20: the [holes] detector's numbers for the capture .txt (menu_nx.cpp). Returns the number of samples. */
extern "C" uint64_t mgs_gpu_holes_stats(unsigned* last, unsigned* max_all, uint64_t* with_holes, uint32_t* dest, int* attribs)
{   /* no lock: called from the menu's watchdog thread */
    if (last) *last = s_holes_pub_last.load(std::memory_order_relaxed);
    if (max_all) *max_all = s_holes_pub_max.load(std::memory_order_relaxed);
    if (with_holes) *with_holes = s_holes_pub_bad.load(std::memory_order_relaxed);
    if (dest) *dest = s_holes_pub_dest.load(std::memory_order_relaxed);
    if (attribs) *attribs = s_vtx_attribs.load(std::memory_order_relaxed) ? 1 : 0;
    return s_holes_pub_total.load(std::memory_order_relaxed);
}
void mgs_gpu_timing(uint64_t* submit,uint64_t* nsubmit,uint64_t* fence,uint64_t* nfence)
{ if(submit)*submit=s_ns_submit;if(nsubmit)*nsubmit=s_n_submit;if(fence)*fence=s_ns_fence;if(nfence)*nfence=s_n_fence; }
}

/* ==========================================================================
 * PORT MENU OVERLAY (switch/menu_nx.cpp), appended 22/11/2026.
 * Self-contained block: nothing above was changed. Every entry point takes
 * s_lock like the rest of this file.
 *
 * mgs_gpu_menu_present: the last picture (the GPU copy of the external
 * framebuffer at `xfb_dest`, or a CPU ARGB picture) is stretched by the 2D
 * engine onto a swapchain-sized canvas - the same stretch present_texture
 * does - then the menu layers (ARGB rectangles, alpha-blended since Fase 117: the box, the FPS
 * counter) are copied onto it at their pixel positions, and the canvas is
 * presented. Only used while the box or the counter is on screen.
 * ========================================================================== */
#include "menu_nx.h"
#include <sys/stat.h>

extern "C" void mgs_log_flush_now(void);   /* port/host/main.c */

namespace {
RefTextura s_menu_canvas, s_menu_bg, s_menu_last_src;
struct MenuLayerSlot { RefTextura texture; uint64_t gen = 0; };
std::array<MenuLayerSlot, MGS_MENU_MAX_LAYERS> s_menu_slots{};

RefTextura menu_xfb_texture(uint32_t dest, uint64_t* serial = nullptr)
{
    dest &= ~0xFFFu;
    if (serial) *serial = 0;
    if (!dest) return {};
    std::lock_guard<std::mutex> xg(s_xfb_mu);
    int i = xfb_latest_for(dest);
    if (i >= 0 && serial) *serial = s_xfb_slots[i].serial;
    return i >= 0 ? s_xfb_slots[i].texture : RefTextura{};
}

bool menu_texture(RefTextura& t, unsigned w, unsigned h)
{
    if (t && t->descripcion.width == w && t->descripcion.height == h) return false;
    t = s_context->crearTextura(RenderTextureDesc::Texture2D(w, h, 1, RenderFormat::R8G8B8A8_UNORM));
    return true;
}

/* Fase 4c: the canvas is a ColorTarget, created exactly like the XFB copy
 * targets (mgs_gpu_copy_efb / mgs_gpu_copy_xfb), and every barrier comes
 * from the context's own pass / copy handling - no hand-written ones. */
bool menu_target(RefTextura& t, unsigned w, unsigned h)
{
    if (t && t->descripcion.width == w && t->descripcion.height == h) return false;
    t = s_context->crearTextura(RenderTextureDesc::ColorTarget(w, h, RenderFormat::R8G8B8A8_UNORM));
    return true;
}

/* Stretch / quad pipeline: the copy pass's fullscreen triangle (uv 0..1
 * over the viewport) and a plain texture fetch. Quads are placed by
 * viewport + scissor, so no uniform buffer is needed. */
constexpr char kMenuFragmentGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
void main()
{
    out_colour = vec4(texture(s_src, v_uv).rgb, 1.0);
}
)GLSL";

/* Fase 117: the menu layers carry alpha (the 80 % black panel of the LP3-look menu): same pass as above, the texture's alpha
 * is kept and the layer is blended over the picture (SRC_ALPHA / INV_SRC_ALPHA). Opaque layers (alpha 0xFF) look as before. */
constexpr char kMenuFragmentBlendGLSL[] = R"GLSL(#version 460
layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 out_colour;
layout(binding = 0) uniform sampler2D s_src;
void main()
{
    out_colour = texture(s_src, v_uv);
}
)GLSL";

RefPipeline s_menu_pipe, s_menu_pipe_blend;
bool s_menu_pipe_failed = false;
RefSampler s_menu_linear;

RefPipeline menu_pipeline()
{
    if (s_menu_pipe || s_menu_pipe_failed) return s_menu_pipe;
    try {
        SolicitudPipeline req{};
        req.vertice = kCopyVertexGLSL;
        req.fragmento = kMenuFragmentGLSL;
        req.texturasFragmento = 1u;
        auto& d = req.estado;
        d.renderTargetCount = 1;
        d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
        d.depthTargetFormat = RenderFormat::UNKNOWN;
        d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
        d.cullMode = RenderCullMode::NONE;
        d.frontFace = RenderFrontFace::CLOCKWISE;
        d.depthClipEnabled = !dbg().copy_clamp;   /* Fase 22d */
        d.depthEnabled = false;
        d.depthWriteEnabled = false;
        auto& b = d.renderTargetBlend[0];
        b.blendEnabled = false;
        b.renderTargetWriteMask = uint8_t(uint8_t(RenderColorWriteEnable::RED) |
            uint8_t(RenderColorWriteEnable::GREEN) | uint8_t(RenderColorWriteEnable::BLUE) |
            uint8_t(RenderColorWriteEnable::ALPHA));
        MGS_STEP("gpu menu_pipeline: compilar().get() (blocks on the compile worker)");
        s_menu_pipe = s_context->compilar(SolicitudPipeline(req)).get();
        try {   /* Fase 117: the same state with alpha blending on, for the layers (a failure falls back to the opaque pipeline) */
            req.fragmento = kMenuFragmentBlendGLSL;
            auto& bb = req.estado.renderTargetBlend[0];
            bb.blendEnabled = true;
            bb.srcBlend = RenderBlend::SRC_ALPHA;
            bb.dstBlend = RenderBlend::INV_SRC_ALPHA;
            bb.blendOp = RenderBlendOperation::ADD;
            bb.srcBlendAlpha = RenderBlend::ONE;
            bb.dstBlendAlpha = RenderBlend::INV_SRC_ALPHA;
            bb.blendOpAlpha = RenderBlendOperation::ADD;
            MGS_STEP("gpu menu_pipeline: compilar().get() (blend variant)");
            s_menu_pipe_blend = s_context->compilar(std::move(req)).get();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[menu] overlay blend pipeline: %s (layers drawn opaque)\n", e.what());
            s_menu_pipe_blend = {};
        }
        RenderSamplerDesc sd{};
        sd.minFilter = sd.magFilter = RenderFilter::LINEAR;
        sd.mipmapMode = RenderMipmapMode::NEAREST;
        sd.addressU = sd.addressV = sd.addressW = RenderTextureAddressMode::CLAMP;
        sd.maxAnisotropy = 1;
        s_menu_linear = s_context->crearSampler(sd);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[menu] overlay pipeline: %s (no overlay on GPU frames)\n", e.what());
        s_menu_pipe_failed = true;
    }
    return s_menu_pipe;
}

void menu_quad(Paso& p, const RefPipeline& pipe, const RefTextura& tex, const RefSampler& smp,
               unsigned x, unsigned y, unsigned w, unsigned h)
{
    p.comandos.emplace_back(RenderViewport(float(x), float(y), float(w), float(h)));
    p.comandos.emplace_back(Scissor{int32_t(x), int32_t(y), int32_t(w), int32_t(h)});
    Dibujo d{};
    d.pipeline = pipe;
    d.cantidad = 3;
    d.texturas[0] = Muestreo{tex, smp};
    p.comandos.emplace_back(std::move(d));
}

int menu_simple_mode()
{
    static int mode = -1;   /* sdmc:/switch/MGSTTS/config/menu_simple, read once */
    if (mode < 0) {
        struct stat st{};
        mode = ::stat("sdmc:/switch/MGSTTS/config/menu_simple", &st) == 0 ? 1 : 0;
    }
    return mode;
}

}

extern "C" {
int mgs_gpu_menu_screen(unsigned* w, unsigned* h)
{
    MGS_STEP("gpu menu_screen: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window || !w || !h) return 0;
    *w = s_context->ancho(); *h = s_context->alto();
    return *w && *h ? 1 : 0;
}

int mgs_gpu_menu_present(uint32_t xfb_dest, const uint32_t* bg, unsigned bw, unsigned bh, unsigned bstride,
                         const MgsMenuLayer* layers, unsigned count, int mark_presented)
{
    MGS_STEP("gpu menu_present: waiting for s_lock");
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window) return 0;
    MGS_STEP("gpu menu_present: building the pass");
    try {
        const unsigned W = s_context->ancho(), H = s_context->alto();
        if (!W || !H) return 0;
        Paquete pk;
        uint64_t src_serial = 0;
        RefTextura src = menu_xfb_texture(xfb_dest, &src_serial);
        /* FASE 196: a GPU picture was asked for but its ring entry is being rewritten: keep the last one shown here,
         * never the CPU picture (it is only right when xfb_dest is 0). */
        if (src) s_menu_last_src = src;
        else if (xfb_dest && s_menu_last_src) src = s_menu_last_src;
        if (!src) {
            if (!bg || !bw || !bh) return 0;
            menu_texture(s_menu_bg, bw, bh);
            if (!stage_texture(s_menu_bg, bg, bw, bh, bstride, pk)) return 0;
            src = s_menu_bg;
        } else if (mark_presented) {
            /* Fase 15: a game frame shown through the HUD/menu path is a
             * presented frame for the L3 + R3 burst too (kind 4). */
            cap_presented(src, src_serial, xfb_dest & ~0xFFFu, 4);
        }
        RefPipeline pipe = menu_pipeline();
        if (!pipe || !s_menu_linear) return 0;
        const RefPipeline layer_pipe = s_menu_pipe_blend ? s_menu_pipe_blend : pipe;   /* Fase 117: layers with alpha */
        const bool simple = menu_simple_mode() != 0;
        static unsigned logged = 0;
        if (logged < 3) {
            ++logged;
            std::fprintf(stderr, "[menu] overlay present #%u begin (%s, src %ux%u, %u layers)\n", logged,
                         simple ? "simple" : "canvas", unsigned(src->descripcion.width),
                         unsigned(src->descripcion.height), count);
            std::fflush(stderr); mgs_log_flush_now();
        }
        RefTextura canvas;
        Paso pass{};
        if (!simple) {
            /* Canvas: swapchain-sized ColorTarget. The picture is stretched
             * into it by a draw, the layers drawn on top of it, one pass. */
            menu_target(s_menu_canvas, W, H);
            canvas = s_menu_canvas;
            pass.colores.push_back(canvas);
            const unsigned gw = s_shape_43.load(std::memory_order_relaxed) ? std::min(W, (H * 4u + 1u) / 3u) : W;   /* FASE 194 */
            if (gw < W) pass.limpiarColores.emplace_back(0.f, 0.f, 0.f, 1.f);
            menu_quad(pass, pipe, src, s_menu_linear, (W - gw) / 2u, 0, gw, H);
            for (unsigned i = 0; i < count && i < MGS_MENU_MAX_LAYERS; ++i) {
                const MgsMenuLayer& l = layers[i];
                if (!l.argb || !l.w || !l.h || l.x >= W || l.y >= H) continue;
                MenuLayerSlot& slot = s_menu_slots[i];
                if (menu_texture(slot.texture, l.w, l.h)) slot.gen = 0;
                if (!l.gen || slot.gen != l.gen) {
                    if (!stage_texture(slot.texture, l.argb, l.w, l.h, l.w, pk)) continue;
                    slot.gen = l.gen;
                }
                menu_quad(pass, layer_pipe, slot.texture, s_point_clamp, l.x, l.y,
                          std::min(l.w, W - l.x), std::min(l.h, H - l.y));
            }
            pk.operaciones.emplace_back(std::move(pass));
        } else {
            /* Simple: the game frame is presented by present_texture as
             * always; the layers go into a private copy of it (picture
             * size), in their own pass. No swapchain-sized canvas. */
            const unsigned sw = src->descripcion.width, sh = src->descripcion.height;
            menu_target(s_menu_canvas, sw, sh);
            canvas = s_menu_canvas;
            pk.operaciones.emplace_back(Copia{src, canvas, 0, 0, sw, sh, 0, 0});
            pass.colores.push_back(canvas);
            for (unsigned i = 0; i < count && i < MGS_MENU_MAX_LAYERS; ++i) {
                const MgsMenuLayer& l = layers[i];
                if (!l.argb || !l.w || !l.h || l.x >= W || l.y >= H) continue;
                MenuLayerSlot& slot = s_menu_slots[i];
                if (menu_texture(slot.texture, l.w, l.h)) slot.gen = 0;
                if (!l.gen || slot.gen != l.gen) {
                    if (!stage_texture(slot.texture, l.argb, l.w, l.h, l.w, pk)) continue;
                    slot.gen = l.gen;
                }
                const unsigned x0 = unsigned(uint64_t(l.x) * sw / W), y0 = unsigned(uint64_t(l.y) * sh / H);
                const unsigned x1 = std::min(sw, unsigned(uint64_t(l.x + l.w) * sw / W));
                const unsigned y1 = std::min(sh, unsigned(uint64_t(l.y + l.h) * sh / H));
                if (x1 > x0 && y1 > y0)
                    menu_quad(pass, layer_pipe, slot.texture, s_menu_linear, x0, y0, x1 - x0, y1 - y0);
            }
            pk.operaciones.emplace_back(std::move(pass));
        }
        MGS_STEP("gpu menu_present: present_texture (swapchain)");
        present_texture(canvas, std::move(pk), true);
        MGS_STEP("gpu menu_present: done");
        if (logged <= 3 && logged) {
            static unsigned done = 0;
            if (done < 3) {
                ++done;
                std::fprintf(stderr, "[menu] overlay present #%u done\n", done);
                std::fflush(stderr); mgs_log_flush_now();
            }
        }
        if (mark_presented) s_presented_gpu = true;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[menu] error: overlay present: %s\n", e.what()); std::fflush(stderr); mgs_log_flush_now(); return 0;
    }
}

/* Fase 8: watchdog probe, never blocks: 1 when s_lock is held by someone right now. */
int mgs_gpu_lock_busy(void)
{
    if (s_lock.try_lock()) { s_lock.unlock(); return 0; }
    return 1;
}

void mgs_gpu_menu_vsync(int on)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_window) return;
    try {
        s_context->configurarVsync(on != 0);
        std::fprintf(stderr, "[gpu] vsync %s (port menu)\n", on ? "on" : "off");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] vsync: %s\n", e.what());
    }
}

int mgs_gpu_menu_read_xfb(uint32_t xfb_dest, uint32_t* argb, unsigned max_pixels, unsigned* w, unsigned* h)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !argb || !w || !h) return 0;
    RefTextura t = menu_xfb_texture(xfb_dest);
    if (!t) return 0;
    const unsigned tw = t->descripcion.width, th = t->descripcion.height;
    if (!tw || !th || uint64_t(tw) * th > max_pixels) return 0;
    try {
        Paquete pk;
        pk.operaciones.emplace_back(Lectura{t, 0, 0, tw, th,
            [=](std::span<const uint8_t> rgba) {
                if (rgba.size() < size_t(tw) * th * 4) return;
                for (size_t k = 0; k < size_t(tw) * th; ++k)
                    argb[k] = 0xFF000000u | uint32_t(rgba[k * 4 + 0]) << 16 |
                              uint32_t(rgba[k * 4 + 1]) << 8 | rgba[k * 4 + 2];
            }, FormatoLectura::Lineal});
        ejecutar_sync(pk);
        *w = tw; *h = th;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] menu capture: %s\n", e.what()); return 0;
    }
}

/* ==== Fase 21: the frame bench's readback (host/replay.c) ===================
 * Called by the replay thread once a replayed frame is COMPLETE (the render
 * thread has been drained, so the frame's last XFB copy has been submitted).
 * One package, so one wait for the GPU: the newest finished XFB copy into
 * `xfb_dest` (the picture the presenter shows) and every black EFB copy the
 * [holes] detector recognised in this run. Never called mid-frame. */
void mgs_gpu_replay_track(int on)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    s_rp_track.store(on != 0, std::memory_order_relaxed);
    if (!on) {
        for (auto& b : s_rp_black) b = RpBlack{};
        s_rp_black_n = 0;
        s_rs = RsState{};
        s_va = VaState{};   /* Fase 22: the capture buffer (s_va_cap) stays: debug pipelines may still bind it */
        plume::Deko3DCmdAuditSet(false);   /* Fase 22b */
    }
}

const char* mgs_gpu_replay_counter_name(unsigned i) { return i < MGS_GPU_RS_COUNTERS ? kRsName[i] : "?"; }

/* ==== Fase 22: config/vtx_audit, the replay thread's side (see the block before draw_keyed) ==== */
int mgs_gpu_vaudit_config(unsigned first, unsigned last, int mode, int rs_on, unsigned rs_group,
                          unsigned rs_first, unsigned rs_last)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !s_rp_track.load()) {
        std::fprintf(stderr, "[vaudit] config/vtx_audit is set but the audit needs the GPU path with batch tracking "
                     "(replay mode with presentation); running without it\n");
        return 0;
    }
    if (mode < 1 || mode > 3) mode = 1;
    if (mode == 3 && (dbg().fresh_mem || dbg().never_free)) {
        /* Fase 22b: with buffers of their own (dbg_fresh_mem) or the never-free pool the batches do not live in the
         * upload ring, so a check at the ring's wrap would keep their buffers for no reason; checked per frame. */
        std::fprintf(stderr, "[vaudit] mode deferred is refused with config/dbg_fresh_mem or config/dbg_never_free "
                     "(the batches are not in the upload ring): running mode noshader instead\n");
        mode = 2;
    }
    s_va = VaState{};
    VaState& A = s_va;
    A.first = first; A.last = std::max(first, last);
    std::string no_b;
    if (mode == 1) {
        if (dbg().vtx_pull) no_b = "config/vtx_pull is on and only the attribute shader has a debug variant";
        else if (!s_vtx_attribs) no_b = "vertex attributes are off in this run";
        else if (s_pipe_compiles || s_spec_compiles || s_spec_inflight)
            no_b = "GX pipelines were already built before the audit was set up";
        else if (va_vertex_source().empty()) no_b = "the debug shader could not be derived from gx_deko_attr.vert";
        else {
            if (!s_va_cap) {
                try { s_va_cap_cpu = fresh_alloc(kVaCapBytes, s_va_cap); }
                catch (const std::exception& e) { s_va_cap_cpu = nullptr; s_va_cap.reset(); no_b = e.what(); }
                if (!s_va_cap_cpu) { s_va_cap.reset(); if (no_b.empty()) no_b = "no memory for the 16 MiB capture buffer"; }
            }
            if (s_va_cap_cpu) {
                std::memset(s_va_cap_cpu, 0xFF, size_t(kVaCapBytes));
                std::memset(s_va_cap_cpu, 0, size_t(kVaDummy));   // the region of draws that are not audited: count 0
                data_publish(s_va_cap, 0, kVaCapBytes);
                s_va_shader = true;
            }
        }
        if (!no_b.empty()) mode = 2;
    }
    A.mode = mode;
    A.on = true;
    static constexpr const char* kMode[4] = {"?", "full", "noshader", "deferred"};
    std::fprintf(stderr, "[vaudit] config/vtx_audit ON: batches %u..%u of every replayed frame, mode %s. Per audited "
                 "batch: (a) CRC32 of the vertex bytes right after the CPU publishes them (cache clean) and again, "
                 "read from memory, after the GPU has finished the submission that drew them; (c) the draw as "
                 "recorded: vertex buffer GPU address, size, stride 96, first vertex 0, vertex count; the GPU's own "
                 "input-vertices/input-primitives counters (replay_stats mask bits 0 and 1) say what draw it ran, "
                 "judged only when the batch is measured alone (group 1). Also per batch: tris-near (a vertex with "
                 "clip distance < 0) and tris-outside (a vertex with |x| or |y| > w), counted on the CPU at publish, "
                 "and deficit = most common clipper-out - this clipper-out\n",
                 A.first, A.last, kMode[mode]);
    /* Fase 22b: CRC32 of each command list's command memory at submission and again when the list is begun again
     * (its fence has passed). Not in mode deferred: it reads every MiB block of the list (CPU-uncached) on the
     * render thread at every submission. */
    /* Fase 22c, config/vtx_audit_nocmd: the command-memory CRC off in modes full and noshader too. In 61/64 it took
     * ~80% of the render thread and the clipper loss went away; 62 (no CRC) kept the loss but has no debug shader. */
    bool no_cmd = false;
    if (FILE* nf = std::fopen("sdmc:/switch/MGSTTS/config/vtx_audit_nocmd", "rb")) { std::fclose(nf); no_cmd = true; }
    plume::Deko3DCmdAuditSet(mode != 3 && !no_cmd);
    plume::Deko3DCmdAuditStats(A.cmd_base);
    std::memcpy(A.cmd_last, A.cmd_base, sizeof A.cmd_last);
    std::fprintf(stderr, "[vaudit] command memory: %s\n",
                 mode == 3 ? "OFF in mode deferred (it would read every command block at every submission)"
                 : no_cmd ? "OFF (config/vtx_audit_nocmd)"
                 : "ON - CRC32 of every command list's command memory blocks (memory[0..memoryUsed), whole blocks, "
                   "CPU-uncached reads) at executeCommandLists and again when that list is begun again after its "
                   "fence; [vaudit] cmd-crc-changed submit=N on a difference. This reads about 1 MiB per block per "
                   "submission on the render thread: it slows submission");
    if (s_va_shader)
        std::fprintf(stderr, "[vaudit] (b) ON: every GX pipeline is built with a debug variant of gx_deko_attr.vert "
                     "(its own DKSH cache entries) that stores, per vertex, the fetched position, gl_Position, the "
                     "fetched and written clip distance, gl_VertexID and an XOR of the 24 input words into storage "
                     "buffer 1; each audited batch has a region of its own (count + %u records, filled with 0xFF), "
                     "every other draw binds a region with a count of 0 and stores nothing. Compared with the CPU's "
                     "vertices after the GPU wait\n", kVaSlack);
    else
        std::fprintf(stderr, "[vaudit] (b) OFF: %s\n", mode == 1 ? "?" : mode == 3 ? "mode deferred has no debug shader"
                     : no_b.empty() ? "mode noshader" : no_b.c_str());
    if (!rs_on)
        std::fprintf(stderr, "[vaudit] (d) OFF: config/replay_stats is not set, so a varying clipper output cannot be "
                     "seen; only (a)-(c) differences are logged\n");
    else
        std::fprintf(stderr, "[vaudit] (d) ON: replay_stats measures batches %u..%u in groups of %u%s; the line gives "
                     "the measure and the most common clipper-out of that batch of that recorded frame (steady passes)\n",
                     rs_first, rs_last, rs_group, rs_group > 1 ? " (a group's counters are the whole group's)" : "");
    if (mode == 3)
        std::fprintf(stderr, "[vaudit] TIMING: no debug shader and no wait of its own: the after-CRC is taken in "
                     "ring_advance, when the upload ring comes back to the batch's segment and has already waited for "
                     "it; the cost is the CRC on the render thread at publish (ARMv8 CRC instructions) and the check "
                     "at the segment wrap\n");
    else
        std::fprintf(stderr, "[vaudit] TIMING: %sat the end of every frame the replay thread waits for the GPU and "
                     "checks the frame's batches (with readback on the frame already ends with a GPU wait, so this adds "
                     "the check's CPU time between frames, not a new wait; with replay_no_readback and no replay_stats "
                     "it is a new wait per frame). If the defect goes away with this mode, use mode deferred\n",
                     s_va_shader ? "the debug shader adds 48 bytes of stores per vertex of the audited batches and a "
                                   "storage-buffer bind per draw; the CRC and a per-vertex copy are taken on the "
                                   "render thread at publish; " : "the CRC is taken on the render thread at publish; ");
    /* Fase 22b: the reading rule as the reviews put it. A positive finding proves consumption; a negative one only
     * says where the loss is NOT, and only as far as the mode measures. */
    std::fprintf(stderr, "[vaudit] READING RULE: the GPU consumed other bytes or ran another draw can be claimed from "
                 "gpu-mismatch (unshaded, extra, vertex-id, fetched-*, other-attributes), crc-changed, "
                 "draw-count-differs or cmd-crc-changed, best when they fall on the clip-varying batches (both=). "
                 "NO mismatch means only that the loss happens AFTER the vertex shader, and only in mode full with "
                 "(b) ON and a capture present (gpu-mismatch-verts a number, not n/a) on the clip-varying batches; in "
                 "modes noshader and deferred no mismatch rules out only a lasting overwrite of the vertex memory. "
                 "deficit above tris-near + tris-outside cannot come from the near-plane or x/y clip of the batch's "
                 "own triangles. pub-differs = the CPU published other bytes than in the batch's first steady pass "
                 "(CPU side). clip-varies is judged from %u steady samples of the batch on. Lines: one per batch that "
                 "differs (at most %u per 5 s), and [vaudit] 5s\n", kVaMinSamples, kVaLinesPer5s);
    return mode;
}

void mgs_gpu_vaudit_frame_begin(unsigned slot, uint64_t pass, int steady)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    VaState& A = s_va;
    if (!A.on) return;
    A.slot = slot; A.pass = pass; A.steady = steady != 0;
    ++A.frame;
    if (A.pending.empty()) A.cap_frame = 0;
}

void mgs_gpu_vaudit_frame_end(const MgsGpuReplayMeasure* measures, unsigned n)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    VaState& A = s_va;
    if (!A.on) return;
    va_attach_counters(measures, n);
    if (A.mode != 3) va_check_all();
}

void mgs_gpu_vaudit_report(int final_report)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    VaState& A = s_va;
    if (!A.on) return;
    if (final_report) va_check_all();
    const VaCounts& c = A.now;
    const VaCounts& t = A.total;
    /* Fase 22b: command-memory CRCs since the last line, and since the start. */
    uint64_t cmd[4] = {};
    plume::Deko3DCmdAuditStats(cmd);
    std::fprintf(stderr, "[vaudit] %s cmd-submits=%llu cmd-checked=%llu cmd-crc-changed=%llu cmd-crc-ms=%.1f | "
                 "draws-debug=%llu draws-plain=%llu refilled=%llu | since start: cmd-crc-changed=%llu "
                 "draws-debug=%llu draws-plain=%llu\n", final_report ? "final" : "5s",
                 (unsigned long long)(cmd[0] - A.cmd_last[0]), (unsigned long long)(cmd[1] - A.cmd_last[1]),
                 (unsigned long long)(cmd[2] - A.cmd_last[2]), double(cmd[3] - A.cmd_last[3]) / 1e6,
                 (unsigned long long)c.draws_debug, (unsigned long long)c.draws_plain, (unsigned long long)c.refilled,
                 (unsigned long long)(cmd[2] - A.cmd_base[2]), (unsigned long long)t.draws_debug,
                 (unsigned long long)t.draws_plain);
    std::memcpy(A.cmd_last, cmd, sizeof cmd);
    std::fprintf(stderr, "[vaudit] %s audited=%llu crc-changed=%llu gpu-mismatch-batches=%llu clip-varying=%llu "
                 "both=%llu | checked=%llu pending=%zu pub-differs=%llu draw-count-differs=%llu unshaded-verts=%llu "
                 "extra-verts=%llu no-capture=%llu dropped=%llu lines=%llu suppressed=%llu | since start: audited=%llu "
                 "crc-changed=%llu gpu-mismatch-batches=%llu clip-varying=%llu both=%llu draw-count-differs=%llu\n",
                 final_report ? "final" : "5s", (unsigned long long)c.audited, (unsigned long long)c.crc_changed,
                 (unsigned long long)c.gpu_bad, (unsigned long long)c.clip_var, (unsigned long long)c.both,
                 (unsigned long long)c.checked, A.pending.size(), (unsigned long long)c.pub_diff,
                 (unsigned long long)c.count_diff, (unsigned long long)c.unshaded, (unsigned long long)c.extra,
                 (unsigned long long)c.no_capture, (unsigned long long)c.dropped, (unsigned long long)c.lines,
                 (unsigned long long)c.suppressed, (unsigned long long)t.audited, (unsigned long long)t.crc_changed,
                 (unsigned long long)t.gpu_bad, (unsigned long long)t.clip_var, (unsigned long long)t.both,
                 (unsigned long long)t.count_diff);
    A.now = VaCounts{};
    A.lines_window = 0;
}

/* Fase 21b: the upload-ring position and the presents so far. Asked by the replay thread between frames (the
 * render thread is drained), so the ring values are stable; the presents counter is an atomic. */
void mgs_gpu_replay_where(MgsGpuReplayWhere* out)
{
    if (!out) return;
    std::lock_guard<std::recursive_mutex> g(s_lock);
    out->ring_seg = s_ring_seg;
    out->ring_off = s_ring_off;
    out->presents = s_rp_presents.load(std::memory_order_relaxed);
    out->attr_fallbacks = s_attr_fallbacks.load(std::memory_order_relaxed);
}

/* config/replay_stats: counters after every `group` batches, for the batches
 * first..last of the frame, `mask` = which of the MGS_GPU_RS_COUNTERS (bit i =
 * counter i; 0 = all). Returns the number of counters, 0 when it cannot run. */
int mgs_gpu_replay_stats_config(unsigned group, unsigned first, unsigned last, unsigned mask)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    RsState& R = s_rs;
    if (!s_context || !s_rp_track.load()) return 0;
    if (!mask) mask = (1u << MGS_GPU_RS_COUNTERS) - 1u;
    R.group = std::max(1u, group); R.first = first; R.last = std::max(first, last);
    R.dk_mask = 0; R.ncount = 0;
    for (unsigned i = 0; i < MGS_GPU_RS_COUNTERS; ++i) {
        R.slot_of[i] = -1;
        if (mask & (1u << i)) R.dk_mask |= 1u << kRsDk[i];
    }
    /* A report set is written in ascending DkCounter order (native_gfx.cpp). */
    for (unsigned dk = 0; dk < 17u; ++dk) {
        if (!(R.dk_mask & (1u << dk))) continue;
        for (unsigned i = 0; i < MGS_GPU_RS_COUNTERS; ++i) if (kRsDk[i] == dk) R.slot_of[i] = int(R.ncount);
        ++R.ncount;
    }
    const uint64_t bytes = uint64_t(kRsMaxPoints) * R.ncount * 16;
    try {
        R.cpu = fresh_alloc(bytes, R.buf);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] replay stats buffer: %s\n", e.what());
        R.cpu = nullptr;
    }
    if (!R.cpu) { R.on = false; return 0; }
    std::memset(R.cpu, 0, size_t(bytes));
    data_publish(R.buf, 0, bytes);
    R.dirty = 0;
    R.on = true;
    return int(R.ncount);
}

/* Before a replayed frame is fed: batch 0 is the next draw_keyed. */
void mgs_gpu_replay_frame_begin(void)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    RsState& R = s_rs;
    R.batch.clear(); R.point.clear();
    R.need_base = true; R.group_n = 0;
    if (R.on && R.cpu && R.dirty) {
        /* The previous frame's reports were read after its submissions finished (frame_measures). */
        std::memset(R.cpu, 0, size_t(R.dirty));
        data_publish(R.buf, 0, R.dirty);
        R.dirty = 0;
    }
}

unsigned mgs_gpu_replay_frame_batches(MgsGpuReplayBatch* out, unsigned max)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    const unsigned n = unsigned(std::min<size_t>(s_rs.batch.size(), max));
    if (out && n) std::memcpy(out, s_rs.batch.data(), size_t(n) * sizeof *out);
    return unsigned(s_rs.batch.size());
}

/* After the frame is complete: waits for the GPU, then turns the report sets
 * into one measure per group. Returns the number of measures of the frame. */
unsigned mgs_gpu_replay_frame_measures(MgsGpuReplayMeasure* out, unsigned max)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    RsState& R = s_rs;
    if (!R.on || !R.cpu || !s_context) return 0;
    try {
        mgs_gpu_batch_flush();
        rs_close_group();   /* Fase 21b: the batches after the last full group */
        if (R.point.empty()) return 0;
        mgs_gpu_submit();
        envio_wait(envio_now());   /* Fase 49 B */
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] replay stats wait: %s\n", e.what()); return 0;
    }
    const size_t set = size_t(R.ncount) * 16;
    armDCacheFlush(R.cpu, R.point.size() * set);   // the GPU wrote this memory: drop the CPU's lines
    unsigned n = 0;
    for (size_t p = 1; p < R.point.size(); ++p) {
        const RsPoint& pt = R.point[p];
        if (pt.base) continue;
        if (n < max && out) {
            MgsGpuReplayMeasure& m = out[n];
            std::memset(&m, 0, sizeof m);
            m.b0 = pt.b0; m.b1 = pt.b1; m.tris = pt.tris;
            m.flags = pt.taint ? 2u : 0u;
            bool valid = true;
            for (unsigned i = 0; i < MGS_GPU_RS_COUNTERS; ++i) {
                if (R.slot_of[i] < 0) continue;
                uint64_t now[2], before[2];
                std::memcpy(now, R.cpu + p * set + size_t(R.slot_of[i]) * 16, 16);
                std::memcpy(before, R.cpu + (p - 1) * set + size_t(R.slot_of[i]) * 16, 16);
                if (!now[1] || !before[1]) valid = false;   // no timestamp: the report was never written
                m.v[i] = now[0] - before[0];
                m.enabled |= 1u << i;
            }
            if (valid) m.flags |= 1u;
            for (uint32_t b = pt.b0; b <= pt.b1 && b < R.batch.size(); ++b) {
                R.batch[b].measure = n;
                R.batch[b].flags |= 2u | (pt.taint ? 4u : 0u);
            }
        }
        ++n;
    }
    return n;
}

int mgs_gpu_replay_read(uint32_t xfb_dest, MgsGpuReplayRead* r)
{
    std::lock_guard<std::recursive_mutex> g(s_lock);
    if (!s_context || !r || !r->xfb) return 0;
    r->xfb_w = r->xfb_h = 0; r->xfb_serial = 0; r->black_n = 0;
    try {
        mgs_gpu_submit();   // nothing of the frame may still be pending on the CPU side
        uint64_t serial = 0;
        RefTextura t;
        int slot = -1;
        {   /* Fase 21b: the ring entry too, for the per-pass sequence */
            std::lock_guard<std::mutex> xg(s_xfb_mu);
            slot = xfb_latest_for(xfb_dest & ~0xFFFu);
            if (slot >= 0) { t = s_xfb_slots[slot].texture; serial = s_xfb_slots[slot].serial; }
        }
        r->xfb_slot = slot;
        if (!t) return 0;
        const unsigned tw = t->descripcion.width, th = t->descripcion.height;
        if (!tw || !th || uint64_t(tw) * th > r->xfb_max) return 0;
        auto done = std::make_shared<unsigned>(0u);
        Paquete pk;
        uint32_t* argb = r->xfb;
        pk.operaciones.emplace_back(Lectura{t, 0, 0, tw, th,
            [=](std::span<const uint8_t> rgba) {
                if (rgba.size() < size_t(tw) * th * 4) return;
                for (size_t k = 0; k < size_t(tw) * th; ++k)
                    argb[k] = 0xFF000000u | uint32_t(rgba[k * 4 + 0]) << 16 |
                              uint32_t(rgba[k * 4 + 1]) << 8 | rgba[k * 4 + 2];
                *done |= 1u;
            }, FormatoLectura::Lineal});
        unsigned nb = 0;
        for (unsigned k = 0; k < s_rp_black_n && nb < 4u; ++k) {
            const RpBlack& b = s_rp_black[k];
            if (!b.tex || !b.w || !b.h) continue;
            const unsigned bw = b.w, bh = b.h, slot = nb;
            uint32_t* out = (r->black[slot] && uint64_t(bw) * bh <= r->black_max) ? r->black[slot] : nullptr;
            unsigned* count = &r->black_nonblack[slot];
            *count = 0;
            r->black_dest[slot] = b.dest; r->black_w[slot] = bw; r->black_h[slot] = bh;
            pk.operaciones.emplace_back(Lectura{b.tex, 0, 0, bw, bh,
                [=](std::span<const uint8_t> rgba) {
                    if (rgba.size() < size_t(bw) * bh * 4) return;
                    unsigned n = 0;
                    for (size_t q = 0; q < size_t(bw) * bh; ++q) {
                        if (rgba[q * 4 + 0] | rgba[q * 4 + 1] | rgba[q * 4 + 2]) ++n;
                        if (out) out[q] = 0xFF000000u | uint32_t(rgba[q * 4 + 0]) << 16 |
                                          uint32_t(rgba[q * 4 + 1]) << 8 | rgba[q * 4 + 2];
                    }
                    *count = n;
                    *done |= 2u << slot;
                }, FormatoLectura::Lineal});
            ++nb;
        }
        ejecutar_sync(pk);
        ++s_readbacks;
        if (!(*done & 1u)) return 0;
        for (unsigned k = 0; k < nb; ++k) if (!(*done & (2u << k))) nb = k;   // a black copy that did not come back ends the list
        r->xfb_w = tw; r->xfb_h = th; r->xfb_serial = serial; r->black_n = nb;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] replay readback: %s\n", e.what()); return 0;
    }
}
}
/* ==== end of the PORT MENU OVERLAY block ================================== */

/* ==== Fase 120: OUTPUT RESOLUTION + UPSCALER ================================================================================== */
extern "C" void mgs_gpu_set_upscaler(int mode, int sharp)
{
    /* Fase 122: the ports' common list (X-Men Origins Wolverine): 0 OFF, 1 BILINEAR, 2 BICUBIC, 3 CAS, 4 FSR1. OFF and BILINEAR are
     * the same here: the presenter already stretches the picture with a linear filter and no extra pass.
     * Internally 0 = that, 1 CAS, 2 FSR1, 3 BICUBIC. */
    static const int kInner[5] = {0, 0, 3, 1, 2};
    static const char* const kName[5] = {"OFF", "BILINEAR", "BICUBIC", "CAS", "FSR1"};
    mode = mode < 0 ? 0 : mode > 4 ? 4 : mode;
    sharp = sharp < 0 ? 0 : sharp > 100 ? 100 : sharp;
    const int inner = kInner[mode];
    const bool mode_changed = s_up_mode.exchange(inner) != inner;      /* FASE 201: both stored (the || skipped the sharpness) */
    const bool sharp_changed = s_up_sharp.exchange(sharp) != sharp;
    if (mode_changed || sharp_changed)
        std::fprintf(stderr, "[upscaler] %s, sharpness %d\n", kName[mode], sharp);
}

/* Fase 122: output size of the ports' common list (X-Men Origins Wolverine): docked 1440 (experimental) / 1080 / 900 / 720 / 612 /
 * 540 / 480 / 360, handheld 1080 (experimental) / 720 / 612 / 540 / 480 / 360; width = height * 16 / 9 rounded to even (480 -> 854).
 * The experimental size is bigger than the mode's screen (the system scales it down). It falls back to the native size (1080
 * docked, 720 handheld) when free memory is short, or when the previous start with it never got past its first presents (the
 * trial file below stays behind only if that start died). */
namespace {
int toml_int(const char* key, int fallback)
{
    int v = fallback;
    const size_t n = std::strlen(key);
    if (FILE* f = std::fopen("sdmc:/switch/MGSTTS/config/MGSTTS.toml", "rb")) {
        char line[256];
        while (std::fgets(line, sizeof line, f)) {
            const char* p = line;
            while (*p == ' ' || *p == '\t') ++p;
            if (std::strncmp(p, key, n) != 0 || (p[n] != ' ' && p[n] != '=' && p[n] != '\t')) continue;
            p += n;
            while (*p && (*p < '0' || *p > '9')) ++p;
            if (*p) v = std::atoi(p);
        }
        std::fclose(f);
    }
    return v;
}
}

extern "C" int mgs_gpu_saida_recusada(void) { return s_saida_recusada.load(std::memory_order_relaxed) ? 1 : 0; }

/* The swapchain size, asked once by the LMNX context when it is created (native_gfx.cpp, weak symbol). Read straight from
 * MGSTTS.toml (mgs_resolucao_saida_tv / mgs_resolucao_saida_portatil, the menu's OUTPUT rows) because the GPU starts before the
 * menu loads it. */
extern "C" void lmnx_pantalla_tam(int* w, int* h)
{
    const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
    static const int kTv[] = {1440, 1080, 900, 720, 612, 540, 480, 528, 448};   // Fase 129: + 512x448, the size the game draws   // 16/12: lowest = the original 640x528 (user), was 640x360
    static const int kPort[] = {1080, 720, 612, 540, 480, 528, 448};
    const int native = docked ? 1080 : 720, experimental = docked ? 1440 : 1080;
    int v = toml_int(docked ? "mgs_resolucao_saida_tv" : "mgs_resolucao_saida_portatil", native);
    bool ok = false;
    if (v == 360) v = 528;   // 16/12: old saved 640x360 -> the original 640x528
    for (int c : docked ? std::span<const int>(kTv) : std::span<const int>(kPort)) ok |= c == v;
    if (!ok) v = native;
    if (v == experimental) {
        char motivo[128] = "";
        u64 total = 0, used = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        const u64 livre = total > used ? total - used : 0;
        const int ew = (v * 16 / 9 + 1) & ~1;
        const u64 need = u64(ew) * v * 4 * 4 + (96ull << 20);   /* swapchain images + upscaler target + margin */
        struct stat st;
        if (stat(kSaidaEnsaio, &st) == 0) {
            std::snprintf(motivo, sizeof motivo, "the previous start with it did not get past its first presents");
            std::remove(kSaidaEnsaio);
        } else if (livre < need) {
            std::snprintf(motivo, sizeof motivo, "free memory %llu MB < %llu MB needed", (unsigned long long)(livre >> 20),
                          (unsigned long long)(need >> 20));
        }
        if (motivo[0]) {
            s_saida_recusada.store(true);
            std::fprintf(stderr, "[video] output %dp (experimental) refused: %s, back to %dp\n", v, motivo, native);
            v = native;
        } else if (FILE* f = std::fopen(kSaidaEnsaio, "wb")) {
            std::fclose(f);
            s_saida_ensaio_presents.store(0);
        }
    }
    *h = v;
    *w = v == 528 ? 640 : v == 448 ? 512 : (v * 16 / 9 + 1) & ~1;   // 528 = the GameCube picture 1:1, not 16:9
    s_saida_wh.store((uint32_t(*w) << 16) | uint32_t(*h), std::memory_order_relaxed);
    std::fprintf(stderr, "[video] output resolution %dx%d (%s)\n", *w, *h, docked ? "docked" : "handheld");
}
