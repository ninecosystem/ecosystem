#include "internal.hpp"
#include "workspace/tooling.hpp"

#include "workspace/source_dependencies.hpp"
#include "workspace/sync.hpp"
#include "workspace/template_text.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <optional>
#include <set>

namespace fs = std::filesystem;

namespace ecosystem {
using namespace tooling_detail;

namespace {

    std::optional<std::string> cached_source(const fs::path& build_dir) {
        const fs::path cache_path = build_dir / "CMakeCache.txt";
        std::ifstream file(cache_path, std::ios::binary);
        if (!file.is_open()) {
            return std::nullopt;
        }

        std::string line;
        const std::string prefix = "CMAKE_HOME_DIRECTORY:INTERNAL=";
        while (std::getline(file, line)) {
            if (line.rfind(prefix, 0U) == 0U) {
                return line.substr(prefix.size());
            }
        }

        return std::nullopt;
    }

} // namespace

void tooling_detail::set_error(
    std::string* error_message, const std::string& message
) {
    if (error_message != nullptr) {
        *error_message = message;
    }
}

fs::path tooling_detail::configure_stamp(const fs::path& build_dir) {
    return build_dir / ".ecosystem_configured.stamp";
}

void tooling_detail::query_configured_outputs(const fs::path& build_dir) {
    std::string ignored;
    write_text_file(
        build_dir / ".cmake/api/v1/query/codemodel-v2", "", &ignored
    );
}

std::vector<std::string> tooling_detail::prune_departed_outputs(
    const fs::path& build_dir, const fs::file_time_type configured_after
) {
    const auto record = build_dir / ".ecosystem_outputs.json";
    const auto reply_dir = build_dir / ".cmake/api/v1/reply";
    const auto read = [](const fs::path& path) {
        std::string error;
        const auto text = read_text_file(path, &error);
        if (!error.empty())
            throw std::runtime_error(error);
        return json::parse(text);
    };
    const auto reference = [&](const json& item) {
        const fs::path name = item.at("jsonFile").get<std::string>();
        if (name.empty() || name != name.filename())
            throw std::runtime_error("invalid CMake reply reference");
        return read(reply_dir / name);
    };
    std::set<std::string> current;
    try {
        fs::path index;
        std::error_code error;
        for (const auto& entry : fs::directory_iterator(reply_dir, error)) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("index-") && name.ends_with(".json")
                && (index.empty() || name > index.filename().string()))
                index = entry.path();
        }
        if (error || index.empty()
            || fs::last_write_time(index, error) < configured_after || error)
            return {};
        const auto reply = read(index).at("reply");
        if (!reply.contains("codemodel-v2")
            || reply.at("codemodel-v2").contains("error"))
            return {};
        const auto codemodel = reference(reply.at("codemodel-v2"));
        for (const auto& configuration : codemodel.at("configurations"))
            for (const auto& target : configuration.at("targets"))
                for (const auto& artifact :
                     reference(target).value("artifacts", json::array())) {
                    const fs::path path
                        = artifact.at("path").get<std::string>();
                    const auto relative = path.is_absolute()
                        ? path.lexically_relative(build_dir)
                        : path.lexically_normal();
                    if (!relative.empty() && *relative.begin() != "..")
                        current.insert(relative.generic_string());
                }
    } catch (const std::exception&) {
        return {};
    }
    std::vector<std::string> removed;
    try {
        // Keep the parsed record alive: a range over a member of a temporary
        // would dangle in C++20.
        const auto previous = fs::is_regular_file(record)
            ? read(record).at("outputs")
            : json::array();
        for (const auto& item : previous) {
            const auto relative = item.get<std::string>();
            const auto path = (build_dir / relative).lexically_normal();
            std::error_code error;
            if (current.contains(relative) || relative.empty()
                || fs::path(relative).is_absolute()
                || *fs::path(relative).begin() == ".."
                || !fs::is_regular_file(fs::symlink_status(path, error)))
                continue;
            if (fs::remove(path, error) && !error)
                removed.push_back(relative);
        }
    } catch (const std::exception&) {
        // An unreadable record only loses one pruning opportunity.
    }
    std::string ignored;
    write_text_file(
        record,
        json { { "outputs", current }, { "removed", removed } }.dump(2) + "\n",
        &ignored
    );
    return removed;
}

std::string cmake_configuration(const std::string& profile) {
    return profile == "release" ? "Release" : "Debug";
}

bool tooling_detail::reset_source(
    const fs::path& source_dir, const fs::path& build_dir,
    std::string* error_message
) {
    const std::optional<std::string> cached_home = cached_source(build_dir);
    if (!cached_home.has_value()) {
        return true;
    }

    const std::string normalized_source
        = source_dir.lexically_normal().string();
    const std::string normalized_cached_home
        = fs::path(*cached_home).lexically_normal().string();
    if (normalized_cached_home == normalized_source) {
        return true;
    }

    std::error_code error;
    fs::remove_all(build_dir, error);
    if (error) {
        set_error(
            error_message,
            "unable to reset " + build_dir.string() + ": " + error.message()
        );
        return false;
    }
    return true;
}

