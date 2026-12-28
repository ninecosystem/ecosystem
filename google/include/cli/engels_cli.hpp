#pragma once

#include <iosfwd>
#include <string>
#include <vector>

namespace ecosystem {

/// Process entry point. Skip argv[0] and write to the standard streams.
int run_engels(int argc, const char* const* argv);

/// Execute Engels commands using arguments without the executable name.
/// The dispatcher never forwards unknown commands to Marx.
int run_engels_cli(
    const std::vector<std::string>& args, std::ostream& out, std::ostream& err
);

} // namespace ecosystem
