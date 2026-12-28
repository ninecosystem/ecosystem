#include "../ci.hpp"
#include "../test_support.hpp"

namespace ecosystem_test_support {

void test_ci_compiler_cache_configuration() {
    temp_dir root;
    const auto action = ecosystem::render_required_text_template(
        "bot/.github/actions/setup-ecosystem/action.yml.tpl",
        { { "checkout_action", "actions/checkout@v4" },
          { "install_qt_action", "vendor/qt@pin" } }
    );
    const auto script = root.path() / "cache.sh";
    const auto environment = root.path() / "environment";
    write_text(script, ci_shell(action, "Configure compiler cache", 6));
    auto result = ecosystem::capture_command_result(
        { "bash", "-e", "-o", "pipefail", script.string() }, root.path(),
        { { "GITHUB_WORKSPACE", root.path().string() },
          { "GITHUB_ENV", environment.string() } }
    );
    require_true(result.exit_code == 0, result.output);
    std::map<std::string, std::string> values;
    std::istringstream lines(read_text(environment));
    std::string line;
    while (std::getline(lines, line)) {
        const auto split = line.find('=');
        require_true(
            split != std::string::npos, "cache export must be KEY=VALUE"
        );
        values.emplace(line.substr(0, split), line.substr(split + 1));
    }
    require_true(
        values.contains("CCACHE_NODIRECT") && values.contains("CCACHE_NODEPEND")
            && values.at("CCACHE_NODIRECT") == "1"
            && values.at("CCACHE_NODEPEND") == "1"
            && !values.contains("CCACHE_DIRECT")
            && !values.contains("CCACHE_DEPEND"),
        "negative boolean variables must select preprocessor caching"
    );
    require_true(
        values.at("CCACHE_COMPILERCHECK") == "content"
            && values.at("CCACHE_SLOPPINESS").empty()
            && values.at("CCACHE_MAXSIZE") == "500M"
            && values.at("CMAKE_C_COMPILER_LAUNCHER") == "ccache"
            && values.at("CMAKE_CXX_COMPILER_LAUNCHER") == "ccache"
            && !values.contains("CCACHE_DISABLE"),
        "bootstrap must retain safe caching for both compilers"
    );
    const auto ccache = ecosystem::find_command_path("ccache");
    if (ccache.empty()) {
        std::cout << "[not-run] actual ccache configuration/compiler probe: "
                     "ccache is unavailable\n";
        return;
    }
    std::vector<std::pair<std::string, std::string>> build_environment(
        values.begin(), values.end()
    );
    for (const auto* option : { "direct_mode", "depend_mode", "disable" }) {
        result = ecosystem::capture_command_result(
            { ccache, "--get-config", option }, root.path(), build_environment
        );
        require_true(
            result.exit_code == 0 && result.output == "false\n",
            std::string("actual cache option must be false: ")
                .append(option)
                .append("\n")
                .append(result.output)
        );
    }
    write_text(
        root.path() / "CMakeLists.txt",
        "cmake_minimum_required(VERSION 3.20)\n"
        "project(cache_probe LANGUAGES C CXX)\n"
        "add_executable(c_probe main.c)\n"
        "add_executable(cxx_probe main.cpp)\n"
    );
    for (const auto* source : { "main.c", "main.cpp" })
        write_text(root.path() / source, "int main(void) { return 0; }\n");
    const auto build = root.path() / "build";
    result = ecosystem::capture_command_result(
        { "cmake", "-S", root.path().string(), "-B", build.string(),
          "-DCMAKE_BUILD_TYPE=Debug" },
        root.path(), build_environment
    );
    require_true(
        result.exit_code == 0,
        "actual C/C++ compiler detection with cache must succeed:\n"
            + result.output
    );
    result = ecosystem::capture_command_result(
        { "cmake", "--build", build.string(), "--parallel", "2" }, root.path(),
        build_environment
    );
    require_true(result.exit_code == 0, result.output);
    for (const auto* binary : { "c_probe", "cxx_probe" }) {
        result
            = ecosystem::capture_command_result({ (build / binary).string() });
        require_true(result.exit_code == 0, "cached probe must execute");
    }
    build_environment.emplace_back("CCACHE_DISABLE", "1");
    result = ecosystem::capture_command_result(
        { "cmake", "--build", build.string(), "--clean-first", "--parallel",
          "2" },
        root.path(), build_environment
    );
    require_true(
        result.exit_code == 0,
        "CodeQL's uncached traced compilation must remain valid:\n"
            + result.output
    );
}

void test_ci_bootstrap_layouts() {
    scoped_env no_template_override("ECOSYSTEM_TEMPLATE_ROOT", "");
    const auto action = ecosystem::render_required_text_template(
        "bot/.github/actions/setup-ecosystem/action.yml.tpl",
        { { "checkout_action", "actions/checkout@v4" },
          { "install_qt_action", "vendor/qt@pin" } }
    );
    require_contains(
        action, "if: ${{ inputs.bootstrap == 'repository' }}",
        "self-bootstrap must not fetch a different tooling revision"
    );
    require_not_contains(
        action, "sparse-checkout",
        "consumer layout cannot assume a parent monorepo"
    );
    require_contains(
        action, "repository: nlohmann/json\n        ref: v3.12.0",
        "clean Ubuntu runners must obtain the declared JSON version"
    );
    require_contains(
        action, "CMAKE_PREFIX_PATH=$prefix",
        "bootstrapped prerequisites must reach local child builds"
    );
    require_contains(
        action, "ENGELS_BINARY: ${{ steps.paths.outputs.engels-binary }}",
        "the build step must validate the same actor path advertised to callers"
    );
    const auto prepare = ci_shell(action, "Set ecosystem paths", 6);
    const auto build = ci_shell(action, "Build Marx and Engels", 6);
    temp_dir fixture;
    const auto repository = fixture.path() / "provider";
    const auto source = repository / "nested/tool source";
    const auto git = [&](const ecosystem::string_list& args) {
        auto command = ecosystem::string_list { "git" };
        command.insert(command.end(), args.begin(), args.end());
        const auto result
            = ecosystem::capture_command_result(command, repository);
        require_true(
            result.exit_code == 0,
            "isolated revision fixture failed: " + result.output
        );
    };
    write_text(
        source / "CMakeLists.txt",
        "cmake_minimum_required(VERSION 3.20)\nproject(tooling_fixture "
        "LANGUAGES C)\n"
        "add_executable(marx actor.c)\n"
    );
    write_text(source / "manifest.json", "{}\n");
    write_text(source / "assets/templates/version.txt", "runtime data\n");
    write_text(
        source / "prepare.sh",
        "set -eu\nmkdir -p .ecosystem/source\n"
        "cat > .ecosystem/source/CMakeLists.txt <<'CMAKE'\n"
        "cmake_minimum_required(VERSION 3.20)\nproject(actor_owned LANGUAGES "
        "C)\n"
        "add_executable(engels ../../actor.c)\nCMAKE\n"
        "cmake -S .ecosystem/source -B "
        ".ecosystem/build/project/desktop/debug/default\n"
        "cmake --build .ecosystem/build/project/desktop/debug/default\n"
    );
    write_text(
        source / "actor.c",
        "#include <stdio.h>\n#include <stdlib.h>\nint main(int argc, char "
        "**argv) { (void)argv; "
        "if(argc > 1) return system(\"bash prepare.sh\") == 0 ? 0 : 1; "
        "puts(\"old-revision\"); return 0; }\n"
    );
    git({ "init", "-q" });
    git({ "add", "." });
    git({ "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
          "commit", "-qm", "old" });
    git({ "tag", "old" });
    write_text(
        source / "actor.c",
        "#include <stdio.h>\n#include <stdlib.h>\nint main(int argc, char "
        "**argv) { (void)argv; "
        "if(argc > 1) return system(\"bash prepare.sh\") == 0 ? 0 : 1; "
        "puts(\"reviewed-revision\"); return 0; }\n"
    );
    git({ "add", "." });
    git({ "-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
          "commit", "-qm", "reviewed" });
    git({ "tag", "reviewed" });

    for (const auto* mode : { "checkout", "repository" }) {
        temp_dir workspace;
        const auto clone_root = std::string(mode) == "checkout"
            ? workspace.path() / "review"
            : workspace.path() / ".ecosystem/tooling/source";
        const auto clone = ecosystem::capture_command_result(
            { "git", "clone", "-q", repository.string(), clone_root.string() }
        );
        require_true(
            clone.exit_code == 0, "fixture must clone without remote access"
        );
        const auto selected_ref
            = std::string(mode) == "checkout" ? "reviewed" : "old";
        require_true(
            ecosystem::capture_command_result(
                { "git", "checkout", "-q", selected_ref }, clone_root
            )
                    .exit_code
                == 0,
            "fixture checkout must select the requested revision"
        );
        const auto project
            = std::string(mode) == "checkout" ? clone_root : workspace.path();
        const auto outputs = project / "outputs";
        const auto paths_script = project / "paths.sh";
        write_text(paths_script, prepare);
        auto result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", paths_script.string() }, project,
            { { "GITHUB_WORKSPACE", project.string() },
              { "GITHUB_OUTPUT", outputs.string() },
              { "BOOTSTRAP", mode },
              { "SOURCE_PATH", "nested/tool source" },
              { "TOOL_REPOSITORY",
                std::string(mode) == "checkout" ? "" : "fixture/tooling" },
              { "TOOL_REF",
                std::string(mode) == "checkout" ? "" : selected_ref },
              { "BUILD_PARALLELISM", "2" } }
        );
        require_true(
            result.exit_code == 0,
            "explicit bootstrap must prepare paths: " + result.output
        );
        std::map<std::string, std::string> values;
        std::istringstream lines(read_text(outputs));
        std::string line;
        while (std::getline(lines, line)) {
            const auto split = line.find('=');
            values[line.substr(0, split)] = line.substr(split + 1);
        }
        require_contains(
            action, "LOG_CFG: ${{ steps.paths.outputs.aqt-log-config }}",
            "the installer must use the ignored logging configuration"
        );
        const auto logging = ecosystem::capture_command_result(
            { "python3", "-c",
              "import logging.config, os; "
              "logging.config.fileConfig(os.environ['LOG_CFG']); "
              "logging.getLogger('aqt').info('bootstrap log probe')" },
            project, { { "LOG_CFG", values.at("aqt-log-config") } }
        );
        require_true(logging.exit_code == 0, logging.output);
        require_true(
            !fs::exists(project / "aqtinstall.log"),
            "Qt installer logging must not dirty the checkout root"
        );
        require_contains(
            read_text(
                project
                / ".ecosystem/github/reports/00-toolchain/aqtinstall.log"
            ),
            "bootstrap log probe", "installer diagnostics must be retained"
        );
        const auto build_script = project / "build.sh";
        write_text(build_script, build);
        auto build_env = std::vector<std::pair<std::string, std::string>> {
            { "CHECKOUT_ROOT", values.at("ecosystem-checkout-root") },
            { "SOURCE_ROOT", values.at("ecosystem-source-root") },
            { "BUILD_ROOT", values.at("ecosystem-build-root") },
            { "ENGELS_BINARY", values.at("engels-binary") },
            { "GITHUB_WORKSPACE", project.string() },
            { "BUILD_PARALLELISM", "2" }
        };
        result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", build_script.string() }, project,
            build_env
        );
        require_true(
            result.exit_code == 0,
            "rendered bootstrap must build both actors: " + result.output
        );
        for (const auto* actor : { "marx-binary", "engels-binary" }) {
            result = ecosystem::capture_command_result(
                { values.at(actor) }, project
            );
            require_true(
                result.exit_code == 0, "advertised actor must execute"
            );
            require_contains(
                result.output,
                std::string(mode) == "checkout" ? "reviewed-revision"
                                                : "old-revision",
                "bootstrap must build exactly the reviewed or explicitly "
                "selected revision"
            );
        }
        // Keep the existing revision/build fixture, but supply the real current
        // actor for the runtime-data check. A symlink preserves its compiled
        // build location; copying that executable reproduces the hosted defect.
        write_text(
            clone_root / "nested/tool source/prepare.sh",
            "set -eu\nln -s \"$TEST_REAL_ENGELS\" "
            ".ecosystem/build/project/desktop/debug/default/engels\n"
        );
        build_env.emplace_back(
            "TEST_REAL_ENGELS", engels_binary_path().string()
        );
        result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", build_script.string() }, project,
            build_env
        );
        require_true(result.exit_code == 0, result.output);
        const auto consumer = workspace.path() / "consumer";
        write_sample_build_project(consumer, "sample");
        move_sample_into_core_block(consumer);
        const auto synced
            = run_cli_with_binary(marx_binary_path(), consumer, "sync");
        require_true(synced.exit_code == 0, synced.output);
        const auto checked = run_cli_with_binary(
            values.at("engels-binary"), consumer, "check repo"
        );
        require_true(
            checked.exit_code == 0,
            "advertised Engels must retain its template bundle without an "
            "environment override:\n"
                + checked.output
        );
        write_text(consumer / "CMakeLists.txt", "# drift\n");
        require_true(
            run_cli_with_binary(
                values.at("engels-binary"), consumer, "check repo"
            )
                    .exit_code
                != 0,
            "a working actor must still reject actual tracked-surface drift"
        );
        fs::remove_all(clone_root / "nested/tool source/assets/templates");
        result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", build_script.string() }, project,
            build_env
        );
        require_true(
            result.exit_code != 0,
            "incompatible source revisions without runtime templates must fail"
        );
        write_text(
            clone_root / "nested/tool source/assets/templates/version.txt",
            "runtime data\n"
        );
        write_text(
            clone_root / "nested/tool source/CMakeLists.txt",
            "cmake_minimum_required(VERSION 3.20)\nproject(incompatible "
            "LANGUAGES NONE)\n"
        );
        result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", build_script.string() }, project,
            build_env
        );
        require_true(
            result.exit_code != 0,
            "stale actors from a previous build cannot satisfy an incompatible "
            "revision"
        );
        require_contains(
            result.output, "must build both marx and engels",
            "incompatible revisions must identify the required binary layout"
        );
    }
}

