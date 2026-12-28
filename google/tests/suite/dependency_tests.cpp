#include "analysis/dependencies.hpp"
#include "test_cases.hpp"
#include "test_support.hpp"
#include "workspace/build_model.hpp"
#include "workspace/compat.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <tuple>

namespace ecosystem_test_support {

namespace {

    void write_dependency_fixture(const fs::path& root) {
        write_text(
            root / "manifest.json",
            R"({
  "id": "deps_fixture",
  "description": "Observed include evidence fixture.",
  "facade": "app:demo",
  "artifacts": [
    { "id": "core:base", "kind": "static_lib", "root": "core",
      "owns": ["base"] },
    { "id": "core:engine", "kind": "static_lib", "root": "core",
      "owns": ["engine"], "dependencies": ["core:base"] },
    { "id": "core:unused", "kind": "static_lib", "root": "core",
      "owns": ["unused"], "dependencies": ["core:base"] },
    { "id": "app:view", "kind": "static_lib", "root": "app",
      "owns": ["view"], "dependencies": ["core:engine"] },
    { "id": "app:demo", "kind": "exe", "root": "app",
      "entry": "src/main.cpp", "dependencies": ["app:view"] }
  ]
}
)"
        );
        write_text(
            root / "core/include/base/base.hpp", "#pragma once\nint base();\n"
        );
        write_text(
            root / "core/src/base/base.cpp",
            "#include \"base/base.hpp\"\nint base() { return 1; }\n"
        );
        write_text(
            root / "core/include/engine/engine.hpp",
            "#pragma once\n#include \"base/base.hpp\"\nint engine();\n"
        );
        // core -> app: forbidden, undeclared and closes an artifact cycle.
        write_text(
            root / "core/src/engine/engine.cpp",
            "#include \"engine/engine.hpp\"\n#include \"view/view.hpp\"\n"
            "int engine() { return base() + view(); }\n"
        );
        write_text(
            root / "core/include/unused/unused.hpp",
            "#pragma once\nint unused();\n"
        );
        write_text(
            root / "core/src/unused/unused.cpp",
            "#include \"unused/unused.hpp\"\nint unused() { return 0; }\n"
        );
        write_text(
            root / "app/include/view/view.hpp", "#pragma once\nint view();\n"
        );
        write_text(
            root / "app/src/main.cpp",
            "#include \"view/view.hpp\"\nint main() { return view(); }\n"
        );
        write_text(
            root / "core/src/base/detail.hpp", "#pragma once\nint detail();\n"
        );
        // app -> core:base is reachable only through core:engine.
        write_text(
            root / "app/src/view/view.cpp",
            "#include \"view/view.hpp\"\n#include \"engine/engine.hpp\"\n"
            "#include \"../../../core/src/base/detail.hpp\"\n"
            "int view() { return engine(); }\n"
        );
    }

    std::vector<std::string> rules_for(
        const ecosystem::dependency_report& report, const std::string& rule
    ) {
        std::vector<std::string> result;
        for (const auto& finding : report.findings)
            if (finding.rule == rule)
                result.push_back(
                    finding.artifact + " " + finding.file + ":"
                    + std::to_string(finding.line) + " " + finding.entity
                );
        return result;
    }

} // namespace

void test_dependency_report_lifts_include_evidence_to_artifacts() {
    temp_dir root;
    write_dependency_fixture(root.path());
    const auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        loaded.value.has_value() && loaded.errors.empty(),
        "dependency fixture must load: "
            + (loaded.errors.empty() ? std::string() : loaded.errors.front())
    );

    const auto report = ecosystem::analyze_include_dependencies(
        *loaded.value, root.path(), std::nullopt
    );
    const auto json = ecosystem::to_json(report);
    require_true(
        report.errors.empty(),
        "fixture must parse without errors: " + json.at("errors").dump()
    );
    require_true(
        json.at("status") == "findings",
        "violations must surface as findings: " + json.dump()
    );

    const auto forbidden = rules_for(report, "deps.forbidden_direction");
    require_true(
        forbidden.size() == 1U
            && forbidden.front()
                == "core:engine core/src/engine/engine.cpp:2 "
                   "app/include/view/view.hpp",
        "core -> app include must be attributed to its directive"
    );
    const auto undeclared = rules_for(report, "deps.undeclared");
    require_true(
        std::ranges::count_if(
            undeclared,
            [](const auto& text) { return text.starts_with("core:engine "); }
        ) == 1,
        "the undeclared core -> app edge must be reported once"
    );
    // view.cpp reaches base.hpp only through engine.hpp: that include lives in
    // core:engine. Its only direct core:base edge is the private header.
    require_true(
        std::ranges::count_if(
            undeclared,
            [](const auto& text) { return text.starts_with("app:view "); }
        ) == 1
            && std::ranges::count(
                   undeclared,
                   std::string(
                       "app:view app/src/view/view.cpp:3 "
                       "core/src/base/detail.hpp"
                   )
               ) == 1,
        "transitively included headers must be attributed to their includer"
    );
    require_true(
        rules_for(report, "deps.private_header")
            == std::vector<std::string> { "app:view app/src/view/view.cpp:3 "
                                          "core/src/base/detail.hpp" },
        "cross-artifact src/ includes must be reported as private"
    );
    require_true(
        json.at("cycles").size() == 1U
            && json.at("cycles").front()
                == nlohmann::json::array({ "app:view", "core:engine" }),
        "the observed engine/view cycle must be reported as one SCC"
    );
    require_true(
        rules_for(report, "deps.cycle").size() == 1U,
        "a cycle must yield one attributable finding"
    );
    const auto unobserved = rules_for(report, "deps.unobserved");
    require_true(
        unobserved.size() == 1U
            && unobserved.front().starts_with("core:unused "),
        "a fully parsed artifact with a link-only edge must be hinted"
    );
    for (const auto& edge : json.at("edges"))
        if (edge.at("from") == "core:engine" && edge.at("to") == "core:base")
            require_true(
                edge.at("declared") == "direct"
                    && edge.at("forbidden_direction") == false,
                "declared edges keep their status"
            );

    const auto scoped = ecosystem::analyze_include_dependencies(
        *loaded.value, root.path(), ecosystem::artifact_ref { "app", "view" }
    );
    require_true(
        rules_for(scoped, "deps.forbidden_direction").empty()
            && rules_for(scoped, "deps.cycle").size() == 1U,
        "artifact scope selects findings but keeps whole-graph cycles"
    );

    // A missing header is a coverage failure, never a clean result.
    write_text(
        root.path() / "core/src/unused/unused.cpp",
        "#include \"unused/missing.hpp\"\nint unused() { return 0; }\n"
    );
    const auto broken = ecosystem::analyze_include_dependencies(
        *loaded.value, root.path(), std::nullopt
    );
    require_true(
        !broken.errors.empty()
            && ecosystem::to_json(broken).at("status") == "failed",
        "parse failures must fail the dependency report"
    );
    require_true(
        rules_for(broken, "deps.unobserved").empty(),
        "absence of evidence is not reported under incomplete coverage"
    );
}

