#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

extern "C" {
#include "gfx/gpu.h"
}
#include <lmnx/native_gfx.hpp>
#include "gpu_shaders.hpp"

using namespace plume;
using namespace lmnx::gfx;

namespace {
constexpr unsigned kPipeSlots = 32;
constexpr unsigned kTextureSlots = 256;
constexpr unsigned kSamplerSlots = 18;
constexpr unsigned kBatchMax = 65536;
constexpr unsigned kSubmitEvery = 8;

struct PipeSlot { MgsGpuState state{}; RefPipeline pipe; };
struct TextureSlot { uint64_t key = 0, used = 0; RefTextura texture; };

std::unique_ptr<Contexto> s_context;
RefTextura s_colour, s_depth, s_white;
std::array<PipeSlot, kPipeSlots> s_pipes{};
std::array<TextureSlot, kTextureSlots> s_textures{};
std::array<RefSampler, kSamplerSlots> s_samplers{};
RefSampler s_default_sampler;
Paquete s_pending;
std::vector<MgsGpuVertex> s_batch;
std::array<MgsGpuBind, MGS_GPU_TEX_UNITS> s_batch_binds{};
MgsGpuState s_batch_state{};
MgsGpuTev s_batch_tev{};
uint64_t s_batch_tev_key = 0;
bool s_batch_has = false, s_batch_tev_has = false, s_tev_shader = true;
unsigned s_w = 0, s_h = 0, s_since_submit = 0;
uint64_t s_frames = 0, s_readbacks = 0, s_bytes = 0, s_copies = 0;
uint64_t s_tris = 0, s_flushes = 0, s_uploads = 0, s_cache_hits = 0;
uint64_t s_ns_submit = 0, s_n_submit = 0, s_ns_fence = 0, s_n_fence = 0;
uint64_t s_texture_clock = 0;
const char* s_driver = "deko3d (off-screen)";

uint64_t now_ns()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool state_eq(const MgsGpuState& a, const MgsGpuState& b)
{
    return a.blend_enable == b.blend_enable && a.blend_src == b.blend_src &&
        a.blend_dst == b.blend_dst && a.blend_sub == b.blend_sub &&
        a.depth_test == b.depth_test && a.depth_write == b.depth_write &&
        a.depth_func == b.depth_func && a.colour_write == b.colour_write &&
        a.alpha_write == b.alpha_write;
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

RefBuffer upload_buffer(const void* data, size_t bytes, RenderBufferFlags flags)
{
    auto b = std::make_shared<Buffer>();
    b->dispositivo = s_context->dispositivo();
    const auto f = RenderBufferFlags(flags | RenderBufferFlag::HOST_CACHED);
    b->objeto = b->dispositivo->createBuffer(RenderBufferDesc::UploadBuffer(bytes, f));
    b->bytes = bytes;
    if (!b->objeto || !static_cast<Deko3DBuffer*>(b->objeto.get())->cpu) return {};
    void* p = b->objeto->map(0, nullptr);
    if (!p) return {};
    std::memcpy(p, data, bytes);
    b->objeto->unmap(0, nullptr);
    return b;
}

void enqueue_upload(const RefTextura& texture, const RefBuffer& staging,
                    unsigned width, unsigned height)
{
    s_pending.operaciones.emplace_back(OperacionNativa{
        [texture, staging, width, height](RenderCommandList& cmd) {
            cmd.barriers(RenderBarrierStage::ALL,
                RenderTextureBarrier(texture->objeto.get(), RenderTextureLayout::COPY_DEST));
            const auto dst = RenderTextureCopyLocation::Subresource(texture->objeto.get());
            const auto src = RenderTextureCopyLocation::PlacedFootprint(
                staging->objeto.get(), RenderFormat::R8G8B8A8_UNORM,
                width, height, 1, width);
            cmd.copyTextureRegion(dst, src);
            cmd.barriers(RenderBarrierStage::ALL,
                RenderTextureBarrier(texture->objeto.get(), RenderTextureLayout::SHADER_READ));
        }});
}

RefTextura upload_texture(const uint32_t* argb, unsigned width, unsigned height)
{
    if (!argb || !width || !height || uint64_t(width) * height > (64u << 20) / 4) return {};
    const size_t pixels = size_t(width) * height;
    std::vector<uint8_t> rgba(pixels * 4);
    for (size_t i = 0; i < pixels; ++i) {
        const uint32_t c = argb[i];
        rgba[i * 4 + 0] = uint8_t(c >> 16);
        rgba[i * 4 + 1] = uint8_t(c >> 8);
        rgba[i * 4 + 2] = uint8_t(c);
        rgba[i * 4 + 3] = uint8_t(c >> 24);
    }
    auto texture = s_context->crearTextura(RenderTextureDesc::Texture2D(
        width, height, 1, RenderFormat::R8G8B8A8_UNORM));
    const auto flags = RenderBufferFlags(RenderBufferFlag::HOST_CACHED);
    auto staging = upload_buffer(rgba.data(), rgba.size(), flags);
    if (!staging) return {};
    enqueue_upload(texture, staging, width, height);
    ++s_uploads;
    return texture;
}

RefTextura texture_for(const MgsGpuBind& bind)
{
    if (!bind.texels || !bind.w || !bind.h) {
        if (!s_white) {
            const uint32_t white = 0xFFFFFFFFu;
            s_white = upload_texture(&white, 1, 1);
        }
        return s_white;
    }
    if (bind.key) {
        for (auto& slot : s_textures) if (slot.texture && slot.key == bind.key) {
            slot.used = ++s_texture_clock; ++s_cache_hits; return slot.texture;
        }
    }
    auto texture = upload_texture(bind.texels, bind.w, bind.h);
    if (!texture || !bind.key) return texture;
    unsigned victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < kTextureSlots; ++i) {
        if (!s_textures[i].texture) { victim = i; oldest = 0; break; }
        if (s_textures[i].used < oldest) { oldest = s_textures[i].used; victim = i; }
    }
    s_textures[victim] = TextureSlot{bind.key, ++s_texture_clock, texture};
    return texture;
}

RefPipeline pipeline_for(const MgsGpuState& st)
{
    unsigned victim = kPipeSlots;
    for (unsigned i = 0; i < kPipeSlots; ++i) {
        if (s_pipes[i].pipe && state_eq(s_pipes[i].state, st)) return s_pipes[i].pipe;
        if (!s_pipes[i].pipe && victim == kPipeSlots) victim = i;
    }
    if (victim == kPipeSlots) return s_pipes[0].pipe;

    SolicitudPipeline req{};
    req.vertice = MGS_GPU_DEKO_VERTEX_GLSL;
    req.fragmento = MGS_GPU_DEKO_FRAGMENT_GLSL;
    req.ssboVertice = 1u;
    req.uboFragmento = 1u << 3;
    req.texturasFragmento = (1u << MGS_GPU_TEX_UNITS) - 1u;
    auto& d = req.estado;
    d.renderTargetCount = 1;
    d.renderTargetFormat[0] = RenderFormat::R8G8B8A8_UNORM;
    d.depthTargetFormat = RenderFormat::D32_FLOAT;
    d.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
    d.cullMode = RenderCullMode::NONE;
    d.frontFace = RenderFrontFace::CLOCKWISE;
    d.depthClipEnabled = true;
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

    auto pipe = s_context->compilar(std::move(req)).get();
    s_pipes[victim] = PipeSlot{st, pipe};
    return pipe;
}

void execute_pending()
{
    if (!s_context || s_pending.operaciones.empty()) return;
    const uint64_t start = now_ns();
    s_context->ejecutar(s_pending);
    s_ns_submit += now_ns() - start; ++s_n_submit;
    s_pending = Paquete{};
}

int draw_keyed(const MgsGpuVertex* vertices, unsigned count,
               const MgsGpuBind* binds, const MgsGpuState& state,
               const MgsGpuTev* tev)
{
    if (!s_context || !vertices || count < 3) return 0;
    RefPipeline pipe;
    std::array<RefTextura, MGS_GPU_TEX_UNITS> textures{};
    std::array<RefSampler, MGS_GPU_TEX_UNITS> samplers{};
    try {
        pipe = pipeline_for(state);
        if (!pipe) return 0;
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i) {
            textures[i] = texture_for(binds[i]);
            samplers[i] = binds[i].texels ? sampler_for(binds[i]) : s_default_sampler;
            if (!textures[i] || !samplers[i]) return 0;
        }
        auto vertexBuffer = upload_buffer(vertices, size_t(count) * sizeof(MgsGpuVertex),
            RenderBufferFlags(RenderBufferFlag::STORAGE | RenderBufferFlag::DEVICE_ADDRESSABLE));
        if (!vertexBuffer) return 0;
        static const MgsGpuTev zeroTev{};
        const auto* block = tev ? tev : &zeroTev;
        auto tevBuffer = upload_buffer(block, sizeof(*block),
            RenderBufferFlags(RenderBufferFlag::CONSTANT | RenderBufferFlag::DEVICE_ADDRESSABLE));
        if (!tevBuffer) return 0;

        Dibujo draw{};
        draw.pipeline = pipe;
        draw.cantidad = count;
        draw.almacenamiento.push_back(EnlaceBuffer{vertexBuffer, 0, 0, uint32_t(vertexBuffer->bytes)});
        draw.uniformes.push_back(EnlaceBuffer{tevBuffer, 3, 0, uint32_t(tevBuffer->bytes)});
        for (unsigned i = 0; i < MGS_GPU_TEX_UNITS; ++i)
            draw.texturas[i] = Muestreo{textures[i], samplers[i]};

        Paso pass{};
        pass.colores.push_back(s_colour);
        pass.profundidad = s_depth;
        pass.comandos.emplace_back(RenderViewport(0, 0, float(s_w), float(s_h), 0, 1));
        pass.comandos.emplace_back(Scissor{0, 0, int32_t(s_w), int32_t(s_h)});
        pass.comandos.emplace_back(std::move(draw));
        s_pending.operaciones.emplace_back(std::move(pass));
        ++s_frames;
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] draw/pipeline: %s\n", e.what());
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
    s_context->ejecutar(s_pending);
    s_ns_fence += now_ns() - start; ++s_n_fence;
    s_pending = Paquete{};
    ++s_readbacks;
    s_bytes += uint64_t(width) * height * 4;
}
}

