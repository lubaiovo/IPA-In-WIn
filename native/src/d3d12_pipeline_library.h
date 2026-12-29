#pragma once
#include "d3d12_metal.h"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <vector>

// Internal to d3d12_pipeline.cpp; its host probes also inspect the state.
namespace ipa {
struct MetalGraphics::PipelineLibrary {
    using Bytes = std::vector<uint8_t>;
    using Digest = std::array<uint8_t, 32>;

    // CreatePipelineLibrary: concurrent loads of the same PSO require
    // external synchronization. Serialize all library calls, including
    // size/serialize pairs. Never take metal_mutex while holding this lock.
    std::mutex mutex;
    // A foreground miss may have to wait for one driver call, not the
    // worker's whole queue. A Windows mutex need not hand off in FIFO order.
    std::atomic<unsigned> waiting{};
    std::unique_lock<std::mutex> foreground() {
        ++waiting;
        std::unique_lock lock(mutex);
        if (--waiting == 0) waiting.notify_one();
        return lock;
    }
    std::filesystem::path path;
    std::shared_ptr<PipelineLibrary> common; // read-only, shared by all applications
    Bytes loaded; // the library refers to these bytes
    std::span<const uint8_t> stored; // the recipes in loaded
    bool rebuild = false; // another driver wrote it, only its recipes are usable
    Ptr<ID3D12PipelineLibrary> library;
    std::chrono::steady_clock::time_point changed{};
    bool dirty = false, saving = false, replaced = false, record_hits = false;

    // A hit needn't wait for the worker to load an unrelated state. When
    // both locks are needed take mutex before ready_mutex.
    struct Prepared {
        std::span<const uint8_t> recipe; // in loaded
        Ptr<ID3D12PipelineState> state;
    };
    std::mutex ready_mutex;
    std::condition_variable saved;
    std::map<Digest, Prepared> ready;
    std::set<Digest> used;
    Bytes recipes;

    bool persist();

    void mark_dirty() {
        dirty = true;
        changed = std::chrono::steady_clock::now();
    }

    void remember(const Digest& name, const Bytes& recipe, bool known) noexcept;

    bool take(const Digest& name, const Bytes& recipe, Ptr<ID3D12PipelineState>& state) {
        std::lock_guard lock(ready_mutex);
        const auto it = ready.find(name);
        if (it == ready.end() || !std::ranges::equal(it->second.recipe, recipe)) return false;
        state = it->second.state;
        if (record_hits) remember(name, recipe, true);
        return true;
    }
};
} // namespace ipa
