#include "manifest.hpp"

#include "packages/package_registry.hpp"

#include "workspace/assets.hpp"
#include "workspace/project.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <fstream>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>

namespace fs = std::filesystem;

namespace ecosystem {
namespace manifest_support {

    const std::regex id_pattern("^[a-z][a-z0-9_]*$");
    const std::regex android_application_id_pattern(
        "^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+$"
    );
    const std::regex
        relative_path_pattern("^[A-Za-z0-9._-]+(?:/[A-Za-z0-9._-]+)*$");
    const std::regex project_version_pattern(
        "^[0-9]+\\.[0-9]+\\.[0-9]+(?:[-+][0-9A-Za-z.-]+)?$"
    );
    const std::regex
        qml_uri_pattern("^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)*$");
    const std::regex qml_version_pattern("^[0-9]+\\.[0-9]+$");
    const std::set<std::string> artifact_kinds {
        "static_lib", "shared_lib", "interface_lib", "exe", "qt_app",
    };

    std::string trim_copy(const std::string& value) {
        const std::size_t first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            return {};
        }
        const std::size_t last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1U);
    }

    std::string normalize_relative_path(const std::string& raw_path) {
        fs::path path = fs::path(trim_copy(raw_path)).lexically_normal();
        std::string normalized = path.generic_string();
        if (normalized == ".") {
            return normalized;
        }
        while (normalized.size() > 1U && normalized.back() == '/') {
            normalized.pop_back();
        }
        if (normalized.rfind("./", 0U) == 0U) {
            normalized.erase(0U, 2U);
        }
        return normalized;
    }

    std::string require_string(
        const json& object, const std::string& field_name,
        const std::string& context, string_list* errors
    ) {
        if (!object.contains(field_name)
            || !object.at(field_name).is_string()) {
            errors->push_back(
                context + "." + field_name + " must be a non-empty string"
            );
            return {};
        }
        const std::string value
            = trim_copy(object.at(field_name).get<std::string>());
        if (value.empty()) {
            errors->push_back(
                context + "." + field_name + " must be a non-empty string"
            );
        }
        return value;
    }

    int require_integer(
        const json& object, const std::string& field_name,
        const std::string& context, string_list* errors
    ) {
        if (!object.contains(field_name)
            || !object.at(field_name).is_number_integer()) {
            errors->push_back(
                context + "." + field_name + " must be an integer"
            );
            return 0;
        }
        return object.at(field_name).get<int>();
    }

    json require_object(
        const json& object, const std::string& field_name,
        const std::string& context, string_list* errors
    ) {
        if (!object.contains(field_name)) {
            errors->push_back(
                context + "." + field_name + " must be a JSON object"
            );
            return json::object();
        }
        if (!object.at(field_name).is_object()) {
            errors->push_back(
                context + "." + field_name + " must be a JSON object"
            );
            return json::object();
        }
        return object.at(field_name);
    }

    bool
    safe_owned_path(const std::string& text, const bool allow_root = false) {
        if (text == ".") {
            return allow_root;
        }
        if (text.empty() || !std::regex_match(text, relative_path_pattern)) {
            return false;
        }
        const fs::path path(text);
        if (path.is_absolute()
            || path.generic_string()
                != path.lexically_normal().generic_string()) {
            return false;
        }
        return std::none_of(
            path.begin(), path.end(), [](const fs::path& segment) {
                return segment == "." || segment == "..";
            }
        );
    }

    std::vector<fs::path> ownership_candidates(const artifact& owner) {
        std::vector<fs::path> result;
        if (owner.ownership->qml) {
            if (owner.ownership->qml->files.empty())
                result.push_back(fs::path(owner.root) / "qml");
            for (const auto& file : owner.ownership->qml->files) {
                if (safe_owned_path(file))
                    result.push_back(fs::path(owner.root) / file);
            }
        }
        for (const std::string& scope : owner.ownership->scopes) {
            if (!safe_owned_path(scope, true))
                continue;
            const fs::path logical(scope);
            const std::string first = logical.begin()->string();
            const bool qualified = first == "include" || first == "src"
                || first == "tests" || first == "benchmarks";
            const string_list directories = qualified
                ? string_list { "" }
                : string_list { "include", "src", "tests", "benchmarks" };
            for (const auto& directory : directories) {
                const auto candidate
                    = (fs::path(owner.root) / directory / logical)
                          .lexically_normal();
                result.push_back(candidate);
                if (logical.has_extension() || scope == "."
                    || (qualified && logical == fs::path(first)))
                    continue;
                for (const std::string extension :
                     { ".hpp", ".h", ".hh", ".hxx", ".tpp", ".cpp", ".cc",
                       ".cxx", ".c" })
                    result.emplace_back(candidate.string() + extension);
                if (!qualified && directory == "tests")
                    result.emplace_back(candidate.string() + "_tests.cpp");
                if (!qualified && directory == "benchmarks")
                    result.emplace_back(candidate.string() + "_benchmarks.cpp");
            }
        }
        return result;
    }

    bool contains_owned_path(const fs::path& scope, const fs::path& path) {
        const auto relative = path.lexically_relative(scope);
        return !relative.empty() && !relative.is_absolute()
            && *relative.begin() != "..";
    }

    bool safe_output_name(const std::string& text) {
        static const std::regex pattern("^[A-Za-z0-9_][A-Za-z0-9_.+-]*$");
        return std::regex_match(text, pattern);
    }

    bool is_valid_id(const std::string& value) {
        return std::regex_match(value, id_pattern);
    }

    void check_fields(
        const json& object, const std::set<std::string>& allowed,
        const std::string& context, string_list* errors
    ) {
        for (const auto& [key, ignored] : object.items()) {
            if (!allowed.contains(key))
                errors->push_back(
                    std::string(context)
                        .append(": unsupported field '")
                        .append(key)
                        .append("'")
                );
        }
    }

    string_list authored_list(
        const json& object, const std::string& field,
        const std::string& context, string_list* errors, bool required = false
    ) {
        if (!object.contains(field) && !required)
            return {};
        if (!object.contains(field) || !object.at(field).is_array()) {
            errors->push_back(context + "." + field + " must be an array");
            return {};
        }
        string_list values;
        for (std::size_t index = 0; index < object.at(field).size(); ++index) {
            const auto& item = object.at(field).at(index);
            if (!item.is_string()) {
                errors->push_back(
                    std::string(context)
                        .append(".")
                        .append(field)
                        .append("[")
                        .append(std::to_string(index))
                        .append("] must be a string")
                );
                continue;
            }
            values.push_back(trim_copy(item.get<std::string>()));
        }
        return values;
    }

    manifest parse_manifest(const json& root, string_list* errors) {
        check_fields(
            root,
            { "id", "description", "version", "cpp_standard", "qt", "facade",
              "artifacts", "install_artifacts", "install_assets",
              "android_application_id", "android" },
            "manifest", errors
        );
        manifest value;
        value.id = require_string(root, "id", "manifest", errors);
        value.description
            = require_string(root, "description", "manifest", errors);
        if (root.contains("version"))
            value.version = require_string(root, "version", "manifest", errors);
        if (root.contains("cpp_standard"))
            value.cpp_standard
                = require_integer(root, "cpp_standard", "manifest", errors);
        if (root.contains("qt")) {
            const auto settings
                = require_object(root, "qt", "manifest", errors);
            check_fields(
                settings, { "minimum_version", "build_version" }, "manifest.qt",
                errors
            );
            value.qt.emplace();
            if (settings.empty())
                errors->emplace_back(
                    "manifest.qt must declare a minimum or build version"
                );
            if (settings.contains("minimum_version"))
                value.qt->minimum_version = require_string(
                    settings, "minimum_version", "manifest.qt", errors
                );
            if (settings.contains("build_version"))
                value.qt->build_version = require_string(
                    settings, "build_version", "manifest.qt", errors
                );
        }
        value.facade_entry_artifact
            = require_string(root, "facade", "manifest", errors);
        value.install_artifacts
            = authored_list(root, "install_artifacts", "manifest", errors);
        if (root.contains("android_application_id"))
            value.android_application_id = require_string(
                root, "android_application_id", "manifest", errors
            );
        if (root.contains("android"))
            value.android = require_object(root, "android", "manifest", errors);
        if (root.contains("install_assets")) {
            if (!root.at("install_assets").is_boolean())
                errors->emplace_back(
                    "manifest.install_assets must be a boolean"
                );
            else
                value.install_assets = root.at("install_assets").get<bool>();
        }
        if (!root.contains("artifacts") || !root.at("artifacts").is_array()) {
            errors->emplace_back(
                "manifest.artifacts must be an array; "
                "components/modules/file_units are obsolete authored fields"
            );
            return value;
        }
        for (std::size_t index = 0; index < root.at("artifacts").size();
             ++index) {
            const auto& item = root.at("artifacts").at(index);
            const std::string context
                = "manifest.artifacts[" + std::to_string(index) + "]";
            if (!item.is_object()) {
                errors->push_back(context + " must be an object");
                continue;
            }
            check_fields(
                item,
                { "id", "kind", "name", "description", "root", "owns", "entry",
                  "dependencies", "optional_dependencies", "packages", "tests",
                  "benchmarks", "qml", "embed_assets" },
                context, errors
            );
            const std::string identity
                = require_string(item, "id", context, errors);
            const auto ref = parse_artifact_ref(identity);
            if (!ref) {
                errors->push_back(
                    context + ".id must be a namespace:artifact identity"
                );
                continue;
            }
            artifact owner;
            owner.namespace_id = ref->component_id;
            owner.description = item.contains("description")
                ? require_string(item, "description", context, errors)
                : value.description;
            owner.root = item.contains("root")
                ? require_string(item, "root", context, errors)
                : ".";
            owner.ownership.emplace();
            owner.ownership->scopes
                = authored_list(item, "owns", context, errors);
            if (item.contains("entry"))
                owner.ownership->entry
                    = require_string(item, "entry", context, errors);
            if (item.contains("embed_assets")) {
                owner.ownership->embed_assets
                    = authored_list(item, "embed_assets", context, errors);
                if (owner.ownership->embed_assets.empty())
                    errors->push_back(
                        context + ".embed_assets must not be empty"
                    );
            }
            if (item.contains("qml")) {
                const json qml = require_object(item, "qml", context, errors);
                qml_module module;
                module.uri
                    = require_string(qml, "uri", context + ".qml", errors);
                module.version
                    = require_string(qml, "version", context + ".qml", errors);
                module.files
                    = authored_list(qml, "files", context + ".qml", errors);
                if (qml.contains("files") && module.files.empty())
                    errors->push_back(context + ".qml.files must not be empty");
                check_fields(
                    qml, { "uri", "version", "files" }, context + ".qml", errors
                );
                owner.ownership->qml = std::move(module);
            }
            for (const auto& [field, destination] :
                 std::vector<std::pair<std::string, json*>> {
                     { "packages", &owner.packages },
                     { "tests", &owner.tests },
                     { "benchmarks", &owner.benchmarks } }) {
                if (item.contains(field))
                    *destination = require_object(item, field, context, errors);
            }
            const bool imported = owner.packages.contains("external_project");
            if (!imported && !item.contains("root"))
                errors->push_back(
                    context + ".root is required for a local artifact"
                );
            if (imported)
                for (const auto* field :
                     { "root", "owns", "entry", "name", "qml", "tests",
                       "benchmarks", "dependencies", "embed_assets" })
                    if (item.contains(field))
                        errors->push_back(
                            context + ": imported artifact must not declare "
                            + field
                        );
            owner.id = ref->artifact_id;
            owner.kind = require_string(item, "kind", context, errors);
            if (item.contains("name"))
                owner.name = require_string(item, "name", context, errors);
            owner.link = authored_list(item, "dependencies", context, errors);
            if (item.contains("optional_dependencies")) {
                const auto& edges = item.at("optional_dependencies");
                if (!edges.is_array() || edges.empty())
                    errors->push_back(
                        context
                        + ".optional_dependencies must be a nonempty array"
                    );
                else
                    for (const auto& edge : edges) {
                        const auto edge_context
                            = context + ".optional_dependencies";
                        if (!edge.is_object()) {
                            errors->push_back(
                                edge_context + " entries must be objects"
                            );
                            continue;
                        }
                        check_fields(
                            edge, { "artifact", "feature" }, edge_context,
                            errors
                        );
                        owner.optional_links.push_back(
                            { require_string(
                                  edge, "artifact", edge_context, errors
                              ),
                              require_string(
                                  edge, "feature", edge_context, errors
                              ) }
                        );
                    }
            }
            if (imported)
                owner.ownership.reset();
            value.artifacts.push_back(std::move(owner));
        }
        return value;
    }

    bool is_facade_entry_kind(const std::string& kind) {
        return kind == "exe" || kind == "qt_app";
    }

    void validate_external_project(
        const artifact& component_value, string_list* errors
    ) {
        if (!component_value.packages.contains("external_project")) {
            return;
        }

        const std::string context = "artifact.packages.external_project for "
            + format_artifact_ref({ component_value.namespace_id,
                                    component_value.id });
        {
            const artifact& output = component_value;
            if (!output.optional_links.empty())
                errors->push_back(
                    context
                    + ": optional dependencies belong to the provider, not an "
                      "imported artifact"
                );
        }
        const json& external = component_value.packages.at("external_project");
        if (!external.is_object()) {
            errors->push_back(context + " must be a JSON object");
            return;
        }

        check_fields(
            external,
            { "repository", "revision", "package", "artifact", "component" },
            context, errors
        );

        for (const std::string field :
             { "repository", "revision", "package", "artifact" }) {
            if (!external.contains(field) || !external.at(field).is_string()
                || trim_copy(external.at(field).get<std::string>()).empty()) {
                errors->push_back(
                    std::string(context).append(".").append(field).append(
                        " must be a non-empty string"
                    )
                );
            }
        }

        if (external.contains("component")) {
            errors->push_back(
                context
                + ".component is obsolete; declare package and artifact "
                  "install identities"
            );
        }
        if (external.contains("package") && external.at("package").is_string()
            && !is_valid_id(external.at("package").get<std::string>())) {
            errors->push_back(
                context + ".package must be a valid project identifier"
            );
        }
        if (external.contains("artifact")
            && external.at("artifact").is_string()) {
            const auto ref = parse_artifact_ref(
                external.at("artifact").get<std::string>()
            );
            if (!ref || !is_valid_id(ref->component_id)
                || !is_valid_id(ref->artifact_id)) {
                errors->push_back(
                    context
                    + ".artifact must name a valid provider component:artifact"
                );
            }
        }
        for (const auto* field : { "repository", "revision" }) {
            if (external.contains(field) && external.at(field).is_string()) {
                const auto text = external.at(field).get<std::string>();
                if ((!text.empty() && text.front() == '-')
                    || std::any_of(
                        text.begin(), text.end(),
                        [](const unsigned char character) {
                            return std::iscntrl(character);
                        }
                    )) {
                    errors->push_back(
                        context + "." + field
                        + " must be a literal source selector without control "
                          "characters or a leading dash"
                    );
                }
            }
        }

        const fs::path root(component_value.root);
        const std::string normalized = root.lexically_normal().generic_string();
        if (root.is_absolute() || normalized == ".."
            || normalized.rfind("../", 0U) == 0U) {
            errors->push_back(
                "external component.root must be repository-relative: "
                + component_value.namespace_id
            );
        }
        if (component_value.ownership
            && (!component_value.ownership->scopes.empty()
                || !component_value.ownership->entry.empty())) {
            errors->push_back(
                "external artifacts must not declare local owns or entry: "
                + component_value.namespace_id
            );
        }

        {
            const artifact& artifact_value = component_value;
            if (artifact_value.kind != "static_lib"
                && artifact_value.kind != "shared_lib"
                && artifact_value.kind != "interface_lib") {
                errors->push_back(
                    "external_project requires a library artifact: "
                    + component_value.namespace_id
                );
            }
        }
    }

} // namespace manifest_support

