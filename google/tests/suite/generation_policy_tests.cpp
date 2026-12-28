#include "test_cases.hpp"
#include "test_support.hpp"

namespace ecosystem_test_support {

void test_ignored_local_surfaces_respect_repository_policy() {
    temp_dir root;
    write_sample_build_project(root.path(), "sample");
    move_sample_into_core_block(root.path());
    require_sync_success(root.path(), "local configuration fixture must sync");
    const auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        loaded.value.has_value() && loaded.errors.empty(),
        "fixture manifest must load"
    );
    const auto paths = ecosystem::ignored_local_surface_paths();
    require_true(
        paths.size() == 2U,
        "canonical local configuration policy must cover both Clang files"
    );
    for (const auto& path : paths) {
        require_true(
            fs::is_regular_file(root.path() / path),
            "sync must retain local generation capability"
        );
    }
    for (const unsigned present_mask : { 0U, 1U, 2U, 3U }) {
        for (std::size_t i = 0; i < paths.size(); ++i) {
            fs::remove(root.path() / paths[i]);
            if ((present_mask & (1U << i)) != 0U) {
                write_text(
                    root.path() / paths[i], "# locally selected configuration\n"
                );
            }
        }
        require_true(
            ecosystem::tracked_surface_drift(root.path(), *loaded.value)
                .empty(),
            "absent/partial/edited ignored configurations must not be tracked "
            "drift"
        );
        for (const auto& command : { "doctor repo", "check repo" }) {
            const auto result = run_cli(root.path(), command);
            require_true(
                result.exit_code == 0,
                std::string(command)
                    + " must accept optional configurations: " + result.output
            );
            for (std::size_t i = 0; i < paths.size(); ++i) {
                require_true(
                    fs::exists(root.path() / paths[i])
                        == ((present_mask & (1U << i)) != 0U),
                    "read-only checks must not create local configuration"
                );
            }
        }
    }
    // GitHub files are Ecosystem-Bot's: native sync neither creates nor
    // checks them, and malformed Bot configuration cannot block native work.
    require_true(
        !fs::exists(root.path() / ".github"),
        "native sync must not write Bot-owned GitHub files"
    );
    write_text(
        root.path() / ".github/workflows/tests.yml", "name: Bot owned\n"
    );
    write_text(root.path() / "ecosystem.github.vars.json", "{ not json");
    require_true(
        ecosystem::tracked_surface_drift(root.path(), *loaded.value).empty(),
        "Bot-owned files and configuration must not be native drift"
    );
    require_true(
        run_cli(root.path(), "check repo").exit_code == 0,
        "repository check must ignore Bot-owned GitHub files"
    );
    require_sync_success(
        root.path(), "malformed Bot configuration must not block native sync"
    );
    require_true(
        read_text(root.path() / ".github/workflows/tests.yml")
            == "name: Bot owned\n",
        "native sync must leave Bot-owned files untouched"
    );
    fs::remove_all(root.path() / ".github");
    fs::remove(root.path() / "ecosystem.github.vars.json");
    const auto ignore = root.path() / ".gitignore";
    const auto ignore_contents = read_text(ignore);
    write_text(ignore, "# missing canonical local ignore rules\n");
    require_contains(
        join_lines(
            ecosystem::tracked_surface_drift(root.path(), *loaded.value)
        ),
        ".gitignore is out of sync",
        "unignored generated configuration must not relax required ignore "
        "policy"
    );
    write_text(ignore, ignore_contents);

    // Exercise the tracked-file branch without creating or mutating a Git
    // index.
    temp_dir fake_tools;
    write_executable_script(
        fake_tools.path() / "git",
        "#!/bin/sh\ncase \"$1\" in\n"
        "rev-parse) if [ \"$2\" = --show-toplevel ]; then printf '%s\\n' "
        "\"$POLICY_TEST_ROOT\"; fi ;;\n"
        "ls-files) printf '.clang-format\\n.clang-tidy\\n' ;;\nesac\n"
    );
    for (const auto& path : paths)
        write_text(root.path() / path, "# local\n");
    scoped_env project_env("POLICY_TEST_ROOT", root.path().string());
    scoped_env path_env(
        "PATH", fake_tools.path().string() + ":" + current_path_env()
    );
    for (const bool present : { true, false }) {
        if (!present)
            for (const auto& path : paths)
                fs::remove(root.path() / path);
        const auto issues
            = join_lines(ecosystem::forbidden_repository_entries(root.path()));
        for (const auto& path : paths) {
            require_contains(
                issues,
                path.generic_string()
                    + ": ignored local generated configuration must not be "
                      "tracked",
                "repository check must reject tracked local configurations "
                "even when absent"
            );
        }
    }
}

