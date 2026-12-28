#include "workspace/mutation.hpp"

#include "workspace/project.hpp"
#include "workspace/template_text.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace ecosystem {
namespace mutation_support {

    // The single-threaded actor has at most one active transaction; scaffold
    // writers journal through it without changing the public mutation API.
    mutation_transaction* active_transaction = nullptr;

    constexpr const char* journal_header = "ecosystem mutation journal 1";

    /// FNV-1a: a stable content identity, not a security property.
    std::string content_hash(const std::string& contents) {
        std::uint64_t hash = 14695981039346656037ULL;
        for (const char byte : contents) {
            hash ^= static_cast<unsigned char>(byte);
            hash *= 1099511628211ULL;
        }
        char text[17];
        std::snprintf(
            text, sizeof text, "%016llx", static_cast<unsigned long long>(hash)
        );
        return text;
    }

    std::string current_manifest_hash(const fs::path& root) {
        std::error_code error;
        if (!fs::exists(root / "manifest.json", error))
            return "absent";
        std::string read_error;
        const auto text = read_text_file(root / "manifest.json", &read_error);
        return read_error.empty() ? content_hash(text) : "unreadable";
    }

    fs::path topmost_missing(const fs::path& root, fs::path path) {
        fs::path result;
        std::error_code error;
        while (!path.empty() && path != root && path != path.parent_path()
               && !fs::exists(path, error)) {
            result = path;
            path = path.parent_path();
        }
        return result;
    }

    bool only_directories(const fs::path& directory) {
        std::error_code error;
        for (auto it = fs::recursive_directory_iterator(directory, error);
             !error && it != fs::recursive_directory_iterator();
             it.increment(error))
            if (!it->is_directory(error) || it->is_symlink(error))
                return false;
        return !error;
    }

    artifact*
    find_mutable_component(manifest* value, const std::string& component_id) {
        const auto* selected = find_artifact(*value, component_id);
        for (auto& item : value->artifacts)
            if (&item == selected)
                return &item;
        return nullptr;
    }

    const artifact* scaffold_owner(
        const manifest& value, const std::string& id, mutation_report& report
    ) {
        const auto* owner = find_artifact(value, id);
        if (!owner)
            report.errors.push_back("unknown component: " + id);
        else if (!owner->ownership)
            report.errors.push_back(
                "component has no authored files to scaffold: " + id
            );
        else
            return owner;
        return nullptr;
    }

    std::string normalize_module_path(std::string value) {
        value = fs::path(std::move(value)).lexically_normal().generic_string();
        if (value.rfind("./", 0U) == 0U) {
            value.erase(0U, 2U);
        }
        while (value.size() > 1U && value.back() == '/') {
            value.pop_back();
        }
        return value;
    }

    bool contains_value(
        const std::vector<std::string>& values, const std::string& candidate
    ) {
        return std::find(values.begin(), values.end(), candidate)
            != values.end();
    }

    bool starts_with(const std::string& value, const std::string& prefix) {
        return value.rfind(prefix, 0U) == 0U;
    }

    bool
    is_supported_component_template_kind(const std::string& template_kind) {
        return template_kind == "static_lib" || template_kind == "shared_lib"
            || template_kind == "interface_lib" || template_kind == "exe"
            || template_kind == "qt_app" || template_kind == "tests"
            || template_kind == "benchmarks";
    }

    bool is_library_artifact_kind(const std::string& kind) {
        return kind == "static_lib" || kind == "shared_lib"
            || kind == "interface_lib";
    }

    bool
    artifact_refs_match(const artifact_ref& left, const artifact_ref& right) {
        return left.component_id == right.component_id
            && left.artifact_id == right.artifact_id;
    }

    bool component_template_supports_default_links(
        const std::string& template_kind
    ) {
        return template_kind == "exe" || template_kind == "qt_app"
            || template_kind == "tests" || template_kind == "benchmarks";
    }

    std::string default_component_artifact_id(
        const std::string& component_id, const std::string& template_kind,
        const std::string& artifact_id
    ) {
        if (!artifact_id.empty()) {
            return artifact_id;
        }
        if (template_kind == "exe" || template_kind == "qt_app") {
            return "app";
        }
        if (template_kind == "tests") {
            return "tests";
        }
        if (template_kind == "benchmarks") {
            return "bench";
        }
        return component_id;
    }

