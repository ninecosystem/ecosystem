#pragma once

#include "manifest.hpp"
#include "workspace/template_text.hpp"

#include <filesystem>
#include <optional>
#include <string>

namespace ecosystem::sync_support {
struct github_vars {
    std::string ecosystem_bootstrap = "repository";
    std::string ecosystem_repository;
    std::string ecosystem_ref;
    std::string ecosystem_source_path = ".";
    std::string ecosystem_setup_action = "./.github/actions/setup-ecosystem";
    std::string ecosystem_build_parallelism = "2";
    std::string sphinx_theme = "sphinx_rtd_theme";
    std::string sphinx_theme_package = "sphinx-rtd-theme";
    std::string checkout_action = "actions/checkout@v4";
    std::string install_qt_action
        = "jurplel/"
          "install-qt-action@48d3ad6db93f3627c8ee7a0454bc6f3744f7e730";
    std::string github_script_action = "actions/github-script@v7";
    std::string codeql_action_ref = "v3";
    std::string upload_artifact_action = "actions/upload-artifact@v4";
    std::string download_artifact_action = "actions/download-artifact@v4";
    std::string configure_pages_action = "actions/configure-pages@v5";
    std::string upload_pages_artifact_action
        = "actions/upload-pages-artifact@v3";
    std::string deploy_pages_action = "actions/deploy-pages@v4";
};

std::optional<github_vars> load_github_vars(
    const std::filesystem::path& project_root, string_list* errors
);
/// Select the local action independently of the tooling bootstrap mode.
bool uses_local_setup(const github_vars& vars);
template_bindings
github_bindings(const manifest& value, const github_vars& vars);

} // namespace ecosystem::sync_support
