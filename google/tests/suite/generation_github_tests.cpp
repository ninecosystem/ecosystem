#include "test_cases.hpp"
#include "test_support.hpp"

namespace ecosystem_test_support {

void test_github_export_uses_vars() {
    temp_dir root;
    write_sample_build_project(root.path(), "sample");
    write_text(
        root.path() / "ecosystem.github.vars.json",
        "{\n"
        "  \"ecosystem_repository\": \"example/ecosystem\",\n"
        "  \"ecosystem_ref\": \"release/preview\",\n"
        "  \"ecosystem_build_parallelism\": \"3\",\n"
        "  \"sphinx_theme\": \"furo\",\n"
        "  \"sphinx_theme_package\": \"furo\",\n"
        "  \"checkout_action\": \"actions/checkout@checkout-pin\",\n"
        "  \"install_qt_action\": \"vendor/qt@qt-pin\",\n"
        "  \"github_script_action\": \"actions/github-script@script-pin\",\n"
        "  \"codeql_action_ref\": \"codeql-pin\",\n"
        "  \"upload_artifact_action\": "
        "\"actions/upload-artifact@upload-pin\",\n"
        "  \"download_artifact_action\": "
        "\"actions/download-artifact@download-pin\",\n"
        "  \"configure_pages_action\": "
        "\"actions/configure-pages@configure-pin\",\n"
        "  \"upload_pages_artifact_action\": "
        "\"actions/upload-pages-artifact@pages-upload-pin\",\n"
        "  \"deploy_pages_action\": \"actions/deploy-pages@pages-deploy-pin\"\n"
        "}\n"
    );

    const ecosystem::manifest_report report
        = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        report.errors.empty(),
        "sample manifest must load before tracked-surface generation"
    );
    require_true(
        report.value.has_value(),
        "sample manifest must parse before tracked-surface generation"
    );

    ecosystem::string_list errors;
    const std::vector<ecosystem::tracked_surface_file> generated_files
        = ecosystem::render_github_export_files(
            *report.value, root.path(), &errors
        );
    require_true(
        errors.empty(), "tracked surface generation must accept a vars file"
    );

    const ecosystem::tracked_surface_file* tests_workflow
        = find_tracked_surface_file(
            generated_files, ".github/workflows/tests.yml"
        );
    require_true(
        tests_workflow != nullptr,
        "tracked surface generation must include the tests workflow"
    );
    require_contains(
        tests_workflow->contents, "uses: ./.github/actions/setup-ecosystem",
        "tests workflow must use the generated local setup action"
    );
    require_contains(
        tests_workflow->contents, "uses: actions/checkout@checkout-pin",
        "tests workflow must use the configured immutable checkout action"
    );
    require_contains(
        tests_workflow->contents, "uses: actions/upload-artifact@upload-pin",
        "tests workflow must use the configured immutable upload action"
    );
    require_contains(
        tests_workflow->contents, "ecosystem-repository: \"example/ecosystem\"",
        "tests workflow must pass the configured ecosystem repository"
    );
    require_contains(
        tests_workflow->contents, "ecosystem-ref: \"release/preview\"",
        "tests workflow must pass the configured ecosystem ref"
    );
    require_contains(
        tests_workflow->contents, "workflow_dispatch:",
        "tests workflow must stay branch-friendly through manual dispatch"
    );
    require_contains(
        tests_workflow->contents, "cancel-in-progress: true",
        "tests workflow must cancel superseded branch runs"
    );
    require_contains(
        tests_workflow->contents, "uses: ./.github/actions/run-ecosystem-stage",
        "tests workflow must reuse the shared stage runner"
    );
    require_contains(
        tests_workflow->contents,
        "uses: ./.github/actions/publish-ecosystem-report",
        "tests workflow must publish the shared CI report surface"
    );
    require_contains(
        tests_workflow->contents,
        "\"${{ steps.ecosystem.outputs.engels-binary }}\" check ci",
        "CI must invoke the canonical local aggregate"
    );
    for (const auto* operation :
         { "check naming", "report cxx", "check tidy", "check leaks",
           "check sphinx", "build release", "package", "sync", "git diff" }) {
        require_not_contains(
            tests_workflow->contents, operation,
            "default CI must delegate policy without repairing or expanding it"
        );
    }

