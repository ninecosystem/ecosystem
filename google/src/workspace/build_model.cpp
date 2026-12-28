#include "workspace/build_model.hpp"

#include "workspace/project.hpp"
#include "workspace/source_dependencies.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <string_view>

namespace ecosystem {
namespace build_model_support {

    namespace fs = std::filesystem;

    fs::path normalized_path(const fs::path& path) {
        std::error_code error;
        auto result = fs::weakly_canonical(path, error);
        return error ? path.lexically_normal() : result;
    }

    std::string live_clang_version(const std::string& path) {
        const auto result = capture_command_result(
            { path, "-dM", "-E", "-x", "c++", "/dev/null" }
        );
        if (result.exit_code != 0)
            throw std::runtime_error(
                "unable to probe the native C++ driver " + path + ": "
                + result.output
            );
        std::map<std::string, std::string> defines;
        std::istringstream output(result.output);
        for (std::string line; std::getline(output, line);) {
            std::istringstream fields(line);
            std::string directive, name, number;
            if (fields >> directive >> name >> number && directive == "#define"
                && (name == "__clang_major__" || name == "__clang_minor__"
                    || name == "__clang_patchlevel__"
                    || name == "__apple_build_version__")
                && number.find_first_not_of("0123456789") == std::string::npos)
                defines.emplace(name, number);
        }
        if (!defines.contains("__clang_major__")
            || !defines.contains("__clang_minor__")
            || !defines.contains("__clang_patchlevel__"))
            throw std::runtime_error(
                "unable to identify the native Clang version at " + path
            );
        auto version = defines.at("__clang_major__") + "."
            + defines.at("__clang_minor__") + "."
            + defines.at("__clang_patchlevel__");
        if (const auto apple = defines.find("__apple_build_version__");
            apple != defines.end())
            version += "." + apple->second;
        return version;
    }

    bool compiled(const fs::path& path) {
        const auto extension = path.extension();
        return extension == ".c" || extension == ".cc" || extension == ".cpp"
            || extension == ".cxx";
    }

    std::string expected_type(const std::string& kind) {
        if (kind == "static_lib")
            return "STATIC_LIBRARY";
        if (kind == "shared_lib")
            return "SHARED_LIBRARY";
        if (kind == "interface_lib")
            return "INTERFACE_LIBRARY";
        if (kind == "exe" || kind == "qt_app")
            return "EXECUTABLE";
        return {};
    }

    json read_json(const fs::path& path) {
        std::string error;
        const auto text = read_text_file(path, &error);
        if (!error.empty())
            throw std::runtime_error(error);
        return json::parse(text);
    }

    json reply_object(const fs::path& directory, const json& reference) {
        const fs::path name = reference.at("jsonFile").get<std::string>();
        if (name.empty() || name != name.filename()
            || name.extension() != ".json"
            || !fs::is_regular_file(fs::symlink_status(directory / name)))
            throw std::runtime_error(
                "invalid CMake reply reference: " + name.string()
            );
        return read_json(directory / name);
    }

    struct target_facts {
        std::string type;
        bool imported = false;
        std::string qt_dependency;
        std::set<std::string> link_libraries;
        std::set<fs::path> sources;
        std::set<std::string> dependencies;
    };