using namespace manifest_support;

manifest_report load_manifest(const fs::path& manifest_path) {
    manifest_report report;
    report.path = manifest_path;
    std::error_code status_error;
    report.has_manifest
        = std::filesystem::symlink_status(manifest_path, status_error).type()
        != std::filesystem::file_type::not_found;
    report.errors = validate_project_paths(
        manifest_path.parent_path(), { manifest_path.filename() }
    );
    if (!report.errors.empty()) {
        return report;
    }
    std::ifstream file(manifest_path);
    if (!file.is_open()) {
        report.errors.push_back("missing manifest: " + manifest_path.string());
        return report;
    }

    try {
        std::vector<std::set<std::string>> keys;
        json root = json::parse(
            file, [&](int, json::parse_event_t event, json& item) {
                if (event == json::parse_event_t::object_start)
                    keys.emplace_back();
                else if (event == json::parse_event_t::object_end)
                    keys.pop_back();
                else if (
                    event == json::parse_event_t::key
                    && !keys.back().insert(item.get<std::string>()).second
                )
                    throw std::invalid_argument(
                        "duplicate manifest key: " + item.get<std::string>()
                    );
                return true;
            }
        );
        if (!root.is_object()) {
            report.errors.emplace_back(
                "manifest top-level must be a JSON object"
            );
            return report;
        }
        report.has_manifest = true;
        report.value = parse_manifest(root, &report.errors);
        // A persisted project always has a runnable demo. Internal operation
        // projections may select an SDK library without changing that intent.
        for (const auto& item : report.value->artifacts)
            if (format_artifact_ref({ item.namespace_id, item.id })
                    == report.value->facade_entry_artifact
                && !is_facade_entry_kind(item.kind))
                report.errors.push_back(
                    "manifest.facade must reference a runnable local artifact: "
                    + report.value->facade_entry_artifact
                );
        if (report.errors.empty()) {
            for (auto& owner : report.value->artifacts) {
                if (owner.packages.contains("external_project")
                    || !owner.ownership)
                    continue;
                auto& entry = owner.ownership->entry;
                const auto& output = owner;
                if (entry.empty()
                    && (output.kind == "exe" || output.kind == "qt_app")) {
                    const auto conventional = manifest_path.parent_path()
                        / owner.root / "src/main.cpp";
                    const auto path_errors = validate_project_paths(
                        manifest_path.parent_path(),
                        { fs::path(owner.root) / "src/main.cpp" }
                    );
                    if (!path_errors.empty()) {
                        report.errors.insert(
                            report.errors.end(), path_errors.begin(),
                            path_errors.end()
                        );
                        continue;
                    }
                    std::error_code error;
                    if (fs::is_regular_file(conventional, error) && !error)
                        entry = "src/main.cpp";
                    else
                        report.errors.push_back(
                            "runnable artifact requires an explicit entry or "
                            "unambiguous src/main.cpp: "
                            + owner.namespace_id + ":" + output.id
                        );
                }
            }
        }
        if (report.value.has_value()) {
            const string_list validation_errors = validate_manifest_paths(
                *report.value, manifest_path.parent_path()
            );
            report.errors.insert(
                report.errors.end(), validation_errors.begin(),
                validation_errors.end()
            );
        }
        if (report.value && report.errors.empty()) {
            const auto discovery_errors = discover_owned_files(
                &*report.value, manifest_path.parent_path()
            );
            report.errors.insert(
                report.errors.end(), discovery_errors.begin(),
                discovery_errors.end()
            );
        }
    } catch (const json::exception& error) {
        report.errors.push_back(
            "invalid JSON in manifest: " + std::string(error.what())
        );
    } catch (const fs::filesystem_error& error) {
        report.errors.emplace_back(error.what());
    } catch (const std::invalid_argument& error) {
        report.errors.emplace_back(error.what());
    }

    return report;
}

