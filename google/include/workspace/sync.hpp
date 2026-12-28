#pragma once

#include "manifest.hpp"

#include <filesystem>
#include <vector>

namespace ecosystem {

/// Tracks generated project files and any errors encountered while
/// materializing them.
struct sync_report {
    std::vector<std::filesystem::path> written_files;
    std::vector<std::filesystem::path> removed_files;
    string_list errors;
};

struct tracked_surface_file {
    std::filesystem::path relative_path;
    std::string contents;
};

enum class cmake_surface { visitor, developer, distribution };

/// Complete generated graph in publication order, with the entry point last.
std::vector<tracked_surface_file> generate_cmake_files(
    const manifest& value, const std::filesystem::path& project_root,
    cmake_surface surface,
    const std::optional<artifact_ref>& requested_artifact = std::nullopt
);
/// Publish inside the actor's .ecosystem tree after validating every
/// destination.
void write_local_cmake_files(
    const std::filesystem::path& actor_root,
    const std::filesystem::path& source_dir,
    const std::vector<tracked_surface_file>& files
);

bool artifact_has_cmake_export(const manifest& value, const artifact_ref& ref);

/// String generators return the root CMakeLists.txt. Use generate_cmake_files
/// for all included modules. Required render failures throw
/// template_render_error. The tracked-surface generator translates that failure
/// into errors when supplied.
std::string generate_cmakelists(
    const manifest& value, const std::filesystem::path& project_root = "."
);
std::string generate_developer_cmakelists(
    const manifest& value, const std::filesystem::path& project_root = ".",
    const std::optional<artifact_ref>& requested_artifact = std::nullopt
);
// Operation-local model for the existing package roots and mandatory closure.
// Does not rewrite the authored manifest or change package identities.
manifest
distribution_build_manifest(const manifest& value, const artifact_ref& primary);
/// Actor-owned SDK source: facade + declared distribution roots, without the
/// unrelated developer graph. Configure with ECOSYSTEM_PROJECT_ROOT explicitly.
std::string generate_distribution_cmakelists(
    const manifest& value, const std::filesystem::path& project_root
);
/// Uses the identical mandatory selection as developer CMake generation.
std::vector<const artifact*> developer_component_closure(
    const manifest& value, const std::optional<artifact_ref>& requested_artifact
);
std::vector<const artifact*>
distribution_component_closure(const manifest& value);
std::string generate_gitignore();
/// Tracked CMake inputs to repository conformance and preparation.
std::vector<std::filesystem::path> facade_cmake_paths(const manifest& value);
/// Local generated configurations, ignored by the repository.
std::vector<std::filesystem::path> ignored_local_surface_paths();
/// The generation inventory also retains these optional local configurations.
std::vector<tracked_surface_file> generate_tracked_surface_files(
    const manifest& value, const std::filesystem::path& project_root = ".",
    string_list* errors = nullptr
);
/// Bot-owned GitHub resources (workflows, actions, SECURITY.md, renovate.json)
/// rendered from the installed template bundle for verification only. Native
/// sync never writes them and native freshness never checks them; Ecosystem-Bot
/// is their single writer.
std::vector<tracked_surface_file> render_github_export_files(
    const manifest& value, const std::filesystem::path& project_root = ".",
    string_list* errors = nullptr
);
string_list tracked_surface_drift(
    const std::filesystem::path& project_root, const manifest& value
);
sync_report
sync_project(const std::filesystem::path& project_root, const manifest& value);

} // namespace ecosystem
