#include "test_cases.hpp"
#include "test_support.hpp"

namespace ecosystem_test_support {

void test_template_root_obeys_ecosystem_environment() {
    temp_dir root;
    scoped_env no_override("ECOSYSTEM_TEMPLATE_ROOT", "");
    const auto canonical = ecosystem::template_root_path();
    require_true(
        !canonical.empty(), "current template bundle must be available"
    );
    const auto selected = root.path() / "selected";
    write_text(selected / "cmake/surface_prefix.tpl", "# explicit override\n");
    scoped_env current_name("ECOSYSTEM_TEMPLATE_ROOT", selected.string());
    require_true(
        ecosystem::template_root_path() == selected,
        "the explicit Ecosystem template override must select its bundle"
    );
}

void test_loader_renders_repository_templates() {
    {
        temp_dir obsolete;
        write_text(obsolete.path() / ".clang-format", "obsolete format policy");
        write_text(
            obsolete.path() / ".github/workflows/tests.yml", "obsolete workflow"
        );
        scoped_env override(
            "ECOSYSTEM_TEMPLATE_ROOT", obsolete.path().string()
        );
        const auto current = ecosystem::generate_tracked_surface_files(
            sample_manifest(), obsolete.path()
        );
        const auto* format
            = find_tracked_surface_file(current, ".clang-format");
        const auto exported = ecosystem::render_github_export_files(
            sample_manifest(), obsolete.path()
        );
        const auto* workflow = find_tracked_surface_file(
            exported, ".github/workflows/tests.yml"
        );
        require_true(
            format && workflow,
            "canonical current template inputs must remain available"
        );
        require_true(
            format->contents != "obsolete format policy"
                && workflow->contents != "obsolete workflow",
            "old template filenames must not override the current canonical "
            "inputs"
        );
    }
    const fs::path mutation_template
        = ecosystem::locate_template_path("mutation/source.cpp.tpl");
    require_true(
        !mutation_template.empty(),
        "template loader must resolve mutation templates from the repo"
    );

    std::string error_message;
    const std::string source_contents = ecosystem::render_text_template(
        "mutation/source.cpp.tpl", { { "module_path", "sample/core" } },
        &error_message
    );
    require_true(
        error_message.empty(), "template loader must render mutation templates"
    );
    require_contains(
        source_contents, "#include \"sample/core.hpp\"",
        "mutation source template must substitute the module path"
    );

    error_message.clear();
    const std::string sphinx_contents = ecosystem::render_text_template(
        "tooling/sphinx_conf.py.tpl",
        {
            { "project_name", "\"sample\"" },
            { "exclude_patterns", "['_build']" },
            { "extensions", "    'myst_parser',\n" },
            { "source_suffix_markdown", "    '.md': 'markdown',\n" },
        },
        &error_message
    );
    require_true(
        error_message.empty(), "template loader must render tooling templates"
    );
    require_contains(
        sphinx_contents, "project = \"sample\"",
        "tooling templates must substitute the project name"
    );
    require_contains(
        sphinx_contents, "'myst_parser'",
        "tooling templates must preserve injected extension blocks"
    );
    require_contains(
        sphinx_contents, "sphinx_rtd_theme",
        "tooling templates must keep the default Read the Docs theme"
    );

    const fs::path shared_format_template
        = ecosystem::locate_template_path("tooling/clang-format.tpl");
    require_true(
        !shared_format_template.empty(),
        "template loader must resolve the shared format template"
    );
    require_contains(
        read_text(shared_format_template), "ColumnLimit:     80",
        "template loader must retain the shipped format defaults "
        "when it is available"
    );

    const fs::path shared_workflow_template = ecosystem::locate_template_path(
        "tracked/.github/workflows/tests.yml.tpl"
    );
    require_true(
        !shared_workflow_template.empty(),
        "template loader must resolve the shared workflow template"
    );
    require_contains(
        shared_workflow_template.generic_string(),
        "/assets/templates/tracked/.github/workflows/tests.yml.tpl",
        "template loader must prefer the executable-owned workflow "
        "template when it is available"
    );

    const fs::path shared_action_template = ecosystem::locate_template_path(
        "bot/.github/actions/setup-ecosystem/action.yml.tpl"
    );
    require_true(
        !shared_action_template.empty(),
        "template loader must resolve the shared GitHub action template"
    );
    require_contains(
        shared_action_template.generic_string(),
        "/assets/templates/bot/.github/actions/setup-ecosystem/"
        "action.yml.tpl",
        "template loader must prefer the executable-owned GitHub action "
        "template when it is available"
    );

    const fs::path shared_doxygen_template
        = ecosystem::locate_template_path("tooling/Doxyfile.tpl");
    require_true(
        !shared_doxygen_template.empty(),
        "template loader must resolve the shared Doxygen template"
    );
    require_contains(
        shared_doxygen_template.generic_string(),
        "/assets/templates/tooling/Doxyfile.tpl",
        "template loader must prefer the executable-owned Doxygen template"
    );

    error_message.clear();
    const std::string doxygen_contents = ecosystem::render_text_template(
        "tooling/Doxyfile.tpl",
        { { "project_name", "\"sample\"" },
          { "project_version", "\"2.3.4\"" },
          { "input_files", "\"src/main.cpp\"" },
          { "output_dir", "\".ecosystem/doxygen\"" },
          { "warning_log", "\".ecosystem/doxygen/warnings.log\"" },
          { "clang_database", "\"\"" } },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render the shared Doxygen template"
    );
    require_contains(
        doxygen_contents, "PROJECT_NAME           = \"sample\"",
        "shared Doxygen template must substitute the project name"
    );
    require_contains(
        doxygen_contents, "OUTPUT_DIRECTORY       = \".ecosystem/doxygen\"",
        "shared Doxygen template must keep the ecosystem-local "
        "output directory"
    );

    const fs::path shared_cmake_template
        = ecosystem::locate_template_path("cmake/surface_prefix.tpl");
    require_true(
        !shared_cmake_template.empty(),
        "template loader must resolve shared CMake surface templates"
    );
    require_true(
        shared_cmake_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR) / "assets/templates/cmake"
                / "surface_prefix.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned CMake template "
        "when it is available"
    );