    mutation_report write_if_missing(
        const fs::path& path, const std::string& contents,
        const bool overwrite = false
    ) {
        mutation_report report;
        std::error_code error;
        if (!overwrite && fs::exists(path, error) && !error) {
            return report;
        }
        std::string error_message;
        // Only a file this mutation creates can be rolled back.
        if (active_transaction != nullptr && !fs::exists(path, error)
            && !active_transaction->record_file(
                path, contents, &error_message
            )) {
            report.errors.push_back(error_message);
            return report;
        }
        if (!write_text_file(path, contents, &error_message)) {
            report.errors.push_back(error_message);
            return report;
        }
        report.written_files.push_back(path);
        return report;
    }

    std::optional<std::string> render_mutation_template(
        const fs::path& relative_path, const template_bindings& bindings,
        mutation_report* report
    ) {
        std::string error_message;
        std::string contents
            = render_text_template(relative_path, bindings, &error_message);
        if (!error_message.empty()) {
            report->errors.push_back(error_message);
            return std::nullopt;
        }
        return contents;
    }

    std::optional<std::string> render_mutation_template(
        const fs::path& relative_path, const template_bindings& bindings,
        string_list* errors
    ) {
        std::string error_message;
        std::string contents
            = render_text_template(relative_path, bindings, &error_message);
        if (!error_message.empty()) {
            errors->push_back(error_message);
            return std::nullopt;
        }
        return contents;
    }

    void
    append_report(mutation_report* destination, const mutation_report& source) {
        destination->written_files.insert(
            destination->written_files.end(), source.written_files.begin(),
            source.written_files.end()
        );
        destination->errors.insert(
            destination->errors.end(), source.errors.begin(),
            source.errors.end()
        );
    }

    struct scaffold_file {
        fs::path path;
        std::string contents;
    };

    bool check_scaffold_destination(
        const fs::path& path, fs::file_type expected, mutation_report* report
    ) {
        std::error_code error;
        const auto status = fs::status(path, error);
        if (error == std::errc::no_such_file_or_directory
            || (!error
                && (status.type() == fs::file_type::not_found
                    || status.type() == expected)))
            return true;
        const auto reason = expected == fs::file_type::directory
            ? "expected a directory"
            : "expected a regular file";
        report->errors.push_back(
            "invalid scaffold destination " + path.string() + ": "
            + (error ? error.message() : reason)
        );
        return false;
    }

    bool preflight_scaffold(
        const fs::path& project_root, const std::vector<scaffold_file>& files,
        mutation_report* report
    ) {
        std::vector<fs::path> paths;
        paths.reserve(files.size());
        for (const auto& file : files)
            paths.push_back(file.path.lexically_relative(project_root));
        auto errors = validate_project_paths(project_root, paths);
        report->errors.insert(
            report->errors.end(), errors.begin(), errors.end()
        );
        if (!errors.empty())
            return false;
        for (const auto& file : files)
            if (!check_scaffold_destination(
                    file.path, fs::file_type::regular, report
                ))
                return false;
        return true;
    }

    void extend_owned_scope(
        artifact* owner, const fs::path& project_root,
        const std::vector<scaffold_file>& files
    ) {
        if (!owner->ownership)
            return;
        for (const auto& file : files) {
            const auto relative
                = file.path
                      .lexically_relative(
                          component_root_path(project_root, *owner)
                      )
                      .generic_string();
            if (!contains_value(owner->ownership->scopes, relative))
                owner->ownership->scopes.push_back(relative);
        }
    }

    void commit_scaffold_model(
        manifest* value, manifest& candidate, const fs::path& root,
        mutation_report* report
    ) {
        if (!report->errors.empty())
            return;
        report->errors = discover_owned_files(&candidate, root);
        if (report->errors.empty()) {
            *value = std::move(candidate);
            report->changed_manifest = true;
        }
    }

    void write_scaffold_files(
        const std::vector<scaffold_file>& scaffold_files,
        mutation_report* report
    ) {
        for (const scaffold_file& file_value : scaffold_files) {
            if (!report->errors.empty())
                return;
            append_report(
                report, write_if_missing(file_value.path, file_value.contents)
            );
        }
    }

    std::vector<scaffold_file> prepare_module_scaffold_files(
        const fs::path& project_root, const artifact& component_value,
        const std::string& module_path, string_list* errors
    ) {
        std::vector<scaffold_file> scaffold_files;
        const fs::path root
            = component_root_path(project_root, component_value);
        if (const std::optional<std::string> header_contents
            = render_mutation_template("mutation/header.hpp.tpl", {}, errors);
            header_contents.has_value()) {
            scaffold_files.push_back(
                scaffold_file { root / "include" / (module_path + ".hpp"),
                                *header_contents }
            );
        }
        if (const std::optional<std::string> source_contents
            = render_mutation_template(
                "mutation/source.cpp.tpl", { { "module_path", module_path } },
                errors
            );
            source_contents.has_value()) {
            scaffold_files.push_back(
                scaffold_file { root / "src" / (module_path + ".cpp"),
                                *source_contents }
            );
        }
        return scaffold_files;
    }

