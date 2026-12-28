#include "../ci.hpp"
#include "../test_support.hpp"

namespace ecosystem_test_support {

void test_ci_evidence() {
    temp_dir root;
    const auto files
        = ecosystem::render_github_export_files(sample_manifest(), root.path());
    const auto* workflow
        = find_tracked_surface_file(files, ".github/workflows/tests.yml");
    require_true(workflow != nullptr, "Checks workflow must be generated");
    const auto workflow_path = root.path() / "tests.yml";
    write_text(workflow_path, workflow->contents);
    const auto* codeql
        = find_tracked_surface_file(files, ".github/workflows/codeql.yml");
    require_true(codeql != nullptr, "CodeQL workflow must be generated");
    const auto codeql_path = root.path() / "codeql.yml";
    write_text(codeql_path, codeql->contents);
    for (const auto* adapter : { "changes.cjs", "evidence.cjs" }) {
        const auto* script = find_tracked_surface_file(
            files, ".github/actions/select-ecosystem-ci/" + std::string(adapter)
        );
        require_true(script != nullptr, "CI adapter must be generated");
        const auto destination = root.path() / adapter;
        write_text(destination, script->contents);
    }
    const auto* selection = find_tracked_surface_file(
        files, ".github/actions/select-ecosystem-ci/action.yml"
    );
    require_true(selection != nullptr, "preliminary selection action exists");
    write_text(root.path() / "action.yml", selection->contents);
    const auto* diagnostics = find_tracked_surface_file(
        files, ".github/actions/publish-ecosystem-report/diagnostics.cjs"
    );
    require_true(diagnostics != nullptr, "CI diagnostics must be generated");
    write_text(root.path() / "diagnostics.cjs", diagnostics->contents);
    for (const auto& [adapter, fixture] :
         std::vector<std::pair<std::string, std::string>> {
             { "changes.cjs", "suite/ci_change_policy_cases.cjs" },
             { "changes.cjs", "suite/ci_changed_format_cases.cjs" },
             { "changes.cjs", "suite/ci_cheap_format_cases.cjs" },
             { "changes.cjs", "suite/ci_classification_cases.cjs" },
             { "changes.cjs", "suite/ci_codeql_cases.cjs" } }) {
        const auto destination = root.path() / adapter;
        const auto result = ecosystem::capture_command_result(
            { "node",
              (fs::path(ECOS_TEST_SOURCE_DIR) / "assets/dataset/test" / fixture)
                  .string(),
              destination.string(), engels_binary_path().string(),
              workflow_path.string(), codeql_path.string() },
            root.path()
        );
        require_true(
            result.exit_code == 0,
            "Native CI integration regressions require Node and must pass:\n"
                + result.output
        );
    }
    const auto fixtures = root.path() / "fixtures";
    fs::copy(
        fs::path(ECOS_TEST_SOURCE_DIR) / "assets/dataset/test/bot", fixtures,
        fs::copy_options::recursive
    );
    const ecosystem::string_list command {
        "node", (fixtures / "run.cjs").string(), ECOS_TEST_SOURCE_DIR,
        engels_binary_path().string(), root.path().string()
    };
    auto transport = ecosystem::capture_command_result(command, root.path());
    require_true(
        transport.exit_code == 0,
        "shipped Bot transport suites must pass without a Bot checkout:\n"
            + transport.output
    );
    const auto changes = read_text(root.path() / "changes.cjs");
    fs::remove(root.path() / "changes.cjs");
    transport = ecosystem::capture_command_result(command, root.path());
    require_true(
        transport.exit_code != 0,
        "missing generated modules must fail without using Bot source modules"
    );
    require_contains(
        transport.output, "changes.cjs", "missing module is named"
    );
    write_text(root.path() / "changes.cjs", changes);
    fs::remove(fixtures / "ci_change_cases.cjs");
    transport = ecosystem::capture_command_result(command, root.path());
    require_true(
        transport.exit_code != 0,
        "missing shipped test cases must fail without falling back to Bot"
    );
    require_contains(
        transport.output, "ci_change_cases.cjs", "missing fixture is named"
    );
}

} // namespace ecosystem_test_support
