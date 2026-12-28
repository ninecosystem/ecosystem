#include "workspace/read_commands.hpp"

#include "analysis/dependencies.hpp"
#include "analysis/personal.hpp"
#include "command_internal.hpp"
#include "workspace/build_model.hpp"
#include "workspace/changes.hpp"
#include "workspace/compat.hpp"
#include "workspace/source_dependencies.hpp"

#include <algorithm>
#include <optional>
#include <sstream>
#include <string>

namespace ecosystem::command_support {

/// Kinds that produce the shared diagnostic snapshot (findings, errors,
/// status) and therefore accept display views and workspace validation.
bool is_diagnostic_report(const std::string& kind) {
    return kind == "cxx" || kind == "naming" || kind == "style"
        || kind == "deps" || kind == "model" || kind == "compat";
}

struct diagnostic_report_result {
    json report = json::object();
    command_error status = command_error::ok;
};

using hint_list = std::vector<std::vector<std::string>>;

/// Each --variant value is one whitespace-separated argument list.
hint_list configuration_hints(const report_options& options) {
    hint_list result;
    for (const auto& text : options.variants) {
        std::istringstream stream(text);
        std::vector<std::string> args;
        for (std::string arg; stream >> arg;)
            args.push_back(arg);
        result.push_back(std::move(args));
    }
    return result;
}

diagnostic_report_result build_diagnostic_report(
    const fs::path& root, const manifest& value, const std::string& kind,
    const std::optional<artifact_ref>& requested,
    const std::string& build_profile, const hint_list& hints
) {
    if (kind == "naming" || kind == "style") {
        const auto report
            = analyze_personal_checks(value, root, requested, kind);
        return { to_json(report),
                 report.errors.empty() ? command_error::ok
                                       : command_error::task_failed };
    }
    if (kind == "compat") {
        // Manual or scheduled compiler compatibility matrix.
        const auto report
            = run_compat_matrix(value, root, compat_request_from_environment());
        return { to_json(report),
                 report.errors.empty() ? command_error::ok
                                       : command_error::task_failed };
    }
    const auto resolved = resolve_artifact(value, requested);
    const bool benchmarks = kind == "cxx" && resolved
        && component_is_benchmark_only(*resolved->artifact_value);
    const auto build = local_build_dir(root, build_profile);
    manifest selected;
    std::string error;
    command_error status = command_error::task_failed;
    fs::file_time_type configured_after {};
    try {
        selected = select_local_features(root, value, requested);
        if (kind != "model" || write_build_model_query(root, build, &error)) {
            configured_after
                = fs::file_time_type::clock::now() - std::chrono::seconds(2);
            // Clang needs the commands of neighboring owners for include
            // attribution. A scoped model only needs the selected target tree.
            status = configure_build_tree(
                root, selected, build_profile, has_tests_enabled(selected),
                false, benchmarks || has_benchmarks_enabled(selected), &error,
                true, kind == "model" ? requested : std::nullopt
            );
        }
    } catch (const std::exception& failure) {
        error = failure.what();
    }

    if (kind == "model") {
        build_model_report report;
        report.project = value.id;
        report.requested_artifact = requested;
        report.requested_configuration = cmake_configuration(build_profile);
        report.enabled_features = selected.enabled_features;
        if (status != command_error::ok) {
            report.errors.push_back(
                "configure failed for build model: " + error
            );
            return { to_json(report), status };
        }
        report = read_build_model(
            selected, root, build, requested, configured_after,
            report.requested_configuration
        );
        return { to_json(report),
                 report.errors.empty() && report.findings.empty()
                     ? command_error::ok
                     : command_error::task_failed };
    }

    json snapshot;
    if (kind == "deps") {
        dependency_report report;
        if (status == command_error::ok) {
            report = analyze_include_dependencies(
                selected, root, requested, build_profile, hints
            );
            if (!report.errors.empty())
                status = command_error::task_failed;
        } else {
            report.project = value.id;
            report.requested_artifact = requested;
            report.errors.push_back(
                "configure failed for dependency analysis: " + error
            );
        }
        snapshot = to_json(report);
    } else {
        cxx_analysis_report report;
        if (status == command_error::ok) {
            report = analyze_project_sources(
                selected, root, requested, true, benchmarks
            );
            if (!report.errors.empty())
                status = command_error::task_failed;
        } else {
            report.project_id = value.id;
            report.requested_artifact = requested;
            report.cpp_standard = value.cpp_standard;
            report.tests_included = true;
            report.benchmarks_included = benchmarks;
            report.errors.push_back(
                "configure failed for C++ analysis: " + error
            );
        }
        snapshot = to_json(report);
    }
    snapshot["enabled_features"] = selected.enabled_features;
    return { std::move(snapshot), status };
}

diagnostic_report_result build_workspace_diagnostic_report(
    const workspace_context& workspace, const workspace_scope& scope,
    const std::string& kind, const std::string& build_profile,
    const hint_list& hints
) {
    diagnostic_report_result result;
    result.report["workspace_root"] = workspace.root.string();
    result.report["profile"] = kind;
    json projects = json::array();
    json errors = json::array();
    bool findings = false;
    for (const workspace_project* project :
         selected_workspace_projects(workspace, scope)) {
        for (const auto& requested :
             workspace_artifact_requests_for_project(scope, project)) {
            auto analysis = build_diagnostic_report(
                project->root, *project->manifest_value, kind, requested,
                build_profile, hints
            );
            result.status = combine_status(result.status, analysis.status);
            auto& report = analysis.report;
            report["project"] = project->identity();
            report["root"] = relative_workspace_path(workspace, project->root);
            findings = findings || !report.at("findings").empty();
            for (const auto& message : report.at("errors"))
                errors.push_back(
                    project->identity() + ": " + message.get<std::string>()
                );
            projects.push_back(std::move(report));
        }
    }
    result.report["projects"] = projects;
    result.report["errors"] = errors;
    result.report["status"] = result.status != command_error::ok ? "failed"
        : findings                                               ? "findings"
                                                                 : "clean";
    const json selection = workspace_scope_json(workspace, scope);
    if (!selection.is_null() && !selection.empty())
        result.report["selection"] = selection;
    return result;
}

command_error write_diagnostic_report(
    const diagnostic_report_result& result, const fs::path& root,
    const fs::path& path, const bool json_output, const diagnostic_view& view,
    std::ostream& out, std::ostream& err
) {
    const auto issues = validate_local_output_paths(
        root, { path.lexically_relative(local_state_dir(root)) }
    );
    if (!issues.empty()) {
        print_error(err, command_error::task_failed, issues.front());
        return command_error::task_failed;
    }
    std::string error;
    if (!write_text_file(path, result.report.dump(2) + "\n", &error)) {
        print_error(err, command_error::task_failed, error);
        return command_error::task_failed;
    }
    if (json_output)
        out << result.report.dump(2) << "\n";
    else {
        render_diagnostic_report(result.report, out, view);
        if (view.format == diagnostic_format::terminal)
            out << "report: " << path.lexically_relative(root).generic_string()
                << "\n";
    }
    return result.status;
}

bool valid_report_options(
    const std::string& kind, const report_options& options, std::ostream& err
) {
    if (options.build_profile
        && (kind != "model"
            || (*options.build_profile != "debug"
                && *options.build_profile != "release"))) {
        print_error(
            err, command_error::invalid_request,
            "--profile requires report model and a debug or release profile"
        );
        return false;
    }
    if (!options.variants.empty()
        && (kind != "deps"
            || std::ranges::any_of(options.variants, [](const auto& text) {
                   return text.find_first_not_of(" \t") == std::string::npos;
               }))) {
        print_error(
            err, command_error::invalid_request,
            "--variant requires report deps and nonempty compiler arguments"
        );
        return false;
    }
    const auto& view = options.view;
    const bool display_options = view.category || view.severity
        || view.format != diagnostic_format::terminal;
    if (display_options
        && (!is_diagnostic_report(kind) || options.json_output)) {
        print_error(
            err, command_error::invalid_request,
            "display options require a diagnostic terminal or Markdown report"
        );
        return false;
    }
    return true;
}

std::string
report_filename(const std::string& kind, const report_options& options) {
    return kind
        + (options.build_profile == "release" ? "-release.json" : ".json");
}

command_error run_report(
    const fs::path& project_root, const manifest& manifest_value,
    const std::string& kind,
    const std::optional<artifact_ref>& requested_artifact, std::ostream& out,
    std::ostream& err, const report_options& options
) {
    if (!valid_report_options(kind, options, err))
        return command_error::invalid_request;
    if (!contains_string(known_report_kinds, kind)) {
        print_error(
            err, command_error::invalid_request, "unknown report kind: " + kind
        );
        return command_error::invalid_request;
    }

    if (requested_artifact
        && !resolve_artifact(manifest_value, requested_artifact)) {
        print_error(
            err, command_error::invalid_request,
            "unknown artifact request: "
                + format_artifact_ref(*requested_artifact)
        );
        return command_error::invalid_request;
    }
    if ((kind == "toolchains" || kind == "changes" || kind == "compat")
        && requested_artifact) {
        print_error(
            err, command_error::invalid_request,
            kind + " report does not support artifact filters"
        );
        return command_error::invalid_request;
    }
    if (kind == "changes") {
        // Optional local inspection of shared change policy; it does not
        // configure or build the project.
        out << change_report(project_root, manifest_value).dump(2) << "\n";
        return command_error::ok;
    }
    ensure_local_artifacts(project_root, false, false);

    if (kind == "toolchains") {
        const json report = toolchains_report();
        const fs::path report_path
            = local_report_dir(project_root) / "toolchains.json";
        std::string error_message;
        if (!write_text_file(
                report_path, report.dump(2) + "\n", &error_message
            )) {
            print_error(err, command_error::task_failed, error_message);
            return command_error::task_failed;
        }
        out << report.dump(2) << "\n";
        return command_error::ok;
    }

    if (kind == "matrix") {
        const json report = matrix_report(manifest_value, requested_artifact);
        const fs::path report_path
            = local_report_dir(project_root) / "matrix.json";
        std::string error_message;
        if (!write_text_file(
                report_path, report.dump(2) + "\n", &error_message
            )) {
            print_error(err, command_error::task_failed, error_message);
            return command_error::task_failed;
        }
        out << report.dump(2) << "\n";
        return command_error::ok;
    }

    const auto result = build_diagnostic_report(
        project_root, manifest_value, kind, requested_artifact,
        options.build_profile.value_or("debug"), configuration_hints(options)
    );
    return write_diagnostic_report(
        result, project_root,
        local_report_dir(project_root) / report_filename(kind, options),
        options.json_output, options.view, out, err
    );
}

command_error run_workspace_report(
    const workspace_context& workspace, const std::string& kind,
    const workspace_scope& scope, std::ostream& out, std::ostream& err,
    const report_options& options
) {
    if (kind == "changes") {
        print_error(
            err, command_error::invalid_request,
            "changes report requires a project root and its event record"
        );
        return command_error::invalid_request;
    }
    if (!valid_report_options(kind, options, err))
        return command_error::invalid_request;
    if (!contains_string(known_report_kinds, kind)) {
        print_error(
            err, command_error::invalid_request, "unknown report kind: " + kind
        );
        return command_error::invalid_request;
    }

    if (is_diagnostic_report(kind)) {
        const command_error validity
            = validate_workspace_scope(workspace, scope, err);
        if (validity != command_error::ok)
            return validity;
    }
    ensure_local_artifacts(workspace.root, false, false);

    if (kind == "toolchains") {
        if (workspace_artifact_filter_count(scope) > 0U) {
            print_error(
                err, command_error::invalid_request,
                "toolchains report does not support artifact filters"
            );
            return command_error::invalid_request;
        }
        json report = toolchains_report();
        report["workspace_root"] = workspace.root.string();
        report["projects"]
            = workspace_matrix_report(workspace, scope).at("projects");
        const json selection = workspace_scope_json(workspace, scope);
        if (!selection.is_null() && !selection.empty()) {
            report["selection"] = selection;
        }
        const fs::path report_path
            = local_report_dir(workspace.root) / "workspace_toolchains.json";
        std::string error_message;
        if (!write_text_file(
                report_path, report.dump(2) + "\n", &error_message
            )) {
            print_error(err, command_error::task_failed, error_message);
            return command_error::task_failed;
        }
        out << report.dump(2) << "\n";
        return command_error::ok;
    }

    if (kind == "matrix") {
        const json report = workspace_matrix_report(workspace, scope);
        const fs::path report_path
            = local_report_dir(workspace.root) / "workspace_matrix.json";
        std::string error_message;
        if (!write_text_file(
                report_path, report.dump(2) + "\n", &error_message
            )) {
            print_error(err, command_error::task_failed, error_message);
            return command_error::task_failed;
        }
        out << report.dump(2) << "\n";
        return command_error::ok;
    }

    const auto result = build_workspace_diagnostic_report(
        workspace, scope, kind, options.build_profile.value_or("debug"),
        configuration_hints(options)
    );
    return write_diagnostic_report(
        result, workspace.root,
        local_report_dir(workspace.root)
            / report_filename("workspace_" + kind, options),
        options.json_output, options.view, out, err
    );
}

} // namespace ecosystem::command_support

namespace ecosystem {

command_error run_report(
    const std::filesystem::path& project_root, const manifest& manifest_value,
    const std::string& kind,
    const std::optional<artifact_ref>& requested_artifact, std::ostream& out,
    std::ostream& err, const report_options& options
) {
    return command_support::run_report(
        project_root, manifest_value, kind, requested_artifact, out, err,
        options
    );
}

command_error run_workspace_report(
    const workspace_context& workspace, const std::string& kind,
    const workspace_scope& scope, std::ostream& out, std::ostream& err,
    const report_options& options
) {
    return command_support::run_workspace_report(
        workspace, kind, scope, out, err, options
    );
}

} // namespace ecosystem