void test_dependency_report_records_owned_declaration_types() {
    temp_dir fixture;
    const auto& root = fixture.path();
    write_dependency_fixture(root);
    write_text(
        root / "core/include/base/types.hpp",
        "#pragma once\nnamespace api { struct record {}; }\n"
    );
    write_text(
        root / "core/include/engine/types.hpp",
        "#pragma once\n#include \"base/types.hpp\"\n"
        "template<class T, int N> struct slots {};\n"
        "struct engine_data : api::record {\n"
        "  api::record items[2];\n"
        "  slots<api::record*, 4> selected[2];\n"
        "  const api::record& select(api::record* input);\n"
        "  int count;\n};\n"
    );
    write_text(
        root / "app/src/view/view.cpp",
        "#include \"engine/types.hpp\"\n#include \"base/types.hpp\"\n"
        "#if 0\n#include \"unused/unused.hpp\"\n#endif\nint view() { return 1; "
        "}\n"
    );
    const auto loaded = ecosystem::load_manifest(root / "manifest.json");
    require_true(
        loaded.value && loaded.errors.empty(), "typed fixture must load"
    );
    const auto collect
        = [&](const std::optional<ecosystem::artifact_ref>& scope) {
              return ecosystem::analyze_include_dependencies(
                  *loaded.value, root, scope
              );
          };
    const auto report = collect(std::nullopt);
    require_true(report.errors.empty(), join_lines(report.errors));
    std::map<std::string, std::string> observed;
    for (const auto& row : report.type_relations) {
        require_true(
            row.at("from") == "core:engine" && row.at("to") == "core:base"
                && row.at("file") == "core/include/engine/types.hpp"
                && row.at("declaration") == "core/include/base/types.hpp"
                && row.at("declaration_line") == 2 && row.at("line") >= 3
                && row.at("column") > 0,
            "each typed use retains both owned source locations: " + row.dump()
        );
        observed.emplace(
            row.at("kind").get<std::string>(),
            row.at("symbol").get<std::string>()
        );
    }
    require_true(
        report.type_relations.size() == 5
            && observed
                == std::map<std::string, std::string> { { "inherits",
                                                          "engine_data" },
                                                        { "field_type",
                                                          "items" },
                                                        { "return_type",
                                                          "select" },
                                                        { "parameter_type",
                                                          "input" },
                                                        { "template_argument",
                                                          "selected" } },
        "records, array elements, references and pointers must resolve exactly "
        "once: "
            + report.type_relations.dump()
    );
    bool guarded_direct_include = false;
    for (const auto& edge : report.edges) {
        if (edge.at("from") != "app:view")
            continue;
        require_true(
            edge.at("to") != "core:unused",
            "inactive code cannot supply an edge"
        );
        if (edge.at("to") == "core:base")
            for (const auto& site : edge.at("evidence"))
                if (site.at("file") == "app/src/view/view.cpp"
                    && site.at("line") == 2)
                    guarded_direct_include = true;
    }
    require_true(
        guarded_direct_include,
        "a direct directive still counts when a guard skips re-entry"
    );
    const auto scoped = collect(ecosystem::artifact_ref { "app", "view" });
    require_true(
        scoped.type_relations.empty(),
        "scoped typed uses must belong to the selected consumer"
    );
    for (const auto& row : report.coverage.at("contexts"))
        require_true(
            row.at("command") == "manifest"
                && row.at("configured_commands") == 0,
            "a parse without a compilation database cannot claim configured "
            "coverage"
        );
    const auto source = root / "core/src/base/base.cpp";
    const auto command
        = json { { "directory", root.string() },
                 { "file", source.string() },
                 { "arguments",
                   { "clang++", "-Icore/include", "-Iapp/include", "-c",
                     source.string() } } };
    write_text(
        ecosystem::local_build_dir(root, "debug") / "compile_commands.json",
        json::array({ command, command }).dump()
    );
    const auto with_database = collect(std::nullopt);
    bool saw_configured = false, saw_inferred = false;
    for (const auto& row : with_database.coverage.at("contexts")) {
        if (row.at("file") == "core/src/base/base.cpp")
            saw_configured = row.at("command") == "configured"
                && row.at("configured_commands") == 2;
        if (row.at("file") == "app/src/view/view.cpp")
            saw_inferred = row.at("command") == "inferred"
                && row.at("configured_commands") == 0;
    }
    require_true(
        saw_configured && saw_inferred && with_database.errors.empty(),
        "distinguish the selected configured command from a borrowed one: "
            + with_database.coverage.dump()
    );
    require_true(
        with_database.edges == report.edges
            && with_database.type_relations == report.type_relations,
        "relative includes from the command directory must preserve include "
        "and type edges"
    );
    fs::remove(root / "core/src/unused/unused.cpp");
    const auto missing = collect(std::nullopt);
    require_true(
        !missing.errors.empty()
            && rules_for(missing, "deps.unobserved").empty(),
        "lost owned inputs must fail coverage and suppress absence claims"
    );
}

void test_dependency_report_binds_calls_to_owned_declarations() {
    temp_dir fixture;
    const auto& root = fixture.path();
    write_dependency_fixture(root);
    write_text(
        root / "core/include/base/api.hpp",
        "#pragma once\nnamespace api {\n"
        "struct tool { explicit tool(int); virtual int run(int) const; };\n"
        "int choose(int); int choose(double);\n}\n"
    );
    const auto file = "core/src/engine/engine.cpp";
    const std::string source
        = "#include \"base/api.hpp\"\nstatic int local() { return 1; }\n"
          "int engine(int (*callback)()) {\n"
          "  api::tool tool(api::choose(1));\n"
          "  return tool.run(local() + callback());\n}\n";
    write_text(root / file, source);
    const auto loaded = ecosystem::load_manifest(root / "manifest.json");
    require_true(loaded.value && loaded.errors.empty(), "load call fixture");
    const auto collect = [&] {
        return ecosystem::analyze_include_dependencies(
            *loaded.value, root, ecosystem::artifact_ref { "core", "engine" }
        );
    };
    const auto report = collect();
    require_true(report.errors.empty(), join_lines(report.errors));
    std::set<std::tuple<std::string, std::string, unsigned, unsigned>> calls;
    for (const auto& site : report.call_sites) {
        require_true(
            site.at("file") == file && site.at("from") == "core:engine"
                && site.at("to") == "core:base"
                && site.at("declaration") == "core/include/base/api.hpp"
                && site.at("column") > 0 && site.at("declaration_column") > 0,
            "call sites must retain both owned endpoints: " + site.dump()
        );
        calls.emplace(
            site.at("kind"), site.at("callee"), site.at("line"),
            site.at("declaration_line")
        );
    }
    require_true(
        report.call_sites.size() == 3
            && calls
                == decltype(calls) { { "constructs", "tool(int)", 4, 3 },
                                     { "calls", "choose(int)", 4, 4 },
                                     { "calls", "run(int)", 5, 3 } },
        "resolve the overload, constructor and declared virtual method only: "
            + report.call_sites.dump()
    );
    write_text(root / file, source + "void broken() { missing_function(); }\n");
    const auto incomplete = collect();
    require_true(
        !incomplete.errors.empty() && incomplete.call_sites.empty(),
        "an invalid function body cannot supply verified calls"
    );
}