extern "C" {
int mgs_gpu_init(unsigned width, unsigned height)
{
    if (s_context) return 1;
    if (!width || !height || width > 4096 || height > 4096 || std::getenv("MGS_NO_GPU")) return 0;
    try {
        s_context = std::make_unique<Contexto>(false);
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
        s_batch.reserve(kBatchMax);
        const bool ready = s_colour && s_depth && s_default_sampler;
        if (!ready) {
            std::fprintf(stderr, "[gpu/deko3d] incomplete render target initialization\n");
            mgs_gpu_shutdown();
            return 0;
        }
        std::fprintf(stderr, "[gpu] %s, %ux%u color + depth\n", s_driver, width, height);
        return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] init: %s\n", e.what());
        mgs_gpu_shutdown();
        return 0;
    }
}

void mgs_gpu_shutdown(void)
{
    if (s_context) {
        try { mgs_gpu_submit(); } catch (...) { }
    }
    s_batch.clear();
    s_pending = Paquete{};
    for (auto& p : s_pipes) p = PipeSlot{};
    for (auto& t : s_textures) t = TextureSlot{};
    for (auto& s : s_samplers) s.reset();
    s_default_sampler.reset(); s_white.reset(); s_colour.reset(); s_depth.reset();
    s_context.reset(); s_w = s_h = s_since_submit = 0; s_batch_has = s_batch_tev_has = false;
}

