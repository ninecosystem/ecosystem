#include "workspace/compat.hpp"

#include "command_internal.hpp"

#include "workspace/project.hpp"
#include "workspace/source_dependencies.hpp"
#include "workspace/sync.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

namespace ecosystem {
namespace compat_support {

    namespace fs = std::filesystem;

    struct compiler {
        std::string label;
        fs::path path;
        std::string version;
        fs::path c_path;
    };

    std::vector<std::string>
    split(const std::string& text, const char separator) {
        std::vector<std::string> parts;
        std::stringstream stream(text);
        std::string part;
        while (std::getline(stream, part, separator))
            if (!part.empty())
                parts.push_back(part);
        return parts;
    }

    std::string first_line(const std::string& text) {
        return text.substr(0, text.find('\n'));
    }

    /// The matching C driver keeps mixed C/C++ projects on one toolchain.
    fs::path c_driver(const fs::path& cxx) {
        auto name = cxx.filename().string();
        for (const auto& [from, to] :
             { std::pair { "clang++", "clang" }, std::pair { "g++", "gcc" } })
            if (const auto at = name.find(from); at != std::string::npos) {
                name.replace(at, std::string(from).size(), to);
                const auto candidate = cxx.parent_path() / name;
                if (fs::exists(candidate))
                    return candidate;
            }
        return {};
    }

    std::vector<compiler> discover(const compat_request& request) {
        std::vector<std::string> names = request.compilers;
        if (names.empty()) {
            if (const char* cxx = std::getenv("CXX"); cxx != nullptr && *cxx)
                names.emplace_back(cxx);
            for (const auto* name : { "c++", "clang++", "g++" })
                names.emplace_back(name);
            for (int version = 30; version >= 9; --version) {
                names.push_back("clang++-" + std::to_string(version));
                names.push_back("g++-" + std::to_string(version));
            }
        }
        std::vector<compiler> found;
        std::set<fs::path> seen;
        for (const auto& name : names) {
            const fs::path path = name.find('/') != std::string::npos
                ? fs::path(name)
                : fs::path(find_command_path(name));
            std::error_code error;
            if (path.empty() || !fs::exists(path, error))
                continue;
            const auto real = fs::canonical(path, error);
            if (error || !seen.insert(real).second)
                continue;
            const auto version
                = first_line(capture_command({ path.string(), "--version" }));
            auto label = path.filename().string();
            std::replace(label.begin(), label.end(), '+', 'x');
            found.push_back({ label, path, version, c_driver(path) });
        }
        return found;
    }

    std::size_t count_warnings(const std::string& output) {
        std::size_t count = 0;
        for (std::size_t at = output.find("warning:"); at != std::string::npos;
             at = output.find("warning:", at + 1))
            ++count;
        return count;
    }