bool save_manifest(
    const fs::path& manifest_path, const manifest& value,
    std::string* error_message
) {
    const string_list path_errors = validate_project_paths(
        manifest_path.parent_path(), { manifest_path.filename() }
    );
    if (!path_errors.empty()) {
        *error_message = path_errors.front();
        return false;
    }
    std::error_code error;
    fs::create_directories(
        manifest_path.has_parent_path() ? manifest_path.parent_path()
                                        : fs::path("."),
        error
    );
    if (error) {
        *error_message = "unable to create "
            + manifest_path.parent_path().string() + ": " + error.message();
        return false;
    }

    return write_text_file(
        manifest_path, to_json(value).dump(2) + "\n", error_message
    );
}

std::string artifact_output_name(const artifact& artifact_value) {
    if (!artifact_value.name.empty()) {
        return artifact_value.name;
    }

    return artifact_value.namespace_id + "_" + artifact_value.id;
}

std::vector<fs::path> artifact_output_candidates(
    const fs::path& build_dir, const artifact& artifact_value,
    const std::string& output_name
) {
    if (artifact_value.kind == "exe" || artifact_value.kind == "qt_app") {
        return {
            build_dir / output_name,
            build_dir / (output_name + ".exe"),
            build_dir / (output_name + ".app") / "Contents" / "MacOS"
                / output_name,
        };
    }
    if (artifact_value.kind == "shared_lib") {
        return {
            build_dir / ("lib" + output_name + ".so"),
            build_dir / ("lib" + output_name + ".dylib"),
            build_dir / (output_name + ".dll"),
            build_dir / ("cyg" + output_name + ".dll"),
        };
    }
    if (artifact_value.kind == "static_lib") {
        return {
            build_dir / ("lib" + output_name + ".a"),
            build_dir / (output_name + ".lib"),
        };
    }
    return {};
}