const char* mgs_gpu_driver(void) { return s_context ? s_driver : nullptr; }
int mgs_gpu_ready(void) { return s_context && s_colour && s_depth && s_default_sampler; }

void mgs_gpu_clear(uint32_t argb)
{
    if (!s_context) return;
    mgs_gpu_batch_flush();
    Paso p{}; p.colores.push_back(s_colour); p.profundidad = s_depth;
    p.limpiarColores.emplace_back(
        float((argb >> 16) & 255) / 255.f,
        float((argb >> 8) & 255) / 255.f,
        float(argb & 255) / 255.f,
        float((argb >> 24) & 255) / 255.f);
    p.limpiarProfundidad = true; p.z = 1.f;
    s_pending.operaciones.emplace_back(std::move(p));
}

int mgs_gpu_draw(const MgsGpuVertex* verts, unsigned count,
                 const uint32_t* tex, unsigned tw, unsigned th)
{
    MgsGpuState state{}; state.depth_test = state.depth_write = 1;
    state.depth_func = 3; state.colour_write = state.alpha_write = 1;
    MgsGpuBind binds[MGS_GPU_TEX_UNITS]{};
    binds[0].texels = tex; binds[0].w = tw; binds[0].h = th;
    return draw_keyed(verts, count, binds, state, nullptr);
}