    diagnostic_finding finding(
        const std::string& rule, const std::string& artifact,
        const std::string& entity, std::string message
    ) {
        diagnostic_finding result;
        result.rule = rule;
        result.artifact = artifact;
        result.file = "manifest.json";
        result.entity_kind = "target";
        result.entity = entity;
        result.message = std::move(message);
        result.category = "build-model";
        result.severity = "error";
        result.authority = "ecosystem";
        result.enforcement = "required";
        return result;
    }

} // namespace build_model_support

bool write_build_model_query(
    const std::filesystem::path& project_root,
    const std::filesystem::path& build_dir, std::string* error_message
) {
    const auto api = build_dir / ".cmake/api/v1";
    const auto relative = api.lexically_relative(local_state_dir(project_root));
    const auto errors = validate_local_output_paths(
        project_root,
        { relative / "query/codemodel-v2", relative / "query/toolchains-v1",
          relative / "reply" }
    );
    if (!errors.empty()) {
        if (error_message)
            *error_message = errors.front();
        return false;
    }
    return write_text_file(api / "query/codemodel-v2", "", error_message)
        && write_text_file(api / "query/toolchains-v1", "", error_message);
}

build_model_report read_build_model(
    const manifest& value, const std::filesystem::path& project_root,
    const std::filesystem::path& build_dir,
    const std::optional<artifact_ref>& requested,
    const std::filesystem::file_time_type configured_after,
    const std::string& expected_configuration
) {
    using namespace build_model_support;
    build_model_report report;
    report.project = value.id;
    report.requested_artifact = requested;
    report.requested_configuration = expected_configuration;
    report.enabled_features = value.enabled_features;
    const auto reply_dir = build_dir / ".cmake/api/v1/reply";
    fs::path index;
    std::string newest_suffix;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(reply_dir, error)) {
        const auto name = entry.path().filename().string();
        if (!(name.starts_with("index-") || name.starts_with("error-"))
            || !name.ends_with(".json"))
            continue;
        const auto suffix = name.substr(6);
        if (suffix > newest_suffix
            || (suffix == newest_suffix && name.starts_with("error-"))) {
            newest_suffix = suffix;
            index = entry.path();
        }
    }
    if (error || index.empty()) {
        report.errors.push_back(
            "no CMake File API reply in " + reply_dir.string()
        );
        return report;
    }
    if (index.filename().string().starts_with("error-")
        || !fs::is_regular_file(fs::symlink_status(index, error))) {
        report.errors.push_back(
            "invalid or failed CMake File API index: "
            + index.filename().string()
        );
        return report;
    }
    if (fs::last_write_time(index, error) < configured_after || error) {
        report.errors.push_back(
            "stale CMake File API reply " + index.filename().string()
            + " predates this configuration"
        );
        return report;
    }
    std::map<std::string, source_dependency> providers;
    for (const auto& owner : value.artifacts)
        if (const auto provider = source_dependency_for(owner))
            providers.emplace(
                format_artifact_ref({ owner.namespace_id, owner.id }), *provider
            );
    std::map<std::string, target_facts> targets;
    std::set<std::string> ambiguous_targets;
    fs::path source_dir;
    try {
        const auto index_json = read_json(index);
        const auto& reply = index_json.at("reply");
        if (!reply.contains("codemodel-v2")
            || reply.at("codemodel-v2").contains("error")) {
            report.errors.push_back(
                "CMake File API did not answer codemodel-v2: " + reply.dump()
            );
            return report;
        }
        const auto codemodel
            = reply_object(reply_dir, reply.at("codemodel-v2"));
        const auto& version = codemodel.at("version");
        if (version.at("major") != 2)
            throw std::runtime_error("expected CMake codemodel version 2");
        const auto* focus = requested
            ? find_artifact(value, format_artifact_ref(*requested))
            : nullptr;
        const bool verifies_import = !providers.empty()
            && (!focus || providers.contains(format_artifact_ref(*requested))
                || std::ranges::any_of(focus->link, [&](const auto& link) {
                       return providers.contains(link);
                   }));
        if (verifies_import && version.at("minor").get<int>() < 9)
            throw std::runtime_error(
                "verifying an SDK import requires CMake File API codemodel 2.9 "
                "or later"
            );
        if (version.at("minor").get<int>() < 9
            && std::ranges::any_of(value.artifacts, [&](const artifact& item) {
                   return source_block(item) == "google"
                       && (!focus || focus == &item);
               }))
            throw std::runtime_error(
                "verifying Google-domain link isolation requires CMake File "
                "API codemodel 2.9 or later"
            );
        const auto& paths = codemodel.at("paths");
        source_dir = paths.at("source").get<std::string>();
        if (normalized_path(source_dir)
                != normalized_path(local_developer_source_dir(project_root))
            || normalized_path(paths.at("build").get<std::string>())
                != normalized_path(build_dir))
            throw std::runtime_error(
                "codemodel source/build directory does not match the "
                "configured tree"
            );

        const auto& configurations = codemodel.at("configurations");
        const auto selected = [&](const json& config) {
            return config.at("name") == expected_configuration;
        };
        if (std::ranges::count_if(configurations, selected) != 1)
            throw std::runtime_error(
                "expected exactly one " + expected_configuration
                + " configuration in the codemodel"
            );
        const auto& configuration
            = *std::ranges::find_if(configurations, selected);
        report.configuration = configuration.at("name").get<std::string>();

        const auto toolchains
            = reply_object(reply_dir, reply.at("toolchains-v1"));
        for (const auto& toolchain : toolchains.at("toolchains")) {
            const auto language = toolchain.at("language").get<std::string>();
            const auto& compiler = toolchain.at("compiler");
            if (report.toolchains.contains(language))
                throw std::runtime_error(
                    "duplicate CMake toolchain for " + language
                );
            auto& facts = report.toolchains[language] = json::object();
            for (const auto* key : { "path", "id", "version", "target" })
                if (compiler.contains(key))
                    facts[key] = compiler.at(key).get<std::string>();
        }
        const auto expected_cxx = find_command_path("clang++");
        auto& cxx = report.toolchains.at("CXX");
        const auto configured_cxx = cxx.at("path").get<std::string>();
        if (expected_cxx.empty()
            || !fs::equivalent(expected_cxx, configured_cxx, error))
            throw std::runtime_error(
                "configured C++ compiler " + configured_cxx
                + " differs from the native driver " + expected_cxx
            );
        const auto observed_version = live_clang_version(expected_cxx);
        cxx["observed_version"] = observed_version;
        const auto configured_version = cxx.at("version").get<std::string>();
        if (configured_version != observed_version)
            throw std::runtime_error(
                "configured C++ compiler version " + configured_version
                + " differs from live version " + observed_version + " at "
                + configured_cxx + ". Use a freshly configured build tree."
            );
        std::map<std::string, std::vector<std::string>> consumers;
        std::map<std::string, std::string> qt_dependencies;
        std::vector<std::string> pending;
        std::map<std::string, std::string> names;
        std::map<std::string, json> details;
        // Codemodel 2.9+ lists interface/imported libraries separately.
        for (const auto* key : { "targets", "abstractTargets" })
            for (const auto& target : configuration.value(key, json::array())) {
                const auto name = target.at("name").get<std::string>();
                const auto id = target.at("id").get<std::string>();
                if (!names.emplace(id, name).second)
                    throw std::runtime_error(
                        "duplicate codemodel target ID: " + id
                    );
                auto detail = reply_object(reply_dir, target);
                if (detail.at("name") != name || detail.value("id", id) != id)
                    throw std::runtime_error(
                        "codemodel target identity differs from its reference: "
                        + name
                    );
                // Trace configured link and usage requirements by File API ID.
                // Build-order edges alone (e.g. host tools) do not imply
                // linkage.
                if (detail.value("imported", false)
                    && name.starts_with("Qt6::")) {
                    qt_dependencies.emplace(id, name);
                    pending.push_back(id);
                }
                for (const auto* relationship :
                     { "linkLibraries", "interfaceLinkLibraries",
                       "compileDependencies", "interfaceCompileDependencies" })
                    for (const auto& edge :
                         detail.value(relationship, json::array()))
                        if (edge.contains("id"))
                            consumers[edge.at("id").get<std::string>()]
                                .push_back(id);
                detail["id"] = id;
                if (!details.emplace(name, std::move(detail)).second)
                    ambiguous_targets.insert(name);
            }
        while (!pending.empty()) {
            const auto id = std::move(pending.back());
            pending.pop_back();
            for (const auto& consumer : consumers[id])
                if (qt_dependencies.emplace(consumer, qt_dependencies.at(id))
                        .second)
                    pending.push_back(consumer);
        }
        for (const auto& [name, detail] : details) {
            auto& facts = targets[name];
            if (const auto qt
                = qt_dependencies.find(detail.value("id", std::string()));
                qt != qt_dependencies.end())
                facts.qt_dependency = qt->second;
            facts.type = detail.at("type").get<std::string>();
            facts.imported = detail.value("imported", false);
            for (const auto& source : detail.value("sources", json::array())) {
                fs::path path = source.at("path").get<std::string>();
                if (path.is_relative())
                    path = source_dir / path;
                if (source.contains("compileGroupIndex"))
                    facts.sources.insert(normalized_path(path));
            }
            // Build-order dependencies omit interface libraries; usage
            // requirements carry them (codemodel 2.9+).
            for (const auto* key :
                 { "dependencies", "linkLibraries", "interfaceLinkLibraries",
                   "compileDependencies", "interfaceCompileDependencies" })
                for (const auto& dependency : detail.value(key, json::array()))
                    if (const auto found
                        = names.find(dependency.value("id", std::string()));
                        found != names.end()) {
                        facts.dependencies.insert(found->second);
                        if (std::string_view(key) == "linkLibraries"
                            || std::string_view(key)
                                == "interfaceLinkLibraries")
                            facts.link_libraries.insert(found->second);
                    }
        }
    } catch (const std::exception& failure) {
        report.errors.push_back(
            "unreadable CMake File API reply: " + std::string(failure.what())
        );
        return report;
    }

