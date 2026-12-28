#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace ecosystem {

/// Process entry point. Skip argv[0] and write to the standard streams.
int run_marx(int argc, const char* const* argv);

/// Execute Marx commands using arguments without the executable name.
/// Engels commands are rejected even when both actors share a workspace.
int run_marx_cli(
    const std::vector<std::string>& args, std::ostream& out, std::ostream& err
);

} // namespace ecosystem