void test_dependency_report_combines_configured_commands() {
    temp_dir fixture;
    const auto& root = fixture.path();
    write_dependency_fixture(root);
    const auto file = "core/src/unused/unused.cpp";
    write_text(
        root / "core/include/base/base.hpp",
        "#pragma once\nstruct result { int value; }; int base();\n"
    );
    write_text(
        root / file,
        "#ifdef USE_BASE\n#include \"base/base.hpp\"\n"
        "result compute() { return {base()}; }\n#endif\n"
        "#ifdef BROKEN\n#error failed second build context\n#endif\n"
        "int unused() {return 0;}\n"
    );
    const auto loaded = ecosystem::load_manifest(root / "manifest.json");
    require_true(loaded.value && loaded.errors.empty(), "load context fixture");
    const auto command = [&](const char* definition, const char* output) {
        return json { { "file", file },
                      { "directory", root.string() },
                      { "arguments",
                        { "clang++", "-Icore/include", "-Iapp/include",
                          definition, "-c", file, "-o", output } } };
    };
    const auto collect = [&](const json& entries) {
        write_text(
            ecosystem::local_build_dir(root, "debug") / "compile_commands.json",
            entries.dump()
        );
        return ecosystem::analyze_include_dependencies(
            *loaded.value, root, ecosystem::artifact_ref { "core", "unused" }
        );
    };
    const auto first = command("-DFIRST", "one.o");
    const auto duplicate = command("-DFIRST", "other.o");
    const auto second = command("-DUSE_BASE", "two.o");
    const auto report = collect(json::array({ first, duplicate, second }));
    require_true(report.errors.empty(), join_lines(report.errors));
    const auto& contexts = report.coverage.at("contexts");
    const auto row = std::ranges::find_if(contexts, [&](const auto& ctx) {
        return ctx.at("file") == file;
    });
    require_true(
        row != contexts.end() && row->at("configured_commands") == 3
            && row->at("attempted_commands") == 2,
        "equivalent analysis commands are parsed once"
    );
    const auto& variants = row->at("variants");
    const auto active = std::ranges::find_if(variants, [](const auto& variant) {
        return variant.at("database_entries") == json::array({ 3 });
    });
    require_true(
        variants.size() == 2 && active != variants.end()
            && active->at("parsed") == true && active->at("command_index") == 2
            && std::ranges::any_of(
                variants,
                [](const auto& variant) {
                    return variant.at("database_entries")
                        == json::array({ 1, 2 });
                }
            ),
        "map normalized variants back to explicit commands for this file"
    );
    const auto witnesses = json::array({ active->at("id") });
    require_true(
        std::ranges::any_of(
            report.edges,
            [&](const auto& edge) {
                return edge.at("from") == "core:unused"
                    && edge.at("to") == "core:base"
                    && edge.at("evidence").at(0).at("contexts") == witnesses;
            }
        ) && rules_for(report, "deps.unobserved").empty()
            && report.type_relations.size() == 1
            && report.type_relations.at(0).at("contexts") == witnesses
            && report.call_sites.size() == 1
            && report.call_sites.at(0).at("contexts") == witnesses,
        "only the configuration enabling USE_BASE witnesses the include, type "
        "and call"
    );
    const auto reversed = collect(json::array({ second, first }));
    require_true(
        reversed.errors.empty() && reversed.edges == report.edges
            && reversed.call_sites == report.call_sites
            && reversed.type_relations == report.type_relations,
        "reordering the configured commands must preserve observed edges"
    );
    auto invalid_variant = command("-DBROKEN", "bad.o");
    invalid_variant.at("arguments").push_back("-DUSE_BASE");
    const auto broken
        = collect(json::array({ first, duplicate, invalid_variant }));
    unsigned failed_context = 0;
    for (const auto& ctx : broken.coverage.at("contexts"))
        if (ctx.at("file") == file)
            for (const auto& variant : ctx.at("variants"))
                if (variant.at("command_index") == 2
                    && variant.at("parsed") == false
                    && variant.at("database_entries") == json::array({ 3 }))
                    failed_context = variant.at("id").get<unsigned>();
    require_true(
        !broken.errors.empty()
            && std::ranges::any_of(
                broken.coverage.at("failed"),
                [&](const auto& failure) {
                    return failure.at("file") == file
                        && failure.at("command_index") == 2;
                }
            )
            && failed_context != 0
            && std::ranges::any_of(
                broken.edges,
                [&](const auto& edge) {
                    return edge.at("from") == "core:unused"
                        && edge.at("to") == "core:base"
                        && edge.at("evidence").at(0).at("contexts")
                        == json::array({ failed_context });
                }
            )
            && broken.call_sites.empty() && broken.type_relations.empty()
            && rules_for(broken, "deps.unobserved").empty(),
        "a failing second context must fail coverage and suppress absence "
        "claims"
    );
}

void test_dependency_report_covers_branches_hints_and_attachment() {
    temp_dir fixture;
    const auto& root = fixture.path();
    write_dependency_fixture(root);
    const auto file = "core/src/unused/unused.cpp";
    write_text(
        root / file,
        "#include \"unused/unused.hpp\"\n"
        "#ifdef USE_BASE\n"
        "#include \"base/base.hpp\"\n"
        "int with_base() { return base(); }\n"
        "#else\n"
        "int with_base() { return 0; }\n"
        "#endif\n"
        "#if 0\n"
        "#ifdef USE_BASE\n"
        "int nested();\n"
        "#endif\n"
        "#endif\n"
        "#ifdef BROKEN\n"
        "#error broken hint\n"
        "#endif\n"
        "int unused() { return 0; }\n"
    );
    const auto core = root / "core";
    write_text(
        core / "include/unused/unused_cache.hpp", "#pragma once\nint cache();\n"
    );
    write_text(
        core / "src/unused/unused_cache.cpp",
        "#include \"unused/unused.hpp\"\n"
        "#include \"unused/unused_cache.hpp\"\n"
        "int cache() { return unused(); }\n"
    );
    write_text(
        core / "src/unused/helper.cpp",
        "#include \"unused/unused.hpp\"\n"
        "static int helper() { return unused(); }\n"
        "int (*use_helper)() = helper;\n"
    );
    write_text(
        core / "include/unused/guarded.hpp",
        "#ifndef GUARDED_HPP\n#define GUARDED_HPP\nint guarded();\n#endif\n"
    );
    write_text(
        core / "src/unused/unused_view.cpp",
        "#include \"base/base.hpp\"\n#include \"unused/guarded.hpp\"\n"
        "#include \"unused/guarded.hpp\"\nint base() { return 2; }\n"
    );
    write_text(core / "src/unused/stray.cpp", "static int stray = 0;\n");
    const auto loaded = ecosystem::load_manifest(root / "manifest.json");
    require_true(loaded.value && loaded.errors.empty(), "load branch fixture");
    write_text(
        ecosystem::local_build_dir(root, "debug") / "compile_commands.json",
        json::array(
            { { { "file", file },
                { "directory", root.string() },
                { "arguments",
                  { "clang++", "-Icore/include", "-Iapp/include", "-c", file,
                    "-o", "one.o" } } } }
        ).dump()
    );
    const auto collect
        = [&](const std::vector<std::vector<std::string>>& hints) {
              return ecosystem::analyze_include_dependencies(
                  *loaded.value, root,
                  ecosystem::artifact_ref { "core", "unused" }, "debug", hints
              );
          };
    const auto statuses = [&](const ecosystem::dependency_report& report) {
        std::map<unsigned, std::string> result;
        for (const auto& range : report.coverage.at("branches"))
            if (range.at("file") == file)
                result[range.at("line").get<unsigned>()]
                    = range.at("status").get<std::string>();
        return result;
    };

    const auto plain = collect({});
    require_true(plain.errors.empty(), join_lines(plain.errors));
    require_true(
        statuses(plain)
                == std::map<unsigned, std::string> { { 2, "unobserved" },
                                                     { 8, "unobserved" },
                                                     { 13, "unobserved" } }
            && plain.coverage.at("unobserved_branches") == 3
            && plain.coverage.at("hints").empty(),
        "one configuration leaves every inactive branch unobserved: "
            + plain.coverage.at("branches").dump()
    );
    require_true(
        std::ranges::none_of(
            plain.edges,
            [&](const auto& edge) {
                return std::ranges::any_of(
                    edge.at("evidence"),
                    [&](const auto& item) { return item.at("file") == file; }
                );
            }
        ),
        "the inactive include is not evidence"
    );
    require_true(
        std::ranges::none_of(
            plain.coverage.at("branches"),
            [](const auto& range) {
                return range.at("file") == "core/include/unused/guarded.hpp";
            }
        ),
        "a repeated guarded include is not an inactive branch"
    );

    const auto hinted = collect({ { "-DUSE_BASE" } });
    require_true(hinted.errors.empty(), join_lines(hinted.errors));
    const auto& contexts = hinted.coverage.at("contexts");
    const auto row = std::ranges::find_if(contexts, [&](const auto& ctx) {
        return ctx.at("file") == file;
    });
    require_true(
        row != contexts.end() && row->at("command") == "configured"
            && row->at("attempted_commands") == 2
            && row->at("variants").size() == 2U
            && !row->at("variants").at(0).contains("hint")
            && row->at("variants").at(1).at("hint") == 1
            && row->at("variants").at(1).at("command_index") == 1,
        "a hint is one more variant of the file's first command"
    );
    const auto hint_context = row->at("variants").at(1).at("id");
    const auto plain_context = row->at("variants").at(0).at("id");
    require_true(
        std::ranges::any_of(
            hinted.edges,
            [&](const auto& edge) {
                return edge.at("from") == "core:unused"
                    && edge.at("to") == "core:base"
                    && std::ranges::any_of(
                           edge.at("evidence"), [&](const auto& item) {
                               return item.at("file") == file
                                   && item.at("contexts")
                                   == json::array({ hint_context });
                           }
                    );
            }
        )
            && hinted.coverage.at("hints")
                == json::array({ json::array({ "-DUSE_BASE" }) }),
        "evidence only the hint activates is attributed to the hint"
    );
    require_true(
        statuses(hinted)
            == std::map<unsigned, std::string> { { 2,
                                                   "configuration-dependent" },
                                                 { 5,
                                                   "configuration-dependent" },
                                                 { 8, "unobserved" },
                                                 { 13, "unobserved" } },
        "both halves of the hinted #ifdef become configuration-dependent: "
            + hinted.coverage.at("branches").dump()
    );
    for (const auto& range : hinted.coverage.at("branches"))
        if (range.at("file") == file && range.at("line") == 2)
            require_true(
                range.at("observed_in") == json::array({ hint_context })
                    && range.at("skipped_in").at(0) == plain_context,
                "branch witnesses name the observing and skipping parses"
            );

    const auto broken = collect({ { "-DBROKEN" } });
    require_true(
        std::ranges::any_of(
            broken.errors,
            [](const auto& error) {
                return error.find("hint 1 on configured command 1")
                    != std::string::npos;
            }
        )
            && std::ranges::any_of(
                broken.coverage.at("failed"),
                [&](const auto& failure) {
                    return failure.at("file") == file
                        && failure.at("hint") == 1;
                }
            ),
        "a failing hint fails coverage and names the hint: "
            + join_lines(broken.errors)
    );

    std::map<std::string, std::string> relations;
    std::map<std::string, json> rows;
    for (const auto& item : hinted.attachments) {
        relations[item.at("file").get<std::string>()]
            = item.at("relation").get<std::string>();
        rows[item.at("file").get<std::string>()] = item;
    }
    require_true(
        relations
            == std::map<
                std::string,
                std::string> { { "core/src/unused/unused.cpp", "agreement" },
                               { "core/src/unused/unused_cache.cpp",
                                 "agreement" },
                               { "core/src/unused/helper.cpp",
                                 "semantic-only" },
                               { "core/src/unused/unused_view.cpp",
                                 "conflict" },
                               { "core/src/unused/stray.cpp", "unresolved" } },
        "source attachment keeps every evidence state: "
            + hinted.attachments.dump()
    );
    const auto& cache = rows.at("core/src/unused/unused_cache.cpp");
    require_true(
        cache.at("ambiguous") == true && cache.at("exact") == true
            && cache.at("structural")
                == json::array(
                    { "core/include/unused/unused.hpp",
                      "core/include/unused/unused_cache.hpp" }
                )
            && cache.at("matched")
                == json::array({ "core/include/unused/unused_cache.hpp" })
            && cache.at("locality") == "unused",
        "both token-prefix referents stay candidates; the definition decides: "
            + cache.dump()
    );
    require_true(
        rows.at("core/src/unused/helper.cpp").at("defines").empty()
            && rows.at("core/src/unused/helper.cpp").at("included")
                == json::array({ "core/include/unused/unused.hpp" })
            && rows.at("core/src/unused/unused_view.cpp").at("defines")
                == json::array({ "core/include/base/base.hpp" })
            && hinted.coverage.at("attachment").at("agreement") == 2
            && std::ranges::none_of(
                hinted.findings,
                [](const auto& finding) {
                    return finding.rule.starts_with("attachment");
                }
            ),
        "attachment is advisory evidence, never a finding"
    );

    const auto invalid = run_engels_cli(root, "report naming --variant -DX");
    const auto missing = run_engels_cli(root, "report deps --variant");
    require_true(
        invalid.exit_code != 0
            && invalid.output.find("--variant requires report deps")
                != std::string::npos
            && missing.exit_code != 0
            && missing.output.find("--variant requires compiler arguments")
                != std::string::npos,
        "--variant is a deps-only option with a value: " + invalid.output
            + missing.output
    );
}