    mutation_report scaffold_module_files(
        const fs::path& project_root, const artifact& component_value,
        const std::string& module_path
    ) {
        mutation_report report;
        const std::vector<scaffold_file> scaffold_files
            = prepare_module_scaffold_files(
                project_root, component_value, module_path, &report.errors
            );
        if (!report.errors.empty()) {
            return report;
        }
        if (!preflight_scaffold(project_root, scaffold_files, &report))
            return report;
        write_scaffold_files(scaffold_files, &report);
        return report;
    }

    void
    ensure_component_layout(const fs::path& root, mutation_report* report) {
        const std::vector<fs::path> directories {
            root / "include",
            root / "src",
            root / "tests",
            root / "benchmarks",
        };
        for (const auto& path : directories)
            if (!check_scaffold_destination(
                    path, fs::file_type::directory, report
                ))
                return;
        for (const fs::path& path : directories) {
            std::error_code error;
            std::string journal_error;
            if (active_transaction != nullptr
                && !active_transaction->record_directory(
                    path, &journal_error
                )) {
                report->errors.push_back(journal_error);
                return;
            }
            fs::create_directories(path, error);
            if (error) {
                report->errors.push_back(
                    "unable to create directory " + path.generic_string() + ": "
                    + error.message()
                );
                return;
            }
        }
    }

    fs::path resolve_source_only_path(
        const fs::path& component_root, const std::string& unit_id
    ) {
        if (starts_with(unit_id, "tests/")) {
            return component_root / "tests" / (unit_id.substr(6U) + ".cpp");
        }
        if (starts_with(unit_id, "benchmarks/")) {
            return component_root / "benchmarks"
                / (unit_id.substr(11U) + ".cpp");
        }
        if (starts_with(unit_id, "src/")) {
            return component_root / (unit_id + ".cpp");
        }
        return component_root / "src" / (unit_id + ".cpp");
    }

    fs::path resolve_header_path(
        const fs::path& component_root, const std::string& unit_id,
        const std::string& extension
    ) {
        if (starts_with(unit_id, "tests/")) {
            return component_root / "tests" / (unit_id.substr(6U) + extension);
        }
        if (starts_with(unit_id, "benchmarks/")) {
            return component_root / "benchmarks"
                / (unit_id.substr(11U) + extension);
        }
        if (starts_with(unit_id, "include/")) {
            return component_root / (unit_id + extension);
        }
        return component_root / "include" / (unit_id + extension);
    }

    std::vector<fs::path> file_unit_paths(
        const fs::path& component_root, const std::string& unit_id,
        const std::string& kind
    ) {
        if (kind == "header_only") {
            return { resolve_header_path(component_root, unit_id, ".hpp") };
        }
        if (kind == "header_only_h") {
            return { resolve_header_path(component_root, unit_id, ".h") };
        }
        if (kind == "header_template_impl") {
            return {
                resolve_header_path(component_root, unit_id, ".hpp"),
                resolve_header_path(component_root, unit_id, ".tpp"),
            };
        }
        if (kind == "source_only") {
            return { resolve_source_only_path(component_root, unit_id) };
        }
        if (kind == "source_pair_h") {
            return {
                resolve_header_path(component_root, unit_id, ".h"),
                resolve_source_only_path(component_root, unit_id),
            };
        }
        return {};
    }

    std::optional<std::string> file_unit_contents(
        const std::string& unit_id, const std::string& kind,
        const fs::path& path, string_list* errors
    ) {
        const std::string extension = path.extension().generic_string();
        if (extension == ".hpp" || extension == ".h") {
            if (kind == "header_template_impl") {
                return render_mutation_template(
                    "mutation/header_template_impl.hpp.tpl",
                    { { "unit_id",
                        fs::path(unit_id).filename().generic_string() } },
                    errors
                );
            }
            return render_mutation_template(
                "mutation/header.hpp.tpl", {}, errors
            );
        }
        if (extension == ".tpp") {
            return std::string();
        }
        if (kind == "source_pair_h") {
            return render_mutation_template(
                "mutation/source_pair.cpp.tpl", { { "unit_id", unit_id } },
                errors
            );
        }
        return render_mutation_template(
            "mutation/source_only.cpp.tpl", { { "unit_id", unit_id } }, errors
        );
    }

    bool
    artifact_ref_is_library(const manifest& value, const artifact_ref& ref) {
        const artifact* artifact_value
            = find_artifact(value, format_artifact_ref(ref));
        return artifact_value != nullptr
            && is_library_artifact_kind(artifact_value->kind);
    }