string_list validate_manifest(const manifest& value) {
    string_list errors;
    if (!is_valid_id(value.id)) {
        errors.emplace_back("manifest.id must match ^[a-z][a-z0-9_]*$");
    }
    if (trim_copy(value.description).empty()) {
        errors.emplace_back("manifest.description must not be empty");
    }
    if (!value.version.empty()
        && !std::regex_match(value.version, project_version_pattern)) {
        errors.emplace_back(
            "manifest.version must be a three-part semantic version"
        );
    }
    if (value.cpp_standard != 17 && value.cpp_standard != 20
        && value.cpp_standard != 23 && value.cpp_standard != 26) {
        errors.emplace_back(
            "manifest.cpp_standard must be 17, 20, 23 or 26 (experimental)"
        );
    }
    if (value.qt) {
        const std::regex minimum_pattern(
            R"(^6\.(0|[1-9][0-9]*)(\.(0|[1-9][0-9]*))?$)"
        );
        const std::regex build_pattern(
            R"(^6\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$)"
        );
        if (!std::regex_match(value.qt->minimum_version, minimum_pattern))
            errors.emplace_back(
                "manifest.qt.minimum_version must be a Qt 6 version "
                "(6.minor[.patch])"
            );
        if (!value.qt->build_version.empty()
            && !std::regex_match(value.qt->build_version, build_pattern))
            errors.emplace_back(
                "manifest.qt.build_version must be an exact stable Qt 6 "
                "version (6.minor.patch)"
            );
    }
    if (!value.android_application_id.empty()
        && !std::regex_match(
            value.android_application_id, android_application_id_pattern
        )) {
        errors.emplace_back(
            "manifest.android_application_id must be a reverse-DNS identifier"
        );
    }
    if (!value.android.is_object()) {
        errors.emplace_back("manifest.android must be an object");
    } else {
        check_fields(
            value.android,
            { "name", "version_code", "min_sdk", "target_sdk", "permissions",
              "excluded_permissions", "features", "allow_backup",
              "full_backup_content", "full_backup_only", "supports_rtl", "icon",
              "icon_export_id", "round_icon", "activity_config_changes" },
            "manifest.android", &errors
        );
        for (const std::string field : { "name", "icon", "icon_export_id" })
            if (value.android.contains(field))
                require_string(
                    value.android, field, "manifest.android", &errors
                );
        if (value.android.contains("name")
            && value.android.at("name").is_string()) {
            const auto name = value.android.at("name").get<std::string>();
            if (std::any_of(name.begin(), name.end(), [](unsigned char ch) {
                    return ch < 32;
                }))
                errors.emplace_back(
                    "manifest.android.name must not contain control characters"
                );
        }
        for (const std::string field :
             { "version_code", "min_sdk", "target_sdk" }) {
            if (!value.android.contains(field))
                continue;
            const auto& number = value.android.at(field);
            if (!number.is_number_integer() || number < 1
                || number > (field == "version_code" ? 2100000000 : 1000))
                errors.push_back(
                    "manifest.android." + field
                    + " must be a positive Android integer"
                );
        }
        if (value.android.contains("min_sdk")
            && value.android.contains("target_sdk")
            && value.android.at("min_sdk").is_number_integer()
            && value.android.at("target_sdk").is_number_integer()
            && value.android.at("target_sdk") < value.android.at("min_sdk"))
            errors.emplace_back(
                "manifest.android.target_sdk must be >= min_sdk"
            );
        for (const std::string field :
             { "allow_backup", "full_backup_content", "full_backup_only",
               "supports_rtl", "round_icon" })
            if (value.android.contains(field)
                && !value.android.at(field).is_boolean())
                errors.push_back(
                    "manifest.android." + field + " must be a boolean"
                );
        std::set<std::string> permissions;
        for (const std::string field : { "permissions", "excluded_permissions",
                                         "activity_config_changes" }) {
            if (!value.android.contains(field))
                continue;
            const auto& items = value.android.at(field);
            if (!items.is_array()) {
                errors.push_back(
                    "manifest.android." + field + " must be an array"
                );
                continue;
            }
            std::set<std::string> seen;
            for (const auto& entry : items) {
                if (!entry.is_string()) {
                    errors.push_back(
                        "manifest.android." + field + " entries must be strings"
                    );
                    continue;
                }
                const auto item = entry.get<std::string>();
                // Qt's configChanges tokens also contain upper-case letters.
                const bool valid = field == "activity_config_changes"
                    ? std::regex_match(
                          item, std::regex("^[A-Za-z][A-Za-z0-9]*$")
                      )
                    : std::regex_match(item, android_application_id_pattern);
                if (!valid || !seen.insert(item).second)
                    errors.push_back(
                        "manifest.android." + field
                        + " contains an invalid or duplicate name"
                    );
                if (field == "permissions")
                    permissions.insert(item);
                if (field == "excluded_permissions"
                    && permissions.contains(item))
                    errors.push_back(
                        "manifest.android permission is both included "
                        "and excluded: "
                        + item
                    );
            }
        }
        if (value.android.contains("features")) {
            const auto& features = value.android.at("features");
            if (!features.is_array()) {
                errors.emplace_back(
                    "manifest.android.features must be an array"
                );
            } else {
                std::set<std::string> names;
                for (const auto& feature : features) {
                    if (!feature.is_object()) {
                        errors.emplace_back(
                            "manifest.android.features entries must be objects"
                        );
                        continue;
                    }
                    check_fields(
                        feature, { "name", "required" },
                        "manifest.android.features", &errors
                    );
                    const auto name = require_string(
                        feature, "name", "manifest.android.features", &errors
                    );
                    if (!feature.contains("name") || feature.at("name") != name
                        || !std::regex_match(
                            name, android_application_id_pattern
                        )
                        || !names.insert(name).second)
                        errors.emplace_back(
                            "manifest.android.features contains an invalid "
                            "or duplicate name"
                        );
                    if (!feature.contains("required")
                        || !feature.at("required").is_boolean())
                        errors.emplace_back(
                            "manifest.android.features.required must be a "
                            "boolean"
                        );
                }
            }
        }
        if (value.android.value("round_icon", json(false)) == true
            && !value.android.contains("icon"))
            errors.emplace_back(
                "manifest.android.round_icon requires icon metadata"
            );
        if (value.android.contains("icon_export_id")
            && !value.android.contains("icon"))
            errors.emplace_back(
                "manifest.android.icon_export_id requires icon metadata"
            );
        if (value.android.contains("icon")
            && value.android.at("icon").is_string()) {
            const auto path = value.android.at("icon").get<std::string>();
            if (!safe_owned_path(path) || !path.starts_with("assets/brand/")
                || fs::path(path).extension() != ".svg")
                errors.emplace_back(
                    "manifest.android.icon must name a safe assets/brand/*.svg "
                    "file"
                );
        }
    }
    if (value.artifacts.empty()) {
        errors.emplace_back("manifest.artifacts must not be empty");
    }

    std::map<std::string, const artifact*> artifacts;
    std::map<std::string, std::string> output_owners;
    std::map<std::string, std::string> target_owners;
    std::set<std::string> embedded_categories;
    const auto runtime_categories = runtime_asset_categories();
    const bool domains = uses_source_domains(value);
    for (const artifact& component_value : value.artifacts) {
        const auto block = source_block(component_value);
        if (domains && component_value.ownership) {
            const auto id = format_artifact_ref(
                { component_value.namespace_id, component_value.id }
            );
            if (block != "google" && block != "qt")
                errors.push_back(
                    id
                    + ": owned root must be inside google/ or qt/ in a "
                      "source-domain project"
                );
            if (block == "google"
                && (declares_qt_runtime(component_value)
                    || (component_value.tests.contains("qttest")
                        && component_value.tests.at("qttest") == true)))
                errors.push_back(
                    id
                    + ": Qt requirements belong in qt/, including QtCore and "
                      "Qt Test"
                );
        }
        if (!is_valid_id(component_value.namespace_id)) {
            errors.push_back(
                "component.id must match ^[a-z][a-z0-9_]*$: "
                + component_value.namespace_id
            );
        }

        if (trim_copy(component_value.description).empty()) {
            errors.push_back(
                "component.description must not be empty: "
                + component_value.namespace_id
            );
        }
        if (!safe_owned_path(component_value.root, true)) {
            errors.push_back(
                "component.root must be a safe project-relative path: "
                + component_value.namespace_id
            );
        }
        if (component_value.packages.contains("external_project")
            == component_value.ownership.has_value())
            errors.push_back(
                "local ownership must be present only for local artifacts: "
                + component_value.namespace_id + ":" + component_value.id
            );
        const auto package_errors
            = validate_package_declarations(component_value);
        errors.insert(
            errors.end(), package_errors.begin(), package_errors.end()
        );
        validate_external_project(component_value, &errors);
        for (const auto& [field, flags, allowed] :
             std::vector<std::tuple<std::string, json, std::set<std::string>>> {
                 { "tests",
                   component_value.tests,
                   { "selftest", "gtest", "qttest", "gtest_main" } },
                 { "benchmarks",
                   component_value.benchmarks,
                   { "google_benchmark" } } }) {
            check_fields(flags, allowed, field, &errors);
            int harnesses = 0;
            for (const auto& [name, enabled] : flags.items()) {
                if (!enabled.is_boolean())
                    errors.push_back(
                        std::string(field).append(".").append(name).append(
                            " must be a boolean"
                        )
                    );
                else if (name != "gtest_main" && enabled.get<bool>())
                    ++harnesses;
            }
            if (harnesses > 1)
                errors.push_back(field + " must select at most one harness");
            if (flags.contains("gtest_main")
                && (!flags.contains("gtest") || flags.at("gtest") != true))
                errors.emplace_back("tests.gtest_main requires tests.gtest");
        }
        if (component_value.ownership) {
            const auto& owned = *component_value.ownership;

            std::set<std::string> scopes;
            for (const auto& scope : owned.scopes) {
                if (!safe_owned_path(scope, true))
                    errors.push_back(
                        "artifact.owns must contain safe project-relative "
                        "scopes: "
                        + scope
                    );
                if (!scopes.insert(scope).second)
                    errors.push_back("duplicate ownership scope: " + scope);
            }
            if (!owned.entry.empty() && !safe_owned_path(owned.entry))
                errors.push_back(
                    "artifact.entry must be a safe root-relative file: "
                    + owned.entry
                );
            if (!owned.entry.empty()) {
                const auto ext = fs::path(owned.entry).extension().string();
                if (ext != ".cpp" && ext != ".cc" && ext != ".cxx")
                    errors.push_back(
                        "artifact.entry must name a C++ source file: "
                        + owned.entry
                    );
            }
            {
                const auto& item = component_value;
                const bool runnable
                    = item.kind == "exe" || item.kind == "qt_app";
                if (runnable && owned.entry.empty())
                    errors.push_back(
                        "runnable artifact requires an explicit entry: "
                        + component_value.namespace_id + ":" + item.id
                    );
                if (!runnable && !owned.entry.empty())
                    errors.push_back(
                        "library artifact must not declare an entry: "
                        + component_value.namespace_id + ":" + item.id
                    );
                if (!owned.embed_assets.empty()) {
                    if (!value.install_assets || item.kind != "static_lib"
                        || component_stack_values(item, "qt").empty())
                        errors.emplace_back(
                            "artifact.embed_assets requires a local Qt static "
                            "library and install_assets"
                        );
                    for (const auto& category : owned.embed_assets) {
                        if (std::ranges::find(runtime_categories, category)
                            == runtime_categories.end())
                            errors.push_back(
                                "invalid embedded runtime asset category: "
                                + category
                            );
                        if (!embedded_categories.insert(category).second)
                            errors.push_back(
                                "duplicate embedded asset ownership: "
                                + category
                            );
                    }
                }
                if (owned.qml.has_value()) {
                    const auto qt
                        = component_stack_values(component_value, "qt");
                    if (std::find(qt.begin(), qt.end(), "Qml") == qt.end())
                        errors.push_back(
                            "artifact.qml requires packages.qt to include Qml: "
                            + component_value.namespace_id + ":" + item.id
                        );
                    if (item.kind != "qt_app")
                        errors.push_back(
                            "artifact.qml requires a qt_app artifact: "
                            + component_value.namespace_id + ":" + item.id
                        );
                    if (component_value.root != "app" && block != "qt")
                        errors.push_back(
                            "artifact.qml must be rooted at app/ before "
                            "migration or under qt/: "
                            + component_value.namespace_id + ":" + item.id
                        );
                    if (!std::regex_match(owned.qml->uri, qml_uri_pattern))
                        errors.push_back(
                            "artifact.qml.uri must be a dotted QML module "
                            "identifier: "
                            + component_value.namespace_id + ":" + item.id
                        );
                    if (!std::regex_match(
                            owned.qml->version, qml_version_pattern
                        ))
                        errors.push_back(
                            "artifact.qml.version must have major.minor "
                            "form: "
                            + component_value.namespace_id + ":" + item.id
                        );
                    std::set<std::string> qml_files;
                    for (const std::string& file : owned.qml->files) {
                        const fs::path path(file);
                        if (!safe_owned_path(file) || path.extension() != ".qml"
                            || path.begin()->string() != "qml") {
                            errors.push_back(
                                "artifact.qml.files must contain safe "
                                "qml/*.qml paths: "
                                + component_value.namespace_id + ":" + file
                            );
                        }
                        if (!qml_files.insert(file).second)
                            errors.push_back(
                                "duplicate artifact.qml file: "
                                + component_value.namespace_id + ":" + file
                            );
                    }
                }
            }
        }

        {
            const artifact& artifact_value = component_value;
            if (!is_valid_id(artifact_value.id)) {
                errors.push_back(
                    "artifact.id must match ^[a-z][a-z0-9_]*$: "
                    + component_value.namespace_id + ":" + artifact_value.id
                );
            }

            if (!artifact_kinds.contains(artifact_value.kind)) {
                errors.push_back(
                    "unsupported artifact kind for "
                    + component_value.namespace_id + ":" + artifact_value.id
                    + ": " + artifact_value.kind
                );
            }
            const std::string ref
                = component_value.namespace_id + ":" + artifact_value.id;
            if (!artifacts.emplace(ref, &artifact_value).second)
                errors.push_back("duplicate artifact identity: " + ref);
            const std::string target
                = component_value.namespace_id + "__" + artifact_value.id;
            if (const auto [existing, inserted]
                = target_owners.emplace(target, ref);
                !inserted && existing->second != ref) {
                errors.push_back(
                    std::string("CMake target collision: ")
                        .append(existing->second)
                        .append(" and ")
                        .append(ref)
                        .append(" produce ")
                        .append(target)
                );
            }
            const std::string output = artifact_output_name(artifact_value);
            if (!safe_output_name(output)) {
                errors.push_back(
                    std::string(
                        "artifact output name must be a safe filename: "
                    )
                        .append(ref)
                        .append(": ")
                        .append(output)
                );
            } else if (!component_value.packages.contains("external_project")) {
                for (const fs::path& path :
                     artifact_output_candidates({}, artifact_value, output)) {
                    const std::string key = path.generic_string();
                    if (const auto [existing, inserted]
                        = output_owners.emplace(key, ref);
                        !inserted && existing->second != ref) {
                        errors.push_back(
                            std::string("artifact output collision: ")
                                .append(existing->second)
                                .append(" and ")
                                .append(ref)
                                .append(" produce ")
                                .append(key)
                        );
                    }
                }
            }
        }
    }

    std::vector<std::pair<fs::path, std::string>> ownership_claims;
    std::set<std::pair<std::string, std::string>> reported_overlaps;
    for (const auto& owner : value.artifacts) {
        if (!owner.ownership)
            continue;
        const auto identity
            = format_artifact_ref({ owner.namespace_id, owner.id });
        const auto claims = owned_path_candidates(owner);
        for (const auto& claim : claims) {
            for (const auto& [prior, other] : ownership_claims) {
                if (identity != other
                    && (contains_owned_path(prior, claim)
                        || contains_owned_path(claim, prior))) {
                    if (reported_overlaps.insert({ other, identity }).second)
                        errors.push_back(
                            std::string("overlapping artifact ownership: ")
                                .append(other)
                                .append(" and ")
                                .append(identity)
                                .append(" claim ")
                                .append(claim.generic_string())
                        );
                    break;
                }
            }
            ownership_claims.emplace_back(claim, identity);
        }
    }

    // The developer surface creates test executables from declared test
    // support. Reserve their target and filenames even before test files are
    // discovered.
    for (const artifact& owner : value.artifacts) {
        for (const auto& [kind, target] :
             std::vector<std::pair<std::string, std::optional<std::string>>> {
                 { "tests", component_generated_test_target(owner) },
                 { "benchmarks",
                   component_generated_benchmark_target(owner) } }) {
            if (!target.has_value()) {
                continue;
            }
            const std::string ref = "generated " + kind + " for "
                + owner.namespace_id + (owner.ownership ? ":" + owner.id : "");
            if (const auto [existing, inserted]
                = target_owners.emplace(*target, ref);
                !inserted) {
                errors.push_back(
                    "CMake target collision: " + existing->second + " and "
                    + ref + " produce " + *target
                );
            }
            const artifact test_artifact { "tests", "exe", *target, {} };
            for (const fs::path& path :
                 artifact_output_candidates({}, test_artifact, *target)) {
                const std::string key = path.generic_string();
                if (const auto [existing, inserted]
                    = output_owners.emplace(key, ref);
                    !inserted) {
                    errors.push_back(
                        std::string("artifact output collision: ")
                            .append(existing->second)
                            .append(" and ")
                            .append(ref)
                            .append(" produce ")
                            .append(key)
                    );
                }
            }
        }
    }

    for (const auto& [ref, item] : artifacts) {
        std::set<std::string> links;
        auto all_links = item->link;
        for (const auto& edge : item->optional_links) {
            if (!std::regex_match(edge.feature, id_pattern))
                errors.push_back(
                    "invalid optional feature name: " + edge.feature
                );
            all_links.push_back(edge.artifact);
        }
        for (const std::string& link : all_links) {
            if (!links.insert(link).second) {
                errors.push_back(
                    std::string("duplicate artifact link: ")
                        .append(ref)
                        .append(" -> ")
                        .append(link)
                );
            }
            const auto target = artifacts.find(link);
            if (!parse_artifact_ref(link).has_value()
                || target == artifacts.end()) {
                errors.push_back(
                    std::string("unresolved artifact link: ")
                        .append(ref)
                        .append(" -> ")
                        .append(link)
                );
            } else if (
                target->second->kind == "exe"
                || target->second->kind == "qt_app"
            ) {
                errors.push_back(
                    std::string("artifact link must reference a library: ")
                        .append(ref)
                        .append(" -> ")
                        .append(link)
                );
            }
            if (target != artifacts.end()) {
                const auto from = source_block(*item);
                const auto to = source_block(*target->second);
                if (forbidden_source_direction(from, to))
                    errors.push_back(
                        std::string("forbidden ")
                            .append(from)
                            .append(" -> ")
                            .append(to)
                            .append(" dependency: ")
                            .append(ref)
                            .append(" -> ")
                            .append(link)
                    );
            }
        }
    }
    std::map<std::string, int> state;
    std::vector<std::string> chain;
    std::function<void(const std::string&)> visit
        = [&](const std::string& ref) {
              if (state[ref] == 2) {
                  return;
              }
              if (state[ref] == 1) {
                  std::string cycle;
                  for (auto it = std::find(chain.begin(), chain.end(), ref);
                       it != chain.end(); ++it) {
                      cycle += *it + " -> ";
                  }
                  errors.push_back("artifact dependency cycle: " + cycle + ref);
                  return;
              }
              state[ref] = 1;
              chain.push_back(ref);
              auto all_links = artifacts.at(ref)->link;
              for (const auto& edge : artifacts.at(ref)->optional_links)
                  all_links.push_back(edge.artifact);
              for (const auto& link : all_links) {
                  if (artifacts.contains(link)) {
                      visit(link);
                  }
              }
              chain.pop_back();
              state[ref] = 2;
          };
    for (const auto& [ref, item] : artifacts) {
        visit(ref);
    }

    std::set<std::string> installed;
    for (const std::string& ref_text : value.install_artifacts) {
        const auto ref = parse_artifact_ref(ref_text);
        bool found = false;
        if (ref.has_value()) {
            for (const artifact& owner : value.artifacts) {
                {
                    const artifact& item = owner;
                    found = found
                        || (owner.namespace_id == ref->component_id
                            && item.id == ref->artifact_id);
                }
            }
        }
        if (!found) {
            errors.push_back(
                "manifest.install_artifacts does not resolve: " + ref_text
            );
        }
        if (!installed.insert(ref_text).second) {
            errors.push_back(
                "duplicate manifest.install_artifacts entry: " + ref_text
            );
        }
    }

    const std::optional<artifact_ref> facade_ref
        = parse_artifact_ref(value.facade_entry_artifact);
    if (!facade_ref.has_value()) {
        errors.emplace_back(
            "manifest.facade must be in component:artifact form"
        );
        return errors;
    }

    bool found_facade = false;
    for (const artifact& component_value : value.artifacts) {
        if (component_value.namespace_id != facade_ref->component_id) {
            continue;
        }
        {
            const artifact& artifact_value = component_value;
            if (artifact_value.id != facade_ref->artifact_id) {
                continue;
            }
            found_facade = true;

            if (artifact_value.kind == "exe"
                || artifact_value.kind == "qt_app") {
                for (const std::string name : { "mvp", "mvp.exe" }) {
                    const auto owner = output_owners.find(name);
                    if (owner != output_owners.end()
                        && owner->second != value.facade_entry_artifact) {
                        errors.push_back(
                            "visitor facade output collision: " + owner->second
                            + " produces " + name + "; reserved for "
                            + value.facade_entry_artifact
                        );
                    }
                }
            }
            break;
        }
    }
    if (!found_facade) {
        errors.push_back(
            "manifest.facade does not resolve: " + value.facade_entry_artifact
        );
    }

    return errors;
}

