#include "test_cases.hpp"
#include "test_support.hpp"
#include "workspace/write_commands.hpp"

namespace ecosystem_test_support {

void test_mutate_add_module_updates_manifest_and_files() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    const ecosystem::mutation_report report = ecosystem::add_module(
        root.path(), &manifest_value, "sample", "sample/core"
    );
    require_true(report.errors.empty(), "add_module must succeed");
    require_true(
        report.changed_manifest, "add_module must update the manifest"
    );
    require_true(
        fs::exists(root.path() / "include/sample/core.hpp"),
        "header must be scaffolded"
    );
    require_true(
        fs::exists(root.path() / "src/sample/core.cpp"),
        "source must be scaffolded"
    );
}

void test_mutate_scaffolds_preflight_destinations_and_preserve_model() {
    temp_dir project;
    const auto& root = project.path();
    auto model = sample_manifest();
    const auto original = ecosystem::to_json(model);
    fs::create_directories(root / "src/feature.cpp");
    const auto collision
        = ecosystem::add_module(root, &model, "sample", "feature");
    require_contains(
        join_lines(collision.errors), "feature.cpp",
        "the error must name the obstructed source file"
    );
    require_true(
        !collision.changed_manifest && collision.written_files.empty()
            && !fs::exists(root / "include/feature.hpp")
            && ecosystem::to_json(model) == original,
        "a late destination collision must be rejected before creating the "
        "first file"
    );

    write_text(root / "extra/benchmarks", "authored file\n");
    const auto failed = ecosystem::add_component(root, &model, "extra");
    require_true(
        !failed.errors.empty() && !failed.changed_manifest
            && failed.written_files.empty()
            && ecosystem::to_json(model) == original
            && !fs::exists(root / "extra/include")
            && read_text(root / "extra/benchmarks") == "authored file\n",
        "a component layout failure must stop scaffolding and preserve the "
        "caller's model"
    );

    fs::rename(root / "src/feature.cpp", root / "src/fixture-directory");
    write_text(root / "include/feature.hpp", "// user's declaration\n");
    const auto retry = ecosystem::add_module(root, &model, "sample", "feature");
    require_true(
        retry.errors.empty() && retry.changed_manifest
            && retry.written_files
                == std::vector<fs::path> { root / "src/feature.cpp" }
            && read_text(root / "include/feature.hpp")
                == "// user's declaration\n",
        "retry must create only the missing file and commit the candidate"
    );

    auto external = sample_external_project_manifest();
    const auto before = ecosystem::to_json(external);
    const std::string provider = "packing_library:core";
    for (const auto& report :
         { ecosystem::add_module(root, &external, provider, "foreign"),
           ecosystem::add_files(root, external, provider, "foreign"),
           ecosystem::add_file_unit(
               root, &external, provider, "foreign", "header_only"
           ) }) {
        require_contains(
            join_lines(report.errors), "no authored files",
            "external artifact has no scaffold root"
        );
        require_true(
            !report.changed_manifest && report.written_files.empty()
                && ecosystem::to_json(external) == before,
            "a rejected external selection cannot create files or change the "
            "model"
        );
    }
}

void test_mutate_failed_manifest_save_rolls_back_scaffold() {
    temp_dir project;
    const auto& root = project.path();
    auto model = sample_build_manifest("sample");
    write_text(root / "src/main.cpp", "int main() {}\n");
    model.description = std::string(2048, 'x');
    std::string error;
    require_true(
        ecosystem::save_manifest(root / "manifest.json", model, &error), error
    );
    const auto original = read_text(root / "manifest.json");
    const auto child = ::fork();
    require_true(child >= 0, "could not isolate manifest-save failure");
    if (child == 0) {
        std::signal(SIGXFSZ, SIG_IGN);
        const rlimit limit { 256, 256 };
        if (::setrlimit(RLIMIT_FSIZE, &limit))
            ::_exit(2);
        std::ostringstream out, err;
        const auto status = ecosystem::run_add_module(
            root, "marx", "sample:app", "feature", out, err
        );
        const auto text = out.str();
        if (status != ecosystem::command_error::task_failed
            || err.str().find("manifest.json") == std::string::npos
            || text.find("wrote include/feature.hpp") == std::string::npos
            || text.find("rolled back include/feature.hpp") == std::string::npos
            || text.find("rolled back src/feature.cpp") == std::string::npos) {
            std::cerr << text << err.str();
            ::_exit(1);
        }
        ::_exit(0);
    }
    int status = 0;
    require_true(
        ::waitpid(child, &status, 0) == child && WIFEXITED(status)
            && WEXITSTATUS(status) == 0,
        "a manifest save failure must report and roll back both scaffolds"
    );
    require_true(
        read_text(root / "manifest.json") == original
            && !fs::exists(root / "src/feature.cpp")
            && !fs::exists(root / "include/feature.hpp")
            && !fs::exists(root / ".ecosystem/mutation.journal"),
        "a failed save leaves the previous authored state and no journal"
    );
    const auto retry
        = run_marx_cli(root, "mutate add module sample:app feature");
    require_true(
        retry.exit_code == 0 && fs::is_regular_file(root / "src/feature.cpp")
            && fs::is_regular_file(root / "include/feature.hpp")
            && read_text(root / "manifest.json") != original,
        "retry creates the scaffold and commits the manifest: " + retry.output
    );
}