    void append_unique_artifact_ref(
        std::vector<artifact_ref>* refs, const artifact_ref& candidate
    ) {
        for (const artifact_ref& ref : *refs) {
            if (artifact_refs_match(ref, candidate)) {
                return;
            }
        }
        refs->push_back(candidate);
    }

    std::vector<artifact_ref> direct_library_artifact_links(
        const manifest& value, const artifact& value_
    ) {
        std::vector<artifact_ref> refs;
        for (const std::string& link : value_.link) {
            const std::optional<artifact_ref> ref = parse_artifact_ref(link);
            if (!ref.has_value() || !artifact_ref_is_library(value, *ref)) {
                continue;
            }
            append_unique_artifact_ref(&refs, *ref);
        }
        return refs;
    }

    std::vector<artifact_ref> library_artifact_refs(const manifest& value) {
        std::vector<artifact_ref> refs;
        for (const artifact& component_value : value.artifacts) {
            {
                const artifact& artifact_value = component_value;
                if (!is_library_artifact_kind(artifact_value.kind)) {
                    continue;
                }
                refs.push_back(
                    artifact_ref { component_value.namespace_id,
                                   artifact_value.id }
                );
            }
        }
        return refs;
    }

    string_list format_artifact_links(const std::vector<artifact_ref>& refs) {
        string_list links;
        for (const artifact_ref& ref : refs) {
            links.push_back(format_artifact_ref(ref));
        }
        return links;
    }

    void collect_library_artifact_closure(
        const manifest& value, const artifact_ref& ref,
        std::vector<artifact_ref>* refs, string_list* seen_refs
    ) {
        if (!artifact_ref_is_library(value, ref)) {
            return;
        }
        const std::string formatted_ref = format_artifact_ref(ref);
        if (contains_value(*seen_refs, formatted_ref)) {
            return;
        }
        seen_refs->push_back(formatted_ref);
        refs->push_back(ref);

        const artifact* artifact_value
            = find_artifact(value, format_artifact_ref(ref));
        if (artifact_value == nullptr) {
            return;
        }
        for (const artifact_ref& linked_ref :
             direct_library_artifact_links(value, *artifact_value)) {
            collect_library_artifact_closure(
                value, linked_ref, refs, seen_refs
            );
        }
    }

    std::vector<artifact_ref>
    facade_default_library_artifact_refs(const manifest& value) {
        const std::optional<artifact_ref> facade_ref
            = parse_artifact_ref(value.facade_entry_artifact);
        if (!facade_ref.has_value()) {
            return {};
        }

        const artifact* facade_artifact
            = find_artifact(value, format_artifact_ref(*facade_ref));
        if (!facade_artifact)
            return {};
        const auto start_refs
            = direct_library_artifact_links(value, *facade_artifact);

        std::vector<artifact_ref> refs;
        string_list seen_refs;
        for (const artifact_ref& ref : start_refs) {
            collect_library_artifact_closure(value, ref, &refs, &seen_refs);
        }
        return refs;
    }

    string_list default_component_artifact_links(
        const manifest& value, const std::string& template_kind
    ) {
        if (!component_template_supports_default_links(template_kind)) {
            return {};
        }
        const std::vector<artifact_ref> facade_refs
            = facade_default_library_artifact_refs(value);
        if (!facade_refs.empty()) {
            return format_artifact_links(facade_refs);
        }

        const std::vector<artifact_ref> refs = library_artifact_refs(value);
        if (refs.size() == 1U) {
            return { format_artifact_ref(refs.front()) };
        }
        return {};
    }

    string_list validate_artifact_links(
        const manifest& value, const std::vector<artifact_ref>& artifact_links
    ) {
        string_list errors;
        std::vector<std::string> seen_links;
        for (const artifact_ref& ref : artifact_links) {
            const std::string formatted_ref = format_artifact_ref(ref);
            if (contains_value(seen_links, formatted_ref)) {
                errors.push_back("duplicate artifact link: " + formatted_ref);
                continue;
            }
            seen_links.push_back(formatted_ref);

            const artifact* component_value
                = find_artifact(value, format_artifact_ref(ref));
            if (component_value == nullptr)
                errors.push_back("unknown linked artifact: " + formatted_ref);
        }
        return errors;
    }

    struct component_template_value {
        std::string description;
        std::string artifact_kind;
        json stack = json::object();
        json tests = json::object();
        json benchmarks = json::object();
        std::vector<scaffold_file> scaffold_files;
    };

