#include "workspace/sync.hpp"
#include "packages/package_registry.hpp"
#include "workspace/assets.hpp"

#include "packages/package_summary.hpp"
#include "packages/package_surface.hpp"
#include "workspace/project.hpp"
#include "workspace/source_dependencies.hpp"
#include "workspace/template_text.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace ecosystem {
namespace sync_support {

    std::string to_upper_identifier(std::string value) {
        std::replace(value.begin(), value.end(), '-', '_');
        std::replace(value.begin(), value.end(), '/', '_');
        for (char& character : value) {
            character = static_cast<char>(
                std::toupper(static_cast<unsigned char>(character))
            );
        }
        return value;
    }

    std::string
    component_prefix(const manifest& project, const artifact& owner) {
        return to_upper_identifier(
            project.id + "_" + owner.namespace_id
            + (owner.ownership ? "_" + owner.id : "")
        );
    }

    std::string
    relative_path_string(const fs::path& project_root, const fs::path& path) {
        const fs::path relative = path.lexically_relative(project_root);
        if (!relative.empty()) {
            return relative.generic_string();
        }
        return path.generic_string();
    }

    void append_unique_paths(
        std::vector<fs::path>* destination, const std::vector<fs::path>& source
    ) {
        std::set<std::string> seen;
        for (const fs::path& path : *destination) {
            seen.insert(path.lexically_normal().generic_string());
        }
        for (const fs::path& path : source) {
            if (seen.insert(path.lexically_normal().generic_string()).second) {
                destination->push_back(path);
            }
        }
    }

    void emit_line(
        std::ostringstream& stream, const std::string& indent,
        const std::string& line
    ) {
        stream << indent << line << "\n";
    }

    void append_paths(
        std::ostringstream& stream, const std::string& variable_name,
        const std::vector<fs::path>& paths, const fs::path& project_root,
        const std::string& source_root_expression
    ) {
        std::ostringstream path_block;
        for (const fs::path& path : paths) {
            path_block << "        " << source_root_expression << "/"
                       << relative_path_string(project_root, path) << "\n";
        }

        std::string error_message;
        const std::string block = render_text_template(
            "cmake/path_set_block.tpl",
            {
                { "variable_name", variable_name },
                { "paths_block", path_block.str() },
            },
            &error_message
        );
        if (!error_message.empty()) {
            stream << "# " << error_message << "\n\n";
            return;
        }
        stream << block;
    }

    bool json_flag_enabled(const json& object, const std::string& key) {
        return object.contains(key) && object.at(key).is_boolean()
            && object.at(key).get<bool>();
    }

    bool is_library_kind(const std::string& kind) {
        return kind == "static_lib" || kind == "shared_lib"
            || kind == "interface_lib";
    }

    bool is_runnable_kind(const std::string& kind) {
        return kind == "exe" || kind == "qt_app";
    }

    bool artifact_is_runnable(const artifact& artifact_value) {
        return is_runnable_kind(artifact_value.kind);
    }

    bool
    install_surface_is_library_first(const artifact* entry_artifact_value) {
        return entry_artifact_value != nullptr
            && is_library_kind(entry_artifact_value->kind);
    }

    bool artifact_participates_in_install_surface(
        const artifact& artifact_value, const bool is_entry_artifact,
        const bool library_first_surface
    ) {
        if (is_entry_artifact) {
            return true;
        }
        if (artifact_value.kind == "shared_lib") {
            return true;
        }
        return library_first_surface && is_library_kind(artifact_value.kind);
    }

    bool artifact_installs_target_file(
        const artifact& artifact_value, const bool is_entry_artifact,
        const bool library_first_surface
    ) {
        return artifact_participates_in_install_surface(
                   artifact_value, is_entry_artifact, library_first_surface
               )
            && artifact_value.kind != "interface_lib";
    }

    bool artifact_installs_public_headers(
        const artifact& artifact_value, const bool is_entry_artifact,
        const bool library_first_surface
    ) {
        return artifact_participates_in_install_surface(
                   artifact_value, is_entry_artifact, library_first_surface
               )
            && is_library_kind(artifact_value.kind);
    }

    std::vector<fs::path> component_core_sources(
        const fs::path& project_root, const artifact& component_value
    ) {
        std::vector<fs::path> files
            = component_module_sources(project_root, component_value);
        return files;
    }

    std::vector<fs::path> component_runtime_sources(
        const fs::path& project_root, const artifact& component_value
    ) {
        std::vector<fs::path> files
            = component_core_sources(project_root, component_value);
        append_unique_paths(
            &files, component_runtime_only_files(project_root, component_value)
        );
        return files;
    }

    std::vector<fs::path> component_public_headers(
        const fs::path& project_root, const artifact& component_value,
        const bool include_checks = false
    ) {
        std::vector<fs::path> files
            = component_module_headers(project_root, component_value);
        if (!include_checks && !component_is_test_only(component_value)
            && !component_is_benchmark_only(component_value)) {
            const auto root
                = component_root_path(project_root, component_value);
            std::erase_if(files, [&](const auto& path) {
                const auto relative = path.lexically_relative(root);
                return !relative.empty()
                    && (*relative.begin() == "tests"
                        || *relative.begin() == "benchmarks");
            });
        }
        return files;
    }

    // Both halves of a public template belong to the same library. Other
    // implementation fragments under src/ stay private.
    std::map<const artifact*, std::set<fs::path>> public_template_companions(
        const fs::path& project_root,
        const std::vector<const artifact*>& components
    ) {
        std::map<const artifact*, std::set<fs::path>> companions;
        for (const auto* owner : components) {
            if (!owner->ownership || !is_library_kind(owner->kind))
                continue;
            const auto include_root
                = (fs::path(owner->root) / "include").lexically_normal();
            const auto source_root
                = (fs::path(owner->root) / "src").lexically_normal();
            std::set<fs::path> declarations;
            for (const auto& header : owner->ownership->headers) {
                auto key = header.lexically_relative(include_root);
                if (!key.empty() && *key.begin() != ".."
                    && key.extension() != ".tpp")
                    declarations.insert(key.replace_extension(".tpp"));
            }
            for (const auto& header : owner->ownership->headers) {
                if (header.extension() != ".tpp")
                    continue;
                const auto key = header.lexically_relative(source_root);
                if (!declarations.contains(key))
                    continue;
                if (fs::exists(
                        fs::symlink_status(project_root / include_root / key)
                    ))
                    throw template_render_error(
                        "ambiguous public template companion: "
                        + key.generic_string()
                    );
                if (key.generic_string().find_first_of(";[]\\\"$\n\r")
                    != std::string::npos)
                    throw template_render_error(
                        "template companion cannot be represented as a CMake "
                        "include path: "
                        + key.generic_string()
                    );
                companions[owner].insert(key);
            }
        }
        return companions;
    }

    std::vector<fs::path> component_qml_files(
        const fs::path& project_root, const artifact& component_value
    ) {
        std::vector<fs::path> files;
        if (!component_value.ownership
            || !component_value.ownership->qml.has_value()) {
            return files;
        }
        for (const auto& file :
             discover_qml_files(component_value, project_root))
            files.push_back((project_root / file).lexically_normal());
        return files;
    }

    std::string link_scope_for_artifact(const artifact& artifact_value) {
        if (artifact_value.kind == "interface_lib") {
            return "INTERFACE";
        }
        if (is_library_kind(artifact_value.kind)) {
            return "PUBLIC";
        }
        return "PRIVATE";
    }

    std::vector<std::string> component_link_targets(
        const artifact& artifact_value, const package_dependency_scope scope
    ) {
        std::vector<std::string> targets
            = component_package_link_targets(artifact_value, scope);
        std::set<std::string> seen;
        for (const std::string& target : targets) {
            seen.insert(target);
        }

        for (const std::string& link : artifact_value.link) {
            const std::optional<artifact_ref> ref = parse_artifact_ref(link);
            const std::string target
                = ref.has_value() ? cmake_target_name(*ref) : link;
            if (!target.empty() && seen.insert(target).second) {
                targets.push_back(target);
            }
        }

        return targets;
    }

    package_dependency_scope artifact_package_scope(const artifact& output) {
        if (is_runnable_kind(output.kind) && component_is_test_only(output))
            return package_dependency_scope::tests;
        if (is_runnable_kind(output.kind)
            && component_is_benchmark_only(output))
            return package_dependency_scope::benchmarks;
        return package_dependency_scope::production;
    }

    bool project_has_assets_dir(const fs::path& project_root) {
        std::error_code error;
        return fs::exists(project_root / "assets", error) && !error;
    }