void test_repository_requires_core_or_app_source_block() {
    const auto check = [](const std::string& core_root,
                          const std::string& app_root) {
        temp_dir root;
        std::string artifacts;
        const auto add = [&](const std::string& id, const std::string& block) {
            if (block.empty())
                return;
            write_text(
                root.path() / block / "src" / (id + ".cpp"),
                "int f() { return 0; }\n"
            );
            artifacts += std::string(artifacts.empty() ? "" : ",\n")
                + R"(    { "id": ")" + id + R"(:)" + id
                + R"(", "kind": "exe", "root": ")" + block
                + R"(", "entry": "src/)" + id + R"(.cpp" })";
        };
        add("tool", core_root);
        add("view", app_root);
        const std::string facade
            = core_root.empty() ? "view:view" : "tool:tool";
        write_text(
            root.path() / "manifest.json",
            R"({ "id": "blocks", "description": "Block fixture.", "facade": ")"
                + facade + "\",\n  \"artifacts\": [\n" + artifacts
                + "\n  ]\n}\n"
        );
        const auto loaded
            = ecosystem::load_manifest(root.path() / "manifest.json");
        require_true(
            loaded.value.has_value() && loaded.errors.empty(),
            "block fixture must load: "
                + (loaded.errors.empty() ? std::string()
                                         : loaded.errors.front())
        );
        return ecosystem::validate_source_blocks(*loaded.value, root.path());
    };
    require_true(check("core", "").empty(), "core-only project is valid");
    require_true(check("", "app").empty(), "app-only project is valid");
    require_true(check("core", "app").empty(), "core+app project is valid");
    require_true(
        check("core/demo", "app/widgets").empty(),
        "nested artifact roots stay inside their block"
    );
    require_true(
        check("google/demo", "qt").empty(),
        "a domain project can have multiple owned roots"
    );
    const auto neither = check("tools", "");
    require_true(
        neither.size() == 2U
            && neither.front().find("core/ or app/") != std::string::npos
            && neither.back().find("tools") != std::string::npos,
        "a neither-core-nor-app project must be rejected"
    );
    const auto mixed = check("core", "ui");
    require_true(
        mixed.size() == 1U
            && mixed.front().find("view:view") != std::string::npos,
        "an owned root outside both blocks is attributed to its artifact"
    );
}