    std::optional<component_template_value> make_component_template(
        const fs::path& project_root, const std::string& component_id,
        const std::string& template_kind, bool qt_domain, string_list* errors
    ) {
        component_template_value template_value;
        template_value.artifact_kind = template_kind;

        if (template_kind == "static_lib") {
            template_value.description
                = component_id + " static library component.";
            if (const std::optional<std::string> header_contents
                = render_mutation_template(
                    "mutation/header.hpp.tpl", {}, errors
                );
                header_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "include"
                          / (component_id + ".hpp"),
                      *header_contents }
                );
            }
            if (const std::optional<std::string> source_contents
                = render_mutation_template(
                    "mutation/source.cpp.tpl",
                    { { "module_path", component_id } }, errors
                );
                source_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "src"
                          / (component_id + ".cpp"),
                      *source_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "shared_lib") {
            template_value.description
                = component_id + " shared library component.";
            template_value.artifact_kind = "shared_lib";
            if (const std::optional<std::string> header_contents
                = render_mutation_template(
                    "mutation/header.hpp.tpl", {}, errors
                );
                header_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "include"
                          / (component_id + ".hpp"),
                      *header_contents }
                );
            }
            if (const std::optional<std::string> source_contents
                = render_mutation_template(
                    "mutation/source.cpp.tpl",
                    { { "module_path", component_id } }, errors
                );
                source_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "src"
                          / (component_id + ".cpp"),
                      *source_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "interface_lib") {
            template_value.description
                = component_id + " interface library component.";
            template_value.artifact_kind = "interface_lib";
            if (const std::optional<std::string> header_contents
                = render_mutation_template(
                    "mutation/header.hpp.tpl", {}, errors
                );
                header_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "include"
                          / (component_id + ".hpp"),
                      *header_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "exe") {
            template_value.description
                = component_id + " executable component.";
            template_value.artifact_kind = "exe";
            if (const std::optional<std::string> main_contents
                = render_mutation_template("mutation/main.cpp.tpl", {}, errors);
                main_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "src/main.cpp",
                      *main_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "qt_app") {
            template_value.description
                = component_id + " Qt application component.";
            template_value.artifact_kind = "qt_app";
            template_value.stack = json::object(
                { { "qt", json::array({ "Core", "Gui", "Widgets" }) } }
            );
            if (const std::optional<std::string> main_contents
                = render_mutation_template(
                    "mutation/qt_main.cpp.tpl", {}, errors
                );
                main_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "src/main.cpp",
                      *main_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "tests") {
            template_value.description = component_id + " test component.";
            template_value.artifact_kind = "exe";
            template_value.tests
                = json::object({ { qt_domain ? "qttest" : "gtest", true } });
            if (qt_domain)
                template_value.stack
                    = { { "qt", json::array({ "Core", "Test" }) } };
            if (const std::optional<std::string> main_contents
                = render_mutation_template(
                    qt_domain ? "mutation/qttest_main.cpp.tpl"
                              : "mutation/gtest_main.cpp.tpl",
                    {}, errors
                );
                main_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "tests/test_main.cpp",
                      *main_contents }
                );
            }
            return template_value;
        }

        if (template_kind == "benchmarks") {
            template_value.description = component_id + " benchmark component.";
            template_value.artifact_kind = "exe";
            template_value.benchmarks
                = json::object({ { "google_benchmark", true } });
            if (const std::optional<std::string> main_contents
                = render_mutation_template(
                    "mutation/benchmark_main.cpp.tpl", {}, errors
                );
                main_contents.has_value()) {
                template_value.scaffold_files.push_back(
                    { project_root / component_id / "benchmarks/bench_main.cpp",
                      *main_contents }
                );
            }
            return template_value;
        }

        return std::nullopt;
    }

    mutation_report scaffold_component_files(
        const fs::path& project_root, const artifact& component_value,
        const component_template_value& template_value
    ) {
        mutation_report report;
        const fs::path root
            = component_root_path(project_root, component_value);
        ensure_component_layout(root, &report);
        write_scaffold_files(template_value.scaffold_files, &report);
        return report;
    }

} // namespace mutation_support

using namespace mutation_support;

