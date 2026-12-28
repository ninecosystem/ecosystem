#include "workspace/project.hpp"

#include <algorithm>
#include <functional>
#include <set>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace ecosystem {
namespace project_support {

    bool path_is_within(const fs::path& root, const fs::path& path) {
        const fs::path relative = path.lexically_relative(root);
        return !relative.empty() && !relative.is_absolute()
            && *relative.begin() != "..";
    }

    // Unlike weakly_canonical alone, this rejects dangling symlinks in a future
    // scaffold destination instead of treating them as ordinary missing paths.
    fs::path resolve_owned_path(
        const fs::path& path, const fs::path& boundary,
        std::string* error_message
    ) {
        fs::path resolved = path.root_path();
        for (const fs::path& part : path.relative_path()) {
            if (part.empty() || part == ".") {
                continue;
            }
            if (part == "..") {
                resolved = resolved.parent_path();
                continue;
            }
            resolved /= part;
            std::error_code error;
            const fs::file_status status = fs::symlink_status(resolved, error);
            if (error == std::errc::no_such_file_or_directory) {
                continue;
            }
            if (error) {
                *error_message = "unable to inspect owned path " + path.string()
                    + ": " + error.message();
                return {};
            }
            if (!fs::is_symlink(status)) {
                continue;
            }
            resolved = fs::canonical(resolved, error);
            if (error) {
                *error_message = "unable to resolve owned symlink "
                    + path.string() + ": " + error.message();
                return {};
            }
            if (!boundary.empty() && !path_is_within(boundary, resolved)) {
                *error_message
                    = "owned path resolves outside project: " + path.string();
                return {};
            }
        }
        return resolved;
    }

    std::vector<fs::path> owned_paths(
        const fs::path& project_root, const std::vector<fs::path>& files
    ) {
        std::vector<fs::path> result;
        result.reserve(files.size());
        for (const auto& path : files)
            result.push_back((project_root / path).lexically_normal());
        return result;
    }

    std::string normalize_generic(const fs::path& path) {
        return path.lexically_normal().generic_string();
    }

    void append_unique_paths(
        std::vector<fs::path>* destination, const std::vector<fs::path>& source
    ) {
        std::set<std::string> seen;
        for (const fs::path& path : *destination) {
            seen.insert(normalize_generic(path));
        }
        for (const fs::path& path : source) {
            if (seen.insert(normalize_generic(path)).second) {
                destination->push_back(path);
            }
        }
    }

    void visit_artifact_closure(
        const manifest& value, const artifact_ref& ref,
        std::vector<const artifact*>* components,
        std::set<std::string>* seen_artifacts
    ) {
        const std::string ref_key = format_artifact_ref(ref);
        if (!seen_artifacts->insert(ref_key).second) {
            return;
        }

        const artifact* component_value
            = find_artifact(value, format_artifact_ref(ref));
        if (component_value == nullptr) {
            return;
        }
        components->push_back(component_value);

        for (const std::string& link : component_value->link) {
            const std::optional<artifact_ref> linked_ref
                = parse_artifact_ref(link);
            if (!linked_ref.has_value()) {
                continue;
            }
            visit_artifact_closure(
                value, *linked_ref, components, seen_artifacts
            );
        }
    }

    bool has_enabled_flag(const json& flags) {
        return std::ranges::any_of(flags.items(), [](const auto& item) {
            const auto& flag = item.value();
            return item.key() != "gtest_main" && flag.is_boolean()
                && flag.template get<bool>();
        });
    }

    bool component_has_runnable_artifact(const artifact& value) {
        return value.kind == "exe" || value.kind == "qt_app";
    }

    bool analysis_category_enabled(
        const std::string& category, const bool include_tests,
        const bool include_benchmarks
    ) {
        if (category == "tests") {
            return include_tests;
        }
        if (category == "benchmarks") {
            return include_benchmarks;
        }
        return true;
    }

    void append_unique_analysis_source(
        std::vector<cxx_analysis_source>* destination, const fs::path& path,
        const std::string& component_id, const std::string& category,
        const std::string& artifact_id = {}
    ) {
        const std::string normalized_path = normalize_generic(path);
        for (const cxx_analysis_source& source : *destination) {
            if (normalize_generic(source.path) == normalized_path) {
                return;
            }
        }
        destination->push_back(
            cxx_analysis_source { path, component_id, category, artifact_id }
        );
    }