    std::string tail(const std::string& output, const std::size_t lines = 12) {
        std::size_t at = output.size();
        for (std::size_t seen = 0; seen <= lines && at > 0; ++seen) {
            const auto previous = output.rfind('\n', at - 1);
            if (previous == std::string::npos) {
                at = 0;
                break;
            }
            at = previous;
        }
        return output.substr(at == 0 ? 0 : at + 1);
    }

} // namespace compat_support

compat_request compat_request_from_environment() {
    using namespace compat_support;
    compat_request request;
    if (const char* compilers = std::getenv("ECOSYSTEM_COMPAT_COMPILERS"))
        request.compilers = split(compilers, ':');
    if (const char* standards = std::getenv("ECOSYSTEM_COMPAT_STANDARDS"))
        for (const auto& item : split(standards, ','))
            try {
                request.standards.push_back(std::stoi(item));
            } catch (const std::exception&) { }
    return request;
}

compat_report run_compat_matrix(
    const manifest& value, const std::filesystem::path& project_root,
    const compat_request& request
) {
    using namespace compat_support;
    compat_report report;
    report.project = value.id;
    report.declared_standard = value.cpp_standard;
    if (const auto issues
        = validate_local_output_paths(project_root, { "compat" });
        !issues.empty()) {
        report.errors = issues;
        return report;
    }
    std::set<int> standards(request.standards.begin(), request.standards.end());
    if (standards.empty())
        standards = { 17, 20, 23, value.cpp_standard };
    const auto compilers = discover(request);
    if (compilers.empty()) {
        report.errors.emplace_back(
            "no C++ compiler found for the compat matrix"
        );
        return report;
    }
    const auto ctest = find_command_path("ctest");
    if (ctest.empty()) {
        report.errors.emplace_back("ctest is required for the compat matrix");
        return report;
    }
    const auto selected = select_local_features(project_root, value);
    const auto test_targets
        = command_support::collect_test_targets(selected, std::nullopt);
    std::map<std::string, string_list> dependency_options;
    for (const auto* profile : { "debug", "release" }) {
        std::string error;
        if (prepare_source_dependencies(
                project_root, selected, profile, &dependency_options[profile],
                &error
            )
            != command_error::ok) {
            report.errors.push_back(
                std::string(profile) + " source providers failed: " + error
            );
            return report;
        }
    }
    const auto root = local_state_dir(project_root) / "compat";
    // results[standard][compiler] -> passed
    std::map<int, std::map<std::string, bool>> results;
    const auto run_cell = [&](const compiler& item, const int standard,
                              const std::string& profile) {
        const auto start = std::chrono::steady_clock::now();
        auto variant = selected;
        variant.cpp_standard = standard;
        const auto source
            = root / ("cxx" + std::to_string(standard)) / "source";
        const std::string configuration
            = profile == "debug" ? "Debug" : "Release";
        const auto build = root
            / (item.label + "-cxx" + std::to_string(standard) + "-" + profile);
        json cell { { "compiler", item.label },
                    { "path", item.path.string() },
                    { "version", item.version },
                    { "standard", standard },
                    { "configuration", configuration } };
        std::string stage = "configure";
        std::string output;
        std::string error;
        bool passed = false;
        try {
            const auto local = local_state_dir(project_root);
            const auto path_errors = validate_local_output_paths(
                project_root,
                { (source / "CMakeLists.txt").lexically_relative(local),
                  build.lexically_relative(local) }
            );
            if (!path_errors.empty())
                throw std::runtime_error(path_errors.front());
            write_local_cmake_files(
                project_root, source,
                generate_cmake_files(
                    variant, project_root, cmake_surface::developer
                )
            );
            auto options = dependency_options.at(profile);
            options.insert(
                options.end(),
                { "-DECOSYSTEM_PROJECT_ROOT:PATH=" + project_root.string(),
                  "-DCMAKE_CXX_COMPILER=" + item.path.string(),
                  test_targets.empty() ? "-DECOSYSTEM_BUILD_TESTS=OFF"
                                       : "-DECOSYSTEM_BUILD_TESTS=ON",
                  "-DECOSYSTEM_BUILD_BENCHMARKS=OFF",
                  "-DECOSYSTEM_ENABLE_COVERAGE=OFF",
                  "-DECOSYSTEM_PROFILE_KDE=OFF",
                  "-DECOSYSTEM_PROFILE_ANDROID=OFF" }
            );
            if (!item.c_path.empty())
                options.push_back("-DCMAKE_C_COMPILER=" + item.c_path.string());
            if (configure_cmake_source_tree(
                    source, build, options, configuration, &error, true
                )
                != command_error::ok) {
                output = error;
                throw std::runtime_error("configure failed");
            }
            stage = "build";
            const auto built = capture_command_result(
                { "cmake", "--build", build.string(), "--config",
                  configuration }
            );
            output = built.output;
            cell["warnings"] = count_warnings(built.output);
            if (built.exit_code != 0)
                throw std::runtime_error("build failed");
            cell["tests_ran"] = false;
            cell["test_status"] = "not_applicable";
            if (!test_targets.empty()) {
                stage = "tests";
                const auto tested = capture_command_result(
                    { ctest, "--test-dir", build.string(), "-C", configuration,
                      "--output-on-failure", "--no-tests=error", "-R",
                      command_support::ctest_regex_for(test_targets) },
                    {}, { { "LC_ALL", "C" } }
                );
                output = tested.output;
                const bool ran
                    = output.find("% tests passed") != std::string::npos;
                const bool incomplete = !ran
                    || output.find("The following tests did not run")
                        != std::string::npos;
                cell["tests_ran"] = !incomplete;
                cell["test_status"] = incomplete ? "incomplete"
                    : tested.exit_code != 0      ? "failed"
                                                 : "passed";
                if (incomplete || tested.exit_code != 0)
                    throw std::runtime_error("tests failed or did not run");
            }
            stage = "passed";
            passed = true;
        } catch (const std::exception& failure) {
            cell["output_tail"]
                = output.empty() ? failure.what() : tail(output);
        }
        cell["stage"] = stage;
        cell["passed"] = passed;
        cell["seconds"] = std::chrono::duration<double>(
                              std::chrono::steady_clock::now() - start
        )
                              .count();
        if (!passed) {
            diagnostic_finding finding;
            finding.rule = "compat." + stage;
            finding.file = "manifest.json";
            finding.entity_kind = "compiler";
            finding.entity = item.label + " " + configuration + " c++"
                + std::to_string(standard);
            finding.message = item.label + " " + configuration + " fails at "
                + stage + " with C++" + std::to_string(standard);
            finding.category = "compatibility";
            // Failing the authored mode is a real defect; other modes are
            // empirical observations.
            finding.severity
                = standard == value.cpp_standard ? "warning" : "hint";
            finding.authority = "external";
            finding.measurements = { { "compiler", item.version },
                                     { "standard", standard },
                                     { "configuration", configuration },
                                     { "stage", stage } };
            report.findings.push_back(std::move(finding));
        }
        report.cells.push_back(std::move(cell));
        return passed;
    };
    for (const auto& item : compilers) {
        std::optional<int> lowest;
        for (const int standard : standards) {
            bool all_passed = true;
            for (const auto* profile : { "debug", "release" })
                if (!run_cell(item, standard, profile))
                    all_passed = false;
            results[standard][item.label] = all_passed;
            if (all_passed && !lowest)
                lowest = standard;
        }
        report.compilers.push_back(
            json { { "compiler", item.label },
                   { "version", item.version },
                   { "lowest_passing_standard",
                     lowest ? json(*lowest) : json(nullptr) } }
        );
    }
    // Compiler-specific outcomes: one mode passes on some compilers only.
    for (const auto& [standard, outcomes] : results) {
        const auto passes
            = std::ranges::count_if(outcomes, [](const auto& entry) {
                  return entry.second;
              });
        if (passes > 0 && static_cast<std::size_t>(passes) < outcomes.size())
            for (auto& summary : report.compilers)
                if (!outcomes.at(summary.at("compiler").get<std::string>()))
                    summary["compiler_specific_failures"].push_back(standard);
    }
    return report;
}

json to_json(const compat_report& report) {
    json findings = json::array();
    for (const auto& finding : report.findings)
        findings.push_back(to_json(finding));
    return json { { "project", report.project },
                  { "profile", "compat" },
                  { "status",
                    !report.errors.empty()        ? "failed"
                        : report.findings.empty() ? "clean"
                                                  : "findings" },
                  { "declared_standard", report.declared_standard },
                  { "findings", findings },
                  { "errors", report.errors },
                  { "compilers", report.compilers },
                  { "cells", report.cells } };
}

} // namespace ecosystem