mutation_transaction::mutation_transaction(
    const std::filesystem::path& project_root
)
    : root_(project_root) {
    errors_ = validate_local_output_paths(
        root_, { "mutation.lock", "mutation.journal" }
    );
    if (!errors_.empty())
        return;
    const auto state = local_state_dir(root_);
    std::error_code error;
    fs::create_directories(state, error);
    const auto lock_path = state / "mutation.lock";
    lock_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_ < 0 || ::flock(lock_, LOCK_EX | LOCK_NB) != 0) {
        errors_.push_back(
            errno == EWOULDBLOCK
                ? "another mutation of this project is in progress: "
                    + lock_path.string()
                : "unable to lock " + lock_path.string()
        );
        return;
    }
    manifest_hash_ = current_manifest_hash(root_);
    const auto journal = state / "mutation.journal";
    if (fs::exists(journal, error)) {
        std::string read_error;
        std::istringstream text(read_text_file(journal, &read_error));
        std::string line;
        std::string saved_manifest;
        std::vector<entry> interrupted;
        bool valid = read_error.empty() && std::getline(text, line)
            && line == journal_header;
        while (valid && std::getline(text, line)) {
            std::vector<std::string> fields;
            std::istringstream row(line);
            for (std::string field; std::getline(row, field, '\t');)
                fields.push_back(field);
            if (fields.size() == 2U && fields[0] == "manifest")
                saved_manifest = fields[1];
            else if (fields.size() >= 3U && fields[0] == "file")
                interrupted.push_back(
                    { fields[1], fields[2],
                      fields.size() > 3U ? fields[3] : std::string() }
                );
            else if (fields.size() == 2U && fields[0] == "dir")
                interrupted.push_back({ {}, fields[1], {} });
            else
                valid = false;
        }
        if (!valid || saved_manifest.empty()) {
            errors_.push_back(
                "unreadable mutation journal; inspect and remove it: "
                + journal.string()
            );
            return;
        }
        if (saved_manifest == manifest_hash_) {
            recovered_ = undo(interrupted);
        } else {
            // The interrupted mutation saved its manifest: its files belong
            // to the committed model.
            for (const auto& item : interrupted)
                recovered_.push_back(
                    "kept " + item.path.generic_string()
                    + ": its manifest change was saved"
                );
        }
        fs::remove(journal, error);
        if (error)
            errors_.push_back(
                "unable to remove " + journal.string() + ": " + error.message()
            );
    }
    if (errors_.empty())
        active_transaction = this;
}

mutation_transaction::~mutation_transaction() {
    if (active_transaction == this)
        active_transaction = nullptr;
    if (lock_ >= 0)
        ::close(lock_);
}

bool mutation_transaction::manifest_unchanged() const {
    return current_manifest_hash(root_) == manifest_hash_;
}

bool mutation_transaction::save_journal(std::string* error_message) const {
    std::string text
        = std::string(journal_header) + "\nmanifest\t" + manifest_hash_ + "\n";
    for (const auto& item : entries_)
        text += item.hash.empty()
            ? "dir\t" + item.path.generic_string() + "\n"
            : "file\t" + item.hash + "\t" + item.path.generic_string() + "\t"
                + item.created_directory.generic_string() + "\n";
    return write_text_file(
        local_state_dir(root_) / "mutation.journal", text, error_message
    );
}

bool mutation_transaction::record_file(
    const fs::path& path, const std::string& contents,
    std::string* error_message
) {
    const auto directory = topmost_missing(root_, path.parent_path());
    entries_.push_back(
        { content_hash(contents), path.lexically_relative(root_),
          directory.empty() ? fs::path() : directory.lexically_relative(root_) }
    );
    return save_journal(error_message);
}

bool mutation_transaction::record_directory(
    const fs::path& path, std::string* error_message
) {
    const auto directory = topmost_missing(root_, path);
    if (directory.empty())
        return true;
    entries_.push_back({ {}, directory.lexically_relative(root_), {} });
    return save_journal(error_message);
}

string_list
mutation_transaction::undo(const std::vector<entry>& entries) const {
    string_list messages;
    std::vector<fs::path> directories;
    for (auto item = entries.rbegin(); item != entries.rend(); ++item) {
        if (item->hash.empty()) {
            directories.push_back(item->path);
            continue;
        }
        if (!item->created_directory.empty())
            directories.push_back(item->created_directory);
        const auto path = root_ / item->path;
        std::error_code error;
        if (!fs::is_regular_file(path, error))
            continue;
        std::string read_error;
        const auto contents = read_text_file(path, &read_error);
        if (!read_error.empty() || content_hash(contents) != item->hash) {
            messages.push_back(
                "kept " + item->path.generic_string()
                + ": changed after it was written"
            );
            continue;
        }
        fs::remove(path, error);
        messages.push_back(
            error ? "unable to remove " + item->path.generic_string() + ": "
                    + error.message()
                  : "rolled back " + item->path.generic_string()
        );
    }
    // A created directory goes only when nothing but directories remain.
    for (const auto& directory : directories) {
        const auto path = root_ / directory;
        std::error_code error;
        if (!fs::is_directory(path, error) || fs::is_symlink(path, error)
            || !only_directories(path))
            continue;
        fs::remove_all(path, error);
        if (!error)
            messages.push_back(
                "rolled back " + directory.generic_string() + "/"
            );
    }
    return messages;
}