string_list
discover_owned_files(manifest* value, const fs::path& project_root) {
    string_list errors = validate_manifest(*value);
    if (!errors.empty())
        return errors;
    const fs::path base = project_root.empty() ? fs::path(".") : project_root;
    const auto physical_root = fs::weakly_canonical(fs::absolute(base));
    const auto in_domain
        = [&](const artifact& owner, const fs::path& resolved) {
              const auto block = source_block(owner);
              if ((block == "google" || block == "qt")
                  && !contains_owned_path(physical_root / block, resolved)) {
                  errors.push_back(
                      "ownership crosses " + block + "/ source domain: "
                      + format_artifact_ref({ owner.namespace_id, owner.id })
                      + " -> " + resolved.string()
                  );
                  return false;
              }
              return true;
          };
    std::vector<std::pair<fs::path, std::string>> physical_scopes;
    std::set<std::pair<std::string, std::string>> overlaps;
    for (const auto& owner : value->artifacts) {
        if (!owner.ownership)
            continue;
        const auto identity
            = format_artifact_ref({ owner.namespace_id, owner.id });
        const auto candidates = owned_path_candidates(owner);
        auto path_errors = validate_project_paths(base, candidates);
        errors.insert(errors.end(), path_errors.begin(), path_errors.end());
        if (!path_errors.empty())
            continue;
        if (owner.ownership->qml) {
            for (const auto& path : discover_qml_files(owner, base)) {
                std::error_code error;
                if (!fs::is_regular_file(base / path, error) || error)
                    errors.push_back(
                        "QML file must exist and be a regular file: " + identity
                        + ": " + path.generic_string()
                    );
                else
                    in_domain(owner, fs::canonical(base / path));
            }
        }
        for (const auto& candidate : candidates) {
            std::error_code error;
            const auto resolved = fs::weakly_canonical(base / candidate, error);
            if (error) {
                errors.push_back(
                    "unable to resolve ownership scope: " + candidate.string()
                    + ": " + error.message()
                );
                continue;
            }
            if (!in_domain(owner, resolved))
                continue;
            for (const auto& [prior, other] : physical_scopes) {
                if (identity != other
                    && (contains_owned_path(prior, resolved)
                        || contains_owned_path(resolved, prior))
                    && overlaps.insert({ other, identity }).second)
                    errors.push_back(
                        std::string(
                            "overlapping artifact ownership through "
                            "filesystem paths: "
                        )
                            .append(other)
                            .append(" and ")
                            .append(identity)
                            .append(" claim ")
                            .append(candidate.generic_string())
                    );
            }
            physical_scopes.emplace_back(resolved, identity);
        }
    }
    if (!errors.empty())
        return errors;
    std::map<fs::path, std::string> owners;
    for (artifact& owner : value->artifacts) {
        if (!owner.ownership)
            continue;
        auto& owned = *owner.ownership;
        owned.headers.clear();
        owned.sources.clear();
        owned.tests.clear();
        owned.benchmarks.clear();
        const std::string identity
            = format_artifact_ref({ owner.namespace_id, owner.id });
        std::set<fs::path> files;
        auto accept = [&](const fs::path& path) {
            auto path_errors = validate_project_paths(base, { path });
            errors.insert(errors.end(), path_errors.begin(), path_errors.end());
            if (!path_errors.empty()
                || !files.insert(path.lexically_normal()).second)
                return;
            const std::string extension = path.extension().string();
            const bool header = extension == ".hpp" || extension == ".h"
                || extension == ".hh" || extension == ".hxx"
                || extension == ".tpp";
            const bool source = extension == ".cpp" || extension == ".cc"
                || extension == ".cxx" || extension == ".c";
            if (!header && !source)
                return;
            std::error_code error;
            const fs::path physical = fs::weakly_canonical(base / path, error);
            if (error) {
                errors.push_back(
                    "unable to resolve owned file: " + path.string() + ": "
                    + error.message()
                );
                return;
            }
            if (!in_domain(owner, physical))
                return;
            const auto [prior, inserted] = owners.emplace(physical, identity);
            if (!inserted && prior->second != identity) {
                errors.push_back(
                    "overlapping artifact ownership: " + prior->second + " and "
                    + identity + " own " + path.string()
                );
                return;
            }
            const fs::path relative
                = path.lexically_relative(fs::path(owner.root));
            if (header)
                owned.headers.push_back(path.lexically_normal());
            else if (
                *relative.begin() == "tests"
                && relative != fs::path(owned.entry)
            )
                owned.tests.push_back(path.lexically_normal());
            else if (
                *relative.begin() == "benchmarks"
                && relative != fs::path(owned.entry)
            )
                owned.benchmarks.push_back(path.lexically_normal());
            else
                owned.sources.push_back(path.lexically_normal());
        };
        std::set<fs::path> visited;
        auto inspect = [&](const fs::path& candidate) {
            auto path_errors = validate_project_paths(base, { candidate });
            errors.insert(errors.end(), path_errors.begin(), path_errors.end());
            if (!path_errors.empty())
                return;
            std::error_code error;
            if (!fs::exists(base / candidate, error) && !error) {
                // Leaf referents may have a bunch rather than just foo.cpp.
                // Header discovery precedes the other conventional layers.
                if (!candidate.has_extension()
                    && fs::is_directory(
                        (base / candidate).parent_path(), error
                    )) {
                    for (const auto& item : fs::directory_iterator(
                             (base / candidate).parent_path()
                         )) {
                        const auto path = item.path().lexically_relative(base);
                        if (item.is_regular_file() && owns_path(owner, path))
                            accept(path);
                    }
                }
                return;
            }
            if (!error && fs::is_regular_file(base / candidate, error)) {
                accept(candidate);
                return;
            }
            fs::recursive_directory_iterator iterator;
            if (!error)
                iterator = fs::recursive_directory_iterator(
                    base / candidate,
                    fs::directory_options::follow_directory_symlink, error
                );
            const fs::recursive_directory_iterator end;
            while (!error && iterator != end) {
                const fs::path path = iterator->path().lexically_relative(base);
                auto entry_errors = validate_project_paths(base, { path });
                errors.insert(
                    errors.end(), entry_errors.begin(), entry_errors.end()
                );
                if (!entry_errors.empty())
                    iterator.disable_recursion_pending();
                else if (iterator->is_directory(error) && !error) {
                    const fs::path canonical
                        = fs::canonical(iterator->path(), error);
                    if (!error && !visited.insert(canonical).second)
                        iterator.disable_recursion_pending();
                } else if (!error && iterator->is_regular_file(error))
                    accept(path);
                if (!error)
                    iterator.increment(error);
            }
            if (error)
                errors.push_back(
                    "unable to inspect ownership scope " + candidate.string()
                    + ": " + error.message()
                );
        };
        for (const auto& candidate : ownership_candidates(owner))
            inspect(candidate);
        if (!owned.entry.empty())
            accept((fs::path(owner.root) / owned.entry).lexically_normal());
        for (auto* paths : { &owned.headers, &owned.sources, &owned.tests,
                             &owned.benchmarks })
            std::sort(paths->begin(), paths->end());
    }
    return errors;
}