void mgs_gpu_batch_tri(const MgsGpuVertex* a, const MgsGpuVertex* b,
                       const MgsGpuVertex* c, const MgsGpuBind* binds,
                       const MgsGpuState* state, const MgsGpuTev* tev,
                       uint64_t tev_key)
{
    if (!s_context || !a || !b || !c || !binds || !state) return;
    if (!s_batch_has) {
        std::memcpy(s_batch_binds.data(), binds, sizeof(s_batch_binds));
        s_batch_state = *state; s_batch_has = true;
    } else if (!binds_eq(s_batch_binds.data(), binds) || !state_eq(s_batch_state, *state) ||
               (tev ? tev_key : 0) != s_batch_tev_key || s_batch.size() + 3 > kBatchMax) {
        mgs_gpu_batch_flush();
        std::memcpy(s_batch_binds.data(), binds, sizeof(s_batch_binds));
        s_batch_state = *state; s_batch_has = true;
    }
    const uint64_t key = tev ? tev_key : 0;
    if (!s_batch_tev_has || key != s_batch_tev_key) {
        if (tev) { s_batch_tev = *tev; s_batch_tev_has = true; }
        else s_batch_tev_has = false;
        s_batch_tev_key = key;
    }
    s_batch.push_back(*a); s_batch.push_back(*b); s_batch.push_back(*c);
}

void mgs_gpu_batch_flush(void)
{
    if (!s_context || s_batch.empty()) { s_batch.clear(); s_batch_has = false; return; }
    if (draw_keyed(s_batch.data(), unsigned(s_batch.size()), s_batch_binds.data(),
                   s_batch_state, s_batch_tev_has ? &s_batch_tev : nullptr)) {
        s_tris += s_batch.size() / 3; ++s_flushes;
    }
    s_batch.clear(); s_batch_has = false;
    if (++s_since_submit >= kSubmitEvery) {
        s_since_submit = 0;
        execute_pending();
    }
}

void mgs_gpu_submit(void)
{
    mgs_gpu_batch_flush(); s_since_submit = 0; execute_pending();
}

void mgs_gpu_begin_frame(uint32_t clear_argb, int do_clear)
{
    if (!s_context) return;
    mgs_gpu_batch_flush();
    if (do_clear) mgs_gpu_clear(clear_argb);
    mgs_gpu_submit();
}

int mgs_gpu_read_back(uint32_t* argb, unsigned width, unsigned height, unsigned stride)
{ return mgs_gpu_read_back_rect(argb, 0, 0, width, height, stride); }

int mgs_gpu_read_back_rect(uint32_t* argb, unsigned x, unsigned y,
                           unsigned width, unsigned height, unsigned stride)
{
    if (!s_context || !argb || x >= s_w || y >= s_h) return 0;
    width = std::min(width, s_w - x); height = std::min(height, s_h - y);
    if (!width || !height) return 0;
    mgs_gpu_batch_flush();
    try { readback(argb, x, y, width, height, stride); return 1; }
    catch (const std::exception& e) { std::fprintf(stderr, "[gpu/deko3d] readback: %s\n", e.what()); return 0; }
}

