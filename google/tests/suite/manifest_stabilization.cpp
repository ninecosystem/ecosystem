#include "test_cases.hpp"
#include "test_support.hpp"

namespace ecosystem_test_support {

void test_manifest_stabilization_contract() {
    temp_dir temporary;
    const auto root = temporary.path();
    write_text(root / "core/src/main.cpp", "int main() { return 0; }\n");
    json authored { { "id", "stabilized" },
                    { "description", "Strict conventional project" },
                    { "facade", "demo:demo" },
                    { "artifacts",
                      json::array(
                          { { { "id", "demo:demo" },
                              { "kind", "exe" },
                              { "root", "core" } } }
                      ) } };
    const auto load = [&](const json& input) {
        write_text(root / "manifest.json", input.dump());
        return ecosystem::load_manifest(root / "manifest.json");
    };
    auto loaded = load(authored);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        loaded.value->artifacts.front().ownership->entry == "src/main.cpp",
        "only the unique conventional entry is inferred"
    );
    const auto canonical = ecosystem::to_json(*loaded.value);
    require_true(
        !canonical["artifacts"][0].contains("entry")
            && !canonical["artifacts"][0].contains("owns"),
        "inferred entry is not written back as a second inventory"
    );
    const auto name
        = ecosystem::artifact_output_name(loaded.value->artifacts.front());
    auto ambiguous = authored;
    ambiguous["artifacts"].push_back(
        { { "id", "other:demo" }, { "kind", "exe" }, { "root", "core" } }
    );
    require_contains(
        join_lines(load(ambiguous).errors), "overlapping artifact ownership",
        "selection order cannot choose an entry owner"
    );
    write_text(root / "core/src/other.cpp", "int main() { return 0; }\n");
    ambiguous["artifacts"][1]["entry"] = "src/other.cpp";
    loaded = load(ambiguous);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        name
            == ecosystem::artifact_output_name(loaded.value->artifacts.front()),
        "adding another artifact with the same suffix must not rename an output"
    );
    auto missing = authored;
    missing["artifacts"][0]["root"] = "missing";
    require_contains(
        join_lines(load(missing).errors), "explicit entry",
        "missing defaults must not be guessed"
    );
    for (const auto& flags :
         { json { { "typo", true } }, json { { "gtest", "yes" } },
           json { { "selftest", true }, { "gtest", true } },
           json { { "gtest_main", false } } }) {
        auto invalid = authored;
        invalid["artifacts"][0]["tests"] = flags;
        require_true(
            !load(invalid).errors.empty(),
            "nested check settings must fail closed"
        );
    }
    write_text(root / "manifest.json", "{\"id\":\"first\",\"id\":\"second\"}");
    require_contains(
        join_lines(ecosystem::load_manifest(root / "manifest.json").errors),
        "duplicate manifest key", "duplicate keys never silently choose intent"
    );
    auto qt = authored;
    qt["qt"] = json::object();
    require_true(
        !load(qt).errors.empty(), "an empty object cannot select an SDK"
    );
    qt["qt"] = { { "minimum_version", "6.9" } };
    loaded = load(qt);
    require_true(
        loaded.errors.empty() && loaded.value->qt->build_version.empty(),
        "minimum-only intent remains unpinned"
    );

    qt["qt"] = { { "build_version", "6.11.2" } };
    loaded = load(qt);
    require_true(
        loaded.errors.empty()
            && ecosystem::to_json(*loaded.value).at("qt") == qt.at("qt"),
        "a build-only contract does not serialize its inferred default floor"
    );

    write_text(root / "app/src/main.cpp", "int main() { return 0; }\n");
    write_text(root / "app/qml/Main.qml", "import QtQml\nQtObject {}\n");
    write_text(
        root / "app/qml/components/Thing.qml", "import QtQml\nQtObject {}\n"
    );
    auto provider = authored;
    provider["install_assets"] = true;
    provider["artifacts"].push_back(
        { { "id", "skin:lib" },
          { "root", "app" },
          { "kind", "static_lib" },
          { "packages", { { "qt", { "Core" } } } },
          { "embed_assets", { "brand" } } }
    );
    loaded = load(provider);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        ecosystem::to_json(*loaded.value)["artifacts"][1]["embed_assets"]
            == provider["artifacts"][1]["embed_assets"],
        "retain declared library asset ownership"
    );
    for (const auto& categories :
         { json::array(), json::array({ "docs" }), json::array({ "../sets" }),
           json::array({ "brand", "brand" }) }) {
        auto invalid = provider;
        invalid["artifacts"][1]["embed_assets"] = categories;
        require_true(
            !load(invalid).errors.empty(),
            "reject invalid embedded asset categories"
        );
    }
    auto duplicate = provider;
    auto second = provider["artifacts"][1];
    second["id"] = "second:lib";
    duplicate["artifacts"].push_back(second);
    require_contains(
        join_lines(load(duplicate).errors),
        "duplicate embedded asset ownership",
        "two linked libraries cannot register the same category"
    );
    auto application = provider;
    application["artifacts"][0]["embed_assets"] = { "sets" };
    require_contains(
        join_lines(load(application).errors), "requires a local Qt static",
        "library ownership is distinct from application embedding"
    );
    provider["install_assets"] = false;
    require_contains(
        join_lines(load(provider).errors), "requires",
        "embedding requires project asset opt-in"
    );

    auto qml = authored;
    auto& app = qml["artifacts"][0];
    app["root"] = "app";
    app["kind"] = "qt_app";
    app["packages"] = { { "qt", json::array({ "Core", "Gui", "Qml" }) } };
    app["qml"] = { { "uri", "Probe.Ui" }, { "version", "1.0" } };
    loaded = load(qml);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        ecosystem::discover_qml_files(loaded.value->artifacts.front(), root)
                .size()
            == 2,
        "conventional nested QML files are discovered"
    );
    const auto generated = ecosystem::generate_cmakelists(*loaded.value, root);
    require_contains(
        generated, "QT_RESOURCE_ALIAS components/Thing.qml",
        "resource aliases keep module-relative paths"
    );
    require_true(
        !ecosystem::to_json(*loaded.value)["artifacts"][0]["qml"].contains(
            "files"
        ),
        "discovery does not author a QML file inventory"
    );
    app["qml"]["files"] = json::array({ "qml/Main.qml" });
    loaded = load(qml);
    require_true(
        loaded.errors.empty()
            && ecosystem::discover_qml_files(
                   loaded.value->artifacts.front(), root
               )
                    .size()
                == 1,
        "an explicit subset stays an exact subset"
    );
    auto overlapping = qml;
    auto other = app;
    other["id"] = "other:app";
    other["entry"] = "src/other.cpp";
    write_text(root / "app/src/other.cpp", "int main() { return 0; }\n");
    other["qml"].erase("files");
    overlapping["artifacts"].push_back(other);
    require_contains(
        join_lines(load(overlapping).errors), "overlapping artifact ownership",
        "implicit whole-module ownership cannot overlap explicit subsets"
    );
    app["qml"]["files"] = json::array({ "qml/missing.qml" });
    require_true(!load(qml).errors.empty(), "missing selected QML is an error");
    auto library_facade = authored;
    library_facade["artifacts"][0]["kind"] = "static_lib";
    require_contains(
        join_lines(load(library_facade).errors), "facade",
        "a library is not a runnable demonstration"
    );

    auto imports = authored;
    imports["artifacts"][0]["dependencies"]
        = json::array({ "external:first", "external:second" });
    for (const auto* suffix : { "first", "second" })
        imports["artifacts"].push_back(
            { { "id", std::string("external:") + suffix },
              { "kind", "static_lib" },
              { "packages",
                { { "external_project",
                    { { "repository", "https://example.invalid/provider.git" },
                      { "revision", "main" },
                      { "package", "provider" },
                      { "artifact", std::string("core:") + suffix } } } } } }
        );
    loaded = load(imports);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        ecosystem::artifact_closure(*loaded.value, { "demo", "demo" }).size()
            == 3,
        "separate imports in one namespace retain their independent identities "
        "and required closure"
    );

    write_text(root / "core/include/math.hpp", "#pragma once\nint answer();\n");
    write_text(root / "core/src/math.cpp", "int answer() { return 42; }\n");
    write_text(
        root / "core/benchmarks/math_latency.cpp",
        "#include <benchmark/benchmark.h>\n#include <math.hpp>\n"
        "static void latency(benchmark::State& state) {\n"
        "for (auto iteration : state) { (void)iteration; "
        "benchmark::DoNotOptimize(answer()); } }\n"
        "BENCHMARK(latency)->Iterations(1);\nBENCHMARK_MAIN();\n"
    );
    auto benchmarks = authored;
    benchmarks["artifacts"][0]["dependencies"] = json::array({ "core:lib" });
    benchmarks["artifacts"].push_back(
        { { "id", "core:lib" },
          { "kind", "static_lib" },
          { "root", "core" },
          { "owns", json::array({ "math" }) },
          { "benchmarks", { { "google_benchmark", true } } } }
    );
    loaded = load(benchmarks);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    require_true(
        loaded.value->artifacts.back().ownership->benchmarks.size() == 1,
        "full-token benchmark companions are discovered without file "
        "inventories"
    );
    const auto benchmark_generated
        = ecosystem::generate_developer_cmakelists(*loaded.value, root);
    require_contains(
        benchmark_generated, "add_executable(core__lib__benchmarks",
        "automatic benchmarks remain developer targets rather than authored "
        "products"
    );
    require_not_contains(
        ecosystem::generate_cmakelists(*loaded.value, root),
        "find_package(benchmark",
        "the runnable visitor does not acquire a developer framework"
    );
    const auto benchmark = run_marx_cli(root, "benchmark core:lib");
    require_true(
        benchmark.exit_code == 0,
        "discovered benchmark must compile and run:\n" + benchmark.output
    );

    // AutoMOC must see owned Qt headers, without importing private test headers
    // or their framework requirements into the benchmark.
    write_text(
        root / "core/include/math.hpp",
        "#pragma once\n#include <QObject>\nclass sample final : public QObject "
        "{\n"
        "    Q_OBJECT\npublic: int value() const { return 42; }\n};\nint "
        "answer();\n"
    );
    write_text(
        root / "core/src/math.cpp",
        "#include <math.hpp>\nint answer() { sample value; return "
        "value.value(); }\n"
    );
    write_text(
        root / "core/tests/include/private.hpp",
        "#error private test framework must not enter production benchmarks\n"
    );
    benchmarks["artifacts"].back()["packages"]
        = { { "qt", json::array({ "Core" }) } };
    benchmarks["artifacts"].back()["owns"].push_back("tests/include");
    loaded = load(benchmarks);
    require_true(loaded.errors.empty(), join_lines(loaded.errors));
    const auto qt_generated = ecosystem::generate_developer_cmakelists(
        *loaded.value, root, ecosystem::artifact_ref { "core", "lib" }
    );
    const auto start
        = qt_generated.find("add_executable(core__lib__benchmarks");
    require_true(start != std::string::npos, "Qt benchmark target exists");
    const auto target
        = qt_generated.substr(start, qt_generated.find(')', start) - start);
    require_contains(
        target, "core/include/math.hpp", "AutoMOC receives production headers"
    );
    require_not_contains(
        target, "private.hpp", "test-only headers remain isolated"
    );
    const auto qt_benchmark = run_marx_cli(root, "benchmark core:lib");
    require_true(
        qt_benchmark.exit_code == 0,
        "Qt companion benchmark must build, link and run:\n"
            + qt_benchmark.output
    );
}

} // namespace ecosystem_test_support