    std::string render_required_sync_template(
        const fs::path& relative_path, const template_bindings& bindings
    ) {
        return render_required_text_template(relative_path, bindings);
    }

    std::string
    newline_terminated_lines(const std::vector<std::string>& lines) {
        std::ostringstream stream;
        for (const std::string& line : lines) {
            stream << line << "\n";
        }
        return stream.str();
    }

    std::string
    indent_block(const std::string& block, const std::string& indent) {
        if (block.empty() || indent.empty()) {
            return block;
        }

        std::istringstream input(block);
        std::ostringstream output;
        std::string line;
        bool first_line = true;
        while (std::getline(input, line)) {
            if (!first_line) {
                output << "\n";
            }
            output << indent << line;
            first_line = false;
        }
        return output.str();
    }

    std::string indented_lines_block(
        const std::vector<std::string>& lines, const std::string& indent
    ) {
        std::vector<std::string> indented_lines;
        indented_lines.reserve(lines.size());
        for (const std::string& line : lines) {
            indented_lines.push_back(indent + line);
        }
        return newline_terminated_lines(indented_lines);
    }

    std::string render_indented_sync_template(
        const fs::path& relative_path, const template_bindings& bindings,
        const std::string& indent
    ) {
        return indent_block(
            render_required_sync_template(relative_path, bindings), indent
        );
    }