void test_source_domain_contract_and_facade() {
    temp_dir root;
    const auto& project = root.path();
    write_text(
        project / "google/tool/src/main.cpp", "int main() { return 0; }\n"
    );
    write_text(project / "google/include/engine.hpp", "#pragma once\n");
    write_text(project / "qt/src/model.cpp", "#include <QString>\n");
    const auto authored = json::parse(R"({
        "id":"domain_fixture","description":"Domain fixture","facade":"cli:run",
        "install_artifacts":["ui:model"],"artifacts":[
        {"id":"cli:run","kind":"exe","root":"google/tool","dependencies":["data:engine"]},
        {"id":"data:engine","kind":"interface_lib","root":"google","owns":["engine"]},
        {"id":"ui:model","kind":"static_lib","root":"qt","owns":["model"],
         "dependencies":["data:engine"],"packages":{"qt":["Core"]}}]})");
    const auto load = [&](const json& intent) {
        write_text(project / "manifest.json", intent.dump());
        return ecosystem::load_manifest(project / "manifest.json");
    };
    const auto valid = load(authored);
    require_true(valid.value && valid.errors.empty(), join_lines(valid.errors));
    const auto sync = ecosystem::sync_project(project, *valid.value);
    require_true(sync.errors.empty(), join_lines(sync.errors));
    require_contains(
        read_text(project / "CMakeLists.txt"), "include(google/CMakeLists.txt)",
        "facade selects the CLI domain"
    );
    require_not_contains(
        read_text(project / "CMakeLists.txt"), "include(qt/",
        "SDK intent must not widen the facade"
    );
    require_not_contains(
        read_text(project / "cmake/setup.cmake"), "find_package(Qt6",
        "Google-only facade must not discover Qt"
    );
    require_contains(
        read_text(project / "google/CMakeLists.txt"), "data__engine",
        "target identity is independent of root"
    );
    require_true(
        ecosystem::tracked_surface_drift(project, *valid.value).empty(),
        "generated modules must pass sync checks"
    );
    write_text(project / "google/CMakeLists.txt", "# changed\n");
    require_contains(
        join_lines(ecosystem::tracked_surface_drift(project, *valid.value)),
        "google/CMakeLists.txt", "module drift must be reported"
    );
    fs::remove(project / "google/CMakeLists.txt");
    const auto input = project / "google/include/engine.hpp";
    const auto previous = read_text(input);
    fs::create_symlink(input, project / "google/CMakeLists.txt");
    const auto alias = ecosystem::sync_project(project, *valid.value);
    require_true(
        !alias.errors.empty() && read_text(input) == previous,
        "an aliased module must fail sync without replacing an authored file"
    );
    fs::remove(project / "google/CMakeLists.txt");
    require_true(
        ecosystem::sync_project(project, *valid.value).errors.empty(),
        "a regular domain module must be recoverable"
    );
    const auto source = ecosystem::local_developer_source_dir(project);
    std::string error;
    const auto generate
        = [&](const std::optional<ecosystem::artifact_ref>& selection) {
              return ecosystem::ensure_local_developer_surface(
                  project, *valid.value, &error, selection
              );
          };
    const ecosystem::artifact_ref cli { "cli", "run" };
    require_true(generate(cli) == ecosystem::command_error::ok, error);
    require_true(
        !fs::exists(source / "qt/CMakeLists.txt"),
        "a fresh selected CLI graph emits only its own domain"
    );
    const auto entry = source / "CMakeLists.txt";
    const auto cli_entry = read_text(entry);
    require_contains(
        cli_entry, "include(google/CMakeLists.txt)",
        "developer entry selects the Google domain"
    );
    require_not_contains(
        read_text(source / "cmake/setup.cmake"), "find_package(Qt6",
        "selected CLI has no Qt discovery"
    );
    const auto stamp = fs::last_write_time(entry);
    require_true(
        generate(cli) == ecosystem::command_error::ok
            && fs::last_write_time(entry) == stamp,
        "unchanged regeneration preserves cache freshness"
    );
    const auto google_file = source / "google/CMakeLists.txt";
    const auto google_text = read_text(google_file);
    const auto older = stamp - std::chrono::seconds(30);
    fs::last_write_time(entry, older);
    write_text(google_file, "# stale module\n");
    require_true(
        generate(cli) == ecosystem::command_error::ok
            && read_text(entry) == cli_entry
            && read_text(google_file) == google_text
            && fs::last_write_time(entry) > older,
        "repairing only a module refreshes the entry used by doctor"
    );
    fs::create_directory_symlink(project / "qt", source / "qt");
    const auto tracked_qt = read_text(project / "qt/CMakeLists.txt");
    require_true(
        generate(std::nullopt) != ecosystem::command_error::ok
            && read_text(entry) == cli_entry
            && read_text(project / "qt/CMakeLists.txt") == tracked_qt,
        "preflight rejects a local module directory alias before publication"
    );
    fs::remove(source / "qt");
    require_true(generate(std::nullopt) == ecosystem::command_error::ok, error);
    require_contains(
        read_text(entry), "include(qt/CMakeLists.txt)",
        "the full graph includes Qt targets"
    );
    require_contains(
        read_text(source / "qt/CMakeLists.txt"), "ui__model",
        "the Qt target belongs to its domain"
    );
    require_true(
        generate(cli) == ecosystem::command_error::ok
            && read_text(entry) == cli_entry,
        "reselecting the CLI restores the same build graph"
    );
    temp_dir consumer;
    write_text(consumer.path() / "google/src/main.cpp", "int main() {}\n");
    write_text(
        consumer.path() / "manifest.json", R"({
      "id":"importer","description":"Optional SDK consumer","facade":"cli:run","artifacts":[
      {"id":"cli:run","kind":"exe","root":"google","optional_dependencies":[{"feature":"model","artifact":"sdk:model"}]},
      {"id":"sdk:model","kind":"static_lib","packages":{"external_project":{
        "repository":"https://example.invalid/domain","revision":"fixture","package":"domain_fixture","artifact":"ui:model"}}}]})"
    );
    write_text(
        consumer.path() / "ecosystem.local.json",
        json(
            { { "sources",
                { { "https://example.invalid/domain", project.string() } } },
              { "features", { "model" } } }
        ).dump()
    );
    const auto rejected = run_marx_cli(consumer.path(), "build debug");
    require_true(
        rejected.exit_code != 0, "Google consumer must reject an enabled Qt SDK"
    );
    require_contains(
        rejected.output,
        "forbidden Google-domain provider dependency: domain_fixture ui:model",
        "source resolver must identify the offending provider before configure"
    );

    // An SDK still using core/app may itself import the Qt provider.
    temp_dir bridge;
    write_text(
        bridge.path() / "core/src/lib.cpp", "int bridge() { return 1; }\n"
    );
    write_text(bridge.path() / "app/src/main.cpp", "int main() {}\n");
    write_text(
        bridge.path() / "manifest.json", R"({
      "id":"bridge","description":"SDK bridge","facade":"demo:run","install_artifacts":["api:lib"],"artifacts":[
      {"id":"demo:run","kind":"exe","root":"app","dependencies":["api:lib"]},
      {"id":"api:lib","kind":"static_lib","root":"core","dependencies":["sdk:model"]},
      {"id":"sdk:model","kind":"static_lib","packages":{"external_project":{
        "repository":"https://example.invalid/domain","revision":"fixture","package":"domain_fixture","artifact":"ui:model"}}}]})"
    );
    const auto intent_path = consumer.path() / "manifest.json";
    auto indirect = json::parse(read_text(intent_path));
    auto& package = indirect["artifacts"][1]["packages"]["external_project"];
    package["repository"] = "https://example.invalid/bridge";
    package["package"] = "bridge";
    package["artifact"] = "api:lib";
    write_text(intent_path, indirect.dump());
    const auto overlay_path = consumer.path() / "ecosystem.local.json";
    auto overlay = json::parse(read_text(overlay_path));
    overlay["sources"]["https://example.invalid/bridge"]
        = bridge.path().string();
    overlay.erase("features");
    write_text(overlay_path, overlay.dump());
    const auto disabled = run_marx_cli(consumer.path(), "build debug");
    require_true(disabled.exit_code == 0, disabled.output);
    overlay["features"] = { "model" };
    write_text(overlay_path, overlay.dump());
    const auto transitive = run_marx_cli(consumer.path(), "build debug");
    require_true(
        transitive.exit_code != 0, "Qt must not enter via a neutral SDK"
    );
    require_contains(
        transitive.output,
        "forbidden Google-domain provider dependency: domain_fixture ui:model",
        "enabled two-hop import must preserve the Google consumer's constraint"
    );

    auto bad = authored;
    bad["artifacts"][1]["optional_dependencies"] = json::array(
        { { { "feature", "view" }, { "artifact", "ui:model" } } }
    );
    require_contains(
        join_lines(load(bad).errors), "forbidden google -> qt dependency",
        "a default-off edge must not launder a transitive Qt dependency"
    );
    bad = authored;
    bad["artifacts"][1]["packages"] = { { "qt", json::array({ "Core" }) } };
    require_contains(
        join_lines(load(bad).errors), "Qt requirements belong in qt/",
        "headless QtCore is Qt-dependent"
    );
    bad = authored;
    bad["artifacts"][1]["root"] = "core";
    require_contains(
        join_lines(load(bad).errors), "must be inside google/ or qt/",
        "mixed topologies are rejected"
    );
    fs::create_symlink(
        project / "qt/src/model.cpp", project / "google/src_alias.cpp"
    );
    bad = authored;
    bad["artifacts"][0]["entry"] = "src_alias.cpp";
    bad["artifacts"][0]["root"] = "google";
    require_contains(
        join_lines(load(bad).errors), "ownership crosses google/",
        "sources cannot alias another domain"
    );
    auto model = *valid.value;
    ecosystem::add_component_options options;
    options.template_kind = "tests";
    options.artifact_links = { { "ui", "model" } };
    const auto added
        = ecosystem::add_component(project, &model, "checks", options);
    require_true(added.errors.empty(), join_lines(added.errors));
    require_true(
        fs::is_regular_file(project / "qt/checks/tests/test_main.cpp")
            && model.artifacts.back().tests.at("qttest") == true,
        "Marx scaffolds Qt tests alongside their dependency"
    );
}