    std::vector<cxx_analysis_source> component_analysis_sources(
        const fs::path& project_root, const artifact& component_value,
        const bool include_tests, const bool include_benchmarks
    ) {
        std::vector<cxx_analysis_source> files;
        const fs::path root
            = component_root_path(project_root, component_value);
        const std::string artifact_id = format_artifact_ref(
            { component_value.namespace_id, component_value.id }
        );
        if (component_value.ownership) {
            const auto& owned = *component_value.ownership;
            for (const auto& source : owned.sources) {
                const std::string category
                    = component_is_test_only(component_value) ? "tests"
                    : component_is_benchmark_only(component_value)
                    ? "benchmarks"
                    : source
                        == (fs::path(component_value.root) / owned.entry)
                               .lexically_normal()
                    ? "runtime"
                    : "core";
                if (analysis_category_enabled(
                        category, include_tests, include_benchmarks
                    ))
                    append_unique_analysis_source(
                        &files, project_root / source,
                        component_value.namespace_id, category, artifact_id
                    );
            }
            if (include_tests)
                for (const auto& source : owned.tests)
                    append_unique_analysis_source(
                        &files, project_root / source,
                        component_value.namespace_id, "tests", artifact_id
                    );
            if (include_benchmarks)
                for (const auto& source : owned.benchmarks)
                    append_unique_analysis_source(
                        &files, project_root / source,
                        component_value.namespace_id, "benchmarks", artifact_id
                    );
            return files;
        }

        return files;
    }

    std::vector<fs::path> component_analysis_include_dirs(
        const fs::path& project_root, const artifact& value,
        const bool include_tests, const bool include_benchmarks
    ) {
        std::vector<fs::path> include_dirs;
        const fs::path root = component_root_path(project_root, value);
        const fs::path project_include = root / "include";
        const fs::path test_include = root / "tests" / "include";
        const fs::path benchmark_include = root / "benchmarks" / "include";
        std::error_code error;
        if (fs::exists(project_include, error) && !error) {
            include_dirs.push_back(project_include);
        }
        error.clear();
        if (include_tests && fs::exists(test_include, error) && !error) {
            include_dirs.push_back(test_include);
        }
        error.clear();
        if (include_benchmarks && fs::exists(benchmark_include, error)
            && !error) {
            include_dirs.push_back(benchmark_include);
        }
        if (include_dirs.empty()) {
            include_dirs.push_back(project_include);
        }
        return include_dirs;
    }

} // namespace project_support

using namespace project_support;

std::string source_block(const artifact& value) {
    if (!value.ownership || value.root.empty())
        return {};
    // Keep one normalized path alive: its iterators must not outlive it.
    const auto root = fs::path(value.root).lexically_normal();
    return root.begin() == root.end() ? std::string()
                                      : root.begin()->generic_string();
}

bool declares_qt_runtime(const artifact& owner) {
    return owner.kind == "qt_app" || owner.packages.contains("qt")
        || owner.packages.contains("kde")
        || (owner.ownership && owner.ownership->qml.has_value());
}

bool uses_source_domains(const manifest& value) {
    return std::ranges::any_of(value.artifacts, [](const artifact& item) {
        const auto block = source_block(item);
        return block == "google" || block == "qt";
    });
}

bool forbidden_source_direction(
    const std::string& from, const std::string& to
) {
    return (from == "google" && to == "qt") || (from == "core" && to == "app");
}

string_list
validate_source_blocks(const manifest& value, const fs::path& project_root) {
    string_list errors;
    const bool domains = uses_source_domains(value);
    const std::string allowed = domains ? "google/ or qt/" : "core/ or app/";
    bool present = false;
    for (const artifact& item : value.artifacts) {
        if (!item.ownership)
            continue;
        const auto block = source_block(item);
        const auto id = format_artifact_ref({ item.namespace_id, item.id });
        if (domains ? (block != "google" && block != "qt")
                    : (block != "core" && block != "app")) {
            errors.push_back(
                std::string("artifact ")
                    .append(id)
                    .append(" root '")
                    .append(item.root)
                    .append("' is outside the source blocks ")
                    .append(allowed)
            );
            continue;
        }
        std::error_code error;
        const auto status = fs::symlink_status(project_root / block, error);
        if (!error && fs::is_directory(status))
            present = true;
    }
    if (!present)
        errors.insert(
            errors.begin(),
            "project must contain a " + allowed
                + " source block with an owned "
                  "artifact (MANIFESTO section 0)"
        );
    return errors;
}

