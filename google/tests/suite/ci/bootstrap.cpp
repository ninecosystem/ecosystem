#include "../ci.hpp"
#include "../test_support.hpp"

namespace ecosystem_test_support {

void test_ci_bootstrap_options() {
    temp_dir root;
    const auto source = root.path() / "nested/tool source";
    require_true(
        ecosystem::local_build_dir(source, "debug")
            == source / ".ecosystem/build/project/desktop/debug/default",
        "setup must track the actor's canonical local build layout"
    );
    const auto generate = [&](const json& config,
                              ecosystem::string_list* errors) {
        write_text(root.path() / "ecosystem.github.vars.json", config.dump());
        return ecosystem::render_github_export_files(
            sample_manifest(), root.path(), errors
        );
    };
    for (const auto& config : std::vector<json> {
             { { "ecosystem_bootstrap", "unknown" } },
             { { "ecosystem_repository", "example/tools" } },
             { { "ecosystem_ref", "reviewed-ref" } },
             { { "ecosystem_bootstrap", "checkout" },
               { "ecosystem_repository", "example/tools" },
               { "ecosystem_ref", "old" } },
             { { "ecosystem_source_path", "../tools" } },
             { { "ecosystem_source_path", "/tools" } },
             { { "ecosystem_source_path", "" } },
             { { "ecosystem_source_path", "tools\nnext" } },
             { { "ecosystem_source_path", "${{ github.ref }}" } },
             { { "ecosystem_build_parallelism", "0" } },
             { { "ecosystem_build_parallelism", "2\nnext" } } }) {
        ecosystem::string_list errors;
        generate(config, &errors);
        require_true(
            !errors.empty(),
            "invalid bootstrap inputs must fail generation: " + config.dump()
        );
    }
    for (const auto& config : std::vector<json> {
             json::object(),
             { { "ecosystem_bootstrap", "checkout" } },
             { { "ecosystem_repository", "example/tools" },
               { "ecosystem_ref", "release/preview" },
               { "ecosystem_source_path", "tools/ecosystem" } },
             { { "ecosystem_repository", "example/tools" },
               { "ecosystem_ref", "0123456789abcdef" },
               { "ecosystem_source_path", "tool source/#quoted" } } }) {
        ecosystem::string_list errors;
        const auto files = generate(config, &errors);
        require_true(
            errors.empty(), "explicit compatible bootstrap inputs must render"
        );
        for (const auto* name : { "tests.yml", "codeql.yml", "html.yml" }) {
            const auto* workflow = find_tracked_surface_file(
                files, std::string(".github/workflows/") + name
            );
            require_true(
                workflow != nullptr, "all workflow consumers must exist"
            );
            require_not_contains(
                workflow->contents, "legacy/tooling",
                "no obsolete repository fallback"
            );
            require_not_contains(
                workflow->contents, "ecosystem-ref: master",
                "no mutable implicit ref"
            );
            require_contains(
                workflow->contents,
                "bootstrap: "
                    + config.value("ecosystem_bootstrap", json("repository"))
                          .dump(),
                "workflow must forward explicit bootstrap mode as a YAML scalar"
            );
            require_contains(
                workflow->contents,
                "source-path: "
                    + config.value("ecosystem_source_path", json(".")).dump(),
                "workflow must preserve the selected source layout"
            );
        }
    }
}

} // namespace ecosystem_test_support