void test_mutate_transaction_serializes_and_recovers_interruption() {
    temp_dir project;
    const auto& root = project.path();
    auto model = sample_build_manifest("sample");
    write_text(root / "src/main.cpp", "int main() {}\n");
    std::string error;
    require_true(
        ecosystem::save_manifest(root / "manifest.json", model, &error), error
    );
    const auto journal = root / ".ecosystem/mutation.journal";
    {
        ecosystem::mutation_transaction holder(root);
        require_true(holder.errors().empty(), join_lines(holder.errors()));
        const auto blocked
            = run_marx_cli(root, "mutate add module sample:app other");
        require_true(
            blocked.exit_code != 0
                && blocked.output.find(
                       "another mutation of this project is in progress"
                   ) != std::string::npos
                && !fs::exists(root / "src/other.cpp"),
            "a concurrent writer is refused before it reads or writes: "
                + blocked.output
        );
        write_text(
            root / "manifest.json", read_text(root / "manifest.json") + "\n"
        );
        require_true(
            !holder.manifest_unchanged(),
            "an edit of manifest.json by another writer is detected"
        );
    }

    // A killed mutation leaves its journal; the next one undoes it.
    const auto interrupt = [&](const std::string& module, bool saved) {
        const auto child = ::fork();
        require_true(child >= 0, "could not fork an interrupted mutation");
        if (child == 0) {
            ecosystem::mutation_transaction transaction(root);
            const auto loaded
                = ecosystem::load_manifest(root / "manifest.json");
            if (!transaction.errors().empty() || !loaded.value)
                ::_exit(2);
            auto value = *loaded.value;
            if (!ecosystem::add_module(root, &value, "sample:app", module)
                     .errors.empty())
                ::_exit(3);
            std::string failure;
            if (saved
                && !ecosystem::save_manifest(
                    root / "manifest.json", value, &failure
                ))
                ::_exit(4);
            ::_exit(0); // no commit, no destructor
        }
        int status = 0;
        require_true(
            ::waitpid(child, &status, 0) == child && WIFEXITED(status)
                && WEXITSTATUS(status) == 0 && fs::exists(journal),
            "the interrupted mutation must leave its journal"
        );
    };
    interrupt("feature/deep", false);
    const auto before = read_text(root / "manifest.json");
    write_text(root / "src/feature/deep.cpp", "// edited after the crash\n");
    const auto recovered
        = run_marx_cli(root, "mutate add module sample:app other");
    const auto& text = recovered.output;
    require_true(
        recovered.exit_code == 0
            && text.find(
                   "recovered interrupted mutation: rolled back "
                   "include/feature/deep.hpp"
               ) != std::string::npos
            && text.find(
                   "recovered interrupted mutation: rolled back "
                   "include/feature/"
               ) != std::string::npos
            && text.find(
                   "recovered interrupted mutation: kept "
                   "src/feature/deep.cpp: changed after it was written"
               ) != std::string::npos
            && !fs::exists(root / "include/feature")
            && read_text(root / "src/feature/deep.cpp")
                == "// edited after the crash\n"
            && fs::is_regular_file(root / "src/other.cpp")
            && read_text(root / "manifest.json") != before
            && !fs::exists(journal),
        "recovery removes unchanged files and created directories, keeps an "
        "edited file and lets the new mutation proceed: "
            + text
    );

    interrupt("saved", true);
    const auto committed
        = run_marx_cli(root, "mutate add module sample:app third");
    require_true(
        committed.exit_code == 0
            && committed.output.find(
                   "kept include/saved.hpp: its manifest change was saved"
               ) != std::string::npos
            && fs::is_regular_file(root / "include/saved.hpp")
            && fs::is_regular_file(root / "src/third.cpp"),
        "files of a mutation whose manifest was saved stay: " + committed.output
    );

    write_text(journal, "not a journal\n");
    const auto unreadable
        = run_marx_cli(root, "mutate add module sample:app fourth");
    require_true(
        unreadable.exit_code != 0
            && unreadable.output.find("unreadable mutation journal")
                != std::string::npos
            && !fs::exists(root / "src/fourth.cpp") && fs::exists(journal),
        "an unreadable journal stops mutations without guessing: "
            + unreadable.output
    );
}