string_list validate_project_paths(
    const fs::path& project_root, const std::vector<fs::path>& relative_paths
) {
    string_list errors;
    std::error_code error;
    const fs::path absolute_root = fs::absolute(
        project_root.empty() ? fs::path(".") : project_root, error
    );
    if (error) {
        return { "unable to resolve project root: " + error.message() };
    }
    std::string error_message;
    const fs::path root = resolve_owned_path(absolute_root, {}, &error_message);
    if (!error_message.empty()) {
        return { error_message };
    }
    std::set<fs::path> seen;
    for (const fs::path& relative : relative_paths) {
        if (!seen.insert(relative).second) {
            continue;
        }
        if (relative.empty() || relative.is_absolute()
            || std::find(relative.begin(), relative.end(), fs::path(".."))
                != relative.end()) {
            errors.push_back(
                "owned path must be project-relative: " + relative.string()
            );
            continue;
        }
        error_message.clear();
        resolve_owned_path(
            (root / relative).lexically_normal(), root, &error_message
        );
        if (!error_message.empty()) {
            errors.push_back(error_message);
        }
    }
    return errors;
}

string_list
validate_manifest_paths(const manifest& value, const fs::path& project_root) {
    string_list errors = validate_manifest(value);
    std::vector<fs::path> paths { "manifest.json", ".ecosystem" };
    std::vector<fs::path> trees;
    for (const artifact& owner : value.artifacts) {
        paths.emplace_back(owner.root);
        if (owner.ownership && owner.ownership->qml) {
            for (const auto& file : owner.ownership->qml->files)
                paths.push_back(fs::path(owner.root) / file);
        }
        for (const std::string directory :
             { "include", "src", "tests", "benchmarks" }) {
            paths.push_back(fs::path(owner.root) / directory);
        }
        for (const auto enumerate : {
                 component_module_headers,
                 component_module_sources,
                 component_source_only_files,
             }) {
            append_unique_paths(&paths, enumerate({}, owner));
        }
        trees.push_back(fs::path(owner.root) / "tests");
        trees.push_back(fs::path(owner.root) / "benchmarks");
    }
    if (value.android.is_object() && value.android.contains("icon")
        && value.android.at("icon").is_string())
        paths.emplace_back(value.android.at("icon").get<std::string>());
    if (value.install_assets) {
        trees.emplace_back("assets");
    }
    append_unique_paths(&paths, trees);
    const auto path_errors = validate_project_paths(project_root, paths);
    errors.insert(errors.end(), path_errors.begin(), path_errors.end());
    if (!path_errors.empty()) {
        return errors;
    }

    // Check discovered inputs as well as declared files. Validate each entry
    // before following directory symlinks, and visit each physical directory
    // once so an in-project symlink cycle cannot make traversal unbounded.
    std::set<fs::path> visited;
    const fs::path base = project_root.empty() ? fs::path(".") : project_root;
    for (const fs::path& tree : trees) {
        std::error_code error;
        if (!fs::exists(base / tree, error) && !error) {
            continue;
        }
        const fs::path canonical_tree = fs::canonical(base / tree, error);
        if (!error && !visited.insert(canonical_tree).second) {
            continue;
        }
        fs::recursive_directory_iterator entry;
        if (!error) {
            entry = fs::recursive_directory_iterator(
                base / tree, fs::directory_options::follow_directory_symlink,
                error
            );
        }
        const fs::recursive_directory_iterator end;
        while (!error && entry != end) {
            const fs::path relative = entry->path().lexically_relative(base);
            string_list entry_errors
                = validate_project_paths(base, { relative });
            if (!entry_errors.empty()) {
                errors.insert(
                    errors.end(), entry_errors.begin(), entry_errors.end()
                );
                entry.disable_recursion_pending();
            } else if (entry->is_directory(error) && !error) {
                const fs::path directory = fs::canonical(entry->path(), error);
                if (!error && !visited.insert(directory).second) {
                    entry.disable_recursion_pending();
                }
            }
            if (!error) {
                entry.increment(error);
            }
        }
        if (error) {
            errors.push_back(
                "unable to inspect owned tree " + tree.string() + ": "
                + error.message()
            );
        }
    }
    if (value.android.contains("icon")
        && value.android.at("icon").is_string()) {
        const auto icon = value.android.at("icon").get<std::string>();
        std::error_code icon_error;
        if (!fs::is_regular_file(base / icon, icon_error))
            errors.push_back(
                "manifest.android.icon file is missing or unreadable: " + icon
            );
    }
    return errors;
}