void test_build_model_verifies_configured_targets_against_ownership() {
    temp_dir root;
    write_dependency_fixture(root.path());
    const auto manifest = root.path() / "manifest.json";
    auto authored = json::parse(read_text(manifest));
    authored["artifacts"][0]["tests"] = { { "selftest", true } };
    authored["artifacts"][0]["benchmarks"] = { { "google_benchmark", true } };
    authored["artifacts"][1]["dependencies"].push_back("sdk:numbers");
    authored["artifacts"].push_back(
        json::parse(
            R"({"id":"sdk:numbers","kind":"static_lib","packages":{"external_project":{"repository":"https://example.invalid/numbers.git","revision":"fixture","package":"numbers","artifact":"math:library"}}})"
        )
    );
    write_text(manifest, authored.dump());
    write_text(
        root.path() / "core/tests/base/base_tests.cpp", "int main() {}\n"
    );
    write_text(
        root.path() / "core/benchmarks/base/base_bench.cpp", "int main() {}\n"
    );
    const auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        loaded.value.has_value() && loaded.errors.empty(),
        "build model fixture must load"
    );
    const auto build = root.path() / "build";
    const auto reply = build / ".cmake/api/v1/reply";
    const auto path = [&](const std::string& relative) {
        return (root.path() / relative).string();
    };
    // A hand-written reply isolates the oracle from the generator itself.
    const auto target = [&](const std::string& name, const std::string& type,
                            const std::vector<std::string>& sources,
                            const std::vector<std::string>& dependencies) {
        nlohmann::json files = nlohmann::json::array();
        for (const auto& source : sources)
            files.push_back(
                { { "path", path(source) }, { "compileGroupIndex", 0 } }
            );
        nlohmann::json links = nlohmann::json::array();
        for (const auto& dependency : dependencies)
            links.push_back({ { "id", dependency + "::@1" } });
        write_text(
            reply / ("target-" + name + ".json"),
            nlohmann::json { { "name", name },
                             { "type", type },
                             { "sources", files },
                             { "dependencies", links } }
                .dump()
        );
        return nlohmann::json { { "name", name },
                                { "id", name + "::@1" },
                                { "jsonFile", "target-" + name + ".json" } };
    };
    nlohmann::json targets = nlohmann::json::array(
        { target(
              "core__base", "STATIC_LIBRARY", { "core/src/base/base.cpp" }, {}
          ),
          // Wrong kind and a foreign source; core__base link missing.
          target(
              "core__engine", "SHARED_LIBRARY",
              { "core/src/engine/engine.cpp", "core/src/base/base.cpp",
                "build-authored/foreign.cpp" },
              { "numbers::math__library" }
          ),
          // Owned source missing.
          target("core__unused", "STATIC_LIBRARY", {}, { "core__base" }),
          target(
              "core__base__tests", "STATIC_LIBRARY",
              { "core/src/base/base.cpp", "core/tests/base/base_tests.cpp",
                "core/src/engine/engine.cpp", "build/generated.cpp" },
              {}
          ),
          target(
              "core__base__benchmarks", "EXECUTABLE",
              { "core/tests/base/base_tests.cpp" }, {}
          ),
          target(
              "app__view", "STATIC_LIBRARY", { "app/src/view/view.cpp" },
              { "core__engine", "core__base" }
          ) }
    );
    // A build-order dependency alone cannot prove linkage to a provider. The
    // namespaced target must also be an imported SDK target.
    const std::string provider = "numbers::math__library";
    write_text(
        reply / "provider.json",
        json(
            { { "name", provider },
              { "type", "STATIC_LIBRARY" },
              { "imported", false } }
        ).dump()
    );
    const json providers = json::array(
        { { { "id", provider + "::@1" },
            { "name", provider },
            { "jsonFile", "provider.json" } } }
    );
    write_text(
        reply / "codemodel-v2-1.json",
        nlohmann::json {
            { "version", { { "major", 2 }, { "minor", 9 } } },
            { "paths",
              { { "source",
                  ecosystem::local_developer_source_dir(root.path()).string() },
                { "build", build.string() } } },
            { "configurations",
              nlohmann::json::array(
                  { { { "name", "Release" },
                      { "targets", nlohmann::json::array() } },
                    { { "name", "Debug" },
                      { "targets", targets },
                      { "abstractTargets", providers } } }
              ) } }
            .dump()
    );
    const auto compiler = path("tools/clang++");
    const auto set_compiler_version = [&](const std::string& patch) {
        write_executable_script(
            compiler,
            "#!/bin/sh\nprintf '%s\\n' '#define __clang_major__ 23' "
            "'#define __clang_minor__ 1' '#define __clang_patchlevel__ "
                + patch + "'\n"
        );
    };
    set_compiler_version("5");
    const scoped_env compiler_path(
        "PATH", path("tools") + ":" + current_path_env()
    );
    write_text(
        reply / "toolchains.json",
        nlohmann::json { { "toolchains",
                           nlohmann::json::array(
                               { { { "language", "CXX" },
                                   { "compiler",
                                     { { "path", compiler },
                                       { "id", "Clang" },
                                       { "version", "23.1.5" } } } } }
                           ) } }
            .dump()
    );
    const auto before
        = fs::file_time_type::clock::now() - std::chrono::seconds(2);
    write_text(
        reply / "index-2026-11-20T00-00-00-0000.json",
        R"({"reply":{"codemodel-v2":{"jsonFile":"codemodel-v2-1.json"},"toolchains-v1":{"jsonFile":"toolchains.json"}}})"
    );
    const auto report = ecosystem::read_build_model(
        *loaded.value, root.path(), build, std::nullopt, before
    );
    std::set<std::string> rules;
    for (const auto& finding : report.findings)
        rules.insert(
            finding.rule + " " + finding.artifact + " " + finding.entity
        );
    const auto json = ecosystem::to_json(report).dump();
    for (const auto* expected :
         { "model.missing_target app:demo app__demo",
           "model.kind_mismatch core:engine core__engine",
           "model.foreign_source core:engine core/src/base/base.cpp",
           "model.foreign_source core:engine build-authored/foreign.cpp",
           "model.missing_link core:engine core__base",
           "model.missing_link core:engine numbers::math__library",
           "model.import_mismatch sdk:numbers numbers::math__library",
           "model.missing_source core:unused core/src/unused/unused.cpp",
           "model.kind_mismatch core:base core__base__tests",
           "model.foreign_source core:base core/src/engine/engine.cpp",
           "model.foreign_source core:base core/tests/base/base_tests.cpp",
           "model.missing_source core:base core/src/base/base.cpp",
           ("model.missing_source core:base "
            "core/benchmarks/base/base_bench.cpp") })
        require_true(
            rules.contains(expected),
            std::string("expected build-model finding: ") + expected + "\n"
                + json
        );
    require_true(
        rules.size() == 13U && report.errors.empty(),
        "verified targets must not produce extra findings: " + json
    );

    require_true(
        report.configuration == "Debug"
            && report.toolchains.at("CXX").at("path") == compiler
            && report.toolchains.at("CXX").at("observed_version") == "23.1.5",
        "model evidence must identify the selected configuration and "
        "configured driver"
    );
    for (const auto& row : report.targets)
        if (row.at("artifact") == "core:engine")
            require_true(
                row.at("status") == "mismatch",
                "mismatched targets cannot be verified"
            );
    const auto object = reply / "codemodel-v2-1.json";
    const auto original = nlohmann::json::parse(read_text(object));
    // Imported usage requirements can hide Qt behind a neutral SDK name.
    // Build-order edges alone must not trigger the rule.
    auto domain_model = *loaded.value;
    for (auto& owner : domain_model.artifacts)
        if (owner.namespace_id == "core" && owner.id == "engine")
            owner.root = "google";
    auto with_qt = original;
    auto qt_target = target("Qt6::Core", "SHARED_LIBRARY", {}, {});
    const auto qt_file = reply / qt_target.at("jsonFile").get<std::string>();
    auto qt_detail = json::parse(read_text(qt_file));
    qt_detail["imported"] = true;
    write_text(qt_file, qt_detail.dump());
    with_qt["configurations"][1]["abstractTargets"].push_back(qt_target);
    write_text(object, with_qt.dump());
    const auto sdk_file = reply / "provider.json";
    const auto saved_sdk = read_text(sdk_file);
    auto qt_sdk = json::parse(saved_sdk);
    qt_sdk["interfaceLinkLibraries"]
        = json::array({ { { "id", qt_target.at("id") } } });
    write_text(sdk_file, qt_sdk.dump());
    const auto engine_file = reply / "target-core__engine.json";
    const auto saved_engine = read_text(engine_file);
    const auto has_qt_finding = [&]() {
        const auto observed = ecosystem::read_build_model(
            domain_model, root.path(), build, std::nullopt, before
        );
        return std::ranges::any_of(observed.findings, [](const auto& issue) {
            return issue.rule == "model.google_depends_on_qt"
                && issue.artifact == "core:engine";
        });
    };
    require_true(!has_qt_finding(), "build order does not imply Qt linkage");
    auto engine = json::parse(saved_engine);
    engine["linkLibraries"] = json::array({ { { "id", provider + "::@1" } } });
    write_text(engine_file, engine.dump());
    require_true(
        has_qt_finding(), "transitive imported Qt linkage must be reported"
    );
    write_text(engine_file, saved_engine);
    write_text(sdk_file, saved_sdk);
    write_text(object, original.dump());
    const auto release = ecosystem::read_build_model(
        *loaded.value, root.path(), build, std::nullopt, before, "Release"
    );
    require_true(
        release.configuration == "Release" && release.errors.empty()
            && !release.findings.empty()
            && std::ranges::all_of(
                release.findings,
                [](const auto& f) { return f.rule == "model.missing_target"; }
            ),
        "empty Release target membership must not borrow Debug targets"
    );
    const auto reject = [&](const std::string& message,
                            const std::string& configuration = "Debug") {
        const auto invalid = ecosystem::read_build_model(
            *loaded.value, root.path(), build, std::nullopt, before,
            configuration
        );
        require_true(
            !invalid.errors.empty() && invalid.targets.empty(), message
        );
    };
    auto changed = original;
    changed["version"]["minor"] = 8;
    write_text(object, changed.dump());
    reject("codemodels without SDK link evidence must fail explicitly");
    changed = original;
    changed.at("configurations").erase(0);
    write_text(object, changed.dump());
    reject("missing Release cannot verify Debug in its place", "Release");
    changed = original;
    changed.at("configurations")
        .push_back(original.at("configurations").front());
    write_text(object, changed.dump());
    reject(
        "duplicate Release replies cannot identify a configuration", "Release"
    );
    changed = original;
    changed.at("configurations").erase(1);
    write_text(object, changed.dump());
    reject("missing Debug cannot verify Release in its place");
    changed = original;
    changed["paths"]["build"] = (root.path() / "other-build").string();
    write_text(object, changed.dump());
    reject("a copied reply from another build must fail");
    changed = original;
    changed["paths"]["source"] = root.path().string();
    write_text(object, changed.dump());
    reject("a copied reply from another source tree must fail");
    changed = original;
    changed["configurations"][1]["targets"][0]["jsonFile"] = "../target.json";
    write_text(object, changed.dump());
    reject("CMake object references must stay in the reply directory");
    write_text(object, original.dump());
    const auto toolchain = reply / "toolchains.json";
    const auto actual = nlohmann::json::parse(read_text(toolchain));
    auto different = actual;
    different["toolchains"][0]["compiler"]["path"]
        = (root.path() / "other-driver").string();
    write_text(toolchain, different.dump());
    reject("a cached compiler differing from the configuring driver must fail");
    write_text(toolchain, actual.dump());
    set_compiler_version("6");
    const auto upgraded = ecosystem::read_build_model(
        *loaded.value, root.path(), build, std::nullopt, before
    );
    require_true(
        upgraded.targets.empty() && upgraded.errors.size() == 1
            && upgraded.errors.front().find("differs from live version 23.1.6")
                != std::string::npos,
        "a compiler upgrade at the same path must reject old CMake metadata"
    );
    set_compiler_version("5");

    const auto stale = ecosystem::read_build_model(
        *loaded.value, root.path(), build, std::nullopt,
        fs::file_time_type::clock::now() + std::chrono::hours(1)
    );
    require_true(
        !stale.errors.empty() && stale.findings.empty(),
        "a reply older than the configuration must fail closed"
    );
    write_text(reply / "error-2026-11-20T12-00-00-0000.json", "{}");
    reject("a newer real error index must supersede the last successful index");
    write_text(
        reply / "index-2026-11-21T00-00-00-0000.json",
        R"({"reply":{"codemodel-v2":{"error":"unknown request kind"}}})"
    );
    require_true(
        !ecosystem::read_build_model(
             *loaded.value, root.path(), build, std::nullopt, before
        )
             .errors.empty(),
        "the newest failed reply must not fall back to an older success"
    );
}