std::vector<fs::path> owned_path_candidates(const artifact& owner) {
    if (!owner.ownership)
        return {};
    auto result = manifest_support::ownership_candidates(owner);
    if (!owner.ownership->entry.empty())
        result.push_back(
            (fs::path(owner.root) / owner.ownership->entry).lexically_normal()
        );
    return result;
}

std::vector<fs::path>
discover_qml_files(const artifact& owner, const fs::path& root) {
    if (!owner.ownership || !owner.ownership->qml)
        return {};
    const auto require_safe = [&](const fs::path& path) {
        const auto errors = validate_project_paths(root, { path });
        if (!errors.empty())
            throw std::invalid_argument(errors.front());
    };
    std::vector<fs::path> files;
    const auto& selected = owner.ownership->qml->files;
    if (!selected.empty()) {
        for (const auto& file : selected) {
            auto path = fs::path(owner.root) / file;
            require_safe(path);
            if (!fs::is_regular_file(root / path))
                throw std::invalid_argument(
                    "QML file must exist and be a regular file: "
                    + path.generic_string()
                );
            files.push_back(path);
        }
    } else {
        const auto directory = fs::path(owner.root) / "qml";
        require_safe(directory);
        if (!fs::is_directory(root / directory))
            throw std::invalid_argument(
                "QML discovery requires " + directory.generic_string()
            );
        std::set<fs::path> visited { fs::canonical(root / directory) };
        fs::recursive_directory_iterator it(
            root / directory, fs::directory_options::follow_directory_symlink
        );
        for (; it != fs::recursive_directory_iterator(); ++it) {
            const auto path = it->path().lexically_relative(root);
            require_safe(path);
            if (it->is_directory()) {
                if (!visited.insert(fs::canonical(it->path())).second)
                    it.disable_recursion_pending();
            } else if (it->is_regular_file() && path.extension() == ".qml")
                files.push_back(path);
        }
    }
    std::sort(files.begin(), files.end());
    if (files.empty())
        throw std::invalid_argument(
            "QML module must contain at least one file"
        );
    return files;
}