    std::string render_interface_artifact_block(
        const std::string& target_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/interface_lib.tpl",
            { { "target_name", target_name } }, indent
        );
    }

    std::string render_library_artifact_block(
        const std::string& target_name, const std::string& library_kind,
        const std::vector<std::string>& header_lines,
        const std::vector<std::string>& source_lines, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/library.tpl",
            {
                { "target_name", target_name },
                { "library_kind", library_kind },
                { "headers_block", indented_lines_block(header_lines, "    ") },
                { "sources_block", indented_lines_block(source_lines, "    ") },
            },
            indent
        );
    }

    std::string render_runnable_artifact_block(
        const fs::path& template_path, const std::string& target_name,
        const std::vector<std::string>& header_lines,
        const std::vector<std::string>& source_lines, const std::string& indent
    ) {
        return render_indented_sync_template(
            template_path,
            {
                { "target_name", target_name },
                { "headers_block", indented_lines_block(header_lines, "    ") },
                { "sources_block", indented_lines_block(source_lines, "    ") },
            },
            indent
        );
    }

    std::string render_executable_artifact_block(
        const std::string& target_name,
        const std::vector<std::string>& header_lines,
        const std::vector<std::string>& source_lines, const std::string& indent
    ) {
        return render_runnable_artifact_block(
            "cmake/artifact/executable.tpl", target_name, header_lines,
            source_lines, indent
        );
    }

    std::string render_qt_app_artifact_block(
        const std::string& target_name,
        const std::vector<std::string>& header_lines,
        const std::vector<std::string>& source_lines, const std::string& indent
    ) {
        return render_runnable_artifact_block(
            "cmake/artifact/qt_app.tpl", target_name, header_lines,
            source_lines, indent
        );
    }

    std::string source_path_expression(
        const std::string& source_root_expression, const fs::path& project_root,
        const fs::path& path
    );

    std::string domain_target_properties(
        const artifact& owner, const std::string& target,
        const std::string& indent
    ) {
        const auto domain = source_block(owner);
        if (domain == "google")
            // QtCore exports INTERFACE_QT_MAJOR_VERSION as a compatible string.
            // Set the consuming side only: a Qt target can still link this
            // library.
            return indent + "set_target_properties(" + target
                + " PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF "
                  "QT_MAJOR_VERSION 0)\n";
        if (domain == "qt")
            return indent + "set_target_properties(" + target
                + " PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)\n";
        return {};
    }

    std::string render_qml_module_block(
        const std::string& target_name, const qml_module& module,
        const fs::path& qml_root, const std::vector<fs::path>& files,
        const fs::path& project_root, const std::string& source_root_expression,
        const std::string& indent
    ) {
        std::vector<std::string> qml_file_lines;
        std::vector<std::string> resource_alias_lines;
        auto uri_path = module.uri;
        std::replace(uri_path.begin(), uri_path.end(), '.', '/');
        for (std::size_t index = 0; index < files.size(); ++index) {
            const fs::path& file = files.at(index);
            qml_file_lines.push_back(source_path_expression(
                source_root_expression, project_root, file
            ));
            const fs::path alias = file.lexically_relative(qml_root);
            resource_alias_lines.push_back(
                "set_source_files_properties(" + qml_file_lines.back()
                + " PROPERTIES QT_RESOURCE_ALIAS " + alias.generic_string()
                + ")"
            );
        }
        return render_indented_sync_template(
            "cmake/artifact/qt_qml_module.tpl",
            {
                { "target_name", target_name },
                { "qml_uri", module.uri },
                { "qml_uri_path", uri_path },
                { "qml_version", module.version },
                { "resource_alias_block",
                  newline_terminated_lines(resource_alias_lines) },
                { "qml_files_block",
                  indented_lines_block(qml_file_lines, "    ") },
            },
            indent
        );
    }

    std::string render_include_dirs_block(
        const std::string& target_name, const std::string& visibility,
        const std::vector<std::string>& include_dir_lines,
        const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/include_dirs.tpl",
            {
                { "target_name", target_name },
                { "visibility", visibility },
                { "include_dirs_block",
                  indented_lines_block(include_dir_lines, "    ") },
            },
            indent
        );
    }

    std::string render_link_libraries_block(
        const std::string& target_name, const std::string& link_scope,
        const std::vector<std::string>& link_target_lines,
        const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/link_libraries.tpl",
            {
                { "target_name", target_name },
                { "link_scope", link_scope },
                { "link_targets_block",
                  indented_lines_block(link_target_lines, "    ") },
            },
            indent
        );
    }

    std::string cmake_bracket(const std::string& text);

    std::string render_qt_android_package_block(
        const std::string& target_name, const manifest& value,
        const std::string& output_name,
        const std::string& source_root_expression, const std::string& indent
    ) {
        json config = value.android;
        config["application_id"] = value.android_application_id.empty()
            ? "org.example." + value.id
            : value.android_application_id;
        config["version_name"]
            = value.version.empty() ? "0.1.0" : value.version;
        if (!config.contains("name"))
            config["name"] = output_name;
        if (!config.contains("version_code"))
            config["version_code"] = 1;
        if (!config.contains("min_sdk"))
            config["min_sdk"] = 28;
        return render_indented_sync_template(
            "cmake/artifact/qt_android_package.tpl",
            {
                { "target_name", target_name },
                { "source_root_expression", source_root_expression },
                { "android_config", cmake_bracket(config.dump()) },
            },
            indent
        );
    }

    std::string render_tests_guard_open_block(const std::string& indent) {
        return render_indented_sync_template(
            "cmake/component/tests_guard_open.tpl", {}, indent
        );
    }

    std::string render_gtest_guard_open_block(const std::string& indent) {
        return render_indented_sync_template(
            "cmake/component/gtest_guard_open.tpl", {}, indent
        );
    }

    std::string render_benchmarks_guard_open_block(const std::string& indent) {
        return render_indented_sync_template(
            "cmake/component/benchmarks_guard_open.tpl", {}, indent
        );
    }

    std::string render_benchmark_package_open(const std::string& indent) {
        return render_indented_sync_template(
            "cmake/component/benchmark_package_guard_open.tpl", {}, indent
        );
    }

    std::string render_gtest_guard_else_block(
        const std::string& component_id, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/component/gtest_guard_else.tpl",
            { { "component_id", component_id } }, indent
        );
    }

    std::string render_benchmark_package_else(
        const std::string& component_id, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/component/benchmark_package_guard_else.tpl",
            { { "component_id", component_id } }, indent
        );
    }

    std::string render_opencv_compile_definitions_block(
        const std::string& target_name, const std::string& link_scope,
        const std::string& project_prefix, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/opencv_compile_definitions.tpl",
            {
                { "target_name", target_name },
                { "link_scope", link_scope },
                { "project_prefix", project_prefix },
            },
            indent
        );
    }

    std::string render_kde_compile_definitions_line(
        const std::string& target_name, const std::string& link_scope,
        const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/kde_compile_definitions.tpl",
            {
                { "target_name", target_name },
                { "link_scope", link_scope },
            },
            indent
        );
    }

    std::string render_output_name_line(
        const std::string& target_name, const std::string& output_name,
        const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/output_name.tpl",
            {
                { "target_name", target_name },
                { "output_name", output_name },
            },
            indent
        );
    }

    std::string render_apply_defaults_line(
        const std::string& target_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/apply_defaults_line.tpl",
            { { "target_name", target_name } }, indent
        );
    }

    std::string render_project_version_definition(
        const std::string& target_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/project_version_definition.tpl",
            {
                { "target_name", target_name },
            },
            indent
        );
    }

    std::string render_component_feature_definitions(
        const artifact& owner, const std::string& target_name,
        const std::string& link_scope, const std::string& project_prefix,
        const std::string& indent
    ) {
        std::string block;
        if (component_has_stack_key(owner, "opencv")) {
            block += render_opencv_compile_definitions_block(
                         target_name, link_scope, project_prefix, indent
                     )
                + "\n";
        }
        if (component_has_stack_key(owner, "kde")) {
            block += render_kde_compile_definitions_line(
                         target_name, link_scope, indent
                     )
                + "\n";
        }
        return block;
    }

    std::string render_qt_finalize_line(
        const std::string& target_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/qt_finalize.tpl",
            { { "target_name", target_name } }, indent
        );
    }

    std::string render_stage_assets_line(
        const std::string& target_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/stage_assets.tpl",
            { { "target_name", target_name } }, indent
        );
    }

    std::string render_embed_assets_line(
        const manifest& value, const artifact_ref& ref,
        const std::string& target_name, const std::string& indent
    ) {
        const auto all = runtime_asset_categories();
        auto remaining = all;
        for (const auto* owner : artifact_closure(value, ref)) {
            if (owner->ownership)
                for (const auto& category : owner->ownership->embed_assets)
                    std::erase(remaining, category);
        }
        if (remaining.empty())
            return {};
        std::string arguments;
        if (remaining != all)
            for (const auto& category : remaining)
                arguments += " " + category;
        return render_indented_sync_template(
            "cmake/artifact/embed_assets.tpl",
            { { "target_name", target_name }, { "categories", arguments } },
            indent
        );
    }

    std::string render_add_test_line(
        const std::string& test_name, const std::string& target_name,
        const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/add_test.tpl",
            {
                { "test_name", test_name },
                { "target_name", target_name },
            },
            indent
        );
    }

    std::string render_qttest_offscreen_line(
        const std::string& test_name, const std::string& indent
    ) {
        return render_indented_sync_template(
            "cmake/artifact/qttest_offscreen.tpl",
            { { "test_name", test_name } }, indent
        );
    }

    std::string render_install_target_block(const std::string& target_name) {
        return render_required_sync_template(
            "cmake/install_target.tpl", { { "target_name", target_name } }
        );
    }

    std::string render_install_include_directory_block(
        const std::string& include_dir_expression
    ) {
        return render_required_sync_template(
            "cmake/install_include_dir.tpl",
            { { "include_dir", include_dir_expression } }
        );
    }

    /// Keep the first occurrence of each runnable dependency in manifest order.
    std::vector<std::string>
    test_runtime_targets(const std::vector<const artifact*>& components) {
        std::vector<std::string> targets;
        std::set<std::string> seen;
        for (const auto* owner : components) {
            if (component_is_test_only(*owner)
                || component_is_benchmark_only(*owner)
                || !artifact_is_runnable(*owner))
                continue;
            const auto target = cmake_target_name(
                artifact_ref { owner->namespace_id, owner->id }
            );
            if (seen.insert(target).second)
                targets.push_back(target);
        }
        return targets;
    }

    std::string render_test_links(
        const std::string& test_target,
        const std::vector<std::string>& link_targets
    ) {
        return render_required_sync_template(
            "cmake/generated_tests_link_block.tpl",
            {
                { "test_target", test_target },
                { "link_targets_block",
                  indented_lines_block(link_targets, "                ") },
            }
        );
    }

    std::string render_test_assets(const std::string& test_target) {
        return render_required_sync_template(
            "cmake/generated_tests_stage_assets.tpl",
            { { "test_target", test_target } }
        );
    }

    std::string render_test_dependencies(
        const std::string& test_target,
        const std::vector<std::string>& dependency_targets
    ) {
        return render_required_sync_template(
            "cmake/generated_tests_dependencies.tpl",
            {
                { "test_target", test_target },
                { "dependency_targets_block",
                  indented_lines_block(
                      dependency_targets, "                "
                  ) },
            }
        );
    }

    std::string render_test_gtest_open() {
        return render_required_sync_template(
            "cmake/generated_tests_gtest_open.tpl", {}
        );
    }

    std::string render_test_gtest_else(const std::string& component_id) {
        return render_required_sync_template(
            "cmake/generated_tests_gtest_else.tpl",
            { { "component_id", component_id } }
        );
    }

    std::string render_test_block(
        const std::string& prefix, const std::string& tests_glob,
        const std::string& test_target,
        const std::vector<std::string>& include_dir_expressions,
        const std::vector<std::string>& link_targets,
        const std::string& feature_definitions_block,
        const std::string& source_root_expression,
        const std::string& runtime_definition_block,
        const std::vector<std::string>& runtime_targets,
        const bool stage_assets, const bool gtest_enabled,
        const std::string& component_id,
        const std::optional<std::string>& owned_inputs = std::nullopt
    ) {
        const std::string test_var = prefix + "_TEST_SOURCES";
        const std::string link_block = link_targets.empty()
            ? std::string()
            : render_test_links(test_target, link_targets);
        const std::string stage_assets_block = stage_assets
            ? render_test_assets(test_target) + "\n"
            : std::string();
        const std::string runtime_dependencies_block = runtime_targets.empty()
            ? std::string()
            : render_test_dependencies(test_target, runtime_targets) + "\n";
        const std::string gtest_guard_open
            = gtest_enabled ? render_test_gtest_open() + "\n" : std::string();
        const std::string gtest_guard_close = gtest_enabled
            ? render_test_gtest_else(component_id) + "\n"
            : std::string();

        return render_required_sync_template(
            "cmake/generated_tests_block.tpl",
            {
                { "gtest_guard_open", gtest_guard_open },
                { "test_var", test_var },
                { "test_source_block",
                  owned_inputs
                      ? "set(" + test_var + "\n" + *owned_inputs + "    )"
                      : "file(GLOB_RECURSE " + test_var
                          + " CONFIGURE_DEPENDS\n            " + tests_glob
                          + "\n    )" },
                { "test_target", test_target },
                { "headers_var", "${" + prefix + "_TEST_HEADERS}" },
                { "sources_var", "${" + prefix + "_SOURCES}" },
                { "test_var_expression", "${" + test_var + "}" },
                { "include_dirs_block",
                  indented_lines_block(
                      include_dir_expressions, "                "
                  ) },
                { "link_block", link_block },
                { "feature_definitions_block", feature_definitions_block },
                { "source_root_expression", source_root_expression },
                { "runtime_definition_block", runtime_definition_block },
                { "runtime_dependencies_block", runtime_dependencies_block },
                { "stage_assets_block", stage_assets_block },
                { "component_id", component_id },
                { "test_name",
                  owned_inputs ? test_target : component_id + "_tests" },
                { "gtest_guard_close", gtest_guard_close },
            }
        );
    }

    std::string source_path_expression(
        const std::string& source_root_expression, const fs::path& project_root,
        const fs::path& path
    ) {
        return source_root_expression + "/"
            + relative_path_string(project_root, path);
    }

    bool same_artifact_ref(const artifact_ref& lhs, const artifact_ref& rhs) {
        return lhs.component_id == rhs.component_id
            && lhs.artifact_id == rhs.artifact_id;
    }

    void collect_surface_artifacts(
        const manifest& value, const artifact_ref& ref,
        std::vector<artifact_ref>* artifacts, std::set<std::string>* seen
    ) {
        const std::string key = format_artifact_ref(ref);
        if (!seen->insert(key).second) {
            return;
        }
        artifacts->push_back(ref);

        const artifact* component_value
            = find_artifact(value, format_artifact_ref(ref));
        if (component_value == nullptr) {
            return;
        }
        for (const std::string& link : component_value->link) {
            const std::optional<artifact_ref> linked_ref
                = parse_artifact_ref(link);
            if (linked_ref.has_value()) {
                collect_surface_artifacts(value, *linked_ref, artifacts, seen);
            }
        }
    }

    std::set<std::string> all_artifact_keys(const manifest& value) {
        std::set<std::string> keys;
        for (const artifact& component_value : value.artifacts) {
            {
                const artifact& artifact_value = component_value;
                keys.insert(format_artifact_ref(
                    artifact_ref { component_value.namespace_id,
                                   artifact_value.id }
                ));
            }
        }
        return keys;
    }

    std::set<std::string> developer_artifact_keys(
        const manifest& value, const std::optional<artifact_ref>& requested
    ) {
        if (!requested)
            return all_artifact_keys(value);
        if (!resolve_artifact(value, requested))
            throw template_render_error(
                "unknown developer artifact: " + format_artifact_ref(*requested)
            );
        std::set<std::string> keys;
        std::vector<artifact_ref> roots;
        collect_surface_artifacts(value, *requested, &roots, &keys);
        return keys;
    }

    std::set<std::string> tracked_facade_artifact_keys(const manifest& value) {
        const std::optional<artifact_ref> entry_ref
            = parse_artifact_ref(value.facade_entry_artifact);
        if (!entry_ref.has_value()) {
            return all_artifact_keys(value);
        }

        std::vector<artifact_ref> artifacts;
        std::set<std::string> seen;
        collect_surface_artifacts(value, *entry_ref, &artifacts, &seen);
        return seen;
    }

    std::set<std::string> distribution_artifact_keys(const manifest& value) {
        auto seen = tracked_facade_artifact_keys(value);
        std::vector<artifact_ref> artifacts;
        for (const std::string& installed : value.install_artifacts) {
            if (const auto ref = parse_artifact_ref(installed);
                ref.has_value()) {
                collect_surface_artifacts(value, *ref, &artifacts, &seen);
            }
        }
        return seen;
    }

    std::vector<const artifact*> selected_components(
        const manifest& value,
        const std::set<std::string>& selected_artifact_keys
    ) {
        std::vector<const artifact*> components;
        for (const artifact& component_value : value.artifacts) {
            if (selected_artifact_keys.contains(format_artifact_ref(
                    { component_value.namespace_id, component_value.id }
                ))) {
                components.push_back(&component_value);
            }
        }
        return components;
    }

    std::string render_external_project_component(
        const artifact& component_value, const source_dependency& external
    ) {
        std::ostringstream imported_targets;
        {
            const auto* artifact_value = &component_value;
            const auto target = cmake_target_name(
                { component_value.namespace_id, artifact_value->id }
            );
            imported_targets << "add_library(" << target << " ALIAS "
                             << external.imported_target() << ")\n";
        }
        return render_required_sync_template(
            "cmake/component/external_project.tpl",
            { { "package", external.package },
              { "provider_target", external.imported_target() },
              { "imported_targets_block", imported_targets.str() } }
        );
    }

    std::string cmake_bracket(const std::string& text) {
        std::string equal = "=";
        while (text.find("]" + equal + "]") != std::string::npos)
            equal += "=";
        return "[" + equal + "[" + text + "]" + equal + "]";
    }

    std::string render_facade_outer(
        const manifest& value, const std::vector<const artifact*>& components
    ) {
        std::map<std::string, source_dependency> providers;
        std::map<std::string, std::set<std::string>> provider_targets;
        for (const auto* component_value : components) {
            const auto dependency = source_dependency_for(*component_value);
            if (!dependency)
                continue;
            provider_targets[dependency->package].insert(
                dependency->imported_target()
            );
            const auto [position, inserted]
                = providers.emplace(dependency->package, *dependency);
            if (!inserted
                && (position->second.repository != dependency->repository
                    || position->second.revision != dependency->revision)) {
                throw template_render_error(
                    "conflicting facade provider source selections for package "
                    + dependency->package + ": " + position->second.repository
                    + " @ " + position->second.revision + " versus "
                    + dependency->repository + " @ " + dependency->revision
                );
            }
        }
        if (providers.empty())
            return {};
        std::string declarations;
        json identity = json::array();
        for (const auto& [package, dependency] : providers) {
            declarations += "    _ecosystem_source(" + cmake_bracket(package)
                + " " + cmake_bracket(dependency.repository) + " "
                + cmake_bracket(dependency.revision);
            for (const auto& target : provider_targets.at(package))
                declarations += " " + cmake_bracket(target);
            declarations += ")\n";
            identity.push_back(
                { package, dependency.repository, dependency.revision,
                  provider_targets.at(package) }
            );
        }
        return render_required_sync_template(
            "cmake/facade_outer.tpl",
            { { "project_id", value.id },
              { "project_version",
                value.version.empty() ? "0.1.0" : value.version },
              { "provider_identity", cmake_bracket(identity.dump()) },
              { "provider_setup",
                render_required_sync_template(
                    "cmake/facade_providers.tpl",
                    { { "provider_declarations", declarations } }
                ) } }
        );
    }

    std::set<std::string> exported_library_keys(
        const manifest& value, const std::set<std::string>& selected_keys
    ) {
        std::set<std::string> keys;
        auto roots = value.install_artifacts;
        roots.push_back(value.facade_entry_artifact);
        std::vector<artifact_ref> refs;
        for (const auto& root : roots) {
            if (!selected_keys.contains(root))
                continue;
            const auto ref = parse_artifact_ref(root);
            const auto resolved = resolve_artifact(value, ref);
            if (!resolved || !is_library_kind(resolved->artifact_value->kind)
                || source_dependency_for(*resolved->artifact_value))
                continue;
            std::set<std::string> closure;
            refs.clear();
            collect_surface_artifacts(value, *ref, &refs, &closure);
            keys.insert(closure.begin(), closure.end());
        }
        return keys;
    }

    manifest package_manifest(
        const manifest& value, const std::set<std::string>& keys,
        bool installed,
        const package_dependency_scope scope = package_dependency_scope::all
    ) {
        auto result = value;
        result.artifacts.clear();
        for (const auto* owner : selected_components(value, keys)) {
            if (installed && source_dependency_for(*owner))
                continue;
            if (scope == package_dependency_scope::production
                && (component_is_test_only(*owner)
                    || component_is_benchmark_only(*owner)))
                continue;
            if (scope == package_dependency_scope::tests
                && !component_has_tests(*owner))
                continue;
            if (scope == package_dependency_scope::benchmarks
                && !component_has_benchmarks(*owner))
                continue;
            result.artifacts.push_back(*owner);
            auto& requirements = result.artifacts.back();
            if (installed
                || (scope != package_dependency_scope::tests
                    && !(
                        scope == package_dependency_scope::all
                        && component_is_test_only(*owner)
                    )))
                requirements.tests = json::object();
            if (installed
                || (scope != package_dependency_scope::benchmarks
                    && !(
                        scope == package_dependency_scope::all
                        && component_is_benchmark_only(*owner)
                    )))
                requirements.benchmarks = json::object();
        }
        return result;
    }

    std::string cmake_file_contents(std::string contents) {
        const auto last = contents.find_last_not_of(" \t\r\n");
        contents.erase(last == std::string::npos ? 0 : last + 1);
        contents += '\n';
        return contents;
    }

    constexpr auto setup_path = "cmake/setup.cmake";
    constexpr auto install_path = "cmake/install.cmake";
    constexpr auto generated_comment
        = "# Generated by Marx from manifest.json.\n";

    std::string generate_surface_cmakelists(
        const manifest& authored_value, const fs::path& root,
        const cmake_surface surface,
        const std::optional<artifact_ref>& requested_artifact = std::nullopt,
        std::vector<tracked_surface_file>* modules = nullptr
    ) {
        // Render relative paths against the same root as discovered inputs.
        const auto project_root = fs::weakly_canonical(
            fs::absolute(root.empty() ? fs::path(".") : root)
        );
        for (const auto& owner : authored_value.artifacts) {
            const auto errors = validate_package_declarations(owner);
            if (!errors.empty())
                throw template_render_error(errors.front());
        }
        const auto value = resolve_features(
            authored_value, authored_value.enabled_features, requested_artifact
        );
        const bool developer_surface = surface == cmake_surface::developer;
        const bool local_surface = surface != cmake_surface::visitor;
        const std::string project_prefix = to_upper_identifier(value.id);
        const bool has_assets_dir = project_has_assets_dir(project_root);
        const std::string source_root_expression = local_surface
            ? "${ECOSYSTEM_PROJECT_ROOT}"
            : "${CMAKE_CURRENT_SOURCE_DIR}";
        std::string runtime_categories;
        for (const auto& category : runtime_asset_categories()) {
            if (!runtime_categories.empty())
                runtime_categories += ' ';
            runtime_categories += category;
        }
        const auto selected_artifact_keys = developer_surface
            ? developer_artifact_keys(value, requested_artifact)
            : surface == cmake_surface::distribution
            ? distribution_artifact_keys(value)
            : tracked_facade_artifact_keys(value);
        const std::vector<const artifact*> components
            = selected_components(value, selected_artifact_keys);
        const auto companions
            = public_template_companions(project_root, components);
        std::map<const artifact*, std::string> template_includes;
        const auto export_keys
            = exported_library_keys(value, selected_artifact_keys);
        const dependency_summary dependencies = summarize_dependencies(
            package_manifest(
                value, selected_artifact_keys, false,
                developer_surface ? package_dependency_scope::production
                                  : package_dependency_scope::all
            ),
            std::nullopt
        );

        package_surface_options package_options;
        package_options.support_targets = true;
        package_options.imported_support_targets = !export_keys.empty();
        package_options.qt_automation = !uses_source_domains(value);
        package_options.enable_testing
            = developer_surface && has_tests_enabled(value);
        std::string package_surface
            = render_package_surface(dependencies, package_options);
        if (developer_surface) {
            auto check_options = package_options;
            check_options.enable_testing = false;
            for (const auto scope : { package_dependency_scope::tests,
                                      package_dependency_scope::benchmarks }) {
                const auto check_dependencies = summarize_dependencies(
                    package_manifest(
                        value, selected_artifact_keys, false, scope
                    ),
                    std::nullopt, scope
                );
                const auto check_packages
                    = render_package_surface(check_dependencies, check_options);
                if (!check_packages.empty())
                    package_surface
                        += render_required_sync_template(
                               "cmake/package_surface/if_block.tpl",
                               { { "condition",
                                   scope == package_dependency_scope::tests
                                       ? "ECOSYSTEM_BUILD_TESTS"
                                       : "ECOSYSTEM_BUILD_BENCHMARKS" },
                                 { "body", check_packages } }
                           )
                        + "\n";
            }
        }
        const std::string developer_options_block = developer_surface
            ? render_required_sync_template("cmake/developer_options.tpl", {})
            : local_surface
            ? render_required_sync_template("cmake/sdk_options.tpl", {})
            : std::string();
        const std::string apply_defaults_block
            = render_required_sync_template("cmake/apply_defaults.tpl", {});
        const std::string assets_inventory_functions = has_assets_dir
            ? render_required_sync_template(
                  "cmake/assets_inventory.tpl",
                  { { "runtime_categories", runtime_categories },
                    { "runtime_cache_pattern",
                      cmake_bracket(runtime_asset_cache_pattern()) } }
              )
            : std::string();
        const std::string assets_install_block
            = has_assets_dir && value.install_assets
            ? render_required_sync_template(
                  "cmake/assets_install.tpl",
                  {
                      { "runtime_categories", runtime_categories },
                      { "source_root_expression", source_root_expression },
                      { "project_id", value.id },
                  }
              )
            : std::string();
        const std::string assets_embed_function_block
            = has_assets_dir && value.install_assets
            ? render_required_sync_template(
                  "cmake/assets_embed_function.tpl",
                  {
                      { "assets_embed_block",
                        render_required_sync_template(
                            "cmake/assets_embed.tpl",
                            {
                                { "library_categories",
                                  std::ranges::any_of(
                                      components,
                                      [](const artifact* item) {
                                          return item->ownership
                                              && !item->ownership->embed_assets
                                                      .empty();
                                      }
                                  )
                                      ? " ${ARGN}"
                                      : "" },
                                { "source_root_expression",
                                  source_root_expression },
                                { "project_id", value.id },
                            }
                        ) },
                  }
              )
            : std::string();
        const std::string assets_block = has_assets_dir
            ? render_required_sync_template(
                  "cmake/assets_function.tpl",
                  {
                      { "assets_stage_script",
                        render_required_sync_template(
                            "cmake/assets_stage.tpl",
                            { { "runtime_categories", runtime_categories },
                              { "assets_inventory_functions",
                                assets_inventory_functions } }
                        ) },
                      { "assets_inventory_functions",
                        assets_inventory_functions },
                      { "source_root_expression", source_root_expression },
                      { "project_id", value.id },
                      { "assets_embed_function_block",
                        assets_embed_function_block },
                      { "assets_install_block", assets_install_block },
                  }
              )
            : std::string();

        const bool modular = uses_source_domains(value);
        std::ostringstream main, setup_file, install_file;
        std::map<std::string, std::ostringstream> domain_files;
        if (modular)
            for (const auto& owner : authored_value.artifacts)
                if (owner.ownership)
                    domain_files.try_emplace(source_block(owner));
        auto& setup = modular ? setup_file : main;
        auto& finish = modular ? install_file : main;
        const auto artifact_stream
            = [&](const artifact& owner) -> std::ostringstream& {
            if (!modular)
                return main;
            return owner.ownership ? domain_files.at(source_block(owner))
                                   : setup_file;
        };
        if (!local_surface)
            main << render_facade_outer(value, components);
        auto setup_block = render_required_sync_template(
            "cmake/surface_setup.tpl",
            {
                { "developer_options_block", developer_options_block },
                { "cpp_standard", std::to_string(value.cpp_standard) },
                { "package_surface", package_surface },
                { "apply_defaults_block", apply_defaults_block },
                { "assets_block", assets_block },
            }
        );
        if (modular) {
            setup << generated_comment << setup_block;
            setup_block = "include(cmake/setup.cmake)";
        } else if (setup_block.ends_with('\n')) {
            // The prefix template supplies its final newline.
            setup_block.pop_back();
        }
        main << render_required_sync_template(
            "cmake/surface_prefix.tpl",
            { { "generated_notice",
                local_surface ? "# This file is generated by ecosystem local "
                                "tooling. Do not edit by hand."
                              : "# This file is generated by `marx sync`. Do "
                                "not edit by hand." },
              { "project_id", value.id },
              { "project_version",
                value.version.empty() ? "0.1.0" : value.version },
              { "setup_block", setup_block } }
        );
        const bool has_android_app = std::any_of(
            components.begin(), components.end(), [](const artifact* owner) {
                return component_has_stack_key(*owner, "android")
                    && owner->kind == "qt_app";
            }
        );
        if (has_android_app)
            setup << render_required_sync_template(
                "cmake/android_package_function.tpl",
                { { "android_package_script",
                    cmake_bracket(render_required_sync_template(
                        "android/generate_package.py.tpl", {}
                    )) } }
            );

        if (value.id == "ecosystem") {
            const auto runtime_ref = requested_artifact
                ? requested_artifact
                : parse_artifact_ref(value.facade_entry_artifact);
            if (!runtime_ref)
                throw template_render_error(
                    "tooling runtime needs a valid facade identity"
                );
            // The template reader belongs to core:core; follow its authored
            // source root rather than assuming a particular source domain.
            // Reduced tooling layouts without that owner use the runtime's.
            const artifact* template_owner = find_artifact(value, "core:core");
            if (template_owner == nullptr || template_owner->root.empty())
                template_owner
                    = find_artifact(value, format_artifact_ref(*runtime_ref));
            if (template_owner == nullptr || template_owner->root.empty())
                throw template_render_error(
                    "tooling runtime needs an authored source root"
                );
            setup << render_required_sync_template(
                "cmake/ecosystem_runtime.tpl",
                { { "source_root_expression", source_root_expression },
                  { "template_owner_root", template_owner->root },
                  { "runtime_target", cmake_target_name(*runtime_ref) } }
            ) << "\n";
        }

        for (const artifact* component_value : components) {
            auto& stream = artifact_stream(*component_value);
            if (source_dependency_for(*component_value).has_value()) {
                continue;
            }
            const std::string prefix
                = component_prefix(value, *component_value);
            if (const auto found = companions.find(component_value);
                found != companions.end()) {
                std::string keys;
                for (const auto& key : found->second)
                    keys += "    " + cmake_bracket(key.generic_string()) + "\n";
                const auto template_prefix = cmake_target_name(
                    { component_value->namespace_id, component_value->id }
                );
                stream << render_required_sync_template(
                    "cmake/artifact/template_companions.tpl",
                    { { "prefix", template_prefix },
                      { "paths", keys },
                      { "src",
                        source_path_expression(
                            source_root_expression, project_root,
                            component_root_path(project_root, *component_value)
                                / "src"
                        ) } }
                ) << "\n";
                template_includes.emplace(
                    component_value,
                    "${" + template_prefix + "_TEMPLATE_INCLUDE}"
                );
            }
            append_paths(
                stream, prefix + "_HEADERS",
                component_public_headers(project_root, *component_value),
                project_root, source_root_expression
            );
            if (developer_surface
                && component_generated_test_target(*component_value)) {
                append_paths(
                    stream, prefix + "_TEST_HEADERS",
                    component_public_headers(
                        project_root, *component_value, true
                    ),
                    project_root, source_root_expression
                );
            }
            append_paths(
                stream, prefix + "_SOURCES",
                component_core_sources(project_root, *component_value),
                project_root, source_root_expression
            );
            append_paths(
                stream, prefix + "_RUNTIME_SOURCES",
                component_runtime_sources(project_root, *component_value),
                project_root, source_root_expression
            );
        }

        for (const artifact* component_value : components) {
            auto& stream = artifact_stream(*component_value);

            if (const std::optional<source_dependency> external
                = source_dependency_for(*component_value);
                external.has_value()) {
                stream << render_external_project_component(
                    *component_value, *external
                );
                continue;
            }

            std::string indent;
            bool closes_tests_guard = false;
            bool closes_gtest_guard = false;
            bool closes_bench_guard = false;
            bool closes_benchmark_pkg_guard = false;

            if (developer_surface && component_is_test_only(*component_value)) {
                stream << render_tests_guard_open_block(indent) << "\n";
                indent += "    ";
                closes_tests_guard = true;
                if (json_flag_enabled(component_value->tests, "gtest")) {
                    stream << render_gtest_guard_open_block(indent) << "\n";
                    indent += "    ";
                    closes_gtest_guard = true;
                }
            }
            if (developer_surface
                && component_is_benchmark_only(*component_value)) {
                stream << render_benchmarks_guard_open_block(indent) << "\n";
                indent += "    ";
                closes_bench_guard = true;
                if (json_flag_enabled(
                        component_value->benchmarks, "google_benchmark"
                    )) {
                    stream << render_benchmark_package_open(indent) << "\n";
                    indent += "    ";
                    closes_benchmark_pkg_guard = true;
                }
            }

            const std::string prefix
                = component_prefix(value, *component_value);
            const bool check_component
                = component_is_test_only(*component_value)
                || component_is_benchmark_only(*component_value);
            const std::vector<fs::path> include_dirs = component_include_dirs(
                project_root, *component_value, check_component, check_component
            );
            {
                const auto* artifact_value = component_value;
                const artifact_ref ref { component_value->namespace_id,
                                         artifact_value->id };
                const std::string target_name = cmake_target_name(ref);
                const std::string output_name
                    = artifact_output_name(*artifact_value);
                const std::vector<std::string> link_targets
                    = component_link_targets(
                        *artifact_value, artifact_package_scope(*artifact_value)
                    );
                const std::string link_scope
                    = link_scope_for_artifact(*artifact_value);
                const std::vector<std::string> header_lines
                    = { "${" + prefix + "_HEADERS}" };

                if (artifact_value->kind == "interface_lib") {
                    stream << render_interface_artifact_block(
                        target_name, indent
                    ) << "\n";
                } else if (
                    artifact_value->kind == "static_lib"
                    || artifact_value->kind == "shared_lib"
                ) {
                    stream << render_library_artifact_block(
                        target_name,
                        artifact_value->kind == "static_lib" ? "STATIC"
                                                             : "SHARED",
                        header_lines, { "${" + prefix + "_SOURCES}" }, indent
                    ) << "\n";
                } else if (artifact_value->kind == "qt_app") {
                    const std::vector<std::string> source_lines
                        = { "${" + prefix + "_RUNTIME_SOURCES}" };
                    stream << render_qt_app_artifact_block(
                        target_name, header_lines, source_lines, indent
                    ) << "\n";
                } else {
                    const std::vector<std::string> source_lines
                        = { "${" + prefix + "_RUNTIME_SOURCES}" };
                    stream << render_executable_artifact_block(
                        target_name, header_lines, source_lines, indent
                    ) << "\n";
                }

                stream << domain_target_properties(
                    *component_value, target_name, indent
                );
                if (component_value->ownership
                    && component_value->ownership->qml.has_value()) {
                    stream << render_qml_module_block(
                        target_name, *component_value->ownership->qml,
                        project_root / component_value->root / "qml",
                        component_qml_files(project_root, *component_value),
                        project_root, source_root_expression, indent
                    ) << "\n";
                }

                std::vector<std::string> include_dir_lines;
                if (const auto dir = template_includes.find(component_value);
                    dir != template_includes.end())
                    include_dir_lines.push_back(
                        "\"$<BUILD_INTERFACE:" + dir->second + ">\""
                    );
                for (const fs::path& include_dir : include_dirs) {
                    const auto path = source_path_expression(
                        source_root_expression, project_root, include_dir
                    );
                    include_dir_lines.push_back(
                        export_keys.contains(format_artifact_ref(ref))
                            ? "\"$<BUILD_INTERFACE:" + path + ">\""
                            : path
                    );
                }
                if (export_keys.contains(format_artifact_ref(ref))) {
                    const auto include_root
                        = component_root_path(project_root, *component_value)
                        / "include";
                    const auto headers = component_public_headers(
                        project_root, *component_value
                    );
                    const bool installs_headers = std::ranges::any_of(
                        headers, [&](const fs::path& header) {
                            const auto relative
                                = header.lexically_relative(include_root);
                            return !relative.empty()
                                && *relative.begin() != "..";
                        }
                    );
                    if (installs_headers)
                        include_dir_lines.emplace_back(
                            "\"$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
                            "\""
                        );
                }
                stream << render_required_sync_template(
                    "cmake/artifact/compile_features.tpl",
                    { { "target_name", target_name },
                      { "visibility", link_scope },
                      { "cpp_standard", std::to_string(value.cpp_standard) } }
                ) << "\n";
                stream << render_include_dirs_block(
                    target_name,
                    artifact_value->kind == "interface_lib" ? "INTERFACE"
                                                            : "PUBLIC",
                    include_dir_lines, indent
                ) << "\n";

                if (!link_targets.empty()) {
                    stream << render_link_libraries_block(
                        target_name, link_scope, link_targets, indent
                    ) << "\n";
                }

                stream << render_component_feature_definitions(
                    *component_value, target_name, link_scope, project_prefix,
                    indent
                );

                for (const auto& feature : value.enabled_features)
                    emit_line(
                        stream, indent,
                        std::string("target_compile_definitions(")
                            .append(target_name)
                            .append(" ")
                            .append(link_scope)
                            .append(" ")
                            .append(project_prefix)
                            .append("_FEATURE_")
                            .append(to_upper_identifier(feature))
                            .append("=1)")
                    );

                if (artifact_value->kind != "interface_lib") {
                    stream << render_output_name_line(
                        target_name, output_name, indent
                    ) << "\n";
                }
                if (artifact_value->ownership
                    && !artifact_value->ownership->embed_assets.empty()) {
                    if (!has_assets_dir)
                        throw template_render_error(
                            "embedded asset categories require assets/"
                        );
                    std::string categories;
                    for (const auto& category :
                         artifact_value->ownership->embed_assets)
                        categories += " " + category;
                    stream << render_indented_sync_template(
                        "cmake/artifact/embed_library_assets.tpl",
                        { { "target_name", target_name },
                          { "project_id", value.id },
                          { "source_root_expression", source_root_expression },
                          { "categories", categories } },
                        indent
                    ) << "\n";
                }
                stream << render_apply_defaults_line(target_name, indent)
                       << "\n";
                if (!value.version.empty()
                    && artifact_value->kind != "interface_lib") {
                    stream << render_project_version_definition(
                        target_name, indent
                    ) << "\n";
                }

                if (artifact_value->kind == "qt_app") {
                    if (component_has_stack_key(*component_value, "android")) {
                        stream << render_qt_android_package_block(
                            target_name, value, output_name,
                            source_root_expression, indent
                        ) << "\n";
                    }
                    if (has_assets_dir && value.install_assets) {
                        stream << render_embed_assets_line(
                            value, ref, target_name, indent
                        ) << "\n";
                    }
                    stream << render_qt_finalize_line(target_name, indent)
                           << "\n";
                }
                if (has_assets_dir && is_runnable_kind(artifact_value->kind)) {
                    stream << render_stage_assets_line(target_name, indent)
                           << "\n";
                }

                if (developer_surface
                    && component_is_test_only(*component_value)
                    && is_runnable_kind(artifact_value->kind)) {
                    const std::string test_name = component_value->ownership
                        ? target_name
                        : component_value->namespace_id + "_"
                            + artifact_value->id;
                    stream << render_add_test_line(
                        test_name, target_name, indent
                    ) << "\n";
                    if (json_flag_enabled(component_value->tests, "qttest")) {
                        stream
                            << render_qttest_offscreen_line(test_name, indent)
                            << "\n";
                    }
                }

                stream << "\n";
            }

            if (closes_benchmark_pkg_guard) {
                indent.erase(indent.size() - 4U);
                stream << render_benchmark_package_else(
                    component_value->namespace_id, indent
                ) << "\n";
            }
            if (closes_bench_guard) {
                indent.erase(indent.size() - 4U);
                emit_line(stream, indent, "endif ()");
            }
            if (closes_gtest_guard) {
                indent.erase(indent.size() - 4U);
                stream << render_gtest_guard_else_block(
                    component_value->namespace_id, indent
                ) << "\n";
            }
            if (closes_tests_guard) {
                indent.erase(indent.size() - 4U);
                emit_line(stream, indent, "endif ()");
            }
            if (closes_tests_guard || closes_bench_guard) {
                stream << "\n";
            }
        }

        auto install_artifact_keys = developer_surface
            ? distribution_artifact_keys(value)
            : selected_artifact_keys;
        std::erase_if(install_artifact_keys, [&](const auto& key) {
            return !selected_artifact_keys.contains(key);
        });
        const std::optional<artifact_ref> install_entry_ref
            = parse_artifact_ref(value.facade_entry_artifact);
        const artifact* install_entry_artifact = install_entry_ref
            ? find_artifact(value, format_artifact_ref(*install_entry_ref))
            : nullptr;
        const bool library_first_install_surface
            = install_surface_is_library_first(install_entry_artifact);
        if (install_entry_ref && install_entry_artifact
            && selected_artifact_keys.contains(
                format_artifact_ref(*install_entry_ref)
            )) {
            finish << render_required_sync_template(
                "cmake/visitor_facade.tpl",
                { { "target_name", cmake_target_name(*install_entry_ref) },
                  { "project_id", value.id } }
            ) << "\n";
        }
        std::set<std::string> installed_header_components;
        std::set<fs::path> installed_templates;
        for (const artifact* component_value :
             selected_components(value, install_artifact_keys)) {
            if (source_dependency_for(*component_value).has_value()) {
                continue;
            }
            {
                const auto* artifact_value = component_value;
                const artifact_ref ref {
                    component_value->namespace_id,
                    artifact_value->id,
                };
                const bool is_entry_artifact
                    = (install_entry_ref.has_value()
                       && same_artifact_ref(*install_entry_ref, ref))
                    || std::find(
                           value.install_artifacts.begin(),
                           value.install_artifacts.end(),
                           format_artifact_ref(ref)
                       ) != value.install_artifacts.end();
                const bool exported
                    = export_keys.contains(format_artifact_ref(ref));
                if (exported) {
                    if (component_value->ownership
                        && !component_value->ownership->embed_assets.empty()) {
                        finish << render_required_sync_template(
                            "cmake/install_resource_objects.tpl",
                            { { "resource_targets",
                                "${" + cmake_target_name(ref)
                                    + "_asset_targets}" },
                              { "project_id", value.id } }
                        ) << "\n";
                    }
                    finish << render_required_sync_template(
                        "cmake/install_export_target.tpl",
                        { { "target_name", cmake_target_name(ref) },
                          { "project_id", value.id } }
                    ) << "\n";
                } else if (
                    artifact_installs_target_file(
                        *artifact_value, is_entry_artifact,
                        library_first_install_surface
                    )
                ) {
                    finish << render_install_target_block(
                        cmake_target_name(ref)
                    ) << "\n";
                }
                if (!exported
                    && !artifact_installs_public_headers(
                        *artifact_value, is_entry_artifact,
                        library_first_install_surface
                    )) {
                    continue;
                }
                if (!installed_header_components
                         .insert(
                             component_value->ownership
                                 ? format_artifact_ref(ref)
                                 : component_value->namespace_id
                         )
                         .second) {
                    continue;
                }
                if (component_public_headers(project_root, *component_value)
                        .empty()) {
                    continue;
                }
                const fs::path include_dir
                    = component_root_path(project_root, *component_value)
                    / "include";
                if (component_value->ownership) {
                    for (const auto& header : component_public_headers(
                             project_root, *component_value
                         )) {
                        auto relative = header.lexically_relative(include_dir);
                        if (relative.empty() || *relative.begin() == "..") {
                            relative = header.lexically_relative(
                                include_dir.parent_path() / "src"
                            );
                            const auto found = companions.find(component_value);
                            if (found == companions.end()
                                || !found->second.contains(relative))
                                continue;
                        }
                        if (relative.extension() == ".tpp"
                            && !installed_templates.insert(relative).second)
                            throw template_render_error(
                                "ambiguous installed template: "
                                + relative.generic_string()
                            );
                        finish << render_required_sync_template(
                            "cmake/artifact/install_header.tpl",
                            { { "header",
                                source_path_expression(
                                    source_root_expression, project_root, header
                                ) },
                              { "destination",
                                (fs::path("${CMAKE_INSTALL_INCLUDEDIR}")
                                 / relative.parent_path())
                                    .generic_string() } }
                        ) << "\n";
                    }
                    continue;
                }
                finish << render_install_include_directory_block(
                    source_path_expression(
                        source_root_expression, project_root, include_dir
                    )
                ) << "\n";
            }
        }

        if (!export_keys.empty()) {
            package_surface_options installed_options;
            installed_options.support_targets = true;
            installed_options.imported_support_targets = true;
            installed_options.build_versions = false;
            auto installed_packages = render_package_surface(
                summarize_dependencies(
                    package_manifest(value, export_keys, true), std::nullopt
                ),
                installed_options
            );
            std::set<std::string> external_packages;
            std::string first_exported_target;
            for (const auto& key : export_keys) {
                const auto resolved
                    = resolve_artifact(value, parse_artifact_ref(key));
                const auto external
                    = source_dependency_for(*resolved->artifact_value);
                if (external)
                    external_packages.insert(external->package);
                else if (first_exported_target.empty())
                    first_exported_target
                        = value.id + "::" + cmake_target_name(resolved->ref);
            }
            if (!external_packages.empty())
                installed_packages += "include(CMakeFindDependencyMacro)\n";
            for (const auto& package : external_packages)
                installed_packages
                    += "find_dependency(" + package + " CONFIG)\n";
            // Restore the consumer's profile variable after finding the
            // provider's dependencies.
            installed_packages = "set(_" + value.id
                + "_saved_kde \"${ECOSYSTEM_PROFILE_KDE}\")\n"
                  "set(ECOSYSTEM_PROFILE_KDE \"@ECOSYSTEM_PROFILE_KDE@\")\n"
                + installed_packages + "set(ECOSYSTEM_PROFILE_KDE \"${_"
                + value.id
                + "_saved_kde}\")\n"
                  "unset(_"
                + value.id + "_saved_kde)\n";
            finish << render_required_sync_template(
                "cmake/install_export_package.tpl",
                { { "project_id", value.id },
                  { "first_target", first_exported_target },
                  { "package_surface", installed_packages } }
            ) << "\n";
        }

        if (developer_surface) {
            for (const artifact* component_value : components) {
                if (!component_has_tests(*component_value))
                    continue;
                const auto test_target
                    = component_generated_test_target(*component_value);
                if (!test_target.has_value()) {
                    continue;
                }

                const std::string prefix
                    = component_prefix(value, *component_value);
                const std::vector<std::string> link_targets
                    = component_link_targets(
                        *component_value, package_dependency_scope::tests
                    );
                std::vector<std::string> include_dir_expressions;
                if (const auto dir = template_includes.find(component_value);
                    dir != template_includes.end())
                    include_dir_expressions.push_back(
                        "\"" + dir->second + "\""
                    );
                for (const fs::path& include_dir : component_include_dirs(
                         project_root, *component_value, true, true
                     )) {
                    include_dir_expressions.push_back(source_path_expression(
                        source_root_expression, project_root, include_dir
                    ));
                }
                std::string runtime_target = *test_target;
                if (const std::optional<artifact_ref> entry_ref
                    = parse_artifact_ref(value.facade_entry_artifact);
                    entry_ref.has_value()
                    && selected_artifact_keys.contains(
                        format_artifact_ref(*entry_ref)
                    ))
                    runtime_target = cmake_target_name(*entry_ref);
                const std::string runtime_definition_block
                    = "                ECOS_TEST_BUILD_DIR="
                      "\"$<TARGET_FILE_DIR:"
                    + runtime_target + ">\"\n";
                const auto runtime_targets = test_runtime_targets(components);

                std::string test_inputs;
                if (component_value->ownership) {
                    for (const auto& path : component_test_sources(
                             project_root, *component_value
                         )) {
                        test_inputs
                            += "            "
                            + source_path_expression(
                                   source_root_expression, project_root, path
                            )
                            + "\n";
                    }
                }
                std::string feature_definitions_block
                    = domain_target_properties(
                          *component_value, *test_target, "        "
                      )
                    + render_component_feature_definitions(
                          *component_value, *test_target, "PRIVATE",
                          project_prefix, "        "
                    );
                for (const auto& feature : value.enabled_features)
                    feature_definitions_block
                        += "        target_compile_definitions(" + *test_target
                        + " PRIVATE " + project_prefix + "_FEATURE_"
                        + to_upper_identifier(feature) + "=1)\n";
                if (!value.version.empty()) {
                    feature_definitions_block
                        += render_project_version_definition(
                               *test_target, "        "
                           )
                        + "\n";
                }
                artifact_stream(*component_value) << render_test_block(
                    prefix,
                    component_value->ownership
                        ? ""
                        : source_path_expression(
                              source_root_expression, project_root,
                              component_root_path(
                                  project_root, *component_value
                              ) / "tests"
                          ) + "/*.cpp",
                    *test_target, include_dir_expressions, link_targets,
                    feature_definitions_block, source_root_expression,
                    runtime_definition_block, runtime_targets, has_assets_dir,
                    json_flag_enabled(component_value->tests, "gtest"),
                    component_value->namespace_id,
                    component_value->ownership
                        ? std::optional<std::string>(test_inputs)
                        : std::nullopt
                );
            }
        }

        if (developer_surface) {
            for (const auto* owner : components) {
                const auto target
                    = component_generated_benchmark_target(*owner);
                if (!target || !component_has_benchmarks(*owner))
                    continue;
                auto& stream = artifact_stream(*owner);
                const std::string indent = "    ";
                stream << render_benchmarks_guard_open_block("") << "\n";
                stream << render_benchmark_package_open(indent) << "\n";
                std::vector<std::string> sources;
                for (const auto& path :
                     component_benchmark_sources(project_root, *owner))
                    sources.push_back(source_path_expression(
                        source_root_expression, project_root, path
                    ));
                for (const auto& path :
                     component_core_sources(project_root, *owner))
                    sources.push_back(source_path_expression(
                        source_root_expression, project_root, path
                    ));
                std::vector<std::string> headers;
                for (const auto& path :
                     component_public_headers(project_root, *owner, true)) {
                    const auto relative = path.lexically_relative(
                        component_root_path(project_root, *owner)
                    );
                    if (!relative.empty() && *relative.begin() == "tests")
                        continue;
                    headers.push_back(source_path_expression(
                        source_root_expression, project_root, path
                    ));
                }
                stream << render_executable_artifact_block(
                    *target, headers, sources, "        "
                ) << "\n";
                stream << domain_target_properties(*owner, *target, "        ");
                std::vector<std::string> includes;
                if (const auto dir = template_includes.find(owner);
                    dir != template_includes.end())
                    includes.push_back("\"" + dir->second + "\"");
                for (const auto& path :
                     component_include_dirs(project_root, *owner, false, true))
                    includes.push_back(source_path_expression(
                        source_root_expression, project_root, path
                    ));
                stream << render_include_dirs_block(
                    *target, "PRIVATE", includes, "        "
                ) << "\n";
                const auto links = component_link_targets(
                    *owner, package_dependency_scope::benchmarks
                );
                if (!links.empty())
                    stream << render_link_libraries_block(
                        *target, "PRIVATE", links, "        "
                    ) << "\n";
                stream << render_component_feature_definitions(
                    *owner, *target, "PRIVATE", project_prefix, "        "
                );
                for (const auto& feature : value.enabled_features)
                    emit_line(
                        stream, "        ",
                        "target_compile_definitions(" + *target + " PRIVATE "
                            + project_prefix + "_FEATURE_"
                            + to_upper_identifier(feature) + "=1)"
                    );
                stream << render_benchmark_package_else(
                    owner->namespace_id, indent
                ) << "\nendif()\n\n";
            }
        }

        // Section separators belong between blocks, not after the last one.
        if (modular) {
            if (modules)
                modules->push_back(
                    { setup_path, cmake_file_contents(setup_file.str()) }
                );
            for (const auto& [domain, body] : domain_files) {
                const auto path = fs::path(domain) / "CMakeLists.txt";
                if (!body.view().empty())
                    main << "include(" << path.generic_string() << ")\n";
                if (modules && (!local_surface || !body.view().empty()))
                    modules->push_back(
                        { path,
                          cmake_file_contents(
                              generated_comment
                              + (body.view().empty()
                                     ? std::string(
                                           "# This domain has no targets in "
                                           "the visitor closure."
                                       )
                                     : body.str())
                          ) }
                    );
            }
            main << "include(cmake/install.cmake)\n";
            if (modules)
                modules->push_back(
                    { install_path,
                      cmake_file_contents(
                          generated_comment + install_file.str()
                      ) }
                );
        }
        return cmake_file_contents(main.str());
    }

} // namespace sync_support

