#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
namespace mgs {
struct Progress {   // written by the worker, read by the window
    std::atomic<int> step{0};            // 1..4, 0 idle
    std::atomic<uint64_t> done{0}, total{1};
    std::atomic<bool> cancel{false};
};
struct Failure { std::wstring text; };   // thrown with a message for the player
struct Job { std::wstring disc[2], out; };
struct Result { std::wstring folder; bool usa = false; unsigned shaders = 0; std::wstring warning; };
Result run_job(Job job, Progress& p, const std::function<void(const std::wstring&)>& say);
unsigned write_shader_cache(const std::vector<uint8_t>& keys, const std::wstring& path, Progress& p);   // shader_cache.cpp
std::vector<uint8_t> embedded_keys();
}