void test_ignored_local_rules_match_git() {
    const auto git = ecosystem::find_command_path("git");
    if (git.empty())
        return;
    const auto metadata = ecosystem::capture_command_result(
        { git, "--no-optional-locks", "rev-parse", "--absolute-git-dir" },
        fs::path(ECOS_TEST_SOURCE_DIR)
    );
    if (metadata.exit_code != 0)
        return; // Git is not required in a source distribution.
    std::string git_dir = metadata.output;
    while (!git_dir.empty()
           && (git_dir.back() == '\n' || git_dir.back() == '\r'))
        git_dir.pop_back();
    temp_dir root;
    write_text(root.path() / ".gitignore", ecosystem::generate_gitignore());
    for (const auto& path :
         { ".clang-format", ".clang-tidy", "core/.clang-format",
           "core/.clang-tidy", "core/source.cpp", "core/source.hpp",
           ".ecosystem/local.json", "build-debug/output.o",
           "assets/sets/.card_set_cache/file.svg" }) {
        write_text(root.path() / path, "fixture\n");
        const auto result = ecosystem::capture_command_result(
            { git, "--no-optional-locks", "check-ignore", "--no-index",
              "--verbose", path },
            root.path(),
            { { "GIT_DIR", git_dir },
              { "GIT_WORK_TREE", root.path().string() },
              { "GIT_OPTIONAL_LOCKS", "0" } }
        );
        const std::string name(path);
        const bool ignored = name == ".clang-format" || name == ".clang-tidy"
            || name.starts_with(".ecosystem/")
            || name.starts_with("build-debug/")
            || name.find(".card_set_cache/") != std::string::npos;
        require_true(
            result.exit_code == (ignored ? 0 : 1),
            "actual Git ignore decision must match policy: " + name
                + result.output
        );
    }
}

void test_repository_rejects_legacy_scaffolding() {
    temp_dir root;
    write_sample_build_project(root.path(), "sample");

    write_text(
        root.path() / "scripts/build.sh", "#!/usr/bin/env bash\nexit 0\n"
    );
    write_text(root.path() / "Makefile", "all:\n\t@true\n");
    write_text(root.path() / "Doxyfile", "PROJECT_NAME = legacy\n");
    write_text(root.path() / "cli/run.sh", "#!/usr/bin/env bash\nexit 0\n");
    write_text(root.path() / "cov/index.html", "<html></html>\n");
    write_text(root.path() / "bench/bench_log.txt", "bench\n");
    write_text(root.path() / "java-report/index.html", "<html></html>\n");
    write_text(root.path() / "cmake/legacy.cmake", "# legacy\n");
    write_text(
        root.path() / "frontend/CMakeLists.txt",
        "cmake_minimum_required(VERSION 3.20)\nproject(legacy)\n"
    );

    const ecosystem::string_list issues
        = ecosystem::forbidden_repository_entries(root.path());
    std::ostringstream rendered;
    for (const std::string& issue : issues) {
        rendered << issue << "\n";
    }

    require_contains(
        rendered.str(), "scripts/: script directories are forbidden",
        "repository scan must flag committed script directories"
    );
    require_contains(
        rendered.str(), "Makefile: Makefiles are forbidden",
        "repository scan must flag committed Makefiles"
    );
    require_contains(
        rendered.str(), "Doxyfile: committed Doxyfile is forbidden",
        "repository scan must flag committed Doxyfiles"
    );
    require_contains(
        rendered.str(), "cli/run.sh: committed shell wrappers are forbidden",
        "repository scan must flag committed shell wrappers outside "
        "scripts directories"
    );
    require_contains(
        rendered.str(), "cov/: generated coverage reports are forbidden",
        "repository scan must flag committed coverage reports"
    );
    require_contains(
        rendered.str(), "bench/: generated benchmark reports are forbidden",
        "repository scan must flag committed benchmark reports"
    );
    require_contains(
        rendered.str(), "java-report/: generated Java reports are forbidden",
        "repository scan must flag committed Java report output"
    );
    require_contains(
        rendered.str(), "cmake/legacy.cmake: extra CMake modules are forbidden",
        "repository scan must flag committed auxiliary CMake modules"
    );
    require_contains(
        rendered.str(),
        "frontend/CMakeLists.txt: nested CMakeLists.txt files are forbidden",
        "repository scan must flag nested CMake entry files"
    );
}

void test_repository_handles_gitlink_roots() {
    if (!ecosystem::command_exists("git")) {
        return;
    }

    temp_dir root;
    const fs::path workspace_root = root.path() / "workspace";
    const fs::path project_root = workspace_root / "sample";
    write_sample_build_project(project_root, "sample");
    write_text(
        project_root / "scripts/build.sh", "#!/usr/bin/env bash\nexit 0\n"
    );

    require_true(
        ecosystem::run_command({ "git", "init", "-q" }, workspace_root) == 0,
        "gitlink repository regression test must initialize a temporary "
        "git repo"
    );
    require_true(
        ecosystem::run_command(
            {
                "git",
                "update-index",
                "--add",
                "--cacheinfo",
                "160000,1111111111111111111111111111111111111111,sample",
            },
            workspace_root
        ) == 0,
        "gitlink repository regression test must add a synthetic gitlink entry"
    );

    const ecosystem::string_list issues
        = ecosystem::forbidden_repository_entries(project_root);
    std::ostringstream rendered;
    for (const std::string& issue : issues) {
        rendered << issue << "\n";
    }

    require_contains(
        rendered.str(), "scripts/: script directories are forbidden",
        "gitlink-backed repository scans must fall back to the "
        "filesystem when git lists only the project entry"
    );
}

void test_local_setup_preserves_style_files() {
    temp_dir root;
    ecosystem::ensure_local_artifacts(root.path(), true, true);

    require_true(
        !fs::exists(root.path() / ".clang-format"),
        "local artifact materialization must not rewrite the tracked "
        "format surface"
    );
    require_true(
        !fs::exists(root.path() / ".clang-tidy"),
        "local artifact materialization must not rewrite the tracked "
        "tidy surface"
    );
    require_true(
        fs::exists(root.path() / ".ecosystem" / "source"),
        "local artifact materialization must still prepare the "
        "ecosystem state root"
    );
}

} // namespace ecosystem_test_support