std::vector<std::string>
component_stack_values(const artifact& value, const std::string& key) {
    std::vector<std::string> values;
    if (!value.packages.is_object() || !value.packages.contains(key)) {
        return values;
    }

    const json& entry = value.packages.at(key);
    if (!entry.is_array()) {
        return values;
    }
    for (const json& item : entry) {
        if (item.is_string()) {
            values.push_back(item.get<std::string>());
        }
    }
    return values;
}

bool component_has_stack_key(const artifact& value, const std::string& key) {
    if (!value.packages.is_object() || !value.packages.contains(key))
        return false;
    const auto& requirement = value.packages.at(key);
    return (requirement.is_array() || requirement.is_object())
        && !requirement.empty();
}

const artifact*
find_artifact(const manifest& value, const std::string& component_id) {
    const auto ref = parse_artifact_ref(component_id);
    const artifact* result = nullptr;
    for (const artifact& item : value.artifacts) {
        if (ref && item.namespace_id == ref->component_id
            && item.id == ref->artifact_id)
            return &item;
        if (!ref && item.namespace_id == component_id) {
            if (result != nullptr)
                return nullptr;
            result = &item;
        }
    }
    return result;
}

std::optional<resolved_artifact> resolve_artifact(
    const manifest& value, const std::optional<artifact_ref>& requested
) {
    const artifact_ref resolved_ref = requested.has_value()
        ? *requested
        : *parse_artifact_ref(value.facade_entry_artifact);
    const artifact* artifact_value
        = find_artifact(value, format_artifact_ref(resolved_ref));
    if (!artifact_value)
        return std::nullopt;
    return resolved_artifact { resolved_ref, artifact_value };
}

std::vector<const artifact*>
artifact_closure(const manifest& value, const artifact_ref& root_ref) {
    std::vector<const artifact*> components;
    std::set<std::string> seen_artifacts;
    visit_artifact_closure(value, root_ref, &components, &seen_artifacts);
    return components;
}

fs::path
component_root_path(const fs::path& project_root, const artifact& value) {
    return (project_root / value.root).lexically_normal();
}

std::vector<fs::path> component_include_dirs(
    const fs::path& project_root, const artifact& value,
    const bool include_tests, const bool include_benchmarks
) {
    return component_analysis_include_dirs(
        project_root, value, include_tests, include_benchmarks
    );
}

std::vector<fs::path>
component_module_headers(const fs::path& root, const artifact& value) {
    return value.ownership ? owned_paths(root, value.ownership->headers)
                           : std::vector<fs::path> {};
}

std::vector<fs::path>
component_module_sources(const fs::path& root, const artifact& value) {
    if (!value.ownership)
        return {};
    auto files = owned_paths(root, value.ownership->sources);
    if (!value.ownership->entry.empty())
        std::erase(
            files,
            (root / value.root / value.ownership->entry).lexically_normal()
        );
    return files;
}

std::vector<fs::path>
component_source_only_files(const fs::path& root, const artifact& value) {
    if (!value.ownership || value.ownership->entry.empty())
        return {};
    return { (root / value.root / value.ownership->entry).lexically_normal() };
}

std::vector<fs::path>
component_runtime_only_files(const fs::path& root, const artifact& value) {
    auto files = component_source_only_files(root, value);
    if (component_is_test_only(value) || component_is_benchmark_only(value)) {
        append_unique_paths(&files, component_test_sources(root, value));
        append_unique_paths(&files, component_benchmark_sources(root, value));
    }
    return files;
}

std::vector<fs::path>
component_test_sources(const fs::path& root, const artifact& value) {
    return value.ownership ? owned_paths(root, value.ownership->tests)
                           : std::vector<fs::path> {};
}

std::vector<fs::path>
component_benchmark_sources(const fs::path& root, const artifact& value) {
    return value.ownership ? owned_paths(root, value.ownership->benchmarks)
                           : std::vector<fs::path> {};
}

bool component_is_test_only(const artifact& value) {
    return value.ownership && value.ownership->entry.starts_with("tests/");
}

bool component_is_benchmark_only(const artifact& value) {
    return value.ownership && value.ownership->entry.starts_with("benchmarks/");
}

std::optional<std::string>
component_generated_test_target(const artifact& value) {
    if (!has_enabled_flag(value.tests) || component_is_test_only(value))
        return std::nullopt;
    return cmake_target_name({ value.namespace_id, value.id }) + "__tests";
}