void test_ci_bootstrap_errors() {
    temp_dir root;
    const auto action = ecosystem::render_required_text_template(
        "bot/.github/actions/setup-ecosystem/action.yml.tpl",
        { { "checkout_action", "actions/checkout@v4" },
          { "install_qt_action", "vendor/qt@pin" } }
    );
    const auto paths = root.path() / "paths.sh";
    write_text(paths, ci_shell(action, "Set ecosystem paths", 6));
    const auto clean = std::vector<std::pair<std::string, std::string>> {
        { "GITHUB_WORKSPACE", root.path().string() },
        { "GITHUB_OUTPUT", (root.path() / "outputs").string() },
        { "BOOTSTRAP", "repository" },
        { "SOURCE_PATH", "." },
        { "TOOL_REPOSITORY", "fixture/tooling" },
        { "TOOL_REF", "selected-ref" },
        { "BUILD_PARALLELISM", "2" }
    };
    for (const auto& [name, value] :
         std::vector<std::pair<std::string, std::string>> {
             { "BOOTSTRAP", "unknown" },
             { "BOOTSTRAP", "checkout" },
             { "SOURCE_PATH", "../outside" },
             { "SOURCE_PATH", "/absolute" },
             { "SOURCE_PATH", "" },
             { "SOURCE_PATH", "line\nbreak" },
             { "TOOL_REPOSITORY", "" },
             { "TOOL_REF", "" },
             { "BUILD_PARALLELISM", "0" },
             { "BUILD_PARALLELISM", "2; false" } }) {
        auto env = clean;
        for (auto& item : env)
            if (item.first == name)
                item.second = value;
        const auto result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", paths.string() }, root.path(), env
        );
        require_true(
            result.exit_code != 0,
            "invalid or incomplete bootstrap must fail before checkout/build: "
                + name
        );
    }
    const auto checkout = root.path() / "checkout";
    const auto outside = root.path() / "outside";
    fs::create_directories(checkout);
    fs::create_directories(outside);
    fs::create_directory_symlink(outside, checkout / "tooling");
    const auto build = root.path() / "build.sh";
    write_text(build, ci_shell(action, "Build Marx and Engels", 6));
    const auto result = ecosystem::capture_command_result(
        { "bash", "-e", "-o", "pipefail", build.string() }, root.path(),
        { { "CHECKOUT_ROOT", checkout.string() },
          { "SOURCE_ROOT", (checkout / "tooling").string() },
          { "BUILD_ROOT", (root.path() / "build").string() },
          { "GITHUB_WORKSPACE", root.path().string() },
          { "BUILD_PARALLELISM", "2" } }
    );
    require_true(
        result.exit_code != 0 && !fs::exists(root.path() / "build"),
        "symlinked source layouts cannot escape the selected revision"
    );
}

