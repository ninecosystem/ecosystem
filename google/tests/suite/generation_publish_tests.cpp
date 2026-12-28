#include "../../src/workspace/staged_text.hpp"
#include "test_cases.hpp"
#include "test_support.hpp"
#include <fcntl.h>
#include <list>
#include <sys/file.h>
#include <unistd.h>

namespace ecosystem_test_support {

void test_template_errors_preserve_outputs() {
    for (const std::string path :
         { "cmake/apply_defaults.tpl", "cmake/visitor_facade.tpl",
           "tracked/.gitignore.tpl",
           "cmake/package_surface/add_interface_library.tpl" }) {
        temp_dir root;
        temp_dir templates;
        auto value = sample_manifest();
        value.artifacts.front().packages
            = json::object({ { "llvm_clang", json::array({ "libclang" }) } });
        write_text(root.path() / "CMakeLists.txt", "previous facade\n");
        write_text(root.path() / ".gitignore", "previous ignores\n");
        write_text(templates.path() / path, "{{required_missing_binding}}\n");
        scoped_env env("ECOSYSTEM_TEMPLATE_ROOT", templates.path().string());

        const auto report = ecosystem::sync_project(root.path(), value);
        require_true(
            !report.errors.empty() && report.written_files.empty(),
            "required template failure must fail before generated writes: "
                + path
        );
        require_contains(
            join_lines(report.errors), path,
            "render failure must identify its template"
        );
        require_true(
            read_text(root.path() / "CMakeLists.txt") == "previous facade\n"
                && read_text(root.path() / ".gitignore")
                    == "previous ignores\n",
            "failed generation must preserve previous generated contents"
        );
        require_true(
            !fs::exists(root.path() / ".github"),
            "failed rendering must not create partial workflows"
        );
    }
}

void test_developer_template_errors_propagate() {
    temp_dir root;
    temp_dir templates;
    const auto value = sample_manifest();
    const fs::path cmake
        = ecosystem::local_developer_cmakelists_path(root.path());
    write_text(cmake, "previous developer surface\n");
    write_text(
        templates.path() / "cmake/developer_options.tpl", "{{missing}}\n"
    );
    scoped_env env("ECOSYSTEM_TEMPLATE_ROOT", templates.path().string());
    std::string error;
    const auto status
        = ecosystem::ensure_local_developer_surface(root.path(), value, &error);
    require_true(
        status == ecosystem::command_error::task_failed,
        "developer generation must translate render failure to operation "
        "failure"
    );
    require_contains(
        error, "cmake/developer_options.tpl",
        "developer error must name its template"
    );
    require_true(
        read_text(cmake) == "previous developer surface\n",
        "developer render failure must preserve its previous surface"
    );
}

void test_required_templates_must_be_readable() {
    for (const std::string path :
         { "missing-required-test.tpl", "unreadable-required-test.tpl" }) {
        temp_dir templates;
        fs::create_directories(
            templates.path() / "unreadable-required-test.tpl"
        );
        scoped_env env("ECOSYSTEM_TEMPLATE_ROOT", templates.path().string());
        bool failed = false;
        try {
            ecosystem::render_required_text_template(path, {});
        } catch (const ecosystem::template_render_error& error) {
            failed = true;
            require_contains(
                error.what(), path,
                "required error must identify missing or unreadable template"
            );
        }
        require_true(
            failed, "required renderer must throw on unavailable template"
        );
    }
}

void test_sync_rolls_back_publish_failure() {
    temp_dir root;
    write_sample_build_project(root.path(), "sample");
    const auto loaded = ecosystem::load_manifest(root.path() / "manifest.json");
    require_true(
        loaded.value && loaded.errors.empty(), "sync fixture must load"
    );
    const auto sync
        = [&] { return ecosystem::sync_project(root.path(), *loaded.value); };
    const auto initial = sync();
    require_true(initial.errors.empty(), join_lines(initial.errors));
    const auto facade = root.path() / "CMakeLists.txt";
    const auto stamp = fs::file_time_type::clock::now() - std::chrono::hours(2);
    fs::last_write_time(facade, stamp);
    const auto previous_stamp = fs::last_write_time(facade);
    const auto repeat = sync();
    require_true(
        repeat.errors.empty() && repeat.written_files.empty()
            && fs::last_write_time(facade) == previous_stamp,
        "repeat sync preserves timestamps and reports zero writes"
    );
    write_text(facade, "previous facade\n");
    const auto last = root.path() / ".gitignore";
    fs::remove(last);
    fs::create_directory(last);
    const auto failed = sync();
    require_true(
        !failed.errors.empty() && failed.written_files.empty()
            && read_text(facade) == "previous facade\n"
            && fs::is_directory(last),
        "a late staging failure must preserve earlier destinations"
    );
    fs::remove(last);
    fs::create_symlink(facade, last);
    const auto alias = sync();
    require_true(
        !alias.errors.empty() && alias.written_files.empty()
            && read_text(facade) == "previous facade\n",
        "two selected outputs cannot overwrite the same target through an "
        "internal link"
    );

    // Exercise the same commit loop as Marx with an actual rename failure
    // after one replacement and one creation have already succeeded.
    const auto created = root.path() / "new";
    const auto blocked = root.path() / "blocked";
    {
        std::list<ecosystem::staged_text> batch;
        for (const auto& path : { facade, created, blocked }) {
            auto& file = batch.emplace_back(path);
            file.prepare("replacement\n");
            file.backup();
        }
        fs::create_directory(blocked);
        const auto errors = ecosystem::publish_staged_texts(batch);
        require_true(
            errors.size() == 1 && read_text(facade) == "previous facade\n"
                && !fs::exists(created) && fs::is_directory(blocked),
            "a failed commit restores original contents and removes only newly "
            "published files"
        );
    }
    fs::remove(last);
    fs::permissions(facade, fs::perms::owner_exec, fs::perm_options::add);
    const auto mode = fs::status(facade).permissions();
    const auto descriptor = ::open(root.path().c_str(), O_RDONLY | O_DIRECTORY);
    require_true(
        descriptor >= 0 && ::flock(descriptor, LOCK_EX) == 0,
        "the contention fixture must own the project lock"
    );
    const auto busy = sync();
    ::close(descriptor);
    require_true(
        !busy.errors.empty() && busy.written_files.empty()
            && read_text(facade) == "previous facade\n",
        "a second sync cannot interleave writes"
    );
    const auto retry = sync();
    require_true(
        retry.errors.empty() && retry.written_files.size() == 2
            && fs::status(facade).permissions() == mode
            && ecosystem::tracked_surface_drift(root.path(), *loaded.value)
                   .empty(),
        "retry repairs precisely the changed destinations and preserves "
        "permissions"
    );
    for (const auto& file : fs::recursive_directory_iterator(root.path()))
        require_true(
            !file.path().filename().string().starts_with(".ecosystem-write-"),
            "successful rollback must discard staged copies"
        );
}

void test_sync_preserves_omitted_files() {
    // The Bot owns .github paths. Native sync must leave these untouched:
    // whatever a project (or Bot) keeps there survives native sync and is
    // never native drift, whatever kind of filesystem entry it is.
    for (const std::string kind :
         { "legacy", "custom", "symlink", "dangling_symlink", "hardlink",
           "directory_symlink", "directory" }) {
        temp_dir root;
        temp_dir outside;
        write_sample_build_project(root.path(), "sample");
        move_sample_into_core_block(root.path());
        const auto loaded
            = ecosystem::load_manifest(root.path() / "manifest.json");
        require_true(
            loaded.errors.empty() && loaded.value.has_value(),
            "preservation fixture must load: " + kind
        );
        const auto initial
            = ecosystem::sync_project(root.path(), *loaded.value);
        require_true(initial.errors.empty(), join_lines(initial.errors));
        require_true(
            !fs::exists(root.path() / ".github"),
            "native sync must not create .github: " + kind
        );
        const fs::path relative = ".github/actions/setup-ecosystem/action.yml";
        const auto omitted = root.path() / relative;
        const auto retained = outside.path() / "retained";
        write_text(retained, "outside content\n");
        write_text(outside.path() / "action.yml", "outside action\n");
        fs::create_directories(omitted.parent_path());
        if (kind == "legacy" || kind == "custom") {
            write_text(
                omitted,
                kind == "legacy" ? "# Generated by Ecosystem\nlegacy\n"
                                 : "custom action\n"
            );
        } else if (kind == "symlink") {
            fs::create_symlink(retained, omitted);
        } else if (kind == "dangling_symlink") {
            fs::create_symlink(outside.path() / "missing", omitted);
        } else if (kind == "hardlink") {
            fs::create_hard_link(retained, omitted);
        } else if (kind == "directory_symlink") {
            fs::remove(omitted.parent_path());
            fs::create_directory_symlink(outside.path(), omitted.parent_path());
        } else {
            fs::create_directory(omitted);
        }
        const auto custom = root.path() / ".github/workflows/hardening.yml";
        write_text(custom, "# user-owned workflow\n");
        write_text(root.path() / "ecosystem.github.vars.json", "{}\n");
        ecosystem::string_list errors;
        const auto plan = ecosystem::generate_tracked_surface_files(
            *loaded.value, root.path(), &errors
        );
        require_true(errors.empty(), join_lines(errors));
        for (const auto& output : plan)
            require_true(
                !output.relative_path.generic_string().starts_with(".github"),
                "the native plan must not contain GitHub files"
            );
        for (int repeat = 0; repeat < 2; ++repeat) {
            const auto synced
                = ecosystem::sync_project(root.path(), *loaded.value);
            require_true(
                synced.errors.empty(), kind + ": " + join_lines(synced.errors)
            );
            require_true(
                synced.removed_files.empty(), "sync must not report removals"
            );
            for (const auto& written : synced.written_files)
                require_true(
                    written.lexically_relative(root.path())
                            .generic_string()
                            .find(".github")
                        == std::string::npos,
                    "sync must not write below .github: " + kind
                );
            if (kind == "dangling_symlink") {
                require_true(
                    fs::is_symlink(fs::symlink_status(omitted))
                        && !fs::exists(outside.path() / "missing"),
                    "a dangling symlink must survive without its target"
                );
            } else if (kind == "directory") {
                require_true(
                    fs::is_directory(omitted), "a directory must survive"
                );
            } else {
                const std::string expected = kind == "legacy"
                    ? "# Generated by Ecosystem\nlegacy\n"
                    : kind == "custom"            ? "custom action\n"
                    : kind == "directory_symlink" ? "outside action\n"
                                                  : "outside content\n";
                require_true(
                    read_text(omitted) == expected,
                    "GitHub bytes must survive: " + kind
                );
            }
            require_true(
                read_text(retained) == "outside content\n"
                    && read_text(custom) == "# user-owned workflow\n",
                "outside and user-owned files must remain unchanged"
            );
            require_true(
                ecosystem::tracked_surface_drift(root.path(), *loaded.value)
                    .empty(),
                "GitHub content must not create native drift: " + kind
            );
        }
        require_true(
            run_cli(root.path(), "check repo").exit_code == 0,
            "repository checks must accept GitHub content: " + kind
        );
        if (kind == "legacy") {
            // Path safety still guards the native outputs themselves.
            const auto ignore = root.path() / ".gitignore";
            fs::remove(ignore);
            fs::create_symlink(retained, ignore);
            write_text(root.path() / "CMakeLists.txt", "preflight sentinel\n");
            const auto rejected
                = ecosystem::sync_project(root.path(), *loaded.value);
            require_contains(
                join_lines(rejected.errors), "outside project",
                "an escaping native destination must be rejected"
            );
            require_true(
                rejected.written_files.empty() && rejected.removed_files.empty()
                    && read_text(root.path() / "CMakeLists.txt")
                        == "preflight sentinel\n"
                    && read_text(retained) == "outside content\n",
                "invalid destinations must fail before writing"
            );
        }
    }
}

} // namespace ecosystem_test_support