    error_message.clear();
    const std::string doctor_probe_contents = ecosystem::render_text_template(
        "cmake/doctor_probe.tpl",
        {
            { "cpp_standard", "20" },
            { "package_surface",
              "find_package(nlohmann_json CONFIG REQUIRED)\n" },
        },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render the shared doctor probe template"
    );
    require_contains(
        doctor_probe_contents, "set(CMAKE_CXX_STANDARD 20)",
        "doctor probe template must substitute the project C++ standard"
    );
    require_contains(
        doctor_probe_contents, "find_package(nlohmann_json CONFIG REQUIRED)",
        "doctor probe template must preserve injected package surface text"
    );

    const fs::path shared_runtime_template
        = ecosystem::locate_template_path("release/runtime_scan.cmake.tpl");
    require_true(
        shared_runtime_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR)
                / "assets/templates/release/runtime_scan.cmake.tpl")
                   .lexically_normal(),
        "upstream runtime preparation uses executable-owned templates"
    );
    error_message.clear();
    const auto runtime_scan = ecosystem::render_text_template(
        "release/runtime_scan.cmake.tpl",
        { { "executables", "sample" },
          { "libraries", "" },
          { "directories", "" },
          { "resolved_path", "runtime.txt" } },
        &error_message
    );
    require_true(error_message.empty(), error_message);
    require_contains(
        runtime_scan, "file(GET_RUNTIME_DEPENDENCIES",
        "render the retained preparation scanner"
    );
    require_contains(
        runtime_scan, "sample", "substitute the selected product output"
    );

    const fs::path shared_benchmark_template
        = ecosystem::locate_template_path("benchmark/plot.svg.tpl");
    require_true(
        !shared_benchmark_template.empty(),
        "template loader must resolve shared benchmark templates"
    );
    require_true(
        shared_benchmark_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR) / "assets/templates/benchmark"
                / "plot.svg.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned benchmark "
        "template when it is available"
    );

    error_message.clear();
    const std::string benchmark_svg = ecosystem::render_text_template(
        "benchmark/plot.svg.tpl",
        {
            { "svg_width", "960" },
            { "svg_height", "540" },
            { "margin_left", "80.00" },
            { "margin_top", "50.00" },
            { "plot_width", "660.00" },
            { "plot_height", "420.00" },
            { "title", "sample plot" },
            { "x_axis_label_y", "522.00" },
            { "y_axis_label_y", "260.00" },
            { "y_ticks", "  <line />\n" },
            { "x_ticks", "  <text>64</text>\n" },
            { "series_layers", "  <polyline />\n" },
        },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render the shared benchmark template"
    );
    require_contains(
        benchmark_svg, "sample plot",
        "benchmark templates must substitute the plot title"
    );
    require_contains(
        benchmark_svg, "GFLOPs/s",
        "benchmark templates must preserve the throughput axis label"
    );

    const fs::path shared_package_surface_template
        = ecosystem::locate_template_path(
            "cmake/package_surface/add_interface_library.tpl"
        );
    require_true(
        !shared_package_surface_template.empty(),
        "template loader must resolve shared package-surface templates"
    );
    require_true(
        shared_package_surface_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR)
                / "assets/templates/cmake/package_surface/"
                  "add_interface_library.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned package-surface "
        "template when it is available"
    );

    error_message.clear();
    const std::string package_surface_line = ecosystem::render_text_template(
        "cmake/package_surface/target_link_libraries_single.tpl",
        {
            { "indent", {} },
            { "target_name", "sample_support" },
            { "library", "sample::core" },
        },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render the shared package-surface template"
    );
    require_contains(
        package_surface_line,
        "target_link_libraries(sample_support INTERFACE sample::core)",
        "package-surface templates must substitute target link bindings"
    );

    const fs::path shared_sync_surface_template
        = ecosystem::locate_template_path("cmake/generated_tests_block.tpl");
    require_true(
        !shared_sync_surface_template.empty(),
        "template loader must resolve shared sync CMake templates"
    );
    require_true(
        shared_sync_surface_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR)
                / "assets/templates/cmake/generated_tests_block.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned sync CMake "
        "template when it is available"
    );

    error_message.clear();
    const std::string path_set_block = ecosystem::render_text_template(
        "cmake/path_set_block.tpl",
        {
            { "variable_name", "SAMPLE_HEADERS" },
            { "paths_block",
              "        ${CMAKE_CURRENT_SOURCE_DIR}/include/sample/core.hpp\n" },
        },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render shared path-set templates"
    );
    require_contains(
        path_set_block, "set(SAMPLE_HEADERS",
        "path-set templates must substitute the variable name"
    );
    require_contains(
        path_set_block, "include/sample/core.hpp",
        "path-set templates must preserve injected path entries"
    );

    error_message.clear();
    const std::string install_target_block = ecosystem::render_text_template(
        "cmake/install_target.tpl", { { "target_name", "sample__app" } },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render shared install templates"
    );
    require_contains(
        install_target_block, "install(TARGETS sample__app",
        "install templates must substitute the target name"
    );

    const fs::path shared_artifact_template
        = ecosystem::locate_template_path("cmake/artifact/library.tpl");
    require_true(
        !shared_artifact_template.empty(),
        "template loader must resolve shared artifact CMake templates"
    );
    require_true(
        shared_artifact_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR)
                / "assets/templates/cmake/artifact/library.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned artifact CMake "
        "template when it is available"
    );

    error_message.clear();
    const std::string artifact_link_block = ecosystem::render_text_template(
        "cmake/artifact/link_libraries.tpl",
        {
            { "target_name", "sample__app" },
            { "link_scope", "PRIVATE" },
            { "link_targets_block", "    sample__core\n    sample::dep\n" },
        },
        &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render shared artifact templates"
    );
    require_contains(
        artifact_link_block, "target_link_libraries(sample__app PRIVATE",
        "artifact templates must substitute the target and link scope"
    );
    require_contains(
        artifact_link_block, "sample::dep",
        "artifact templates must preserve injected link targets"
    );

    const fs::path shared_component_template = ecosystem::locate_template_path(
        "cmake/component/tests_guard_open.tpl"
    );
    require_true(
        !shared_component_template.empty(),
        "template loader must resolve shared artifact CMake templates"
    );
    require_true(
        shared_component_template.lexically_normal()
            == (fs::path(ECOS_TEST_SOURCE_DIR)
                / "assets/templates/cmake/component/tests_guard_open.tpl")
                   .lexically_normal(),
        "template loader must prefer the executable-owned artifact CMake "
        "template when it is available"
    );

    error_message.clear();
    const std::string gtest_warning_block = ecosystem::render_text_template(
        "cmake/component/gtest_guard_else.tpl",
        { { "component_id", "sample_tests" } }, &error_message
    );
    require_true(
        error_message.empty(),
        "template loader must render shared artifact templates"
    );
    require_contains(
        gtest_warning_block,
        "GTest not found; skipping test component sample_tests",
        "artifact templates must substitute the artifact id in warnings"
    );
}

} // namespace ecosystem_test_support
