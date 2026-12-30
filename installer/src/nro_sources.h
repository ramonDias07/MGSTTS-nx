#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace mgs {
struct Source { uint32_t stage; std::string glsl; };   // stage: 0 vertex, 4 fragment; glsl = exactly what the NRO compiles
void sources_for(const void* state, const void* tev, std::vector<Source>& out);   // tev may be null (general pipeline)
void sources_tev(const void* tev, std::vector<Source>& out);
void sources_fixed(std::vector<Source>& out);
size_t state_size(); size_t tev_size();
}