using namespace sync_support;

std::vector<tracked_surface_file> generate_cmake_files(
    const manifest& value, const fs::path& project_root, cmake_surface surface,
    const std::optional<artifact_ref>& requested_artifact
) {
    std::vector<tracked_surface_file> files;
    auto entry = generate_surface_cmakelists(
        value, project_root, surface, requested_artifact, &files
    );
    files.push_back({ "CMakeLists.txt", std::move(entry) });
    return files;
}

bool artifact_has_cmake_export(const manifest& value, const artifact_ref& ref) {
    const auto resolved = resolve_artifact(value, ref);
    return resolved && !source_dependency_for(*resolved->artifact_value)
        && exported_library_keys(value, distribution_artifact_keys(value))
               .contains(format_artifact_ref(ref));
}

std::string
generate_cmakelists(const manifest& value, const fs::path& project_root) {
    return generate_surface_cmakelists(
        value, project_root, cmake_surface::visitor
    );
}

std::string generate_developer_cmakelists(
    const manifest& value, const fs::path& project_root,
    const std::optional<artifact_ref>& requested_artifact
) {
    return generate_surface_cmakelists(
        value, project_root, cmake_surface::developer, requested_artifact
    );
}

manifest distribution_build_manifest(
    const manifest& authored_value, const artifact_ref& primary
) {
    const auto value = resolve_features(
        authored_value, authored_value.enabled_features, primary
    );
    if (!resolve_artifact(value, primary))
        throw template_render_error(
            "unknown distribution artifact: " + format_artifact_ref(primary)
        );
    std::set<std::string> keys;
    std::vector<artifact_ref> closure;
    for (const auto& root : distribution_artifacts(value, primary))
        collect_surface_artifacts(value, root, &closure, &keys);
    auto result = value;
    if (format_artifact_ref(primary) != value.facade_entry_artifact)
        result.install_artifacts.clear();
    result.facade_entry_artifact = format_artifact_ref(primary);
    std::erase_if(result.artifacts, [&](const auto& owner) {
        return !keys.contains(
            format_artifact_ref({ owner.namespace_id, owner.id })
        );
    });
    return result;
}

std::string generate_distribution_cmakelists(
    const manifest& value, const fs::path& project_root
) {
    return generate_surface_cmakelists(
        value, project_root, cmake_surface::distribution
    );
}

std::vector<const artifact*> developer_component_closure(
    const manifest& value, const std::optional<artifact_ref>& requested_artifact
) {
    return selected_components(
        value, developer_artifact_keys(value, requested_artifact)
    );
}

std::vector<const artifact*>
distribution_component_closure(const manifest& value) {
    return selected_components(value, distribution_artifact_keys(value));
}

std::vector<fs::path> facade_cmake_paths(const manifest& value) {
    std::vector<fs::path> paths { "CMakeLists.txt" };
    if (uses_source_domains(value)) {
        paths.emplace_back(setup_path);
        paths.emplace_back(install_path);
        for (const auto* domain : { "google", "qt" })
            if (std::ranges::any_of(
                    value.artifacts, [&](const artifact& owner) {
                        return source_block(owner) == domain;
                    }
                ))
                paths.push_back(fs::path(domain) / "CMakeLists.txt");
    }
    return paths;
}

} // namespace ecosystem
