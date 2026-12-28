#pragma once

#include "analysis/diagnostic.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ecosystem {

/// Observed include evidence lifted to authored artifact owners.
/// Edges keep the file/line evidence behind them; the declared graph is only
/// compared, never rewritten.
struct dependency_report {
    std::string project;
    std::optional<artifact_ref> requested_artifact;
    std::vector<diagnostic_finding> findings;
    string_list errors;
    json edges = json::array();
    /// Inter-file declaration evidence from successful translation units.
    json type_relations = json::array();
    /// Direct calls and constructions bound to an owned declaration in another
    /// file.
    json call_sites = json::array();
    json cycles = json::array();
    /// Per-test path candidates, direct includes and called declaration
    /// headers.
    json focal = json::array();
    /// Owned src/ files against their include/ referent candidates:
    /// structural path/token locality next to definitions and includes.
    json attachments = json::array();
    json coverage = json::object();
};

/// Compare observed dependencies with manifest ownership without modifying the
/// project.
/// @param value Authored project and artifact declarations.
/// @param project_root Base directory for resolving project files.
/// @param requested_artifact Optional artifact restriction.
/// @param build_profile Profile whose compilation commands supply the baseline.
/// @param hints Additional argument lists, each appended independently to the
/// first command for each analyzed file to exercise conditional branches.
/// @return Observed edges and coverage, including errors that limit the
/// evidence.
dependency_report analyze_include_dependencies(
    const manifest& value, const std::filesystem::path& project_root,
    const std::optional<artifact_ref>& requested_artifact,
    const std::string& build_profile = "debug",
    const std::vector<std::vector<std::string>>& hints = {}
);

json to_json(const dependency_report& report);

} // namespace ecosystem
