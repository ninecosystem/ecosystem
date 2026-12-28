#pragma once

#include "cli/common_args.hpp"

#include <functional>

namespace ecosystem {

/// Binds one actor's name and usage text to its request handler. The handler
/// receives a single command and borrows the streams for that invocation.
struct actor_frontend {
    std::string name;
    std::string usage;
    std::function<int(const args_list&, std::ostream&, std::ostream&)> execute;
};

/// Interpret frontend options and split chained requests before dispatch.
/// Empty input and explicit help print usage and succeed. A malformed
/// chain reports invalid_request before any handler runs.
int run_actor_frontend(
    const actor_frontend& frontend, const args_list& args, std::ostream& out,
    std::ostream& err
);

} // namespace ecosystem