    const auto generated_build = normalized_path(build_dir);
    const auto generated_state = normalized_path(local_state_dir(project_root));
    const auto ignored = [&](const fs::path& path) {
        const auto inside = [&](const fs::path& directory) {
            const auto relative = path.lexically_relative(directory);
            return !relative.empty() && *relative.begin() != "..";
        };
        return inside(generated_build) || inside(generated_state);
    };
    const auto root = normalized_path(project_root);
    for (const auto& item : value.artifacts) {
        const artifact_ref ref { item.namespace_id, item.id };
        const auto id = format_artifact_ref(ref);
        if (requested && id != format_artifact_ref(*requested))
            continue;
        const auto sdk_provider = providers.find(id);
        const bool imported = sdk_provider != providers.end();
        if (!item.ownership && !imported)
            continue;
        const auto name = imported ? sdk_provider->second.imported_target()
                                   : cmake_target_name(ref);
        const auto found = targets.find(name);
        json summary { { "artifact", id }, { "target", name } };
        if (imported)
            summary["package"] = sdk_provider->second.package;
        if (ambiguous_targets.contains(name)) {
            summary["status"] = "ambiguous";
            report.targets.push_back(summary);
            report.findings.push_back(finding(
                "model.ambiguous_target", id, name,
                "multiple configured targets match " + name
            ));
            continue;
        }
        const bool check_only = item.ownership
            && (component_is_test_only(item)
                || component_is_benchmark_only(item));
        if (found == targets.end() && check_only) {
            // Test/benchmark executables depend on optional frameworks and
            // build switches; absence is reported, not a generator defect.
            summary["status"] = "not-configured";
            report.targets.push_back(summary);
            continue;
        }
        if (found == targets.end()) {
            summary["status"] = "missing";
            report.targets.push_back(summary);
            report.findings.push_back(finding(
                "model.missing_target", id, name,
                "configured build has no target for " + id
            ));
            continue;
        }
        const auto findings_before = report.findings.size();
        const auto& facts = found->second;
        summary["type"] = facts.type;
        summary["sources"] = facts.sources.size();
        if (const auto expected = expected_type(item.kind);
            !expected.empty() && expected != facts.type)
            report.findings.push_back(finding(
                "model.kind_mismatch", id, name,
                id + " is authored as " + item.kind + " but configured as "
                    + facts.type
            ));
        if (facts.imported != imported)
            report.findings.push_back(finding(
                "model.import_mismatch", id, name,
                name
                    + (imported ? " must be imported from its declared SDK"
                                : " must be built from owned sources")
            ));
        if (imported) {
            summary["imported"] = facts.imported;
            summary["status"] = findings_before == report.findings.size()
                ? "verified"
                : "mismatch";
            report.targets.push_back(summary);
            continue;
        }
        std::set<fs::path> owned;
        for (const auto& source : item.ownership->sources)
            if (compiled(source))
                owned.insert(normalized_path(root / source));
        if (check_only)
            for (const auto* files :
                 { &item.ownership->tests, &item.ownership->benchmarks })
                for (const auto& source : *files)
                    if (compiled(source))
                        owned.insert(normalized_path(root / source));
        const auto verify_sources = [&](const std::string& target_name,
                                        const target_facts& target,
                                        const std::set<fs::path>& expected) {
            for (const auto& source : expected)
                if (!target.sources.contains(source))
                    report.findings.push_back(finding(
                        "model.missing_source", id,
                        source.lexically_relative(root).generic_string(),
                        "owned source is not compiled by " + target_name
                    ));
            for (const auto& source : target.sources)
                if (!expected.contains(source) && !ignored(source))
                    report.findings.push_back(finding(
                        "model.foreign_source", id,
                        source.lexically_relative(root).generic_string(),
                        target_name
                            + " compiles a source outside its authored inputs"
                    ));
        };
        const auto verify_domain
            = [&](const std::string& target, const target_facts& configured) {
                  if (source_block(item) == "google"
                      && !configured.qt_dependency.empty())
                      report.findings.push_back(finding(
                          "model.google_depends_on_qt", id, target,
                          "Google-domain target " + target + " reaches "
                              + configured.qt_dependency
                      ));
              };
        verify_domain(name, facts);
        verify_sources(name, facts, owned);
        for (const auto& link : item.link) {
            const auto* linked = find_artifact(value, link);
            if (!linked)
                continue;
            const auto sdk = providers.find(link);
            const auto dependency = sdk == providers.end()
                ? cmake_target_name({ linked->namespace_id, linked->id })
                : sdk->second.imported_target();
            bool observed = facts.dependencies.contains(dependency);
            if (sdk != providers.end()) {
                observed = !ambiguous_targets.contains(dependency)
                    && facts.link_libraries.contains(dependency);
                if (observed) {
                    const auto& sdk_target = targets.at(dependency);
                    if (!sdk_target.imported
                        || sdk_target.type != expected_type(linked->kind))
                        report.findings.push_back(finding(
                            "model.provider_mismatch", id, dependency,
                            "linked target does not match the declared SDK "
                            "library "
                                + link
                        ));
                }
                summary["provider_links"].push_back(
                    { { "artifact", link },
                      { "target", dependency },
                      { "linked", observed } }
                );
            }
            if (!observed)
                report.findings.push_back(finding(
                    "model.missing_link", id, dependency,
                    std::string(name)
                        .append(" does not depend on declared ")
                        .append(link)
                ));
        }
        // A companion compiles the owner's module plus its own check sources.
        // The application's entry point belongs only to the primary target.
        const auto verify_companion =
            [&](const std::optional<std::string>& companion, const char* field,
                const std::vector<fs::path>& check_sources) {
                if (!companion)
                    return;
                const auto target = targets.find(*companion);
                if (target == targets.end())
                    return;
                summary[field] = *companion;
                verify_domain(*companion, target->second);
                if (target->second.type != "EXECUTABLE")
                    report.findings.push_back(finding(
                        "model.kind_mismatch", id, *companion,
                        *companion + " must be an executable, configured as "
                            + target->second.type
                    ));
                std::set<fs::path> expected;
                for (const auto& source : component_module_sources(root, item))
                    if (compiled(source))
                        expected.insert(normalized_path(source));
                for (const auto& source : check_sources)
                    if (compiled(source))
                        expected.insert(normalized_path(root / source));
                verify_sources(*companion, target->second, expected);
            };
        verify_companion(
            component_generated_test_target(item), "test_target",
            item.ownership->tests
        );
        verify_companion(
            component_generated_benchmark_target(item), "benchmark_target",
            item.ownership->benchmarks
        );
        summary["status"] = findings_before == report.findings.size()
            ? "verified"
            : "mismatch";
        report.targets.push_back(summary);
    }
    std::sort(
        report.findings.begin(), report.findings.end(),
        [](const auto& first, const auto& second) {
            return std::tie(first.artifact, first.rule, first.entity)
                < std::tie(second.artifact, second.rule, second.entity);
        }
    );
    return report;
}

json to_json(const build_model_report& report) {
    json findings = json::array();
    for (const auto& finding : report.findings)
        findings.push_back(to_json(finding));
    json result { { "project", report.project },
                  { "profile", "model" },
                  { "enabled_features", report.enabled_features },
                  { "requested_configuration", report.requested_configuration },
                  { "configuration", report.configuration },
                  { "toolchains", report.toolchains },
                  { "status",
                    !report.errors.empty()        ? "failed"
                        : report.findings.empty() ? "clean"
                                                  : "findings" },
                  { "findings", findings },
                  { "errors", report.errors },
                  { "targets", report.targets } };
    if (report.requested_artifact)
        result["artifact"] = format_artifact_ref(*report.requested_artifact);
    return result;
}

} // namespace ecosystem