void test_ci_dependency_setup() {
    temp_dir root;
    const auto files
        = ecosystem::render_github_export_files(sample_manifest(), root.path());
    const auto* setup = find_tracked_surface_file(
        files, ".github/actions/setup-ecosystem/action.yml"
    );
    require_true(setup != nullptr, "local dependency setup must exist");
    require_contains(
        setup->contents,
        "- name: Install Qt 6\n      if: ${{ inputs.install-project-deps == "
        "'true' }}",
        "cheap verification must skip Qt installation"
    );
    require_contains(
        setup->contents,
        "ECOSYSTEM_SOURCE_ROOT: ${{ steps.paths.outputs.ecosystem-source-root "
        "}}",
        "preflight must use the actual reviewed-source output, never an empty "
        "path"
    );
    auto native_setup
        = ci_shell(setup->contents, "Install shared native dependencies", 6);
    native_setup.replace(
        native_setup.find(". /etc/os-release"),
        std::string(". /etc/os-release").size(), ". \"$CI_OS_RELEASE\""
    );
    const auto bin = root.path() / "bin";
    write_executable_script(
        bin / "sudo",
        "#!/bin/sh\nprintf '%s\\n' \"$*\"\n"
        "if [ \"$1\" = tee ]; then cat; fi\n"
    );
    write_executable_script(
        bin / "curl",
        "#!/bin/sh\nwhile [ $# -gt 0 ]; do\n"
        "if [ \"$1\" = -o ]; then printf key > \"$2\"; exit 0; fi\n"
        "shift\ndone\nexit 2\n"
    );
    write_executable_script(
        bin / "gpg",
        "#!/bin/sh\nprintf 'fpr:::::::::%s:\\n' "
        "\"${CI_KEY:-6084F3CF814B57C1CF12EFD515CF4D18AF4F7421}\"\n"
    );
    const auto os_release = root.path() / "os-release";
    write_text(os_release, "ID=ubuntu\nVERSION_CODENAME=noble\n");
    // Synthetic package roots reproduce the hosted Ubuntu image: an older
    // incomplete Clang export is found before the installed default SDK.
    const auto stale = root.path() / "LLVM 17";
    const auto installed = root.path() / "LLVM 23/lib/cmake";
    write_text(stale / "lib/cmake/llvm/LLVMConfig.cmake", "");
    write_text(
        stale / "lib/cmake/clang/ClangConfig.cmake",
        "message(FATAL_ERROR \"The imported target clangBasic references the "
        "missing file libclangBasic.a\")\n"
    );
    write_text(installed / "llvm/LLVMConfig.cmake", "set(TEST_LLVM 23)\n");
    write_text(installed / "clang/ClangConfig.cmake", "set(TEST_CLANG 23)\n");
    write_executable_script(
        bin / "llvm-config-23",
        "#!/bin/sh\ncase \"$1\" in\n"
        "--cmakedir) printf '%s\\n' \"$CI_LLVM_CMAKE_DIR\";;\n"
        "--version) printf '%s\\n' \"${CI_LLVM_VERSION:-23.1.6}\";;\n"
        "--bindir) dirname \"$0\";;\n*) exit 2;;\nesac\n"
    );
    for (const auto* tool :
         { "clang", "clang++", "clang-format", "clang-tidy", "llvm-config" })
        write_executable_script(
            bin / tool,
            "#!/bin/sh\n"
            "if [ \"$1\" = --version ]; then echo \"version "
            "${CI_TOOL_VERSION:-23.1.6}\"; exit 0; fi\n"
            "if [ \"$1\" = --verify-config ]; then exit "
            "\"${CI_CONFIG_EXIT:-0}\"; fi\n"
        );
    const auto probe = root.path() / "sdk-probe";
    write_text(
        probe / "CMakeLists.txt",
        "cmake_minimum_required(VERSION 3.20)\n"
        "project(sdk_selection LANGUAGES NONE)\n"
        "find_package(LLVM CONFIG REQUIRED)\n"
        "find_package(Clang CONFIG REQUIRED)\n"
        "if(NOT TEST_LLVM STREQUAL \"23\" OR NOT TEST_CLANG STREQUAL \"23\")\n"
        "  message(FATAL_ERROR \"SDK selection differs\")\nendif()\n"
    );
    const auto configure = [&](const fs::path& build, const auto& env) {
        return ecosystem::capture_command_result(
            { "cmake", "-S", probe.string(), "-B", build.string() },
            root.path(), env
        );
    };
    const auto unselected = configure(
        root.path() / "before-sdk-selection",
        std::vector<std::pair<std::string, std::string>> {
            { "CMAKE_PREFIX_PATH", stale.string() },
            { "LLVM_DIR", "" },
            { "Clang_DIR", "" } }
    );
    require_true(unselected.exit_code != 0, "the stale hosted SDK must fail");
    require_contains(
        unselected.output, "clangBasic", "reproduce the hosted error"
    );
    const auto dependencies = root.path() / "dependencies.sh";
    const auto environment = root.path() / "sdk-environment";
    for (const auto& [project_deps, docs] :
         std::vector<std::pair<std::string, std::string>> {
             { "false", "false" }, { "true", "false" }, { "false", "true" } }) {
        const auto codename = docs == "true" ? "resolute"
            : project_deps == "true"         ? "jammy"
                                             : "noble";
        write_text(
            os_release,
            std::string("ID=ubuntu\nVERSION_CODENAME=") + codename + "\n"
        );
        auto script = ci_bind(
            native_setup, "inputs.install-project-deps", project_deps
        );
        script = ci_bind(script, "inputs.install-docs", docs);
        write_text(dependencies, script);
        write_text(environment, "");
        const auto result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", dependencies.string() },
            root.path(),
            { { "PATH", bin.string() + ":" + current_path_env() },
              { "GITHUB_ENV", environment.string() },
              { "GITHUB_PATH", (root.path() / "github-path").string() },
              { "CI_OS_RELEASE", os_release.string() },
              { "ECOSYSTEM_SOURCE_ROOT", root.path().string() },
              { "CI_LLVM_CMAKE_DIR", (installed / "llvm").string() },
              { "GITHUB_WORKSPACE", root.path().string() } }
        );
        require_true(
            result.exit_code == 0,
            "dependency selection must execute:\n" + result.output
        );
        require_contains(
            result.output, std::string("llvm-toolchain-") + codename + "-23",
            "each supported Ubuntu release needs its own signed suite"
        );
        require_contains(
            read_text(root.path() / "github-path"), bin.string(),
            "later compiler and cache steps must resolve the selected tools"
        );
        for (const auto* package :
             { "clang-23", "clang-format-23", "clang-tidy-23",
               "libclang-23-dev", "llvm-23-dev", "libclang-rt-23-dev",
               "libcxxopts-dev" })
            require_contains(
                result.output, package,
                "tool bootstrap prerequisites remain required"
            );
        for (const auto* package :
             { "default-jdk", "libopencv-dev", "libgtest-dev",
               "libbenchmark-dev", "qt6-base-dev" })
            require_true(
                (result.output.find(package) != std::string::npos)
                    == (project_deps == "true"),
                "project dependencies must follow the selected scope"
            );
        require_true(
            (result.output.find("doxygen graphviz") != std::string::npos)
                == (project_deps == "true" || docs == "true"),
            "native docs dependencies support full tests or explicit "
            "documentation"
        );
        for (const auto* package :
             { "python3-venv", "poppler-utils", "ffmpeg" })
            require_true(
                (result.output.find(package) != std::string::npos)
                    == (docs == "true"),
                "presentation dependencies remain explicit"
            );
        std::vector<std::pair<std::string, std::string>> sdk_env {
            { "CMAKE_PREFIX_PATH", stale.string() },
            { "LLVM_DIR", "" },
            { "Clang_DIR", "" }
        };
        std::istringstream exported(read_text(environment));
        std::string line;
        while (std::getline(exported, line)) {
            const auto split = line.find('=');
            require_true(split != std::string::npos, "SDK export is KEY=VALUE");
            sdk_env.emplace_back(line.substr(0, split), line.substr(split + 1));
        }
        auto selected_sdk = std::string("selected-sdk-");
        selected_sdk += project_deps;
        selected_sdk += '-';
        selected_sdk += docs;
        const auto configured = configure(root.path() / selected_sdk, sdk_env);
        require_true(
            configured.exit_code == 0,
            "minimal/full/docs bootstrap must select the installed LLVM/Clang "
            "SDK despite the older broken export:\n"
                + configured.output
        );
    }
    for (const auto* missing :
         { "llvm/LLVMConfig.cmake", "clang/ClangConfig.cmake" }) {
        const auto file = installed / missing;
        const auto contents = read_text(file);
        fs::remove(file);
        write_text(environment, "");
        const auto failed = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", dependencies.string() },
            root.path(),
            { { "PATH", bin.string() + ":" + current_path_env() },
              { "GITHUB_WORKSPACE", root.path().string() },
              { "CI_LLVM_CMAKE_DIR", (installed / "llvm").string() },
              { "GITHUB_ENV", environment.string() },
              { "GITHUB_PATH", (root.path() / "github-path").string() },
              { "CI_OS_RELEASE", os_release.string() },
              { "ECOSYSTEM_SOURCE_ROOT", root.path().string() } }
        );
        require_true(
            failed.exit_code != 0 && read_text(environment).empty(),
            "incomplete installed SDKs must fail without partial exports"
        );
        write_text(file, contents);
    }
    // Fail before bootstrap and before exporting any partially validated SDK.
    for (const auto& [key, value] :
         std::vector<std::pair<std::string, std::string>> {
             { "CI_KEY", "FORGED" },
             { "CI_LLVM_VERSION", "21.1.0" },
             { "CI_TOOL_VERSION", "23.1.5" },
             { "CI_CONFIG_EXIT", "1" } }) {
        write_text(environment, "");
        const auto failed = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", dependencies.string() },
            root.path(),
            { { "PATH", bin.string() + ":" + current_path_env() },
              { "GITHUB_WORKSPACE", root.path().string() },
              { "CI_LLVM_CMAKE_DIR", (installed / "llvm").string() },
              { "GITHUB_ENV", environment.string() },
              { "GITHUB_PATH", (root.path() / "github-path").string() },
              { "CI_OS_RELEASE", os_release.string() },
              { "ECOSYSTEM_SOURCE_ROOT", root.path().string() },
              { key, value } }
        );
        require_true(
            failed.exit_code != 0 && read_text(environment).empty(),
            "invalid signing key, tools or policy must fail closed: " + key
        );
    }
    write_text(os_release, "ID=debian\nVERSION_CODENAME=trixie\n");
    write_text(environment, "");
    const auto unsupported = ecosystem::capture_command_result(
        { "bash", "-e", "-o", "pipefail", dependencies.string() }, root.path(),
        { { "PATH", bin.string() + ":" + current_path_env() },
          { "GITHUB_WORKSPACE", root.path().string() },
          { "GITHUB_ENV", environment.string() },
          { "CI_OS_RELEASE", os_release.string() } }
    );
    require_true(
        unsupported.exit_code != 0 && read_text(environment).empty(),
        "unsupported platforms must fail without an inferred suite"
    );
    require_contains(
        unsupported.output, "Unsupported native toolchain platform",
        "platform failure must be explicit"
    );
    write_text(os_release, "ID=ubuntu\nVERSION_CODENAME=noble\n");
    fs::remove(bin / "clang-tidy");
    write_text(environment, "");
    const auto missing = ecosystem::capture_command_result(
        { "bash", "-e", "-o", "pipefail", dependencies.string() }, root.path(),
        { { "PATH", bin.string() + ":" + current_path_env() },
          { "GITHUB_WORKSPACE", root.path().string() },
          { "CI_LLVM_CMAKE_DIR", (installed / "llvm").string() },
          { "GITHUB_ENV", environment.string() },
          { "GITHUB_PATH", (root.path() / "github-path").string() },
          { "CI_OS_RELEASE", os_release.string() },
          { "ECOSYSTEM_SOURCE_ROOT", root.path().string() } }
    );
    require_true(
        missing.exit_code != 0 && read_text(environment).empty(),
        "a missing mandatory diagnostic must not export a partial toolchain"
    );
}

} // namespace ecosystem_test_support