command_error configure_cmake_source_tree(
    const fs::path& source_dir, const fs::path& build_dir,
    const std::vector<std::string>& cmake_options,
    const std::string& build_type, std::string* error_message,
    const bool capture_output
) {
    const tool_status cmake_tool = probe_tool("cmake");
    if (!cmake_tool.available) {
        set_error(error_message, "cmake is not available");
        return command_error::missing_local_tooling;
    }
    const tool_status clang_tool = probe_tool("clang++");
    if (!clang_tool.available) {
        set_error(error_message, "clang++ is not available");
        return command_error::missing_local_tooling;
    }
    const tool_status clang_c_tool = probe_tool("clang");

    std::error_code fs_error;
    if (!reset_source(source_dir, build_dir, error_message)) {
        return command_error::task_failed;
    }
    fs::create_directories(build_dir, fs_error);
    if (fs_error) {
        set_error(error_message, fs_error.message());
        return command_error::task_failed;
    }

    query_configured_outputs(build_dir);
    const auto configured_after
        = fs::file_time_type::clock::now() - std::chrono::seconds(2);
    std::vector<std::string> command {
        cmake_tool.path,     "-S",
        source_dir.string(), "-B",
        build_dir.string(),  std::string("-DCMAKE_BUILD_TYPE=") + build_type,
    };
    command.insert(command.end(), cmake_options.begin(), cmake_options.end());

    const std::vector<std::pair<std::string, std::string>> environment {
        { "CC", clang_c_tool.available ? clang_c_tool.path : clang_tool.path },
        { "CXX", clang_tool.path },
    };
    const auto result = capture_output
        ? capture_command_result(command, source_dir, environment)
        : captured_command { run_command(command, source_dir, environment),
                             {} };
    if (result.exit_code != 0) {
        set_error(error_message, "cmake configure failed\n" + result.output);
        return command_error::task_failed;
    }
    prune_departed_outputs(build_dir, configured_after);

    std::string ignored_error;
    if (!write_text_file(
            configure_stamp(build_dir), "configured\n", &ignored_error
        )) {
        set_error(error_message, ignored_error);
        return command_error::task_failed;
    }
    return command_error::ok;
}

command_error configure_build_tree(
    const fs::path& project_root, const manifest& manifest_value,
    const std::string& profile, const bool with_tests, const bool with_coverage,
    const bool with_benchmarks, std::string* error_message,
    const bool capture_output,
    const std::optional<artifact_ref>& requested_artifact
) {
    const auto output_errors = validate_local_output_paths(
        project_root,
        { "source/CMakeLists.txt", "reports",
          local_build_dir(project_root, profile)
              .lexically_relative(local_state_dir(project_root)) }
    );
    if (!output_errors.empty()) {
        set_error(error_message, output_errors.front());
        return command_error::task_failed;
    }
    ensure_local_artifacts(project_root, false, false);
    const command_error surface_status = ensure_local_developer_surface(
        project_root, manifest_value, error_message, requested_artifact
    );
    if (surface_status != command_error::ok)
        return surface_status;
    string_list dependency_options;
    const auto dependency_status = prepare_source_dependencies(
        project_root, manifest_value, profile, &dependency_options,
        error_message, requested_artifact
    );
    if (dependency_status != command_error::ok)
        return dependency_status;
    dependency_options.insert(
        dependency_options.end(),
        { "-DECOSYSTEM_PROJECT_ROOT:PATH=" + project_root.string(),
          std::string("-DECOSYSTEM_BUILD_TESTS=") + (with_tests ? "ON" : "OFF"),
          std::string("-DECOSYSTEM_BUILD_BENCHMARKS=")
              + (with_benchmarks ? "ON" : "OFF"),
          std::string("-DECOSYSTEM_ENABLE_COVERAGE=")
              + (with_coverage ? "ON" : "OFF") }
    );
    if (profile == "android") {
        return configure_android_source_tree(
            project_root, local_developer_source_dir(project_root),
            local_build_dir(project_root, profile), dependency_options,
            error_message, capture_output
        );
    }

    dependency_options.insert(
        dependency_options.end(),
        { std::string("-DECOSYSTEM_PROFILE_KDE=")
              + (profile == "kde" ? "ON" : "OFF"),
          "-DECOSYSTEM_PROFILE_ANDROID=OFF" }
    );
    return configure_cmake_source_tree(
        local_developer_source_dir(project_root),
        local_build_dir(project_root, profile), dependency_options,
        cmake_configuration(profile), error_message, capture_output
    );
}

command_error ensure_local_developer_surface(
    const fs::path& project_root, const manifest& manifest_value,
    std::string* error_message,
    const std::optional<artifact_ref>& requested_artifact
) try {
    const auto output_errors = validate_local_output_paths(
        project_root, { "source/CMakeLists.txt", "build", "reports" }
    );
    if (!output_errors.empty()) {
        set_error(error_message, output_errors.front());
        return command_error::task_failed;
    }
    const auto files = generate_cmake_files(
        select_local_features(project_root, manifest_value, requested_artifact),
        project_root, cmake_surface::developer, requested_artifact
    );
    ensure_local_artifacts(project_root, false, false);
    write_local_cmake_files(
        project_root, local_developer_source_dir(project_root), files
    );
    return command_error::ok;
} catch (const std::exception& error) {

    set_error(error_message, error.what());
    return command_error::task_failed;
}

} // namespace ecosystem