bool component_has_tests(const artifact& value) {
    if (component_is_test_only(value))
        return component_has_runnable_artifact(value);
    return component_generated_test_target(value).has_value() && value.ownership
        && !value.ownership->tests.empty();
}

std::optional<std::string>
component_generated_benchmark_target(const artifact& value) {
    if (!has_enabled_flag(value.benchmarks)
        || component_is_benchmark_only(value))
        return std::nullopt;
    return cmake_target_name({ value.namespace_id, value.id }) + "__benchmarks";
}

bool component_has_benchmarks(const artifact& value) {
    if (component_is_benchmark_only(value))
        return component_has_runnable_artifact(value);
    return component_generated_benchmark_target(value).has_value()
        && value.ownership && !value.ownership->benchmarks.empty();
}

std::optional<fs::path> artifact_output_path(
    const fs::path& build_dir, const artifact& artifact_value,
    const std::string& output_name
) {
    std::error_code error;
    for (const fs::path& candidate :
         artifact_output_candidates(build_dir, artifact_value, output_name)) {
        if (fs::exists(candidate, error) && !error
            && !fs::is_directory(candidate, error)) {
            return candidate;
        }
        error.clear();
    }
    return std::nullopt;
}

std::vector<fs::path> declared_cpp_files(
    const manifest& value, const fs::path& project_root,
    const std::optional<artifact_ref>& requested_artifact
) {
    std::vector<fs::path> files;
    for (const artifact& component_value : value.artifacts) {
        if (requested_artifact
            && (component_value.namespace_id != requested_artifact->component_id
                || component_value.id != requested_artifact->artifact_id)) {
            continue;
        }
        append_unique_paths(
            &files, component_module_headers(project_root, component_value)
        );
        append_unique_paths(
            &files, component_module_sources(project_root, component_value)
        );
        append_unique_paths(
            &files, component_source_only_files(project_root, component_value)
        );
        append_unique_paths(
            &files, component_test_sources(project_root, component_value)
        );
        append_unique_paths(
            &files, component_benchmark_sources(project_root, component_value)
        );
    }
    return files;
}

std::vector<fs::path> format_candidate_files(
    const manifest& value, const fs::path& project_root,
    const std::optional<artifact_ref>& requested_artifact
) {
    std::vector<fs::path> existing_files;
    for (const fs::path& file :
         declared_cpp_files(value, project_root, requested_artifact)) {
        std::error_code error;
        if (fs::exists(file, error) && !error) {
            existing_files.push_back(file);
        }
    }
    return existing_files;
}

std::vector<cxx_analysis_source> cxx_analysis_sources(
    const manifest& value, const fs::path& project_root,
    const std::optional<std::string>& component_filter,
    const bool include_tests, const bool include_benchmarks
) {
    std::vector<cxx_analysis_source> files;
    for (const artifact& component_value : value.artifacts) {
        if (component_filter.has_value()
            && component_value.namespace_id != *component_filter) {
            continue;
        }
        if (component_is_test_only(component_value) && !include_tests) {
            continue;
        }
        if (component_is_benchmark_only(component_value)
            && !include_benchmarks) {
            continue;
        }
        for (const cxx_analysis_source& source : component_analysis_sources(
                 project_root, component_value, include_tests,
                 include_benchmarks
             )) {
            append_unique_analysis_source(
                &files, source.path, source.component_id, source.category,
                source.artifact
            );
        }
    }
    return files;
}

std::vector<fs::path> manifest_include_dirs(
    const manifest& value, const fs::path& project_root,
    const std::optional<std::string>& component_filter,
    const bool include_tests, const bool include_benchmarks
) {
    std::vector<fs::path> include_dirs;
    for (const artifact& component_value : value.artifacts) {
        if (component_filter.has_value()
            && component_value.namespace_id != *component_filter) {
            continue;
        }
        if (component_is_test_only(component_value) && !include_tests) {
            continue;
        }
        if (component_is_benchmark_only(component_value)
            && !include_benchmarks) {
            continue;
        }
        append_unique_paths(
            &include_dirs,
            component_analysis_include_dirs(
                project_root, component_value, include_tests, include_benchmarks
            )
        );
    }
    return include_dirs;
}

