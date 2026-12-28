#include "internal.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <unistd.h>

namespace fs = std::filesystem;

namespace ecosystem {
using namespace tooling_detail;

namespace {

    std::string env_value(const char* name) {
        const char* value = std::getenv(name);
        return value == nullptr ? std::string() : std::string(value);
    }

    constexpr std::string_view android_keys[] { "ANDROID_HOME",
                                                "ANDROID_SDK_ROOT",
                                                "ANDROID_NDK_ROOT",
                                                "ANDROID_NDK_VERSION",
                                                "ANDROID_PLATFORM",
                                                "ANDROID_BUILD_TOOLS_VERSION",
                                                "QT_DIR",
                                                "QT_VER",
                                                "QT_HOST_PATH",
                                                "ANDROID_QT_ARCH",
                                                "ANDROID_ABI",
                                                "ANDROID_CMAKE_BIN",
                                                "ADB_BIN",
                                                "AAPT_BIN",
                                                "ANDROID_EMULATOR_BIN",
                                                "ANDROID_AVD_NAME",
                                                "ANDROID_SERIAL",
                                                "ANDROID_EMULATOR_BOOT_TIMEOUT",
                                                "ANDROID_QT_QUICK_BACKEND" };

    // Selector pairs must come from the same tier when explicitly set.
    // A local SDK or ABI choice cannot contradict a shell override.
    struct android_settings {
        std::map<std::string, std::string> local;
        fs::path project_root;

        std::string get(const char* name, const char* paired = nullptr) const {
            auto value = env_value(name);
            if (!value.empty() || (paired && !env_value(paired).empty()))
                return value;
            const auto entry = local.find(name);
            return entry == local.end() ? std::string() : entry->second;
        }

        fs::path path(const char* name, const char* paired = nullptr) const {
            const auto value = get(name, paired);
            return value.empty() || !env_value(name).empty()
                ? fs::path(value)
                : project_root / value;
        }
    };

    android_settings
    read_android_settings(const fs::path& project_root, string_list& errors) {
        android_settings settings;
        settings.project_root = project_root;
        if (project_root.empty())
            return settings;
        constexpr auto relative = "android/.env";
        errors = validate_local_output_paths(project_root, { relative });
        if (!errors.empty())
            return settings;
        const auto file = local_state_dir(project_root) / relative;
        std::error_code error;
        const auto status = fs::symlink_status(file, error);
        if (error == std::errc::no_such_file_or_directory)
            return settings;
        std::ifstream input;
        if (!error && fs::is_regular_file(status))
            input.open(file);
        if (!input) {
            errors.push_back(
                "Android configuration must be a readable regular file: "
                + file.string()
            );
            return settings;
        }

        const auto diagnostic = [&](unsigned line, std::string_view message) {
            errors.push_back(
                file.string() + ":" + std::to_string(line) + ": "
                + std::string(message)
            );
        };
        unsigned line_number = 0;
        for (std::string line; std::getline(input, line);) {
            ++line_number;
            line = trim(line);
            if (line.empty() || line.starts_with('#'))
                continue;
            const auto separator = line.find('=');
            if (separator == std::string::npos) {
                diagnostic(line_number, "expected KEY=value");
                continue;
            }
            const auto key = trim(line.substr(0, separator));
            if (std::find(std::begin(android_keys), std::end(android_keys), key)
                == std::end(android_keys)) {
                diagnostic(line_number, "unknown Android selector");
                continue;
            }
            auto value = trim(line.substr(separator + 1));
            if (value.starts_with('"') || value.starts_with('\'')) {
                if (value.size() < 2 || value.back() != value.front()) {
                    diagnostic(line_number, "unterminated quoted value");
                    continue;
                }
                value = value.substr(1, value.size() - 2);
            }
            if (value.empty() || value.find('\0') != std::string::npos) {
                diagnostic(line_number, "expected a nonempty value");
                continue;
            }
            if (!settings.local.emplace(key, value).second)
                diagnostic(line_number, "duplicate Android selector");
        }
        if (input.bad())
            errors.push_back(
                "Unable to read Android configuration: " + file.string()
            );
        return settings;
    }

