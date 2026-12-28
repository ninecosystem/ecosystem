#pragma once

#include "manifest.hpp"

#include <chrono>
#include <filesystem>
#include <map>
#include <string>

namespace ecosystem::verification_detail {

/// Recompute per-source keys. An unavailable helper or unsupported input
/// disables reuse.
json fresh_input_keys(const std::filesystem::path& root);

/// Return an empty path for a missing key, invalid digest or unsafe workspace
/// path.
std::filesystem::path cache_file(
    const std::filesystem::path& root, const json& keys,
    const std::filesystem::path& source, const std::string& kind
);

/// Return the verified clean payload, or JSON null on a cache miss or malformed
/// entry.
json read_success(const std::filesystem::path& file);

/// Shares one initial snapshot across both analysis engines on this thread.
/// Destruction restores the enclosing scope and discards unpublished results.
class input_batch {
public:
    explicit input_batch(
        const std::filesystem::path& root, bool supported_profile = true
    );
    ~input_batch();

    input_batch(const input_batch&) = delete;
    input_batch& operator=(const input_batch&) = delete;

    static input_batch* active() { return active_; }

    [[nodiscard]] const json& keys() const { return keys_; }

    [[nodiscard]] const std::filesystem::path& root() const { return root_; }

    void defer(const std::filesystem::path& file, const json& payload) {
        pending_[file] = payload;
    }

    /// Publish only entries whose recomputed input keys still match.
    void publish(const json& final_keys);

private:
    std::filesystem::path root_;
    json keys_;
    input_batch* previous_;
    std::map<std::filesystem::path, json> pending_;
    static inline thread_local input_batch* active_ = nullptr;
};

/// Use the active snapshot only for its own project root.
json input_keys(const std::filesystem::path& root);

/// Queue a result for the active batch, or publish directly outside a batch.
void write_success(const std::filesystem::path& file, const json& payload);

/// Monotonic elapsed time in seconds.
double elapsed(std::chrono::steady_clock::time_point start);

} // namespace ecosystem::verification_detail
