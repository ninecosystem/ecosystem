#include "sync_github.hpp"

#include "workspace/tooling.hpp"

#include <algorithm>
#include <cctype>
#include <exception>

namespace fs = std::filesystem;

namespace ecosystem::sync_support {
fs::path github_vars_path(const fs::path& project_root) {
    return project_root / "ecosystem.github.vars.json";
}

void assign_string_field(
    const json& object, const std::string& key, std::string* value,
    string_list* errors
) {
    if (!object.contains(key)) {
        return;
    }
    if (!object.at(key).is_string()) {
        errors->push_back(
            key + " must be a string in ecosystem.github.vars.json"
        );
        return;
    }
    *value = object.at(key).get<std::string>();
}

void require_non_empty_field(
    const std::string& key, const std::string& value, string_list* errors
) {
    if (value.empty()) {
        errors->push_back(
            key + " must not be empty in ecosystem.github.vars.json"
        );
    }
}

bool uses_local_setup(const github_vars& vars) {
    return vars.ecosystem_setup_action == "./.github/actions/setup-ecosystem";
}

std::optional<github_vars>
load_github_vars(const fs::path& project_root, string_list* errors) {
    github_vars vars;
    std::error_code fs_error;
    const fs::path path = github_vars_path(project_root);
    if (!fs::exists(path, fs_error) || fs_error) {
        return vars;
    }

    std::string read_error;
    const std::string contents = read_text_file(path, &read_error);
    if (!read_error.empty()) {
        errors->push_back(read_error);
        return std::nullopt;
    }

    json root;
    try {
        root = json::parse(contents);
    } catch (const std::exception& error) {
        errors->push_back(
            "invalid ecosystem.github.vars.json: " + std::string(error.what())
        );
        return std::nullopt;
    }
    if (!root.is_object()) {
        errors->emplace_back(
            "ecosystem.github.vars.json must contain a JSON object"
        );
        return std::nullopt;
    }

    assign_string_field(
        root, "ecosystem_bootstrap", &vars.ecosystem_bootstrap, errors
    );
    assign_string_field(
        root, "ecosystem_repository", &vars.ecosystem_repository, errors
    );
    assign_string_field(
        root, "ecosystem_source_path", &vars.ecosystem_source_path, errors
    );
    assign_string_field(root, "ecosystem_ref", &vars.ecosystem_ref, errors);
    assign_string_field(
        root, "ecosystem_setup_action", &vars.ecosystem_setup_action, errors
    );
    assign_string_field(
        root, "ecosystem_build_parallelism", &vars.ecosystem_build_parallelism,
        errors
    );
    assign_string_field(root, "sphinx_theme", &vars.sphinx_theme, errors);
    assign_string_field(
        root, "sphinx_theme_package", &vars.sphinx_theme_package, errors
    );
    assign_string_field(root, "checkout_action", &vars.checkout_action, errors);
    assign_string_field(
        root, "install_qt_action", &vars.install_qt_action, errors
    );
    assign_string_field(
        root, "github_script_action", &vars.github_script_action, errors
    );
    assign_string_field(
        root, "codeql_action_ref", &vars.codeql_action_ref, errors
    );
    assign_string_field(
        root, "upload_artifact_action", &vars.upload_artifact_action, errors
    );
    assign_string_field(
        root, "download_artifact_action", &vars.download_artifact_action, errors
    );
    assign_string_field(
        root, "configure_pages_action", &vars.configure_pages_action, errors
    );
    assign_string_field(
        root, "upload_pages_artifact_action",
        &vars.upload_pages_artifact_action, errors
    );
    assign_string_field(
        root, "deploy_pages_action", &vars.deploy_pages_action, errors
    );
    if (vars.ecosystem_bootstrap != "checkout"
        && vars.ecosystem_bootstrap != "repository") {
        errors->emplace_back(
            "ecosystem_bootstrap must be checkout or repository in "
            "ecosystem.github.vars.json"
        );
    }
    if (vars.ecosystem_repository.empty() != vars.ecosystem_ref.empty()) {
        errors->emplace_back(
            "ecosystem_repository and ecosystem_ref must be configured "
            "together in ecosystem.github.vars.json"
        );
    }
    if (vars.ecosystem_bootstrap == "checkout"
        && (!vars.ecosystem_repository.empty()
            || !vars.ecosystem_ref.empty())) {
        errors->emplace_back(
            "checkout bootstrap uses the revision under review; omit "
            "ecosystem_repository and ecosystem_ref"
        );
    }
    const fs::path source_path(vars.ecosystem_source_path);
    if (source_path.empty() || source_path.is_absolute()
        || std::find(source_path.begin(), source_path.end(), fs::path(".."))
            != source_path.end()) {
        errors->emplace_back(
            "ecosystem_source_path must stay within the checkout in "
            "ecosystem.github.vars.json"
        );
    }
    for (const auto* field : { &vars.ecosystem_repository, &vars.ecosystem_ref,
                               &vars.ecosystem_source_path }) {
        if (std::any_of(
                field->begin(), field->end(),
                [](const unsigned char character) {
                    return std::iscntrl(character);
                }
            )
            || field->find("${{") != std::string::npos) {
            errors->emplace_back(
                "bootstrap repository, ref and source path must be literal "
                "single-line values in ecosystem.github.vars.json"
            );
        }
    }
    if (vars.ecosystem_build_parallelism.empty()
        || vars.ecosystem_build_parallelism.front() == '0'
        || !std::all_of(
            vars.ecosystem_build_parallelism.begin(),
            vars.ecosystem_build_parallelism.end(),
            [](const unsigned char character) {
                return std::isdigit(character);
            }
        )) {
        errors->emplace_back(
            "ecosystem_build_parallelism must be a positive integer string "
            "in ecosystem.github.vars.json"
        );
    }
    require_non_empty_field(
        "ecosystem_setup_action", vars.ecosystem_setup_action, errors
    );
    require_non_empty_field(
        "ecosystem_build_parallelism", vars.ecosystem_build_parallelism, errors
    );
    require_non_empty_field("sphinx_theme", vars.sphinx_theme, errors);
    require_non_empty_field(
        "sphinx_theme_package", vars.sphinx_theme_package, errors
    );
    require_non_empty_field("checkout_action", vars.checkout_action, errors);
    require_non_empty_field(
        "install_qt_action", vars.install_qt_action, errors
    );
    require_non_empty_field(
        "github_script_action", vars.github_script_action, errors
    );
    require_non_empty_field(
        "codeql_action_ref", vars.codeql_action_ref, errors
    );
    require_non_empty_field(
        "upload_artifact_action", vars.upload_artifact_action, errors
    );
    require_non_empty_field(
        "download_artifact_action", vars.download_artifact_action, errors
    );
    require_non_empty_field(
        "configure_pages_action", vars.configure_pages_action, errors
    );
    require_non_empty_field(
        "upload_pages_artifact_action", vars.upload_pages_artifact_action,
        errors
    );
    require_non_empty_field(
        "deploy_pages_action", vars.deploy_pages_action, errors
    );
    if (!errors->empty()) {
        return std::nullopt;
    }
    return vars;
}

template_bindings
github_bindings(const manifest& value, const github_vars& vars) {
    return {
        { "project_id", value.id },
        { "ecosystem_bootstrap", json(vars.ecosystem_bootstrap).dump() },
        { "ecosystem_repository", json(vars.ecosystem_repository).dump() },
        { "ecosystem_ref", json(vars.ecosystem_ref).dump() },
        { "ecosystem_source_path", json(vars.ecosystem_source_path).dump() },
        { "ecosystem_setup_action", vars.ecosystem_setup_action },
        { "ecosystem_build_parallelism", vars.ecosystem_build_parallelism },
        { "sphinx_theme", vars.sphinx_theme },
        { "sphinx_theme_package", vars.sphinx_theme_package },
        { "checkout_action", vars.checkout_action },
        { "install_qt_action", vars.install_qt_action },
        { "github_script_action", vars.github_script_action },
        { "codeql_action_ref", vars.codeql_action_ref },
        { "upload_artifact_action", vars.upload_artifact_action },
        { "download_artifact_action", vars.download_artifact_action },
        { "configure_pages_action", vars.configure_pages_action },
        { "upload_pages_artifact_action", vars.upload_pages_artifact_action },
        { "deploy_pages_action", vars.deploy_pages_action },
        { "github_matrix_language", "${{ matrix.language }}" },
        { "github_coverage_enabled",
          "${{ steps.coverage.outputs.status == 'passed' }}" },
        { "github_page_url", "${{ steps.deployment.outputs.page_url }}" },
    };
}

} // namespace ecosystem::sync_support