    bool directory_exists(const fs::path& path) {
        if (path.empty()) {
            return false;
        }
        std::error_code error;
        return fs::exists(path, error) && !error
            && fs::is_directory(path, error);
    }

    bool executable_exists(const fs::path& path) {
        std::error_code error;
        return !path.empty() && fs::is_regular_file(path, error) && !error
            && ::access(path.c_str(), X_OK) == 0;
    }

    std::string home_path(const fs::path& relative) {
        const std::string home = env_value("HOME");
        return home.empty() ? std::string()
                            : (fs::path(home) / relative).string();
    }

    std::string normalize_path(const fs::path& path) {
        if (path.empty())
            return {};
        std::error_code error;
        const auto normalized = fs::weakly_canonical(fs::absolute(path), error);
        return error ? path.string() : normalized.string();
    }

    std::vector<fs::path> subdirectories(const fs::path& root) {
        std::vector<fs::path> paths;
        std::error_code error;
        for (fs::directory_iterator it(root, error), end; !error && it != end;
             it.increment(error)) {
            if (it->is_directory(error))
                paths.push_back(it->path());
        }
        std::sort(paths.begin(), paths.end());
        return paths;
    }

    std::string select_path(
        const std::vector<fs::path>& candidates, const std::string& name,
        const std::string& setting, string_list* errors
    ) {
        std::set<std::string> unique;
        for (const auto& candidate : candidates)
            unique.insert(normalize_path(candidate));
        if (unique.size() == 1U)
            return *unique.begin();
        std::string message = unique.empty() ? "missing " : "ambiguous ";
        message += name + "; set " + setting;
        for (const auto& candidate : unique)
            message += "\n  " + candidate;
        errors->push_back(message);
        return {};
    }

    std::string ndk_revision(const fs::path& root) {
        if (root.empty())
            return {};
        std::ifstream input(root / "source.properties");
        for (std::string line; std::getline(input, line);) {
            const auto separator = line.find('=');
            if (separator != std::string::npos
                && trim(line.substr(0, separator)) == "Pkg.Revision")
                return trim(line.substr(separator + 1));
        }
        return {};
    }

    std::string
    adb_path(const std::string& sdk_root, const android_settings& settings) {
        const auto adb_override = settings.path("ADB_BIN");
        if (!adb_override.empty()) {
            return normalize_path(adb_override);
        }

        if (!sdk_root.empty()) {
            const fs::path sdk_adb
                = fs::path(sdk_root) / "platform-tools" / "adb";
            if (executable_exists(sdk_adb)) {
                return sdk_adb.string();
            }
        }

        return find_command_path("adb");
    }

    std::string emulator_path(
        const std::string& sdk_root, const android_settings& settings
    ) {
        const auto emulator_override = settings.path("ANDROID_EMULATOR_BIN");
        if (!emulator_override.empty()) {
            return normalize_path(emulator_override);
        }

        if (!sdk_root.empty()) {
            const fs::path sdk_emulator
                = fs::path(sdk_root) / "emulator" / "emulator";
            if (executable_exists(sdk_emulator)) {
                return sdk_emulator.string();
            }
        }

        return find_command_path("emulator");
    }

    std::string aapt_path(
        const std::string& sdk_root, const std::string& build_tools_version,
        const android_settings& settings, string_list* errors
    ) {
        const auto aapt_override = settings.path("AAPT_BIN");
        if (!aapt_override.empty()) {
            return normalize_path(aapt_override);
        }

        if (!sdk_root.empty()) {
            if (!build_tools_version.empty()) {
                const fs::path preferred = fs::path(sdk_root) / "build-tools"
                    / build_tools_version / "aapt";
                return preferred.string();
            }

            std::vector<fs::path> candidates;
            for (const auto& version :
                 subdirectories(fs::path(sdk_root) / "build-tools"))
                if (executable_exists(version / "aapt"))
                    candidates.push_back(version / "aapt");
            if (!candidates.empty())
                return select_path(
                    candidates, "Android aapt",
                    "AAPT_BIN or ANDROID_BUILD_TOOLS_VERSION", errors
                );
        }

        return find_command_path("aapt");
    }