string_list mutation_transaction::rollback() {
    auto messages = undo(entries_);
    entries_.clear();
    std::error_code error;
    fs::remove(local_state_dir(root_) / "mutation.journal", error);
    return messages;
}

bool mutation_transaction::commit(std::string* error_message) {
    entries_.clear();
    std::error_code error;
    fs::remove(local_state_dir(root_) / "mutation.journal", error);
    if (error) {
        *error_message
            = "unable to remove the mutation journal: " + error.message();
        return false;
    }
    return true;
}

mutation_report add_component(
    const fs::path& project_root, manifest* value,
    const std::string& component_id
) {
    return add_component(
        project_root, value, component_id, add_component_options {}
    );
}

mutation_report add_component(
    const fs::path& project_root, manifest* value,
    const std::string& component_id, const std::string& template_kind
) {
    add_component_options options;
    options.template_kind = template_kind;
    return add_component(project_root, value, component_id, options);
}

mutation_report add_component(
    const fs::path& project_root, manifest* value,
    const std::string& component_id, const add_component_options& options
) {
    mutation_report report;
    const std::string template_kind = options.template_kind.empty()
        ? std::string("static_lib")
        : options.template_kind;
    if (component_id.empty()) {
        report.errors.emplace_back("artifact id must not be empty");
        return report;
    }
    if (find_artifact(*value, component_id) != nullptr) {
        report.errors.push_back("artifact already exists: " + component_id);
        return report;
    }
    if (!is_supported_component_template_kind(template_kind)) {
        report.errors.push_back("unsupported artifact kind: " + template_kind);
        return report;
    }
    const string_list artifact_link_errors
        = validate_artifact_links(*value, options.artifact_links);
    report.errors.insert(
        report.errors.end(), artifact_link_errors.begin(),
        artifact_link_errors.end()
    );
    if (!report.errors.empty()) {
        return report;
    }

    const auto links = options.artifact_links.empty()
        ? default_component_artifact_links(*value, template_kind)
        : format_artifact_links(options.artifact_links);
    fs::path domain;
    if (uses_source_domains(*value)) {
        const bool needs_qt
            = template_kind == "qt_app"
            || std::ranges::any_of(links, [&](const std::string& ref) {
                   const auto* target = find_artifact(*value, ref);
                   return target && source_block(*target) == "qt";
               });
        domain = needs_qt ? "qt" : "google";
    }
    const std::optional<component_template_value> template_value
        = make_component_template(
            project_root / domain, component_id, template_kind, domain == "qt",
            &report.errors
        );
    if (!report.errors.empty()) {
        return report;
    }
    if (!template_value.has_value()) {
        report.errors.push_back("unsupported artifact kind: " + template_kind);
        return report;
    }

    artifact component_value;
    component_value.namespace_id = component_id;
    component_value.description = template_value->description;
    component_value.root = (domain / component_id).generic_string();
    component_value.packages = template_value->stack;
    component_value.tests = template_value->tests;
    component_value.benchmarks = template_value->benchmarks;
    component_value.id = default_component_artifact_id(
        component_id, template_kind, options.artifact_id
    );
    component_value.kind = template_value->artifact_kind;
    component_value.name = {};
    component_value.link = links;
    component_value.ownership.emplace();
    if (is_library_artifact_kind(component_value.kind)) {
        component_value.ownership->scopes = { component_id };
    } else {
        component_value.ownership->entry
            = template_value->scaffold_files.front()
                  .path
                  .lexically_relative(
                      component_root_path(project_root, component_value)
                  )
                  .generic_string();
    }
    manifest candidate = *value;
    candidate.artifacts.push_back(component_value);
    report.errors = validate_manifest_paths(candidate, project_root);
    if (report.errors.empty())
        report.errors = discover_owned_files(&candidate, project_root);
    if (!report.errors.empty()) {
        return report;
    }
    if (!preflight_scaffold(
            project_root, template_value->scaffold_files, &report
        ))
        return report;
    append_report(
        &report,
        scaffold_component_files(project_root, component_value, *template_value)
    );
    commit_scaffold_model(value, candidate, project_root, &report);
    return report;
}