bool owns_path(const artifact& owner, const fs::path& path) {
    if (!owner.ownership)
        return false;
    for (const auto& scope : owned_path_candidates(owner))
        if (scope == path || manifest_support::contains_owned_path(scope, path))
            return true;
    for (const auto& scope : owner.ownership->scopes) {
        const fs::path logical(scope);
        if (logical.has_extension() || scope == ".")
            continue;
        const auto first = logical.begin()->string();
        if (first == "include" || first == "src" || first == "tests"
            || first == "benchmarks")
            continue;
        const auto reference = fs::path(owner.root) / "include" / logical;
        const bool has_reference = std::ranges::any_of(
            owner.ownership->headers, [&](fs::path header) {
                header.replace_extension();
                return header == reference;
            }
        );
        if (!has_reference)
            continue;
        for (const auto* layer : { "src", "tests", "benchmarks" }) {
            const auto stem = fs::path(owner.root) / layer / logical;
            if (path.parent_path() == stem.parent_path()
                && path.stem().string().starts_with(
                    stem.filename().string() + "_"
                ))
                return true;
        }
    }
    return false;
}

json to_json(const manifest& value) {
    json root = json::object();
    root["id"] = value.id;
    root["description"] = value.description;
    if (!value.version.empty())
        root["version"] = value.version;
    if (value.cpp_standard != default_cpp_standard)
        root["cpp_standard"] = value.cpp_standard;
    if (value.qt) {
        root["qt"] = json::object();
        if (value.qt->minimum_version != default_qt_minimum_version
            || value.qt->build_version.empty())
            root["qt"]["minimum_version"] = value.qt->minimum_version;
        if (!value.qt->build_version.empty())
            root["qt"]["build_version"] = value.qt->build_version;
    }
    root["facade"] = value.facade_entry_artifact;
    if (!value.install_artifacts.empty())
        root["install_artifacts"] = value.install_artifacts;
    if (!value.android_application_id.empty())
        root["android_application_id"] = value.android_application_id;
    if (!value.android.empty())
        root["android"] = value.android;
    if (value.install_assets)
        root["install_assets"] = true;
    root["artifacts"] = json::array();
    for (const artifact& owner : value.artifacts) {
        const bool imported = owner.packages.contains("external_project");
        json authored = json::object();
        authored["id"] = format_artifact_ref({ owner.namespace_id, owner.id });
        authored["kind"] = owner.kind;
        if (!imported && owner.kind != "interface_lib" && !owner.name.empty()
            && owner.name != owner.namespace_id + "_" + owner.id)
            authored["name"] = owner.name;
        if (owner.description != value.description)
            authored["description"] = owner.description;
        if (!imported)
            authored["root"] = owner.root;
        if (owner.ownership) {
            auto scopes = owner.ownership->scopes;
            std::erase(scopes, owner.ownership->entry);
            if (!scopes.empty())
                authored["owns"] = scopes;
            if (!owner.ownership->entry.empty()
                && owner.ownership->entry != "src/main.cpp")
                authored["entry"] = owner.ownership->entry;
        }
        if (!owner.link.empty())
            authored["dependencies"] = owner.link;
        if (!owner.optional_links.empty()) {
            authored["optional_dependencies"] = json::array();
            for (const auto& edge : owner.optional_links)
                authored["optional_dependencies"].push_back(
                    { { "artifact", edge.artifact },
                      { "feature", edge.feature } }
                );
        }
        if (!owner.packages.empty())
            authored["packages"] = owner.packages;
        if (!owner.tests.empty())
            authored["tests"] = owner.tests;
        if (!owner.benchmarks.empty())
            authored["benchmarks"] = owner.benchmarks;
        if (owner.ownership) {
            if (!owner.ownership->embed_assets.empty())
                authored["embed_assets"] = owner.ownership->embed_assets;
            if (owner.ownership->qml) {
                const auto& module = *owner.ownership->qml;
                authored["qml"]
                    = { { "uri", module.uri }, { "version", module.version } };
                if (!module.files.empty())
                    authored["qml"]["files"] = module.files;
            }
        }
        root["artifacts"].push_back(std::move(authored));
    }
    return root;
}

