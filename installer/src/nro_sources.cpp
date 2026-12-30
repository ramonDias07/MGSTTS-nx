// The NRO's own shader text functions on the PC: generated/nro_sources.inc comes from switch/gpu_deko.cpp at build time.
#include <plume_render_interface_types.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
extern "C" {
#include "gfx/gpu.h"
#include "gx/gpuv.h"
}
#include "gpu_shaders.hpp"
#include "tev_shadergen.h"
#include <lmnx/shader_source.hpp>
using namespace plume;
// the part of lmnx::gfx::SolicitudPipeline that decides the shader text (native_gfx.hpp)
struct SolicitudPipeline {
    std::string vertice, fragmento;
    std::vector<RenderInputSlot> slots;
    std::vector<RenderInputElement> atributos;
    RenderGraphicsPipelineDesc estado;
    uint32_t uboVertice = 0, ssboVertice = 0, uboFragmento = 0, ssboFragmento = 0, texturasVertice = 0, texturasFragmento = 0;
    bool prioridad = false, enLinea = false;
};
// switches of the NRO at their defaults (no config/ file)
extern "C" int mgs_raster_gpu_clip_mode(void) { return 0; }
static bool s_vtx_attribs = true, s_va_shader = false;
static const std::string& va_vertex_source() { static std::string e; return e; }
struct DbgSwitches { bool clipdist_one = false, clipdist_keep = false; };
static const DbgSwitches& dbg() { static DbgSwitches d; return d; }
static bool file_exists(const char*) { return false; }
#include "../generated/nro_sources.inc"
#include "nro_sources.h"
namespace mgs {
// same rule as Contexto::compilar (native_gfx.cpp): attribute k of the program is number k of the vertex description
static std::string vin_of(const SolicitudPipeline& r)
{
    std::string v;
    uint32_t used = 0; for (const auto& a : r.atributos) used |= 1u << a.location;
    if (used & (used + 1u)) {   // the port fills missing locations, so its list always runs from 0 to the highest one
        for (unsigned k = 0; used >> k; ++k) { if (k) v += ','; v += std::to_string(k); }
        return v;
    }
    for (const auto& a : r.atributos) { if (!v.empty()) v += ','; v += std::to_string(a.location); }
    return v;
}
void sources_for(const void* state, const void* tev, std::vector<Source>& out)
{
    const MgsGpuState& st = *static_cast<const MgsGpuState*>(state);
    const auto r = make_request(st, tev ? GenerateTevShader(*static_cast<const TevSpecKey*>(tev), false) : fragment_source());
    out.push_back({0u, lmnx::prepararGLSL(r.vertice, r.uboVertice, r.ssboVertice, vin_of(r))});
    out.push_back({4u, lmnx::prepararGLSL(r.fragmento, r.uboFragmento, r.ssboFragmento)});
}
void sources_tev(const void* tev, std::vector<Source>& out) { out.push_back({4u, lmnx::prepararGLSL(GenerateTevShader(*static_cast<const TevSpecKey*>(tev), false), 1u << 3, 0)}); }
void sources_fixed(std::vector<Source>& out)   // EFB copies, palette pass, menu, upscaler (modes 1 CAS, 2 EASU, 3 BICUBIC)
{
    out.push_back({0u, lmnx::prepararGLSL(kCopyVertexGLSL, 0, 0)});
    for (const char* f : {kCopyFragmentGLSL, kCopyDepthFragmentGLSL, kPalFragmentGLSL}) out.push_back({4u, lmnx::prepararGLSL(f, 1u << 3, 0)});
    for (const char* f : {kMenuFragmentGLSL, kMenuFragmentBlendGLSL}) out.push_back({4u, lmnx::prepararGLSL(f, 0, 0)});
    static constexpr unsigned kOut[][2] = {{2560, 1440}, {1920, 1080}, {1600, 900}, {1280, 720}, {1088, 612}, {960, 540}, {854, 480}, {640, 528}, {512, 448}};
    for (auto& o : kOut) {
        for (int sharp : {0, 25, 50, 75, 100}) out.push_back({4u, lmnx::prepararGLSL(up_fragment(1, sharp, o[0], o[1]).c_str(), 0, 0)});
        for (int mode : {2, 3}) out.push_back({4u, lmnx::prepararGLSL(up_fragment(mode, 0, o[0], o[1]).c_str(), 0, 0)});
    }
}
size_t state_size() { return sizeof(MgsGpuState); }
size_t tev_size() { return sizeof(TevSpecKey); }
}
