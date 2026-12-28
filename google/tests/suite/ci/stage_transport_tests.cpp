#include "../ci.hpp"
#include "../test_support.hpp"

namespace ecosystem_test_support {

void test_ci_stage_failures() {
    const std::string action = ecosystem::render_required_text_template(
        "bot/.github/actions/run-ecosystem-stage/action.yml.tpl", {}
    );
    const std::string marker = "      run: |\n";
    const auto start = action.find(marker);
    require_true(
        start != std::string::npos,
        "stage action must contain its shell program"
    );
    std::istringstream lines(action.substr(start + marker.size()));
    std::string program, line;
    while (std::getline(lines, line)) {
        program
            += (line.starts_with("        ") ? line.substr(8) : line) + "\n";
    }

    struct stage_case {
        std::string command;
        std::string status;
        int exit_code;
        bool broken_log = false;
    };

    for (const auto& item : std::vector<stage_case> {
             { "false\nprintf should-not-run", "failed", 1 },
             { "false | cat", "failed", 1 },
             { "printf success", "passed", 0 },
             { "echo stdout; echo stderr >&2", "passed", 0 },
             { "exit 3", "skipped", 3 },
             { "exit 4", "failed", 4 },
             { "exit 127", "failed", 127 },
             { "printf streamed", "failed", 9, true },
             { "printf streamed", "failed", 3, true },
         }) {
        temp_dir root;
        std::string script = program;
        for (const auto& [name, value] :
             std::vector<std::pair<std::string, std::string>> {
                 { "stage-id", "audit" },
                 { "stage-label", "Audit" },
                 { "shell-command", item.command },
                 { "skipped-exit-codes", "3" },
             }) {
            const std::string token = "${{ inputs." + name + " }}";
            std::size_t offset = 0;
            while ((offset = script.find(token, offset)) != std::string::npos) {
                script.replace(offset, token.size(), value);
                offset += value.size();
            }
        }
        const fs::path command = root.path() / "stage.sh";
        const fs::path outputs = root.path() / "outputs";
        write_text(command, script);
        if (item.broken_log)
            write_executable_script(
                root.path() / "bin/tee",
                "#!/bin/sh\n/usr/bin/tee \"$@\"\nexit "
                    + std::to_string(item.exit_code) + "\n"
            );
        const auto result = ecosystem::capture_command_result(
            { "bash", "-e", "-o", "pipefail", command.string() }, root.path(),
            { { "PATH",
                (root.path() / "bin").string() + ":" + current_path_env() },
              { "GITHUB_OUTPUT", outputs.string() },
              { "GITHUB_STEP_SUMMARY", (root.path() / "summary").string() } }
        );
        require_true(
            result.exit_code == 0,
            "stage must keep the workflow alive to report: " + result.output
        );
        require_contains(
            read_text(outputs), "status=" + item.status + "\n",
            "stage status must reflect every failure"
        );
        require_contains(
            read_text(outputs),
            "exit-code=" + std::to_string(item.exit_code) + "\n",
            "stage must retain the child exit status"
        );
        require_not_contains(
            read_text(
                root.path() / ".ecosystem/github/reports/audit/output.log"
            ),
            "should-not-run", "stage must stop after an intermediate failure"
        );
        require_contains(
            read_text(root.path() / "summary"),
            "duration seconds:", "every stage records elapsed duration"
        );
        if (item.command == "echo stdout; echo stderr >&2")
            for (const auto* stream : { "stdout", "stderr" }) {
                require_contains(
                    result.output, stream, "both streams reach hosted output"
                );
                require_contains(
                    read_text(
                        root.path()
                        / ".ecosystem/github/reports/audit/output.log"
                    ),
                    stream, "both streams remain in the captured log"
                );
            }
        if (item.command.starts_with("printf"))
            require_contains(
                result.output,
                item.command == "printf success" ? "success" : "streamed",
                "child progress must reach hosted output while retaining logs"
            );
    }
}

} // namespace ecosystem_test_support
