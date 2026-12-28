#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace ecosystem::tooling_detail {

/// Strip spaces, tabs and line endings from tool output and SDK properties.
std::string trim(const std::string& value);

void set_error(std::string* error_message, const std::string& message);

/// Desktop and Android builds share the same successful configure marker.
fs::path configure_stamp(const fs::path& build_dir);

/** Ask CMake (File API codemodel) for the outputs of the configured targets. */
void query_configured_outputs(const fs::path& build_dir);

/**
 * After a successful configure, remove the outputs of targets that left the
 * tree's build graph. This prevents a narrower build from leaving stale
 * executables and libraries. Object files stay for reuse. Returns the removed
 * build-relative paths; without a fresh File API reply nothing is removed.
 */
std::vector<std::string> prune_departed_outputs(
    const fs::path& build_dir, fs::file_time_type configured_after
);

/** Discard the build tree when CMake records a different source directory. */
bool reset_source(
    const fs::path& source_dir, const fs::path& build_dir,
    std::string* error_message
);

} // namespace ecosystem::tooling_detail