void test_cli_report_model_verifies_generated_build() {
    temp_dir root;
    write_sample_build_project(root.path(), "model_sample");
    const auto result = run_engels_cli(root.path(), "report model --json");
    require_true(
        result.exit_code == 0,
        "generated sample build must verify:\n" + result.output
    );
    const auto report = nlohmann::json::parse(
        read_text(root.path() / ".ecosystem/reports/model.json")
    );
    require_true(
        report.at("status") == "clean" && report.at("configuration") == "Debug"
            && !report.at("toolchains").at("CXX").at("path").empty()
            && report.at("toolchains").at("CXX").at("observed_version")
                == report.at("toolchains").at("CXX").at("version")
            && report.at("targets").size() == 1U
            && report.at("targets").front().at("status") == "verified",
        "the configured target must be verified: " + report.dump()
    );
    const auto reports = root.path() / ".ecosystem/reports";
    const auto debug_snapshot = read_text(reports / "model.json");
    for (const auto* invalid :
         { "report model --profile", "report model --profile android",
           "report model --profile release --profile debug",
           "report matrix --profile debug" }) {
        const auto rejected = run_engels_cli(root.path(), invalid);
        require_true(
            rejected.exit_code
                    == ecosystem::exit_code(
                        ecosystem::command_error::invalid_request
                    )
                && !fs::exists(reports / "model-release.json"),
            rejected.output
        );
    }
    const auto release = run_engels_cli(
        root.path(), "report model model_sample:app --profile release --json"
    );
    require_true(release.exit_code == 0, release.output);
    const auto release_report
        = nlohmann::json::parse(read_text(reports / "model-release.json"));
    require_true(
        release_report.at("configuration") == "Release"
            && release_report.at("requested_configuration") == "Release"
            && release_report.at("targets").front().at("status") == "verified"
            && release_report.at("artifact") == "model_sample:app"
            && read_text(reports / "model.json") == debug_snapshot
            && fs::is_regular_file(
                ecosystem::local_build_dir(root.path(), "release")
                / "CMakeCache.txt"
            ),
        "Release must verify its own tree and preserve Debug evidence"
    );
    temp_dir outside;
    const auto query = ecosystem::local_build_dir(root.path(), "debug")
        / ".cmake/api/v1/query";
    fs::remove(query / "toolchains-v1");
    const auto sentinel = outside.path() / "sentinel";
    write_text(sentinel, "outside\n");
    fs::create_symlink(sentinel, query / "toolchains-v1");
    const auto invalid = run_engels_cli(root.path(), "report model --json");
    require_true(
        invalid.exit_code != 0 && read_text(sentinel) == "outside\n",
        "an unsafe query destination fails before configuration or outside "
        "writes"
    );
}

