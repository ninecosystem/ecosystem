#pragma once

#include "manifest.hpp"
#include "workspace/groups.hpp"
#include "workspace/tooling.hpp"

#include <filesystem>
#include <optional>
#include <vector>

namespace ecosystem {

/// One discovered project. Retain the manifest path and diagnostics even
/// when parsing fails so selection can report an invalid project by name.
struct workspace_project {
    std::filesystem::path root;
    std::filesystem::path manifest_path;
    std::optional<manifest> manifest_value;
    string_list errors;

    [[nodiscard]] bool valid() const {
        return manifest_value.has_value() && errors.empty();
    }

    [[nodiscard]] std::string identity() const;
};

/// Resolved projects and workspace configuration for a single invocation.
struct workspace_context {
    std::filesystem::path root;
    std::vector<workspace_project> projects;
    workspace_config config;
    std::filesystem::path config_path;
    string_list errors;
    bool has_config = false;
};

/// Associate a selector with the exact project record in its workspace.
/// Filter matching uses pointer identity.
struct workspace_artifact_filter {
    const workspace_project* project = nullptr;
    artifact_ref artifact;
};

/// Resolved filters borrow entries from workspace_context::projects. Keep
/// the context alive and its project storage stable while using the scope.
struct workspace_scope {
    std::vector<const workspace_project*> projects;
    string_list groups;
    std::vector<workspace_artifact_filter> artifact_filters;
};

/// Inspect immediate, non-hidden child directories for manifests. Return
/// nullopt when none are found. Check both workspace and project errors.
std::optional<workspace_context>
discover_workspace(const std::filesystem::path& root);
void emit_workspace_errors(
    const workspace_context& workspace, std::ostream& err
);
/// Report errors from every selected invalid project, leaving unrelated
/// project failures outside this check.
command_error validate_workspace_scope(
    const workspace_context& workspace, const workspace_scope& scope,
    std::ostream& err
);
json workspace_project_json(
    const workspace_context& workspace, const workspace_project& project
);
std::string relative_workspace_path(
    const workspace_context& workspace, const std::filesystem::path& path
);
/// Return the first match by project identity, relative path or directory
/// name, or nullptr if the selector has no match.
const workspace_project* find_workspace_project(
    const workspace_context& workspace, const std::string& selector
);
/// Expand an empty explicit selection to all discovered projects.
std::vector<const workspace_project*> selected_workspace_projects(
    const workspace_context& workspace, const workspace_scope& scope
);
const workspace_project*
single_selected_workspace_project(const workspace_scope& scope);
std::vector<artifact_ref> workspace_artifacts_for_project(
    const workspace_scope& scope, const workspace_project* project
);
/// Return one request per matching filter, in filter order. Without a
/// match, a single nullopt requests the project as a whole.
std::vector<std::optional<artifact_ref>>
workspace_artifact_requests_for_project(
    const workspace_scope& scope, const workspace_project* project
);
std::optional<artifact_ref> workspace_single_artifact_for_project(
    const workspace_scope& scope, const workspace_project* project
);
std::size_t workspace_artifact_filter_count(const workspace_scope& scope);
command_error parse_workspace_scope(
    const workspace_context& workspace, const string_list& args,
    bool allow_artifact, workspace_scope* scope, std::ostream& err
);
json workspace_scope_json(
    const workspace_context& workspace, const workspace_scope& scope
);

} // namespace ecosystem