    const ecosystem::tracked_surface_file* html_workflow
        = find_tracked_surface_file(
            generated_files, ".github/workflows/html.yml"
        );
    require_true(
        html_workflow != nullptr,
        "tracked surface generation must include the deploy workflow"
    );
    require_contains(
        html_workflow->contents, "check sphinx --theme furo",
        "deploy workflow must forward the configured sphinx theme"
    );
    require_contains(
        html_workflow->contents, "uses: actions/configure-pages@configure-pin",
        "deploy workflow must use the configured Pages setup action"
    );
    require_contains(
        html_workflow->contents,
        "uses: actions/upload-pages-artifact@pages-upload-pin",
        "deploy workflow must use the configured Pages upload action"
    );
    require_contains(
        html_workflow->contents, "uses: actions/deploy-pages@pages-deploy-pin",
        "deploy workflow must use the configured Pages deployment action"
    );
    require_not_contains(
        html_workflow->contents, "Checkout ecosystem tool",
        "deploy workflow must stay thin and rely on the shared setup action"
    );
    require_contains(
        html_workflow->contents, "sphinx-theme-package: furo",
        "deploy workflow must pass the configured sphinx theme package"
    );
    require_contains(
        html_workflow->contents,
        "uses: ./.github/actions/publish-ecosystem-report",
        "deploy workflow must publish the shared Pages report surface"
    );
    require_not_contains(
        html_workflow->contents, "check coverage",
        "deployment must consume coverage evidence without recomputation"
    );
    require_contains(
        html_workflow->contents, "revalidatePublication",
        "deployment must preserve exact-commit evidence validation"
    );
    require_contains(
        html_workflow->contents, "_ecosystem/coverage/index.html",
        "deployment must require the prepared HTML coverage site"
    );
    require_contains(
        html_workflow->contents, "presentation/reports/coverage.zip",
        "deployment must preserve the structured coverage artifact gate"
    );

    const ecosystem::tracked_surface_file* setup_action
        = find_tracked_surface_file(
            generated_files, ".github/actions/setup-ecosystem/action.yml"
        );
    require_true(
        setup_action != nullptr,
        "tracked surface generation must include the local setup action"
    );
    const auto native_dependencies = setup_action->contents.substr(
        setup_action->contents.find("packages=("),
        setup_action->contents.find("if [ \"${{ inputs.install-docs }}\"")
            - setup_action->contents.find("packages=(")
    );
    require_contains(
        native_dependencies, "doxygen",
        "ordinary native documentation regressions require Doxygen without "
        "enabling optional presentation"
    );
    require_contains(
        native_dependencies, "graphviz",
        "ordinary native documentation regressions require the shared graph "
        "renderer"
    );
    require_contains(
        setup_action->contents,
        "repository: ${{ inputs.ecosystem-repository }}",
        "generated setup action must stay reusable through workflow inputs"
    );
    require_contains(
        setup_action->contents, "uses: vendor/qt@qt-pin",
        "generated setup action must use the configured immutable Qt action"
    );
    require_contains(
        setup_action->contents,
        "\"$docs_env/bin/python\" -m pip install sphinx breathe myst-parser "
        "\"${{ inputs.sphinx-theme-package }}\"",
        "generated setup action must install Breathe and the workflow-selected "
        "Sphinx theme in its private environment"
    );
    require_contains(
        setup_action->contents, "--parallel \"$BUILD_PARALLELISM\"",
        "generated setup action must cap build parallelism through inputs"
    );
    require_contains(
        setup_action->contents, "marx-binary=$build_root/marx",
        "generated setup action must expose the bootstrap Marx binary"
    );
    require_contains(
        setup_action->contents,
        "engels-binary=$checkout_root/$SOURCE_PATH/.ecosystem/build/project/"
        "desktop/debug/default/engels",
        "bootstrap must expose Engels at its original actor build location"
    );
    require_not_contains(
        setup_action->contents, "engels-binary=$build_root/engels",
        "a copied actor without its template bundle must not be advertised"
    );
    require_not_contains(
        setup_action->contents, "ecosystem-binary",
        "bootstrap must not expose a third actor"
    );
    require_not_contains(
        tests_workflow->contents, "ecosystem-binary",
        "workflows must use explicit owners"
    );
    require_contains(
        setup_action->contents, "build debug engels:engels",
        "bootstrap must build Engels through the actor-owned developer graph"
    );

    const ecosystem::tracked_surface_file* stage_action
        = find_tracked_surface_file(
            generated_files, ".github/actions/run-ecosystem-stage/action.yml"
        );
    require_true(
        stage_action != nullptr,
        "tracked surface generation must include the shared stage runner"
    );
    require_contains(
        stage_action->contents, "status as passed, failed, or skipped",
        "shared stage runner must expose non-fatal stage status reporting"
    );