void test_dependency_report_classifies_test_focal_subjects() {
    temp_dir root;
    write_text(
        root.path() / "manifest.json",
        R"({
  "id": "focal_fixture",
  "description": "Test focal subject fixture.",
  "facade": "app:demo",
  "artifacts": [
    { "id": "core:lib", "kind": "static_lib", "root": "core",
      "owns": ["lib"], "tests": { "selftest": true } },
    { "id": "app:demo", "kind": "exe", "root": "app",
      "entry": "src/main.cpp", "owns": ["lib"], "dependencies": ["core:lib"] }
  ]
}
)"
    );
    const auto core = root.path() / "core";
    write_text(
        root.path() / "app/src/main.cpp",
        "#include \"../../core/include/lib/alpha.hpp\"\nint main() { return "
        "alpha(); }\n"
    );
    write_text(core / "include/lib/alpha.hpp", "#pragma once\nint alpha();\n");
    write_text(
        root.path() / "app/include/lib/alpha.hpp",
        "#pragma once\nint alpha();\n"
    );
    write_text(core / "include/lib/beta.hpp", "#pragma once\nint beta();\n");
    write_text(
        core / "src/lib/alpha.cpp",
        "#include \"../../include/lib/alpha.hpp\"\nint alpha() { return 1; }\n"
    );
    write_text(
        core / "src/lib/beta.cpp",
        "#include \"lib/beta.hpp\"\nint beta() { return 2; }\n"
    );
    const auto test = [&](const std::string& name, const std::string& header) {
        write_text(
            core / "tests/lib" / (name + "_tests.cpp"),
            (header.empty() ? std::string()
                            : "#include \"lib/" + header + ".hpp\"\n")
                + "int main() { return 0; }\n"
        );
    };
    write_text(
        core / "tests/lib/alpha_tests.cpp",
        "#include \"../../include/lib/alpha.hpp\"\nint main() { return 0; }\n"
    );
    test("alpha_errors", "beta");
    test("misc", "beta");
    test("empty", "");
    write_text(
        core / "include/lib/facade.hpp",
        "#pragma once\n#include \"alpha.hpp\"\n#include \"beta.hpp\"\n"
        "inline int helper() { return beta(); }\n"
    );
    write_text(
        core / "tests/lib/alpha_roundtrip_tests.cpp",
        "#include \"lib/facade.hpp\"\nint main() { return alpha() + helper(); "
        "}\n"
    );
    write_text(core / "tests/lib/support.hpp", "#include \"lib/facade.hpp\"\n");
    write_text(
        core / "tests/lib/stray_tests.cpp",
        "#include \"support.hpp\"\nint main() { return alpha(); }\n"
    );
    write_text(
        core / "tests/lib/paths_tests.cpp",
        "#include \"lib/facade.hpp\"\nint main() { return beta(); }\n"
    );
    const auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        loaded.value.has_value() && loaded.errors.empty(),
        "focal fixture must load: "
            + (loaded.errors.empty() ? std::string() : loaded.errors.front())
    );
    const auto report = ecosystem::analyze_include_dependencies(
        *loaded.value, root.path(), std::nullopt
    );
    const auto json = ecosystem::to_json(report);
    require_true(
        report.errors.empty(), "focal fixture must parse: " + json.dump()
    );
    std::map<std::string, std::string> relations;
    for (const auto& item : json.at("focal"))
        relations[item.at("subject").get<std::string>()]
            = item.at("relation").get<std::string>();
    require_true(
        std::ranges::any_of(
            report.focal,
            [](const auto& item) {
                return item.at("subject") == "lib/alpha"
                    && item.at("ambiguous") == true
                    && item.at("structural")
                    == nlohmann::json::array(
                           { "app/include/lib/alpha.hpp",
                             "core/include/lib/alpha.hpp" }
                    )
                    && item.at("matched")
                    == nlohmann::json::array({ "core/include/lib/alpha.hpp" });
            }
        ),
        "both same-stem headers must survive and only the included header "
        "agrees"
    );
    require_true(
        std::ranges::any_of(
            report.focal,
            [](const auto& item) {
                return item.at("subject") == "lib/alpha_roundtrip"
                    && item.at("ambiguous") == true
                    && item.at("matched").empty()
                    && item.at("matched_calls")
                    == nlohmann::json::array({ "core/include/lib/alpha.hpp" })
                    && item.at("called")
                    == nlohmann::json::array(
                           { "core/include/lib/alpha.hpp",
                             "core/include/lib/facade.hpp" }
                    );
            }
        ),
        "an umbrella include must preserve actual calls without attributing "
        "the helper's beta() call to this test: "
            + report.focal.dump()
    );
    require_true(
        relations
            == std::map<
                std::string, std::string> { { "lib/alpha", "agreement" },
                                            { "lib/alpha_errors", "conflict" },
                                            { "lib/alpha_roundtrip",
                                              "agreement" },
                                            { "lib/stray", "called-only" },
                                            { "lib/paths",
                                              "included-and-called" },
                                            { "lib/misc", "included-only" },
                                            { "lib/empty", "unresolved" } },
        "structural and included subjects must be classified separately: "
            + json.at("focal").dump()
    );
    std::set<std::string> rules;
    for (const auto& finding : report.findings)
        rules.insert(finding.rule + " " + finding.entity);
    require_true(
        rules
            == std::set<std::string> { "tests.focal_conflict lib/alpha_errors",
                                       "tests.focal_unplaced lib/misc",
                                       "tests.focal_unplaced lib/stray",
                                       "tests.focal_unplaced lib/paths" },
        "only conflicting and unplaced tests become hints: " + json.dump()
    );
    write_text(
        core / "tests/lib/alpha_errors_tests.cpp",
        "#include \"lib/beta.hpp\"\n#include \"missing.hpp\"\n"
    );
    const auto incomplete = ecosystem::analyze_include_dependencies(
        *loaded.value, root.path(), std::nullopt
    );
    require_true(
        !incomplete.errors.empty()
            && rules_for(incomplete, "tests.focal_conflict").empty()
            && std::ranges::any_of(
                incomplete.focal,
                [](const auto& entry) {
                    return entry.at("subject") == "lib/alpha_errors"
                        && entry.at("relation") == "incomplete";
                }
            ),
        "an incomplete test parse cannot establish a focal conflict"
    );
}

void test_compat_matrix_reports_lowest_passing_language_mode() {
    temp_dir root;
    write_sample_build_project(
        root.path(), "compat_sample",
        "#include <span>\nint main() { int v[2] {1, 2}; "
        "return std::span<int>(v).size() == 2 ? 0 : 1; }\n"
    );
    const auto manifest = root.path() / "manifest.json";
    auto authored = json::parse(read_text(manifest));
    authored["artifacts"].push_back(
        { { "id", "checks:tests" },
          { "root", "." },
          { "kind", "exe" },
          { "owns", json::array() },
          { "entry", "tests/check.cpp" } }
    );
    write_text(manifest, authored.dump());
    write_text(
        root.path() / "tests/check.cpp",
        "int main() {\n"
        "#if defined(NDEBUG) && __cplusplus <= 202002L\n"
        "  return 1;\n"
        "#else\n"
        "  return 0;\n"
        "#endif\n"
        "}\n"
    );
    const auto loaded = ecosystem::load_manifest(manifest);
    require_true(
        loaded.value.has_value() && loaded.errors.empty(), "compat fixture"
    );
    const char* cxx = std::getenv("CXX");
    ecosystem::compat_request request;
    request.compilers = { cxx != nullptr && *cxx ? cxx : "c++" };
    request.standards = { 17, 20, 23 };
    const auto report
        = ecosystem::run_compat_matrix(*loaded.value, root.path(), request);
    const auto json = ecosystem::to_json(report);
    require_true(
        report.errors.empty() && json.at("cells").size() == 6U,
        "one compiler and three modes must form six cells: " + json.dump()
    );
    const auto& cells = json.at("cells");
    require_true(
        cells.at(0).at("standard") == 17 && cells.at(0).at("passed") == false
            && cells.at(0).at("stage") == "build"
            && cells.at(1).at("stage") == "build"
            && cells.at(2).at("standard") == 20
            && cells.at(2).at("configuration") == "Debug"
            && cells.at(2).at("test_status") == "passed"
            && cells.at(3).at("configuration") == "Release"
            && cells.at(3).at("stage") == "tests"
            && cells.at(3).at("test_status") == "failed"
            && cells.at(4).at("test_status") == "passed"
            && cells.at(5).at("test_status") == "passed",
        "C++17 cannot build, C++20 fails the Release test, C++23 passes both: "
            + json.dump()
    );
    require_true(
        json.at("compilers").at(0).at("lowest_passing_standard") == 23,
        "the lowest passing mode must pass both configurations: " + json.dump()
    );
    require_true(
        report.findings.size() == 3U
            && report.findings.front().severity == "hint"
            && report.findings.front().rule == "compat.build"
            && report.findings.back().rule == "compat.tests",
        "a mode below the authored one is an observation, not a defect"
    );
    require_true(
        fs::exists(
            root.path() / ".ecosystem/compat/cxx17/source/CMakeLists.txt"
        ) && !fs::exists(root.path() / ".ecosystem/build/project"),
        "cells use their own generated surfaces and build trees"
    );
}

} // namespace ecosystem_test_support
