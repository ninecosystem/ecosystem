#include "cli/engels_args.hpp"

namespace ecosystem::engels_cli_support {

bool parse_report_options(
    args_list* args, report_options* options, std::string* error_message
) {
    args_list remaining;
    bool output_selected = false;
    for (std::size_t index = 0; index < args->size(); ++index) {
        const auto& arg = args->at(index);
        if (arg == "--json" || arg == "--markdown") {
            if (output_selected) {
                *error_message = "choose --json or --markdown only once";
                return false;
            }
            output_selected = true;
            options->json_output = arg == "--json";
            if (arg == "--markdown")
                options->view.format = diagnostic_format::markdown;
        } else if (
            arg == "--category" || arg == "--severity" || arg == "--profile"
        ) {
            auto& target = arg == "--category" ? options->view.category
                : arg == "--severity"          ? options->view.severity
                                               : options->build_profile;
            if (target || index + 1 == args->size()
                || args->at(index + 1).empty()
                || args->at(index + 1).starts_with("--")) {
                *error_message
                    = arg + " requires one nonempty value, only once";
                return false;
            }
            target = args->at(++index);
        } else if (arg == "--variant" || arg.starts_with("--variant=")) {
            // The attached form admits arguments that begin with "--".
            if (arg == "--variant"
                && (index + 1 == args->size()
                    || args->at(index + 1).starts_with("--"))) {
                *error_message = "--variant requires compiler arguments; use "
                                 "--variant=<args> when they start with --";
                return false;
            }
            options->variants.push_back(
                arg == "--variant"
                    ? args->at(++index)
                    : arg.substr(std::string("--variant=").size())
            );
        } else {
            remaining.push_back(arg);
        }
    }
    if (options->json_output
        && (options->view.category || options->view.severity)) {
        *error_message
            = "--json emits the full snapshot; filters require a display view";
        return false;
    }
    *args = std::move(remaining);
    return true;
}

} // namespace ecosystem::engels_cli_support
