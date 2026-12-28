#include "test_cases.hpp"
#include "test_support.hpp"
#include <algorithm>

namespace ecosystem_test_support {

void test_check_capabilities_require_enabled_runnable_artifacts() {
    temp_dir root;
    json authored
        = { { "id", "disabled_checks" },
            { "description", "Disabled check ownership" },
            { "facade", "core:lib" },
            { "artifacts",
              json::array(
                  { { { "id", "core:lib" },
                      { "root", "." },
                      { "kind", "static_lib" },
                      { "owns", { "answer", "tests", "benchmarks" } },
                      { "tests", { { "gtest", false } } },
                      { "benchmarks", { { "google_benchmark", false } } } } }
              ) } };
    write_text(root.path() / "manifest.json", authored.dump(2));
    write_text(
        root.path() / "include/answer.hpp", "#pragma once\nint answer();\n"
    );
    write_text(root.path() / "src/answer.cpp", "int answer() { return 42; }\n");
    write_text(root.path() / "tests/disabled.cpp", "#error disabled tests\n");
    write_text(
        root.path() / "benchmarks/disabled.cpp",
        "#error not a runnable benchmark\n"
    );
    for (const auto& flags : { json::object(), json { { "gtest", false } } }) {
        authored["artifacts"][0]["tests"] = flags;
        write_text(root.path() / "manifest.json", authored.dump(2));
        add_library_demo_fixture(
            root.path(), "core:lib", "answer.hpp", "answer() == 42"
        );
        auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
        require_true(loaded.errors.empty(), join_lines(loaded.errors));
        require_true(
            !ecosystem::has_tests_enabled(*loaded.value),
            "owned but disabled tests must not establish capability"
        );
        require_true(
            !ecosystem::has_benchmarks_enabled(*loaded.value),
            "framework metadata alone must not fabricate a benchmark executable"
        );
        require_true(
            ecosystem::benchmark_artifact_refs(*loaded.value).empty(),
            "nonrunnable components must not become benchmark selections"
        );
        const auto generated = ecosystem::generate_developer_cmakelists(
            *loaded.value, root.path()
        );
        require_not_contains(
            generated, "enable_testing()",
            "disabled tests must not enable CTest"
        );
        require_not_contains(
            generated, "add_test(",
            "disabled tests must not register CTest entries"
        );
        require_not_contains(
            generated, "GTest",
            "disabled frameworks must not be discovered or linked"
        );
        require_not_contains(
            generated, "find_package(benchmark",
            "nonrunnable benchmark metadata must not affect production"
        );
    }
    authored["artifacts"][0]["owns"] = { "answer" };
    authored["artifacts"][0]["tests"] = { { "gtest", true } };
    write_text(root.path() / "manifest.json", authored.dump(2));
    add_library_demo_fixture(
        root.path(), "core:lib", "answer.hpp", "answer() == 42"
    );
    const auto unowned
        = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(unowned.errors.empty(), join_lines(unowned.errors));
    require_true(
        !ecosystem::has_tests_enabled(*unowned.value),
        "unowned files cannot supply runnable test capability"
    );
    const auto generated
        = ecosystem::generate_developer_cmakelists(*unowned.value, root.path());
    require_not_contains(
        generated, "add_test(",
        "an empty owned test inventory must not emit a runnable test"
    );
    require_not_contains(
        generated, "find_package(GTest",
        "unowned tests must not trigger dependency discovery"
    );
}

void test_cmake_surfaces_have_canonical_eof() {
    temp_dir root;
    const auto empty = root.path() / "empty";
    const auto output = root.path() / "CMakeLists.txt";
    write_text(empty, "");
    for (const auto& value :
         { sample_build_manifest("eof_executable"), sample_library_manifest(),
           sample_interface_library_manifest(), sample_multi_library_manifest(),
           sample_dual_run_manifest(), sample_qttest_manifest() }) {
        for (const auto& contents :
             { ecosystem::generate_cmakelists(value, root.path()),
               ecosystem::generate_developer_cmakelists(value, root.path()),
               ecosystem::generate_distribution_cmakelists(
                   value, root.path()
               ) }) {
            require_true(
                contents.size() >= 2 && contents.back() == '\n'
                    && contents.find_last_not_of(" \t\r\n")
                        == contents.size() - 2,
                "every CMake surface must have exactly one final newline "
                "without trailing blank lines or spaces"
            );
            write_text(output, contents);
            const auto checked = ecosystem::capture_command_result(
                { "git", "diff", "--no-index", "--check", "--", empty.string(),
                  output.string() },
                root.path()
            );
            // --no-index returns 1 for the nonempty diff; whitespace errors
            // add diagnostics and set a separate failure bit.
            require_true(
                checked.exit_code == 1 && checked.output.empty(),
                "generated CMake must pass Git whitespace validation: "
                    + checked.output
            );
        }
    }
}

void test_sync_matches_tracked_surfaces() {
    const ecosystem::manifest_report report = ecosystem::load_manifest(
        fs::path(ECOS_TEST_SOURCE_DIR) / "manifest.json"
    );
    require_true(
        report.errors.empty(), "self manifest must load before sync comparison"
    );
    require_true(report.value.has_value(), "self manifest must be available");

    ecosystem::string_list errors;
    const std::vector<ecosystem::tracked_surface_file> generated_files
        = ecosystem::generate_tracked_surface_files(
            *report.value, fs::path(ECOS_TEST_SOURCE_DIR), &errors
        );
    require_true(
        errors.empty(),
        "tracked surface generation must succeed for self-hosting"
    );

    const auto local_paths = ecosystem::ignored_local_surface_paths();
    for (const ecosystem::tracked_surface_file& file_value : generated_files) {
        if (std::find(
                local_paths.begin(), local_paths.end(), file_value.relative_path
            )
            != local_paths.end()) {
            continue;
        }
        require_true(
            read_text(fs::path(ECOS_TEST_SOURCE_DIR) / file_value.relative_path)
                == file_value.contents,
            "generated tracked surface must match tracked file: "
                + file_value.relative_path.generic_string()
        );
    }
}

void test_facade_limits_entry_closure() {
    temp_dir root;
    const ecosystem::manifest manifest_value = sample_dependency_manifest();
    const std::string generated_cmake
        = ecosystem::generate_cmakelists(manifest_value, root.path());

    require_contains(
        generated_cmake, "add_library(core__lib STATIC",
        "tracked facade must include the linked library closure"
    );
    require_contains(
        generated_cmake, "add_executable(app__app",
        "tracked facade must include the facade entry artifact"
    );
    require_not_contains(
        generated_cmake, "desktop__support",
        "tracked facade must exclude unrelated non-entry components"
    );
    require_not_contains(
        generated_cmake, "tests__tests",
        "tracked facade must exclude test-only components"
    );
    require_not_contains(
        generated_cmake, "benchmarks__bench",
        "tracked facade must exclude benchmark-only components"
    );
    require_not_contains(
        generated_cmake, "ECOSYSTEM_BUILD_TESTS",
        "tracked facade must not expose developer-only test toggles"
    );
}

void test_developer_surface_includes_full_graph() {
    temp_dir root;
    const ecosystem::manifest manifest_value = sample_dependency_manifest();
    const std::string generated_cmake
        = ecosystem::generate_developer_cmakelists(manifest_value, root.path());

    require_contains(
        generated_cmake,
        "get_filename_component(ECOSYSTEM_PROJECT_ROOT "
        "\"${CMAKE_CURRENT_SOURCE_DIR}/../..\" ABSOLUTE)",
        "developer surface must anchor generated sources back to "
        "the project root"
    );
    require_contains(
        generated_cmake, "desktop__support",
        "developer surface must include non-facade project components"
    );
    require_contains(
        generated_cmake, "if (ECOSYSTEM_BUILD_TESTS)",
        "developer surface must retain test toggles for ecosystem-owned builds"
    );
    require_contains(
        generated_cmake, "if (ECOSYSTEM_BUILD_BENCHMARKS)",
        "developer surface must retain benchmark toggles for "
        "ecosystem-owned builds"
    );
    require_contains(
        generated_cmake, "${ECOSYSTEM_PROJECT_ROOT}/src/main.cpp",
        "developer surface must reference project-owned sources "
        "through the local root anchor"
    );
}

} // namespace ecosystem_test_support