    bool cache_matches(
        const fs::path& build_dir, const android_environment& environment,
        std::string* error_message
    ) {
        const auto qt_toolchain
            = fs::path(environment.qt_cmake_bin).parent_path().parent_path()
            / "lib/cmake/Qt6/qt.toolchain.cmake";
        const std::vector<std::pair<std::string, std::string>> settings {
            { "ANDROID_ABI", environment.abi },
            { "CMAKE_ANDROID_ARCH_ABI", environment.abi },
            { "ANDROID_NDK", environment.ndk_root },
            { "ANDROID_NDK_ROOT", environment.ndk_root },
            { "CMAKE_ANDROID_NDK", environment.ndk_root },
            { "QT_HOST_PATH", environment.qt_host_path },
            { "CMAKE_TOOLCHAIN_FILE",
              fs::is_regular_file(qt_toolchain) ? normalize_path(qt_toolchain)
                                                : std::string() }
        };
        std::ifstream cache(build_dir / "CMakeCache.txt");
        for (std::string line; std::getline(cache, line);)
            for (const auto& [name, expected] : settings) {
                if (expected.empty() || !line.starts_with(name + ":"))
                    continue;
                const auto separator = line.find('=');
                if (separator == std::string::npos)
                    continue;
                auto actual = line.substr(separator + 1);
                if (name != "ANDROID_ABI" && name != "CMAKE_ANDROID_ARCH_ABI")
                    actual = normalize_path(actual);
                if (actual == expected)
                    continue;
                set_error(
                    error_message,
                    std::string("Android build cache conflicts with selected ")
                        .append(name)
                        .append(": ")
                        .append(actual)
                        .append(" (selected ")
                        .append(expected)
                        .append("); use a fresh Android build directory: ")
                        .append(build_dir.string())
                );
                return false;
            }
        return true;
    }

} // namespace

command_error configure_android_source_tree(
    const fs::path& project_root, const fs::path& source_dir,
    const fs::path& build_dir, const string_list& cmake_options,
    std::string* error_message, const bool capture_output
) {
    const auto path_errors = validate_local_output_paths(
        project_root, { "android/environment.json" }
    );
    if (!path_errors.empty()) {
        set_error(error_message, path_errors.front());
        return command_error::task_failed;
    }
    const auto environment = detect_android_environment(project_root);
    const auto report_path
        = local_state_dir(project_root) / "android/environment.json";
    if (!write_text_file(
            report_path, android_environment_report(environment).dump(2) + "\n",
            error_message
        ))
        return command_error::task_failed;
    if (!environment.errors.empty()) {
        std::string message = "Android environment selection failed ("
            + report_path.string() + ")";
        for (const auto& issue : environment.errors)
            message += "\n" + issue;
        set_error(error_message, message);
        return command_error::missing_local_tooling;
    }

    std::error_code fs_error;
    if (!cache_matches(build_dir, environment, error_message))
        return command_error::invalid_request;
    if (!reset_source(source_dir, build_dir, error_message)) {
        return command_error::task_failed;
    }
    fs::create_directories(build_dir, fs_error);
    if (fs_error) {
        set_error(error_message, fs_error.message());
        return command_error::task_failed;
    }

    std::vector<std::string> command {
        environment.qt_cmake_bin,
        "-S",
        source_dir.string(),
        "-B",
        build_dir.string(),
        "-DCMAKE_BUILD_TYPE=Debug",
        std::string("-DQT_HOST_PATH=") + environment.qt_host_path,
        std::string("-DANDROID_ABI=") + environment.abi,
        std::string("-DANDROID_SDK_ROOT=") + environment.sdk_root,
        std::string("-DANDROID_NDK_ROOT=") + environment.ndk_root,
        "-DECOSYSTEM_PROFILE_KDE=OFF",
        "-DECOSYSTEM_PROFILE_ANDROID=ON",
    };
    if (!environment.platform.empty())
        command.push_back("-DANDROID_PLATFORM=" + environment.platform);
    command.insert(command.end(), cmake_options.begin(), cmake_options.end());

    query_configured_outputs(build_dir);
    const auto configured_after
        = fs::file_time_type::clock::now() - std::chrono::seconds(2);
    const auto result = capture_output
        ? capture_command_result(command, source_dir)
        : captured_command { run_command(command, source_dir), {} };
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

android_environment detect_android_environment(const fs::path& project_root) {
    android_environment environment;
    const auto settings
        = read_android_settings(project_root, environment.errors);
    if (!environment.errors.empty())
        return environment;
    const auto sdk_home
        = normalize_path(settings.path("ANDROID_HOME", "ANDROID_SDK_ROOT"));
    const auto sdk_root
        = normalize_path(settings.path("ANDROID_SDK_ROOT", "ANDROID_HOME"));
    if (!sdk_home.empty() && !sdk_root.empty() && sdk_home != sdk_root)
        environment.errors.emplace_back(
            "ANDROID_HOME and ANDROID_SDK_ROOT name different SDKs"
        );
    environment.sdk_root = sdk_home.empty() ? sdk_root : sdk_home;
    if (environment.sdk_root.empty()) {
        std::vector<fs::path> candidates;
        for (const auto& candidate : { home_path(fs::path("Android") / "Sdk"),
                                       std::string("/opt/android-sdk") })
            if (!candidate.empty()
                && directory_exists(fs::path(candidate) / "platform-tools"))
                candidates.emplace_back(candidate);
        for (const auto& tool :
             { find_command_path("adb"), find_command_path("emulator") }) {
            const fs::path path = normalize_path(tool);
            if (path.parent_path().filename() == "platform-tools"
                || path.parent_path().filename() == "emulator")
                candidates.push_back(path.parent_path().parent_path());
        }
        environment.sdk_root = select_path(
            candidates, "Android SDK", "ANDROID_HOME (or ANDROID_SDK_ROOT)",
            &environment.errors
        );
    }
    if (!directory_exists(environment.sdk_root))
        environment.errors.push_back(
            "Android SDK directory is unavailable: " + environment.sdk_root
        );

    const auto requested_ndk
        = settings.get("ANDROID_NDK_VERSION", "ANDROID_NDK_ROOT");
    environment.ndk_root = normalize_path(
        settings.path("ANDROID_NDK_ROOT", "ANDROID_NDK_VERSION")
    );
    if (environment.ndk_root.empty() && !environment.sdk_root.empty()) {
        const fs::path ndks = fs::path(environment.sdk_root) / "ndk";
        if (!requested_ndk.empty()) {
            environment.ndk_root = normalize_path(ndks / requested_ndk);
        } else {
            std::vector<fs::path> candidates;
            for (const auto& candidate : subdirectories(ndks))
                if (fs::is_regular_file(
                        candidate / "build/cmake/android.toolchain.cmake"
                    ))
                    candidates.push_back(candidate);
            environment.ndk_root = select_path(
                candidates, "Android NDK",
                "ANDROID_NDK_ROOT or ANDROID_NDK_VERSION", &environment.errors
            );
        }
    }
    if (environment.ndk_root.empty()
        || !fs::is_regular_file(
            fs::path(environment.ndk_root)
            / "build/cmake/android.toolchain.cmake"
        ))
        environment.errors.push_back(
            "Android NDK lacks build/cmake/android.toolchain.cmake: "
            + environment.ndk_root
        );
    environment.ndk_version = ndk_revision(environment.ndk_root);
    if (environment.ndk_version.empty())
        environment.errors.push_back(
            "Android NDK lacks Pkg.Revision in source.properties: "
            + environment.ndk_root
        );
    else if (!requested_ndk.empty() && requested_ndk != environment.ndk_version)
        environment.errors.push_back(
            "ANDROID_NDK_VERSION does not match the selected NDK revision "
            + environment.ndk_version
        );

    // The selected Qt toolchain owns its minimum API default. An explicit
    // override is forwarded unchanged for upstream validation.
    environment.platform = settings.get("ANDROID_PLATFORM");
    environment.build_tools_version
        = settings.get("ANDROID_BUILD_TOOLS_VERSION");
    environment.qt_dir = settings.path("QT_DIR").string();
    if (environment.qt_dir.empty())
        environment.qt_dir = home_path("Qt");
    environment.qt_dir = normalize_path(environment.qt_dir);
    environment.qt_version = settings.get("QT_VER");
    environment.qt_arch = settings.get("ANDROID_QT_ARCH", "ANDROID_ABI");
    environment.abi = settings.get("ANDROID_ABI", "ANDROID_QT_ARCH");
    const std::vector<std::pair<std::string, std::string>> architectures {
        { "android_arm64_v8a", "arm64-v8a" },
        { "android_armv7", "armeabi-v7a" },
        { "android_x86", "x86" },
        { "android_x86_64", "x86_64" }
    };
    for (const auto& [arch, abi] : architectures) {
        if (environment.qt_arch == arch && environment.abi.empty())
            environment.abi = abi;
        if (environment.abi == abi && environment.qt_arch.empty())
            environment.qt_arch = arch;
    }
    if (!environment.abi.empty()
        && std::none_of(
            architectures.begin(), architectures.end(),
            [&](const auto& item) { return item.second == environment.abi; }
        ))
        environment.errors.push_back(
            "unsupported ANDROID_ABI: " + environment.abi
        );
    if (!environment.qt_arch.empty()
        && std::none_of(
            architectures.begin(), architectures.end(), [&](const auto& item) {
                return item.first == environment.qt_arch
                    && item.second == environment.abi;
            }
        ))
        environment.errors.push_back(
            "ANDROID_QT_ARCH is unsupported or conflicts with ANDROID_ABI: "
            + environment.qt_arch
        );
    environment.qt_cmake_bin
        = normalize_path(settings.path("ANDROID_CMAKE_BIN"));
    if (environment.qt_cmake_bin.empty()) {
        std::vector<fs::path> versions = environment.qt_version.empty()
            ? subdirectories(environment.qt_dir)
            : std::vector<fs::path> { fs::path(environment.qt_dir)
                                      / environment.qt_version };
        std::vector<fs::path> candidates;
        for (const auto& version : versions)
            for (const auto& [arch, abi] : architectures) {
                const auto binary = version / arch / "bin/qt-cmake";
                if ((environment.qt_arch.empty() || environment.qt_arch == arch)
                    && (environment.abi.empty() || environment.abi == abi)
                    && executable_exists(binary))
                    candidates.push_back(binary);
            }
        environment.qt_cmake_bin = select_path(
            candidates, "Qt Android kit",
            "ANDROID_CMAKE_BIN or QT_DIR/QT_VER with ANDROID_ABI (or "
            "ANDROID_QT_ARCH)",
            &environment.errors
        );
    }
    const fs::path kit
        = fs::path(environment.qt_cmake_bin).parent_path().parent_path();
    if (kit.filename() == "gcc_64" || kit.filename() == "clang_64"
        || kit.filename() == "macos")
        environment.errors.push_back(
            "ANDROID_CMAKE_BIN selects a desktop Qt kit: " + kit.string()
        );
    for (const auto& [arch, abi] : architectures)
        if (kit.filename() == arch) {
            if ((!environment.abi.empty() && environment.abi != abi)
                || (!environment.qt_arch.empty()
                    && environment.qt_arch != arch))
                environment.errors.push_back(
                    "selected Qt Android kit conflicts with "
                    "ANDROID_ABI/ANDROID_QT_ARCH: "
                    + kit.string()
                );
            environment.qt_arch = arch;
            environment.abi = abi;
            environment.qt_version = kit.parent_path().filename().string();
        }
    if (environment.abi.empty())
        environment.errors.emplace_back(
            "cannot infer Android ABI; set ANDROID_ABI for the selected "
            "qt-cmake"
        );
    if (!executable_exists(environment.qt_cmake_bin))
        environment.errors.push_back(
            "Qt Android qt-cmake is not executable: " + environment.qt_cmake_bin
        );
    environment.qt_host_path = normalize_path(settings.path("QT_HOST_PATH"));
    if (environment.qt_host_path.empty() && !environment.qt_cmake_bin.empty()) {
        std::vector<fs::path> candidates;
        for (const auto* host : { "gcc_64", "clang_64", "macos" }) {
            const auto candidate = kit.parent_path() / host;
            if (fs::is_regular_file(
                    candidate / "lib/cmake/Qt6/Qt6Config.cmake"
                ))
                candidates.push_back(candidate);
        }
        environment.qt_host_path = select_path(
            candidates, "Qt host kit", "QT_HOST_PATH", &environment.errors
        );
    }
    if (!directory_exists(environment.qt_host_path))
        environment.errors.push_back(
            "Qt host directory is unavailable; set QT_HOST_PATH: "
            + environment.qt_host_path
        );
    environment.emulator_bin = emulator_path(environment.sdk_root, settings);
    environment.avd_name = settings.get("ANDROID_AVD_NAME");
    if (environment.avd_name.find('/') != std::string::npos
        || environment.avd_name.find('\\') != std::string::npos)
        environment.errors.emplace_back(
            "ANDROID_AVD_NAME must be an AVD name without path separators"
        );

    environment.serial = settings.get("ANDROID_SERIAL");
    environment.boot_timeout = settings.get("ANDROID_EMULATOR_BOOT_TIMEOUT");
    environment.quick_backend = settings.get("ANDROID_QT_QUICK_BACKEND");
    if (environment.quick_backend.empty())
        environment.quick_backend = "default";
    if (environment.quick_backend != "default"
        && environment.quick_backend != "software"
        && environment.quick_backend != "vulkan")
        environment.deployment_errors.emplace_back(
            "ANDROID_QT_QUICK_BACKEND must be default, software or vulkan"
        );
    environment.adb_bin = adb_path(environment.sdk_root, settings);
    environment.aapt_bin = aapt_path(
        environment.sdk_root, environment.build_tools_version, settings,
        &environment.deployment_errors
    );
    if (!executable_exists(environment.aapt_bin))
        environment.deployment_errors.push_back(
            "aapt is unavailable; set AAPT_BIN or ANDROID_BUILD_TOOLS_VERSION: "
            + environment.aapt_bin
        );
    if (!executable_exists(environment.adb_bin))
        environment.deployment_errors.push_back(
            "adb is unavailable; set ADB_BIN or install SDK platform-tools: "
            + environment.adb_bin
        );

    return environment;
}

json android_environment_report(const android_environment& environment) {
    return { { "sdk_root", environment.sdk_root },
             { "ndk_root", environment.ndk_root },
             { "ndk_version", environment.ndk_version },
             { "qt_cmake_bin", environment.qt_cmake_bin },
             { "qt_host_path", environment.qt_host_path },
             { "qt_version", environment.qt_version },
             { "qt_arch", environment.qt_arch },
             { "abi", environment.abi },
             { "platform",
               environment.platform.empty() ? "Qt toolchain default"
                                            : environment.platform },
             { "aapt_bin", environment.aapt_bin },
             { "adb_bin", environment.adb_bin },
             { "emulator_bin", environment.emulator_bin },
             { "avd_name", environment.avd_name },
             { "qt_quick_backend", environment.quick_backend },
             { "errors", environment.errors },
             { "deployment_errors", environment.deployment_errors } };
}

} // namespace ecosystem