void test_mutate_add_component_scaffolds_templates() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::mutation_report report
        = ecosystem::add_component(root.path(), &manifest_value, "core");
    require_true(
        report.errors.empty(), "default artifact template must succeed"
    );
    const ecosystem::artifact* core
        = find_component_value(manifest_value, "core");
    require_true(
        core != nullptr, "default artifact template must add a component"
    );
    require_true(
        core->namespace_id == "core",
        "default artifact template must add one artifact"
    );
    require_true(
        core->kind == "static_lib",
        "default artifact template must produce a static library artifact"
    );
    require_true(
        core->id == "core",
        "default artifact template must keep the artifact id as the "
        "library artifact id"
    );
    require_true(
        core->ownership->scopes == std::vector<std::string> { "core" },
        "default artifact template must scaffold a default module"
    );
    require_true(
        fs::exists(root.path() / "core/include/core.hpp"),
        "default artifact header must exist"
    );
    require_true(
        fs::exists(root.path() / "core/src/core.cpp"),
        "default artifact source must exist"
    );
    require_contains(
        read_text(root.path() / "core/src/core.cpp"), "#include \"core.hpp\"",
        "default artifact source must include the scaffolded header"
    );

    report = ecosystem::add_component(
        root.path(), &manifest_value, "headers", "interface_lib"
    );
    require_true(
        report.errors.empty(), "interface artifact template must succeed"
    );
    const ecosystem::artifact* headers
        = find_component_value(manifest_value, "headers");
    require_true(
        headers != nullptr, "interface artifact template must add a component"
    );
    require_true(
        headers->kind == "interface_lib",
        "interface artifact template must produce an interface artifact"
    );
    require_true(
        headers->id == "headers",
        "interface artifact template must keep the artifact id as the "
        "interface artifact id"
    );
    require_true(
        headers->ownership->scopes == ecosystem::string_list { "headers" },
        "interface artifact template must declare a header-only file unit"
    );
    require_true(
        fs::exists(root.path() / "headers/include/headers.hpp"),
        "interface artifact header must exist"
    );

    report = ecosystem::add_component(
        root.path(), &manifest_value, "widget_shell", "qt_app"
    );
    require_true(
        report.errors.empty(), "Qt app artifact template must succeed"
    );
    const ecosystem::artifact* widget_shell
        = find_component_value(manifest_value, "widget_shell");
    require_true(
        widget_shell != nullptr, "Qt app artifact template must add a component"
    );
    require_true(
        widget_shell->kind == "qt_app",
        "Qt app artifact template must produce a Qt app artifact"
    );
    require_true(
        widget_shell->id == "app",
        "Qt app artifact template must default to an app artifact id"
    );
    require_true(
        widget_shell->packages.at("qt")
            == ecosystem::json::array({ "Core", "Gui", "Widgets" }),
        "Qt app artifact template must declare the default Qt stack"
    );
    require_true(
        widget_shell->ownership->entry == "src/main.cpp",
        "Qt app artifact template must declare a main source file"
    );
    require_contains(
        read_text(root.path() / "widget_shell/src/main.cpp"),
        "#include <QApplication>",
        "Qt app artifact template must scaffold a QApplication entrypoint"
    );

    report = ecosystem::add_component(
        root.path(), &manifest_value, "suite", "tests"
    );
    require_true(report.errors.empty(), "test artifact template must succeed");
    const ecosystem::artifact* suite
        = find_component_value(manifest_value, "suite");
    require_true(
        suite != nullptr, "test artifact template must add a component"
    );
    require_true(
        suite->tests.at("gtest").get<bool>(),
        "test artifact template must enable gtest support"
    );
    require_true(
        suite->id == "tests",
        "test artifact template must default to a tests artifact id"
    );
    require_true(
        suite->ownership->scopes.empty()
            && suite->ownership->entry == "tests/test_main.cpp",
        "test artifact template must stay file-unit based"
    );
    require_contains(
        read_text(root.path() / "suite/tests/test_main.cpp"), "RUN_ALL_TESTS()",
        "test artifact template must scaffold a gtest entrypoint"
    );

    report = ecosystem::add_component(
        root.path(), &manifest_value, "perf", "benchmarks"
    );
    require_true(
        report.errors.empty(), "benchmark artifact template must succeed"
    );
    const ecosystem::artifact* perf
        = find_component_value(manifest_value, "perf");
    require_true(
        perf != nullptr, "benchmark artifact template must add a component"
    );
    require_true(
        perf->benchmarks.at("google_benchmark").get<bool>(),
        "benchmark artifact template must enable benchmark support"
    );
    require_true(
        perf->id == "bench",
        "benchmark artifact template must default to a bench artifact id"
    );
    require_true(
        perf->ownership->scopes.empty()
            && perf->ownership->entry == "benchmarks/bench_main.cpp",
        "benchmark artifact template must stay file-unit based"
    );
    require_contains(
        read_text(root.path() / "perf/benchmarks/bench_main.cpp"),
        "BENCHMARK_MAIN()",
        "benchmark artifact template must scaffold a benchmark entrypoint"
    );
}

