#pragma once

#include "analysis/diagnostic.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ecosystem {

/// Configured CMake File API facts compared with authored artifacts.
/// The reply is an independent oracle for the generator: target presence,
/// kind, compiled ownership and declared links. Stale or failed replies fail
/// closed instead of verifying an older configuration.
struct build_model_report {
    std::string project;
    std::optional<artifact_ref> requested_artifact;
    std::vector<diagnostic_finding> findings;
    string_list errors;
    string_list enabled_features;
    std::string requested_configuration;
    std::string configuration;
    json toolchains = json::object();
    json targets = json::array();
};

/// Reads the requested codemodel configuration and compiler facts produced by a
/// configure that must have run after `configured_after`.
build_model_report read_build_model(
    const manifest& value, const std::filesystem::path& project_root,
    const std::filesystem::path& build_dir,
    const std::optional<artifact_ref>& requested_artifact,
    std::filesystem::file_time_type configured_after,
    const std::string& expected_configuration = "Debug"
);

/// Requests the native codemodel and toolchains before configuration.
bool write_build_model_query(
    const std::filesystem::path& project_root,
    const std::filesystem::path& build_dir, std::string* error_message
);

json to_json(const build_model_report& report);

} // namespace ecosystem