string_list
missing_declared_files(const manifest& value, const fs::path& project_root) {
    string_list missing_files;
    for (const artifact& component_value : value.artifacts) {
        std::vector<fs::path> declared_files
            = component_module_headers(project_root, component_value);
        append_unique_paths(
            &declared_files,
            component_module_sources(project_root, component_value)
        );
        append_unique_paths(
            &declared_files,
            component_source_only_files(project_root, component_value)
        );
        for (const fs::path& file : declared_files) {
            std::error_code error;
            if (!fs::exists(file, error)) {
                missing_files.push_back(
                    normalize_generic(file.lexically_relative(project_root))
                );
            }
        }
    }
    return missing_files;
}

std::vector<std::string> supported_build_profiles(const manifest& value) {
    std::vector<std::string> profiles { "debug", "release" };
    if (manifest_has_stack_key(value, "android")) {
        profiles.emplace_back("android");
    }
    if (manifest_has_stack_key(value, "kde")) {
        profiles.emplace_back("kde");
    }
    return profiles;
}

std::vector<std::string> supported_check_profiles(const manifest& value) {
    std::vector<std::string> profiles;
    if (has_tests_enabled(value)) {
        profiles.emplace_back("tests");
        profiles.emplace_back("coverage");
        profiles.emplace_back("leaks");
    }
    if (manifest_has_stack_key(value, "jni")) {
        profiles.emplace_back("java");
    }
    profiles.emplace_back("tidy");
    profiles.emplace_back("format");
    profiles.emplace_back("naming");
    profiles.emplace_back("style");
    profiles.emplace_back("repo");
    profiles.emplace_back("doxy");
    profiles.emplace_back("sphinx");
    profiles.emplace_back("ci");
    return profiles;
}

std::vector<std::string> supported_report_kinds() {
    return { "cxx",     "toolchains", "matrix", "naming", "style",
             "changes", "deps",       "model",  "compat" };
}

std::vector<std::string> supported_platforms(const manifest& value) {
    std::vector<std::string> platforms { "native" };
    if (manifest_has_stack_key(value, "android")) {
        platforms.emplace_back("android");
    }
    return platforms;
}

std::vector<artifact_ref>
artifact_refs_for_kind(const manifest& value, const std::string& kind) {
    std::vector<artifact_ref> refs;
    for (const artifact& component_value : value.artifacts) {
        {
            const artifact& artifact_value = component_value;
            if (artifact_value.kind == kind) {
                refs.push_back(
                    artifact_ref { component_value.namespace_id,
                                   artifact_value.id }
                );
            }
        }
    }
    return refs;
}

std::vector<artifact_ref> benchmark_artifact_refs(const manifest& value) {
    std::vector<artifact_ref> refs;
    for (const auto& item : value.artifacts)
        if (component_has_benchmarks(item))
            refs.push_back({ item.namespace_id, item.id });
    return refs;
}

bool supports_build_profile(const manifest& value, const std::string& profile) {
    const std::vector<std::string> profiles = supported_build_profiles(value);
    return std::find(profiles.begin(), profiles.end(), profile)
        != profiles.end();
}

bool supports_check_profile(const manifest& value, const std::string& profile) {
    const std::vector<std::string> profiles = supported_check_profiles(value);
    return std::find(profiles.begin(), profiles.end(), profile)
        != profiles.end();
}

bool supports_report_kind(const std::string& kind) {
    const std::vector<std::string> reports = supported_report_kinds();
    return std::find(reports.begin(), reports.end(), kind) != reports.end();
}

bool manifest_has_stack_key(const manifest& value, const std::string& key) {
    return std::ranges::any_of(
        value.artifacts, [&](const artifact& component_value) {
            return component_has_stack_key(component_value, key);
        }
    );
}

bool has_tests_enabled(const manifest& value) {
    return std::any_of(
        value.artifacts.begin(), value.artifacts.end(), component_has_tests
    );
}

bool has_benchmarks_enabled(const manifest& value) {
    return std::any_of(
        value.artifacts.begin(), value.artifacts.end(), component_has_benchmarks
    );
}

std::string cmake_target_name(const artifact_ref& ref) {
    return ref.component_id + "__" + ref.artifact_id;
}

std::vector<artifact_ref>
distribution_artifacts(const manifest& value, const artifact_ref& primary) {
    std::vector<artifact_ref> refs { primary };
    if (format_artifact_ref(primary) == value.facade_entry_artifact) {
        for (const std::string& entry : value.install_artifacts) {
            if (entry != format_artifact_ref(primary)) {
                if (const auto ref = parse_artifact_ref(entry);
                    ref.has_value()) {
                    refs.push_back(*ref);
                }
            }
        }
    }
    return refs;
}

} // namespace ecosystem
