#include "staged_text.hpp"
#include "sync_github.hpp"
#include "workspace/project.hpp"
#include "workspace/sync.hpp"
#include "workspace/template_text.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <list>
#include <optional>
#include <set>
#include <string>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace ecosystem {
namespace {
    void append_tracked_template_file(
        std::vector<tracked_surface_file>* files, const fs::path& output_path,
        const fs::path& template_path, const template_bindings& bindings,
        string_list* errors
    ) {
        std::string error;
        auto contents = render_text_template(template_path, bindings, &error);
        if (!error.empty()) {
            errors->push_back(error);
            return;
        }
        files->push_back({ output_path, std::move(contents) });
    }
} // namespace

std::vector<fs::path> ignored_local_surface_paths() {
    return { ".clang-format", ".clang-tidy" };
}

std::string generate_gitignore() {
    std::string local_rules;
    for (const auto& path : ignored_local_surface_paths()) {
        local_rules += "/" + path.generic_string() + "\n";
    }
    return render_required_text_template(
        "tracked/.gitignore.tpl",
        { { "ignored_local_surface_rules", local_rules } }
    );
}

std::vector<tracked_surface_file> generate_tracked_surface_files(
    const manifest& value, const fs::path& project_root, string_list* errors
) try {
    // GitHub files belong to Ecosystem-Bot (single writer). Native sync neither
    // reads ecosystem.github.vars.json nor writes or checks anything in
    // .github.
    string_list local_errors;
    string_list* error_sink = errors == nullptr ? &local_errors : errors;
    std::vector<tracked_surface_file> files
        = generate_cmake_files(value, project_root, cmake_surface::visitor);
    files.push_back(
        tracked_surface_file {
            ".gitignore",
            generate_gitignore(),
        }
    );

    append_tracked_template_file(
        &files, ".clang-format", "tooling/clang-format.tpl", {}, error_sink
    );
    append_tracked_template_file(
        &files, ".clang-tidy", "tooling/clang-tidy.tpl", {}, error_sink
    );

    if (!error_sink->empty()) {
        if (errors == nullptr) {
            throw template_render_error(error_sink->front());
        }
        return {};
    }
    return files;
} catch (const template_render_error& error) {

    if (errors == nullptr) {
        throw;
    }
    errors->emplace_back(error.what());
    return {};
}

std::vector<tracked_surface_file> render_github_export_files(
    const manifest& value, const fs::path& project_root, string_list* errors
) try {
    string_list local_errors;
    string_list* error_sink = errors == nullptr ? &local_errors : errors;
    std::vector<tracked_surface_file> files;
    const std::optional<sync_support::github_vars> vars
        = sync_support::load_github_vars(project_root, error_sink);
    if (!vars.has_value()) {
        return files;
    }

    append_tracked_template_file(
        &files, ".github/SECURITY.md", "tracked/.github/SECURITY.md.tpl", {},
        error_sink
    );
    append_tracked_template_file(
        &files, ".github/renovate.json", ".github/renovate.json", {}, error_sink
    );

    const template_bindings workflow_bindings = github_bindings(value, *vars);
    append_tracked_template_file(
        &files, ".github/actions/select-ecosystem-ci/action.yml",
        "bot/.github/actions/select-ecosystem-ci/action.yml.tpl",
        workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/actions/select-ecosystem-ci/changes.cjs",
        "bot/.github/actions/select-ecosystem-ci/changes.cjs.tpl",
        workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/actions/select-ecosystem-ci/evidence.cjs",
        "bot/.github/actions/select-ecosystem-ci/evidence.cjs.tpl",
        workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/actions/run-ecosystem-stage/action.yml",
        "bot/.github/actions/run-ecosystem-stage/action.yml.tpl",
        workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/actions/publish-ecosystem-report/action.yml",
        "bot/.github/actions/publish-ecosystem-report/action.yml.tpl",
        workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/actions/publish-ecosystem-report/diagnostics.cjs",
        "bot/.github/actions/publish-ecosystem-report/"
        "diagnostics.cjs.tpl",
        workflow_bindings, error_sink
    );
    if (uses_local_setup(*vars)) {
        append_tracked_template_file(
            &files, ".github/actions/setup-ecosystem/action.yml",
            "bot/.github/actions/setup-ecosystem/action.yml.tpl",
            workflow_bindings, error_sink
        );
    }
    append_tracked_template_file(
        &files, ".github/workflows/tests.yml",
        "tracked/.github/workflows/tests.yml.tpl", workflow_bindings, error_sink
    );
    append_tracked_template_file(
        &files, ".github/workflows/codeql.yml",
        "tracked/.github/workflows/codeql.yml.tpl", workflow_bindings,
        error_sink
    );
    append_tracked_template_file(
        &files, ".github/workflows/html.yml",
        "tracked/.github/workflows/html.yml.tpl", workflow_bindings, error_sink
    );

    if (!error_sink->empty()) {
        if (errors == nullptr) {
            throw template_render_error(error_sink->front());
        }
        return {};
    }
    return files;
} catch (const template_render_error& error) {

    if (errors == nullptr) {
        throw;
    }
    errors->emplace_back(error.what());
    return {};
}