int mgs_gpu_copy_to_texture(unsigned x, unsigned y, unsigned width,
                            unsigned height, uint64_t key)
{
    if (!s_context || !key || x >= s_w || y >= s_h || !width || !height) return 0;
    width = std::min(width, s_w - x); height = std::min(height, s_h - y);
    mgs_gpu_batch_flush();
    unsigned victim = 0; uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < kTextureSlots; ++i) {
        if (s_textures[i].texture && s_textures[i].key == key) { victim = i; oldest = 0; break; }
        if (!s_textures[i].texture) { victim = i; oldest = 0; break; }
        if (s_textures[i].used < oldest) { oldest = s_textures[i].used; victim = i; }
    }
    try {
        auto texture = s_context->crearTextura(RenderTextureDesc::Texture2D(
            width, height, 1, RenderFormat::R8G8B8A8_UNORM));
        s_pending.operaciones.emplace_back(Copia{s_colour, texture, x, y, width, height, 0, 0});
        s_textures[victim] = TextureSlot{key, ++s_texture_clock, texture};
        ++s_copies; return 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[gpu/deko3d] EFB copy: %s\n", e.what()); return 0;
    }
}

uint64_t mgs_gpu_copies(void) { return s_copies; }

void mgs_gpu_clear_rect(unsigned x, unsigned y, unsigned width, unsigned height,
                        uint32_t argb, uint32_t z24, int colour, int alpha, int depth)
{
    if (!s_context || !width || !height || (!colour && !alpha && !depth)) return;
    const float x0 = float(x) / s_w * 2.f - 1.f;
    const float x1 = float(x + width) / s_w * 2.f - 1.f;
    const float y0 = 1.f - float(y) / s_h * 2.f;
    const float y1 = 1.f - float(y + height) / s_h * 2.f;
    const float z = float(z24 & 0xFFFFFFu) / 16777215.f;
    const float r = float((argb >> 16) & 255) / 255.f;
    const float g = float((argb >> 8) & 255) / 255.f;
    const float b = float(argb & 255) / 255.f;
    const float a = float((argb >> 24) & 255) / 255.f;
    MgsGpuVertex q[6]{};
    const float xy[6][2]={{x0,y0},{x1,y0},{x0,y1},{x1,y0},{x1,y1},{x0,y1}};
    for(unsigned i=0;i<6;++i){q[i].x=xy[i][0];q[i].y=xy[i][1];q[i].z=z;q[i].w=1;
        q[i].r=r;q[i].g=g;q[i].b=b;q[i].a=a;}
    MgsGpuBind binds[MGS_GPU_TEX_UNITS]{}; MgsGpuState st{}; MgsGpuTev tev{};
    st.depth_test=1;st.depth_func=7;st.depth_write=depth?1:0;
    st.colour_write=colour?1:0;st.alpha_write=alpha?1:0;
    mgs_gpu_batch_tri(&q[0],&q[1],&q[2],binds,&st,&tev,0xC1EA5ull);
    mgs_gpu_batch_tri(&q[3],&q[4],&q[5],binds,&st,&tev,0xC1EA5ull);
    mgs_gpu_batch_flush();
}

void mgs_gpu_stats(uint64_t* frames,uint64_t* readbacks,uint64_t* bytes)
{ if(frames)*frames=s_frames;if(readbacks)*readbacks=s_readbacks;if(bytes)*bytes=s_bytes; }
void mgs_gpu_batch_stats(uint64_t* tris,uint64_t* flushes,uint64_t* uploads,uint64_t* hits)
{ if(tris)*tris=s_tris;if(flushes)*flushes=s_flushes;if(uploads)*uploads=s_uploads;if(hits)*hits=s_cache_hits; }
void mgs_gpu_timing(uint64_t* submit,uint64_t* nsubmit,uint64_t* fence,uint64_t* nfence)
{ if(submit)*submit=s_ns_submit;if(nsubmit)*nsubmit=s_n_submit;if(fence)*fence=s_ns_fence;if(nfence)*nfence=s_n_fence; }
}


