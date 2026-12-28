#pragma once

#include "analysis/clang.hpp"

#include <filesystem>
#include <optional>

namespace ecosystem {

/// A skipped clang-tidy run carries a reason. Check clang_tidy_used before
/// interpreting its exit code.
struct tidy_check_report {
    cxx_analysis_report analysis;
    bool compilation_database_available = false;
    std::string compilation_database;
    bool clang_tidy_available = false;
    std::string clang_tidy_path;
    bool clang_tidy_used = false;
    bool clang_tidy_configuration_error = false;
    int clang_tidy_exit_code = 0;
    string_list clang_tidy_output;
    std::string clang_tidy_skip_reason;
    json execution = json::array();
};

/// Run compiler analysis and collect clang-tidy diagnostics against the same
/// source selection.
tidy_check_report run_tidy_check(
    const manifest& value, const std::filesystem::path& project_root,
    const std::optional<artifact_ref>& requested_artifact, bool include_tests,
    bool include_benchmarks, const std::string& profile
);

json to_json(const tidy_check_report& value);

} // namespace ecosystem