std::optional<artifact_ref> parse_artifact_ref(const std::string& value) {
    const std::size_t separator = value.find(':');
    if (separator == std::string::npos || separator == 0U
        || separator + 1U >= value.size()) {
        return std::nullopt;
    }
    if (value.find(':', separator + 1U) != std::string::npos) {
        return std::nullopt;
    }
    return artifact_ref {
        value.substr(0U, separator),
        value.substr(separator + 1U),
    };
}

std::string format_artifact_ref(const artifact_ref& value) {
    return value.component_id + ":" + value.artifact_id;
}

manifest resolve_features(
    const manifest& value, const string_list& enabled,
    const std::optional<artifact_ref>& requested_artifact
) {
    auto selected = enabled;
    std::sort(selected.begin(), selected.end());
    if (std::adjacent_find(selected.begin(), selected.end()) != selected.end())
        throw std::runtime_error("duplicate feature selection");
    if (value.features_resolved) {
        if (selected != value.enabled_features)
            throw std::runtime_error(
                "cannot reselect an already resolved feature graph"
            );
        return value;
    }
    std::map<std::string, const artifact*> artifacts;
    std::set<std::string> names;
    for (const auto& owner : value.artifacts) {
        const artifact& output = owner;
        artifacts.emplace(
            format_artifact_ref({ owner.namespace_id, output.id }), &output
        );
        for (const auto& edge : output.optional_links)
            names.insert(edge.feature);
    }
    if (names.empty() && selected.empty()) {
        auto result = value;
        result.features_resolved = true;
        return result;
    }
    for (const auto& name : selected)
        if (!names.contains(name))
            throw std::runtime_error("unknown feature selection: " + name);
    // An optional dependency and its private closure are not independent
    // unscoped developer roots. Any genuine mandatory/root use restores them.
    std::set<std::string> optional_closure;
    std::set<std::string> active;
    std::function<void(const std::string&, std::set<std::string>&, bool)> visit
        = [&](const auto& key, auto& seen, const bool all) {
              if (!seen.insert(key).second)
                  return;
              const auto found = artifacts.find(key);
              if (found == artifacts.end())
                  throw std::runtime_error(
                      "unresolved feature artifact: " + key
                  );
              for (const auto& link : found->second->link)
                  visit(link, seen, all);
              for (const auto& edge : found->second->optional_links)
                  if (all
                      || std::ranges::find(selected, edge.feature)
                          != selected.end())
                      visit(edge.artifact, seen, all);
          };
    for (const auto& [key, output] : artifacts)
        for (const auto& edge : output->optional_links)
            visit(edge.artifact, optional_closure, true);
    for (const auto& [key, output] : artifacts)
        if (!optional_closure.contains(key))
            visit(key, active, false);
    visit(value.facade_entry_artifact, active, false);
    for (const auto& key : value.install_artifacts)
        visit(key, active, false);
    if (requested_artifact)
        visit(format_artifact_ref(*requested_artifact), active, false);
    auto result = value;
    result.enabled_features = selected;
    result.features_resolved = true;
    std::erase_if(result.artifacts, [&](const auto& owner) {
        return !active.contains(
            format_artifact_ref({ owner.namespace_id, owner.id })
        );
    });
    for (auto& output : result.artifacts) {
        for (const auto& edge : output.optional_links)
            if (std::ranges::find(selected, edge.feature) != selected.end())
                output.link.push_back(edge.artifact);
        output.optional_links.clear();
    }
    return result;
}

} // namespace ecosystem