void test_mutate_add_component_supports_custom_artifact_ids_and_links() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_library_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::add_component_options tool_options;
    tool_options.template_kind = "exe";
    tool_options.artifact_id = "cli";
    tool_options.artifact_links = { ecosystem::artifact_ref { "core", "lib" } };

    ecosystem::mutation_report report = ecosystem::add_component(
        root.path(), &manifest_value, "tool", tool_options
    );
    require_true(
        report.errors.empty(),
        "custom artifact-id artifact mutation must succeed"
    );
    const ecosystem::artifact* tool
        = find_component_value(manifest_value, "tool");
    require_true(
        tool != nullptr,
        "custom artifact-id artifact mutation must add a component"
    );
    require_true(
        tool->id == "cli",
        "custom artifact ids must be preserved in scaffolded components"
    );
    require_true(
        tool->link == ecosystem::string_list { "core:lib" },
        "explicit artifact links must be preserved in scaffolded components"
    );
    require_true(
        fs::exists(root.path() / "tool/src/main.cpp"),
        "custom artifact-id artifact mutation must still scaffold files"
    );

    ecosystem::add_component_options tests_options;
    tests_options.template_kind = "tests";

    report = ecosystem::add_component(
        root.path(), &manifest_value, "suite", tests_options
    );
    require_true(
        report.errors.empty(),
        "test artifact mutation must infer a default link when unambiguous"
    );
    const ecosystem::artifact* suite
        = find_component_value(manifest_value, "suite");
    require_true(
        suite != nullptr, "test artifact mutation must add a test component"
    );
    require_true(
        suite->id == "tests",
        "test artifact mutation must keep the default tests artifact id"
    );
    require_true(
        suite->link == ecosystem::string_list { "core:lib" },
        "test artifact mutation must default-link to the single library facade"
    );

    ecosystem::add_component_options benchmark_options;
    benchmark_options.template_kind = "benchmarks";

    report = ecosystem::add_component(
        root.path(), &manifest_value, "perf", benchmark_options
    );
    require_true(
        report.errors.empty(),
        "benchmark artifact mutation must infer "
        "a default link when unambiguous"
    );
    const ecosystem::artifact* perf
        = find_component_value(manifest_value, "perf");
    require_true(
        perf != nullptr,
        "benchmark artifact mutation must add a benchmark component"
    );
    require_true(
        perf->id == "bench",
        "benchmark artifact mutation must keep the default bench artifact id"
    );
    require_true(
        perf->link == ecosystem::string_list { "core:lib" },
        "benchmark artifact mutation must default-link to the single "
        "library facade"
    );
}

void test_mutate_add_component_infers_facade_library_closure() {
    temp_dir root;
    ecosystem::manifest manifest_value
        = sample_facade_library_closure_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::add_component_options options;
    options.template_kind = "tests";
    const ecosystem::mutation_report report = ecosystem::add_component(
        root.path(), &manifest_value, "suite", options
    );
    require_true(
        report.errors.empty(),
        "test artifact mutation must infer the facade-library closure"
    );

    const ecosystem::artifact* suite
        = find_component_value(manifest_value, "suite");
    require_true(
        suite != nullptr,
        "facade-library closure inference must add the new component"
    );
    require_true(
        suite->link == ecosystem::string_list { "api:api", "core:core" },
        "default links must include the facade library and its transitive "
        "library dependencies without unrelated spare libraries"
    );
}

