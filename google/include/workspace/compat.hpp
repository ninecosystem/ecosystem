#pragma once

#include "analysis/diagnostic.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace ecosystem {

/// Observed compatibility across compilers, language modes and configurations.
/// Each Debug or Release cell
/// renders the developer surface with that language mode into its own
/// `.ecosystem/compat/` tree, then configures, builds and runs CTest.
struct compat_request {
    /// Compiler commands or paths; empty discovers $CXX, c++, clang++, g++
    /// and versioned clang++-N/g++-N on PATH.
    std::vector<std::string> compilers;
    /// Language modes; empty uses 17, 20, 23 plus the manifest's mode.
    std::vector<int> standards;
};

struct compat_report {
    std::string project;
    int declared_standard = default_cpp_standard;
    std::vector<diagnostic_finding> findings;
    string_list errors;
    json cells = json::array();
    json compilers = json::array();
};

/// Reads ECOSYSTEM_COMPAT_COMPILERS (colon-separated) and
/// ECOSYSTEM_COMPAT_STANDARDS (comma-separated) for scheduled/manual runs.
compat_request compat_request_from_environment();

compat_report run_compat_matrix(
    const manifest& value, const std::filesystem::path& project_root,
    const compat_request& request
);

json to_json(const compat_report& report);

} // namespace ecosystem