mutation_report add_module(
    const fs::path& project_root, manifest* value,
    const std::string& component_id, const std::string& module_path
) {
    mutation_report report;
    const auto* component_value = scaffold_owner(*value, component_id, report);
    if (!component_value)
        return report;

    const std::string normalized_module_path
        = normalize_module_path(module_path);
    if (normalized_module_path.empty() || normalized_module_path == ".") {
        report.errors.emplace_back("module path must not be empty");
        return report;
    }
    if (contains_value(
            component_value->ownership->scopes, normalized_module_path
        )) {
        report.errors.push_back(
            "module already exists: " + normalized_module_path
        );
        return report;
    }

    const std::vector<scaffold_file> scaffold_files
        = prepare_module_scaffold_files(
            project_root, *component_value, normalized_module_path,
            &report.errors
        );
    if (!report.errors.empty()
        || !preflight_scaffold(project_root, scaffold_files, &report))
        return report;
    manifest candidate = *value;
    auto* candidate_owner = find_mutable_component(&candidate, component_id);
    candidate_owner->ownership->scopes.push_back(normalized_module_path);
    report.errors = validate_manifest_paths(candidate, project_root);
    if (report.errors.empty())
        report.errors = discover_owned_files(&candidate, project_root);
    if (!report.errors.empty())
        return report;
    write_scaffold_files(scaffold_files, &report);
    commit_scaffold_model(value, candidate, project_root, &report);
    return report;
}

mutation_report add_files(
    const fs::path& project_root, const manifest& value,
    const std::string& component_id, const std::string& module_path
) {
    mutation_report report;
    report.errors = validate_manifest_paths(value, project_root);
    if (!report.errors.empty()) {
        return report;
    }
    const auto* component_value = scaffold_owner(value, component_id, report);
    if (!component_value)
        return report;

    const std::string normalized_module_path
        = normalize_module_path(module_path);
    bool declared = false;
    if (component_value->ownership)
        for (const auto& scope : component_value->ownership->scopes) {
            declared = declared || scope == "."
                || scope == normalized_module_path
                || normalized_module_path.starts_with(scope + "/")
                || scope == "include/" + normalized_module_path + ".hpp"
                || scope == "src/" + normalized_module_path + ".cpp";
        }
    if (!declared) {
        report.errors.push_back(
            "module is not declared in manifest: " + normalized_module_path
        );
        return report;
    }

    append_report(
        &report,
        scaffold_module_files(
            project_root, *component_value, normalized_module_path
        )
    );
    return report;
}

mutation_report add_file_unit(
    const fs::path& project_root, manifest* value,
    const std::string& component_id, const std::string& unit_id,
    const std::string& kind
) {
    mutation_report report;
    const auto* component_value = scaffold_owner(*value, component_id, report);
    if (!component_value)
        return report;

    if (kind != "header_only" && kind != "header_only_h"
        && kind != "header_template_impl" && kind != "source_only"
        && kind != "source_pair_h") {
        report.errors.push_back("unsupported file-unit kind: " + kind);
        return report;
    }

    const std::string normalized_unit_id = normalize_module_path(unit_id);

    const fs::path component_root
        = component_root_path(project_root, *component_value);
    std::vector<scaffold_file> scaffold_files;
    for (const fs::path& path :
         file_unit_paths(component_root, normalized_unit_id, kind)) {
        const std::optional<std::string> contents = file_unit_contents(
            normalized_unit_id, kind, path, &report.errors
        );
        if (!contents.has_value()) {
            return report;
        }
        scaffold_files.push_back(scaffold_file { path, *contents });
    }
    if (!preflight_scaffold(project_root, scaffold_files, &report))
        return report;
    manifest candidate = *value;
    auto* candidate_owner = find_mutable_component(&candidate, component_id);
    extend_owned_scope(candidate_owner, project_root, scaffold_files);
    report.errors = validate_manifest_paths(candidate, project_root);
    if (report.errors.empty())
        report.errors = discover_owned_files(&candidate, project_root);
    if (!report.errors.empty())
        return report;
    write_scaffold_files(scaffold_files, &report);
    commit_scaffold_model(value, candidate, project_root, &report);
    return report;
}

mutation_report
set_facade_entry(manifest* value, const artifact_ref& entry_ref) {
    mutation_report report;
    const artifact* component_value
        = find_artifact(*value, format_artifact_ref(entry_ref));
    if (component_value == nullptr) {
        report.errors.push_back(
            "unknown artifact in facade entry: " + entry_ref.component_id
        );
        return report;
    }
    if (component_value->kind != "exe" && component_value->kind != "qt_app") {
        report.errors.emplace_back(
            "project facade must be a runnable executable demonstration"
        );
        return report;
    }
    value->facade_entry_artifact = format_artifact_ref(entry_ref);
    report.changed_manifest = true;
    return report;
}

} // namespace ecosystem