string_list
tracked_surface_drift(const fs::path& project_root, const manifest& value) {
    string_list drift;
    const std::vector<tracked_surface_file> files
        = generate_tracked_surface_files(value, project_root, &drift);
    const auto local_paths = ignored_local_surface_paths();
    for (const tracked_surface_file& file_value : files) {
        if (std::find(
                local_paths.begin(), local_paths.end(), file_value.relative_path
            )
            != local_paths.end()) {
            continue;
        }
        std::string error_message;
        const fs::path path = project_root / file_value.relative_path;
        const std::string current_contents
            = read_text_file(path, &error_message);
        if (!error_message.empty()) {
            drift.push_back(
                file_value.relative_path.generic_string()
                + " is missing or unreadable; run `marx sync`"
            );
        } else if (current_contents != file_value.contents) {
            drift.push_back(
                file_value.relative_path.generic_string()
                + " is out of sync with ecosystem defaults; run `marx sync`"
            );
        }
    }
    if (drift.size() >= 2U) {
        std::sort(drift.begin(), drift.end());
    }

    return drift;
}

namespace {

    // Serialize writers through the directory that holds the generated graph.
    // The OS releases the lock on process exit.
    class sync_lock {
    public:
        explicit sync_lock(const fs::path& root) {
            descriptor_
                = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (descriptor_ < 0)
                throw fs::filesystem_error(
                    "cannot open project for sync", root,
                    std::error_code(errno, std::generic_category())
                );
            if (::flock(descriptor_, LOCK_EX | LOCK_NB) != 0) {
                const std::error_code error(errno, std::generic_category());
                ::close(descriptor_);
                throw fs::filesystem_error(
                    "cannot lock project for sync", root, error
                );
            }
        }

        ~sync_lock() { ::close(descriptor_); }

        sync_lock(const sync_lock&) = delete;
        sync_lock& operator=(const sync_lock&) = delete;

    private:
        int descriptor_;
    };

    sync_report publish_outputs(
        const fs::path& root, const std::vector<tracked_surface_file>& files,
        bool refresh_cmake_entry
    ) {
        sync_report report;
        std::string error_message;
        std::set<fs::path> physical_targets;
        std::list<staged_text> staged;
        std::vector<fs::path> changed;
        for (const auto& output : files) {
            const auto path = root / output.relative_path;
            const auto physical = fs::weakly_canonical(fs::absolute(path));
            if (!physical_targets.insert(physical).second)
                throw std::runtime_error(
                    "two generated paths resolve to " + physical.string()
                );
            // Doctor uses the local entry point's timestamp as its freshness
            // input.
            const bool refresh_entry = refresh_cmake_entry && !staged.empty()
                && output.relative_path == "CMakeLists.txt";
            if (!refresh_entry && fs::is_regular_file(physical)
                && fs::file_size(physical) == output.contents.size()) {
                error_message.clear();
                if (read_text_file(physical, &error_message) == output.contents
                    && error_message.empty())
                    continue;
            }
            auto& file = staged.emplace_back(path);
            file.prepare(output.contents);
            file.backup();
            changed.push_back(path);
        }
        report.errors = publish_staged_texts(staged);
        if (!report.errors.empty())
            return report;
        report.written_files = std::move(changed);
        return report;
    }

} // namespace

void write_local_cmake_files(
    const fs::path& actor_root, const fs::path& source_dir,
    const std::vector<tracked_surface_file>& files
) {
    std::vector<fs::path> destinations;
    const auto source
        = source_dir.lexically_relative(local_state_dir(actor_root));
    destinations.push_back(source);
    for (const auto& file : files)
        destinations.push_back(source / file.relative_path);
    const auto errors = validate_local_output_paths(actor_root, destinations);
    if (!errors.empty())
        throw std::runtime_error(errors.front());
    fs::create_directories(source_dir);
    sync_lock lock(source_dir);
    const auto report = publish_outputs(source_dir, files, true);
    if (!report.errors.empty())
        throw std::runtime_error(report.errors.front());
}

sync_report
sync_project(const fs::path& project_root, const manifest& value) try {
    sync_lock lock(project_root.empty() ? fs::path(".") : project_root);
    sync_report report;
    report.errors = validate_manifest_paths(value, project_root);
    if (!report.errors.empty()) {
        return report;
    }
    const std::vector<tracked_surface_file> files
        = generate_tracked_surface_files(value, project_root, &report.errors);
    if (!report.errors.empty()) {
        return report;
    }
    std::vector<fs::path> destinations;
    destinations.reserve(files.size());
    for (const tracked_surface_file& file_value : files) {
        destinations.push_back(file_value.relative_path);
    }
    report.errors = validate_project_paths(project_root, destinations);
    if (!report.errors.empty()) {
        return report;
    }
    const auto physical_root
        = fs::canonical(project_root.empty() ? fs::path(".") : project_root);
    for (const auto& module : facade_cmake_paths(value)) {
        if (module.has_parent_path()
            && fs::weakly_canonical(physical_root / module)
                != physical_root / module)
            throw std::runtime_error(
                "generated facade module must not alias another path: "
                + module.generic_string()
            );
    }
    return publish_outputs(project_root, files, false);
} catch (const std::exception& failure) {
    sync_report report;
    report.errors.emplace_back(failure.what());
    return report;
}

} // namespace ecosystem