    const ecosystem::tracked_surface_file* report_action
        = find_tracked_surface_file(
            generated_files,
            ".github/actions/publish-ecosystem-report/action.yml"
        );
    require_true(
        report_action != nullptr,
        "tracked surface generation must include the shared report publisher"
    );
    require_contains(
        report_action->contents, "issues.updateComment",
        "shared report publisher must update sticky pull request comments"
    );
    require_contains(
        report_action->contents, "issues.create({",
        "shared report publisher must create default-branch issues when "
        "needed"
    );
    require_contains(
        report_action->contents, "uses: actions/github-script@script-pin",
        "report publisher must use the configured immutable script action"
    );

    const ecosystem::tracked_surface_file* codeql_workflow
        = find_tracked_surface_file(
            generated_files, ".github/workflows/codeql.yml"
        );
    require_true(
        codeql_workflow != nullptr,
        "tracked surface generation must include the CodeQL workflow"
    );
    require_contains(
        codeql_workflow->contents, "uses: github/codeql-action/init@codeql-pin",
        "CodeQL workflow must use the configured immutable action ref"
    );

    const auto native_files = ecosystem::generate_tracked_surface_files(
        *report.value, root.path(), &errors
    );
    require_true(errors.empty(), join_lines(errors));
    for (const auto& file : native_files)
        require_true(
            !file.relative_path.generic_string().starts_with(".github"),
            "native generation must not render Bot-owned GitHub files"
        );
    const ecosystem::tracked_surface_file* clang_format
        = find_tracked_surface_file(native_files, ".clang-format");
    require_true(
        clang_format != nullptr,
        "tracked surface generation must include the shared format file"
    );
    require_contains(
        clang_format->contents, "ColumnLimit:     80",
        "tracked format file must retain the shipped style defaults"
    );
}

void test_github_export_uses_remote_setup() {
    temp_dir root;
    write_sample_build_project(root.path(), "sample");
    write_text(
        root.path() / "ecosystem.github.vars.json",
        "{\n"
        "  \"ecosystem_repository\": \"example/ecosystem\",\n"
        "  \"ecosystem_ref\": \"release/preview\",\n"
        "  \"ecosystem_setup_action\": "
        "\"example/ecosystem/.github/actions/setup-ecosystem@release/"
        "preview\",\n"
        "  \"ecosystem_build_parallelism\": \"3\",\n"
        "  \"sphinx_theme\": \"furo\",\n"
        "  \"sphinx_theme_package\": \"furo\"\n"
        "}\n"
    );

    const ecosystem::manifest_report report
        = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        report.errors.empty(),
        "sample manifest must load before remote-action tracked-surface "
        "generation"
    );
    require_true(
        report.value.has_value(),
        "sample manifest must parse before remote-action tracked-surface "
        "generation"
    );

    ecosystem::string_list errors;
    const std::vector<ecosystem::tracked_surface_file> generated_files
        = ecosystem::render_github_export_files(
            *report.value, root.path(), &errors
        );
    require_true(
        errors.empty(),
        "tracked surface generation must accept a remote setup action"
    );

    const ecosystem::tracked_surface_file* tests_workflow
        = find_tracked_surface_file(
            generated_files, ".github/workflows/tests.yml"
        );
    require_true(
        tests_workflow != nullptr,
        "remote-action tracked surface generation must include the tests "
        "workflow"
    );
    require_contains(
        tests_workflow->contents,
        "uses: "
        "example/ecosystem/.github/actions/setup-ecosystem@release/preview",
        "tests workflow must use the configured remote setup action"
    );
    require_not_contains(
        tests_workflow->contents, "uses: ./.github/actions/setup-ecosystem",
        "tests workflow must not keep the local setup action when a remote "
        "action is configured"
    );

    const ecosystem::tracked_surface_file* html_workflow
        = find_tracked_surface_file(
            generated_files, ".github/workflows/html.yml"
        );
    require_true(
        html_workflow != nullptr,
        "remote-action tracked surface generation must include the deploy "
        "workflow"
    );
    require_not_contains(
        html_workflow->contents, "Checkout ecosystem tool",
        "deploy workflow must stay thin when a remote setup action is used"
    );
    require_contains(
        tests_workflow->contents, "build-parallelism: 3",
        "tests workflow must forward configured build parallelism"
    );
    require_true(
        find_tracked_surface_file(
            generated_files, ".github/actions/run-ecosystem-stage/action.yml"
        ) != nullptr,
        "remote-action tracked surface generation must keep the shared stage "
        "runner"
    );
    require_true(
        find_tracked_surface_file(
            generated_files,
            ".github/actions/publish-ecosystem-report/action.yml"
        ) != nullptr,
        "remote-action tracked surface generation must keep the shared "
        "report publisher"
    );

    require_true(
        find_tracked_surface_file(
            generated_files, ".github/actions/setup-ecosystem/action.yml"
        ) == nullptr,
        "remote-action tracked surface generation must not materialize the "
        "local setup action"
    );
}

} // namespace ecosystem_test_support