void test_mutate_add_component_infers_facade_component_library_closure() {
    temp_dir root;
    ecosystem::manifest manifest_value
        = sample_facade_component_library_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::add_component_options options;
    options.template_kind = "exe";
    const ecosystem::mutation_report report = ecosystem::add_component(
        root.path(), &manifest_value, "tool", options
    );
    require_true(
        report.errors.empty(),
        "runnable artifact mutation must infer the facade-component "
        "library closure"
    );

    const ecosystem::artifact* tool
        = find_component_value(manifest_value, "tool");
    require_true(
        tool != nullptr,
        "facade-artifact closure inference must add the new component"
    );
    require_true(
        tool->link
            == ecosystem::string_list { "frontend:ui", "backend_core:core" },
        "default links must include facade-artifact libraries and their "
        "transitive library dependencies"
    );
}

void test_mutate_add_component_infers_direct_runnable_library_links() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_shared_runtime_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::add_component_options options;
    options.template_kind = "benchmarks";
    const ecosystem::mutation_report report = ecosystem::add_component(
        root.path(), &manifest_value, "perf", options
    );
    require_true(
        report.errors.empty(),
        "benchmark artifact mutation must infer direct runnable-library links"
    );

    const ecosystem::artifact* perf
        = find_component_value(manifest_value, "perf");
    require_true(
        perf != nullptr,
        "direct runnable-library inference must add the new component"
    );
    require_true(
        perf->link == ecosystem::string_list { "core:lib" },
        "default links must follow direct runnable-library links and ignore "
        "unrelated spare libraries"
    );
}

void test_mutate_add_file_unit_supports_h_variants() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    ecosystem::mutation_report report = ecosystem::add_file_unit(
        root.path(), &manifest_value, "sample", "sample/detail", "header_only_h"
    );
    require_true(report.errors.empty(), "header_only_h file unit must succeed");
    require_true(
        fs::exists(root.path() / "include/sample/detail.h"),
        "C header must be scaffolded"
    );

    report = ecosystem::add_file_unit(
        root.path(), &manifest_value, "sample", "sample/native_bridge",
        "source_pair_h"
    );
    require_true(report.errors.empty(), "source_pair_h file unit must succeed");
    require_true(
        fs::exists(root.path() / "include/sample/native_bridge.h"),
        "paired .h header must exist"
    );
    require_true(
        fs::exists(root.path() / "src/sample/native_bridge.cpp"),
        "paired .cpp source must exist"
    );
}

void test_cli_mutate_add_component_supports_artifact_id_and_link_options() {
    temp_dir root;
    ecosystem::manifest manifest_value = sample_multi_library_manifest();
    std::string error_message;
    require_true(
        ecosystem::save_manifest(
            root.path() / "manifest.json", manifest_value, &error_message
        ),
        "must write temporary manifest"
    );

    write_text(root.path() / "src/demo_main.cpp", "int main() { return 0; }\n");
    const cli_result result = run_cli(
        root.path(),
        "mutate add component widget_shell --kind qt_app "
        "--artifact-id desktop_app --link support:helper"
    );
    require_true(
        result.exit_code == 0,
        "mutate add component must accept artifact-id and link options: "
            + result.output
    );
    require_contains(
        result.output, "updated manifest.json",
        "mutate add artifact must save the manifest"
    );
    require_contains(
        result.output, "wrote widget_shell/src/main.cpp",
        "mutate add artifact must scaffold files"
    );

    const ecosystem::manifest_report report
        = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        report.errors.empty(),
        "mutate add artifact must keep the manifest valid"
    );
    require_true(
        report.value.has_value(),
        "mutate add artifact must persist the manifest"
    );
    const ecosystem::artifact* widget_shell
        = find_component_value(*report.value, "widget_shell");
    require_true(
        widget_shell != nullptr,
        "mutate add artifact must persist the new component"
    );
    require_true(
        widget_shell->kind == "qt_app",
        "mutate add component --kind qt_app must persist the selected "
        "artifact kind"
    );
    require_true(
        widget_shell->id == "desktop_app",
        "mutate add artifact must persist a custom artifact id"
    );
    require_true(
        widget_shell->link == ecosystem::string_list { "support:helper" },
        "mutate add artifact must persist explicit artifact links "
        "instead of inferred defaults"
    );
    require_true(
        widget_shell->packages.at("qt")
            == ecosystem::json::array({ "Core", "Gui", "Widgets" }),
        "mutate add component --kind qt_app must persist the default Qt stack"
    );
    require_contains(
        read_text(root.path() / "widget_shell/src/main.cpp"),
        "QApplication application",
        "mutate add component --kind qt_app must scaffold the Qt entrypoint"
    );
}

} // namespace ecosystem_test_support
