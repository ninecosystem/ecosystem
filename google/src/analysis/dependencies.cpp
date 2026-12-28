#include "analysis/dependencies.hpp"

#include "dependencies_internal.hpp"
#include "workspace/project.hpp"
#include "workspace/tooling.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <tuple>

namespace ecosystem {
namespace dependency_support {

    fs::path normalized_path(const fs::path& path) {
        std::error_code error;
        auto result = fs::weakly_canonical(path, error);
        return error ? path.lexically_normal() : result;
    }

    fs::path file_path(CXFile file) {
        // A command may resolve relative include paths under its own working
        // directory, which need not be the Engels process directory.
        auto path
            = analysis_support::to_string(clang_File_tryGetRealPathName(file));
        if (path.empty())
            path = analysis_support::to_string(clang_getFileName(file));
        return normalized_path(path);
    }

    bool is_translation_unit(const fs::path& path) {
        const auto extension = path.extension();
        return extension == ".c" || extension == ".cc" || extension == ".cpp"
            || extension == ".cxx";
    }

    bool is_header(const fs::path& path) {
        const auto extension = path.extension();
        return extension == ".h" || extension == ".hh" || extension == ".hpp"
            || extension == ".hxx" || extension == ".tpp";
    }

    std::map<fs::path, owned_file>
    ownership_map(const manifest& value, const fs::path& root) {
        std::map<fs::path, owned_file> owners;
        for (const auto& item : value.artifacts) {
            if (!item.ownership)
                continue;
            const auto id = format_artifact_ref({ item.namespace_id, item.id });
            // The layer comes from the path below the artifact root:
            // include/, src/, tests/ or benchmarks/ (headers live in several).
            const auto add = [&](const std::vector<fs::path>& files) {
                for (const auto& file : files) {
                    const auto local = file.lexically_relative(item.root);
                    const auto layer
                        = local.empty() || local.begin() == local.end()
                        ? std::string()
                        : local.begin()->generic_string();
                    owners.try_emplace(
                        normalized_path(root / file),
                        owned_file { id, layer, file }
                    );
                }
            };
            add(item.ownership->headers);
            add(item.ownership->sources);
            add(item.ownership->tests);
            add(item.ownership->benchmarks);
        }
        return owners;
    }

    void collection::record_include(include_edge edge) {
        const auto it = edges.try_emplace(std::move(edge)).first;
        if (owners.contains(it->first.includer)
            && owners.contains(it->first.included))
            it->second.insert(context_id);
    }

    void record_inclusion(
        CXFile included, CXSourceLocation* stack, const unsigned depth,
        CXClientData data
    ) {
        auto& state = *static_cast<collection*>(data);
        const auto target = file_path(included);
        state.reached.insert(target);
        if (state.owners.contains(target))
            state.entered[target].insert(state.context_id);
        if (depth == 0U)
            return;
        CXFile includer = nullptr;
        unsigned line = 0;
        clang_getSpellingLocation(stack[0], &includer, &line, nullptr, nullptr);
        if (includer == nullptr)
            return;
        state.record_include({ file_path(includer), line, target });
    }

    // Ranges the preprocessor skipped in one successful parse. A range is
    // keyed by its exact lines, so #if/#else halves stay distinct.
    void record_skipped(CXTranslationUnit unit, collection& state) {
        CXSourceRangeList* ranges = clang_getAllSkippedRanges(unit);
        if (ranges == nullptr)
            return;
        for (unsigned index = 0; index < ranges->count; ++index) {
            CXFile file = nullptr;
            unsigned line = 0;
            unsigned end_line = 0;
            clang_getSpellingLocation(
                clang_getRangeStart(ranges->ranges[index]), &file, &line,
                nullptr, nullptr
            );
            clang_getSpellingLocation(
                clang_getRangeEnd(ranges->ranges[index]), nullptr, &end_line,
                nullptr, nullptr
            );
            if (file == nullptr)
                continue;
            auto path = file_path(file);
            if (state.owners.contains(path))
                state.skipped[{ std::move(path), line, end_line }].insert(
                    state.context_id
                );
        }
        clang_disposeSourceRangeList(ranges);
    }

    struct parse_context {
        CXIndex index = clang_createIndex(0, 0);
        CXCompilationDatabase database = nullptr;

        parse_context() = default;
        parse_context(const parse_context&) = delete;
        parse_context& operator=(const parse_context&) = delete;

        ~parse_context() {
            if (database != nullptr)
                clang_CompilationDatabase_dispose(database);
            if (index != nullptr)
                clang_disposeIndex(index);
        }
    };

    // getCompileCommands may synthesize a command for a file that was never
    // configured. Only the database's explicit entries establish coverage.
    struct command_variant {
        unsigned command_index = 1;
        std::vector<unsigned> entries;
    };

    struct file_commands {
        unsigned entries = 0;
        // Normalized argument order gives witnesses stable IDs when CMake
        // reorders the same commands. Keep the original file-local ordinals.
        std::map<std::vector<std::string>, command_variant> variants;
    };

    std::map<fs::path, file_commands>
    configured_commands(CXCompilationDatabase database) {
        std::map<fs::path, file_commands> result;
        if (!database)
            return result;
        auto commands
            = clang_CompilationDatabase_getAllCompileCommands(database);
        for (unsigned i = 0; i < clang_CompileCommands_getSize(commands); ++i) {
            auto command = clang_CompileCommands_getCommand(commands, i);
            const fs::path file = analysis_support::to_string(
                clang_CompileCommand_getFilename(command)
            );
            const fs::path directory = analysis_support::to_string(
                clang_CompileCommand_getDirectory(command)
            );
            const auto path = normalized_path(directory / file);
            auto& group = result[path];
            ++group.entries;
            const auto [variant, inserted] = group.variants.try_emplace(
                analysis_support::command_args(command, path)
            );
            if (inserted)
                variant->second.command_index
                    = static_cast<unsigned>(group.variants.size());
            variant->second.entries.push_back(group.entries);
        }
        clang_CompileCommands_dispose(commands);
        return result;
    }

    /// Returns the first error diagnostic, or an empty string on success.
    std::string parse_inclusions(
        parse_context& context, const fs::path& file,
        std::vector<std::string> args, collection& state
    ) {
        args.emplace_back("-Wno-error");
        std::vector<const char*> raw;
        raw.reserve(args.size());
        for (const auto& arg : args)
            raw.push_back(arg.c_str());
        CXTranslationUnit unit = nullptr;
        const auto status = clang_parseTranslationUnit2(
            context.index, file.c_str(), raw.data(),
            static_cast<int>(raw.size()), nullptr, 0,
            CXTranslationUnit_KeepGoing
                | CXTranslationUnit_DetailedPreprocessingRecord,
            &unit
        );
        if (status != CXError_Success || unit == nullptr)
            return "unable to parse translation unit";
        std::string first_error;
        for (unsigned index = 0; index < clang_getNumDiagnostics(unit);
             ++index) {
            const auto diagnostic = clang_getDiagnostic(unit, index);
            if (first_error.empty()
                && clang_getDiagnosticSeverity(diagnostic)
                    >= CXDiagnostic_Error)
                first_error
                    = analysis_support::to_string(clang_formatDiagnostic(
                        diagnostic, clang_defaultDiagnosticDisplayOptions()
                    ));
            clang_disposeDiagnostic(diagnostic);
        }
        if (first_error.empty()) {
            clang_getInclusions(unit, record_inclusion, &state);
            record_skipped(unit, state);
        }
        collect_declarations(unit, state, first_error.empty());
        clang_disposeTranslationUnit(unit);
        return first_error;
    }

    struct artifact_pair {
        std::string from;
        std::string to;

        auto operator<=>(const artifact_pair&) const = default;
    };

    struct lifted_edge {
        std::vector<std::pair<const owned_file*, include_edge>> evidence;
    };

    std::set<std::string> reachable(
        const std::map<std::string, std::set<std::string>>& declared,
        const std::string& start
    ) {
        std::set<std::string> seen;
        std::vector<std::string> pending { start };
        while (!pending.empty()) {
            const auto current = pending.back();
            pending.pop_back();
            const auto found = declared.find(current);
            if (found == declared.end())
                continue;
            for (const auto& next : found->second)
                if (seen.insert(next).second)
                    pending.push_back(next);
        }
        return seen;
    }

    /// Tarjan's strongly connected components over observed artifact edges.
    std::vector<std::vector<std::string>>
    components(const std::map<std::string, std::set<std::string>>& graph) {
        std::map<std::string, int> order;
        std::map<std::string, int> low;
        std::set<std::string> on_stack;
        std::vector<std::string> stack;
        std::vector<std::vector<std::string>> result;
        int counter = 0;
        std::function<void(const std::string&)> visit
            = [&](const std::string& node) {
                  order[node] = low[node] = counter++;
                  stack.push_back(node);
                  on_stack.insert(node);
                  if (const auto found = graph.find(node); found != graph.end())
                      for (const auto& next : found->second) {
                          if (!order.contains(next)) {
                              visit(next);
                              low[node] = std::min(low[node], low[next]);
                          } else if (on_stack.contains(next)) {
                              low[node] = std::min(low[node], order[next]);
                          }
                      }
                  if (low[node] != order[node])
                      return;
                  std::vector<std::string> members;
                  std::string member;
                  do {
                      member = stack.back();
                      stack.pop_back();
                      on_stack.erase(member);
                      members.push_back(member);
                  } while (member != node);
                  if (members.size() > 1U) {
                      std::sort(members.begin(), members.end());
                      result.push_back(std::move(members));
                  }
              };
        for (const auto& [node, targets] : graph) {
            static_cast<void>(targets);
            if (!order.contains(node))
                visit(node);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    diagnostic_finding finding_for(
        const std::string& rule, const std::string& severity,
        const owned_file& owner, const include_edge& edge,
        const owned_file& target, std::string message
    ) {
        diagnostic_finding finding;
        finding.rule = rule;
        finding.artifact = owner.artifact;
        finding.file = owner.relative.generic_string();
        finding.line = std::max(edge.line, 1U);
        finding.entity_kind = "include";
        finding.entity = target.relative.generic_string();
        finding.message = std::move(message);
        finding.category = "dependencies";
        finding.severity = severity;
        finding.authority = "manifesto";
        finding.enforcement = "advisory";
        return finding;
    }

} // namespace dependency_support

dependency_report analyze_include_dependencies(
    const manifest& value, const std::filesystem::path& project_root,
    const std::optional<artifact_ref>& requested,
    const std::string& build_profile,
    const std::vector<std::vector<std::string>>& hints
) {
    using namespace dependency_support;
    dependency_report report;
    report.project = value.id;
    report.requested_artifact = requested;
    if (requested && !resolve_artifact(value, requested)) {
        report.errors.push_back(
            "unknown artifact request: " + format_artifact_ref(*requested)
        );
        return report;
    }
    const auto root = normalized_path(project_root);
    const auto owners = ownership_map(value, root);
    std::map<std::string, const artifact*> artifacts;
    std::map<std::string, std::set<std::string>> declared;
    for (const auto& item : value.artifacts) {
        const auto id = format_artifact_ref({ item.namespace_id, item.id });
        artifacts[id] = &item;
        auto& targets = declared[id];
        for (const auto& link : item.link)
            if (const auto parsed = parse_artifact_ref(link))
                targets.insert(format_artifact_ref(*parsed));
    }

    parse_context context;
    if (context.index == nullptr) {
        report.errors.emplace_back("unable to create the Clang analysis index");
        return report;
    }
    const auto database_dir = local_build_dir(project_root, build_profile);
    if (fs::exists(database_dir / "compile_commands.json")) {
        CXCompilationDatabase_Error error = CXCompilationDatabase_NoError;
        context.database = clang_CompilationDatabase_fromDirectory(
            database_dir.c_str(), &error
        );
        if (error != CXCompilationDatabase_NoError) {
            report.errors.push_back(
                "unable to read "
                + (database_dir / "compile_commands.json").string()
            );
            return report;
        }
    }
    const auto include_dirs
        = manifest_include_dirs(value, project_root, std::nullopt, true, true);
    const auto system_includes
        = analysis_support::detected_system_include_args();
    // Every owned translation unit, then headers no translation unit reached:
    // header-only artifacts still contribute their own include evidence.
    collection state { owners, {}, {}, {}, {}, 0, {}, {}, {} };
    std::map<std::string, std::pair<int, int>> parsed; // artifact -> ok/failed
    const auto configured = configured_commands(context.database);
    json contexts = json::array();
    json failures = json::array();
    std::set<fs::path> failed_files;
    int translation_units = 0;
    int header_units = 0;
    const auto parse = [&](const fs::path& file, const owned_file& owner) {
        const auto known = configured.find(file);
        const unsigned available
            = known == configured.end() ? 0U : known->second.entries;
        std::string origin = "unavailable";
        unsigned attempted = 0;
        json variants = json::array();
        bool complete = true;
        const auto fail = [&](const std::string& error, unsigned command_index,
                              unsigned hint) {
            complete = false;
            json failure { { "file", owner.relative.generic_string() },
                           { "artifact", owner.artifact },
                           { "command_index", command_index },
                           { "error", error } };
            if (hint)
                failure["hint"] = hint;
            failures.push_back(std::move(failure));
            report.errors.push_back(
                owner.relative.generic_string()
                + ": include evidence incomplete ("
                + (hint ? "hint " + std::to_string(hint) + " on " : "") + origin
                + " command"
                + (command_index ? " " + std::to_string(command_index) : "")
                + "): " + error
            );
        };
        const auto run = [&](std::vector<std::string> args,
                             const command_variant& variant, unsigned hint) {
            ++attempted;
            ++state.context_id;
            args.insert(
                args.end(), system_includes.begin(), system_includes.end()
            );
            const auto error
                = parse_inclusions(context, file, std::move(args), state);
            json entry { { "id", state.context_id },
                         { "command_index", variant.command_index },
                         { "database_entries", variant.entries },
                         { "parsed", error.empty() } };
            if (hint)
                entry["hint"] = hint;
            variants.push_back(std::move(entry));
            if (!error.empty())
                fail(error, variant.command_index, hint);
        };
        // Developer hints extend the file's first command; the configured
        // commands themselves stay the primary evidence.
        std::vector<std::string> base;
        command_variant base_variant;
        if (!fs::is_regular_file(file)) {
            fail("missing or nonregular owned file", 0, 0);
        } else if (available) {
            origin = "configured";
            for (const auto& [args, variant] : known->second.variants) {
                if (variant.command_index == 1U) {
                    base = args;
                    base_variant = variant;
                }
                run(args, variant, 0);
            }
        } else {
            auto args = analysis_support::compilation_database_args(
                context.database, file
            );
            origin = "inferred";
            if (args.empty()) {
                origin = "manifest";
                args = analysis_support::fallback_args(value, include_dirs);
                if (file.extension() == ".c") {
                    args[0] = "-xc";
                    args.erase(args.begin() + 1);
                }
            }
            base = args;
            run(std::move(args), {}, 0);
        }
        if (!base.empty())
            for (std::size_t index = 0; index < hints.size(); ++index) {
                auto args = base;
                args.insert(
                    args.end(), hints[index].begin(), hints[index].end()
                );
                run(std::move(args), base_variant,
                    static_cast<unsigned>(index + 1U));
            }
        contexts.push_back(
            { { "file", owner.relative.generic_string() },
              { "command", origin },
              { "configured_commands", available },
              { "attempted_commands", attempted },
              { "variants", variants } }
        );
        auto& counts = parsed[owner.artifact];
        if (complete)
            ++counts.first;
        else {
            ++counts.second;
            failed_files.insert(file);
        }
    };
    for (const auto& [path, owner] : owners)
        if (is_translation_unit(path)) {
            ++translation_units;
            parse(path, owner);
        }
    for (const auto& [path, owner] : owners)
        if (is_header(path) && !state.reached.contains(path)) {
            ++header_units;
            parse(path, owner);
        }

    // Lift file edges to owners; keep the evidence behind each artifact edge.
    std::map<artifact_pair, lifted_edge> lifted;
    std::set<std::string> unattached;
    int external_edges = 0;
    int internal_edges = 0;
    for (const auto& [edge, witnesses] : state.edges) {
        const auto from = owners.find(edge.includer);
        if (from == owners.end())
            continue;
        const auto to = owners.find(edge.included);
        if (to == owners.end()) {
            const auto relative = edge.included.lexically_relative(root);
            const auto text = relative.generic_string();
            if (!relative.empty() && !text.starts_with("..")
                && !text.starts_with(".ecosystem")
                && !text.starts_with("build"))
                unattached.insert(text);
            else
                ++external_edges;
            continue;
        }
        if (from->second.artifact == to->second.artifact) {
            ++internal_edges;
            continue;
        }
        lifted[{ from->second.artifact, to->second.artifact }]
            .evidence.emplace_back(&from->second, edge);
    }

    std::map<std::string, std::set<std::string>> observed;
    for (const auto& [pair, edge] : lifted)
        observed[pair.from].insert(pair.to);
    const auto selected = [&](const std::string& artifact_id) {
        return !requested || artifact_id == format_artifact_ref(*requested);
    };

    for (const auto& [relation, witnesses] : state.relations) {
        const auto& from = owners.at(relation.file);
        const auto& to = owners.at(relation.declaration);
        if (selected(from.artifact))
            report.type_relations.push_back(
                { { "from", from.artifact },
                  { "to", to.artifact },
                  { "kind", relation.kind },
                  { "file", from.relative.generic_string() },
                  { "line", relation.line },
                  { "column", relation.column },
                  { "symbol", relation.symbol },
                  { "type", relation.type },
                  { "declaration", to.relative.generic_string() },
                  { "declaration_line", relation.declaration_line },
                  { "contexts", witnesses } }
            );
    }

    std::map<fs::path, std::set<std::string>> called_headers;
    for (const auto& [call, witnesses] : state.calls) {
        const auto& from = owners.at(call.file);
        const auto& to = owners.at(call.declaration);
        if (!selected(from.artifact))
            continue;
        if (from.category == "tests" && to.category == "include")
            called_headers[call.file].insert(to.relative.generic_string());
        report.call_sites.push_back(
            { { "from", from.artifact },
              { "to", to.artifact },
              { "file", from.relative.generic_string() },
              { "line", call.line },
              { "column", call.column },
              { "kind", call.kind },
              { "callee", call.callee },
              { "declaration", to.relative.generic_string() },
              { "declaration_line", call.declaration_line },
              { "declaration_column", call.declaration_column },
              { "contexts", witnesses } }
        );
    }

    for (const auto& [pair, edge] : lifted) {
        const bool direct = declared[pair.from].contains(pair.to);
        const bool transitive
            = !direct && reachable(declared, pair.from).contains(pair.to);
        const auto from_block = artifacts.contains(pair.from)
            ? source_block(*artifacts.at(pair.from))
            : std::string();
        const auto to_block = artifacts.contains(pair.to)
            ? source_block(*artifacts.at(pair.to))
            : std::string();
        const bool forbidden = forbidden_source_direction(from_block, to_block);
        json evidence = json::array();
        for (const auto& [owner, include] : edge.evidence) {
            const auto& target = owners.at(include.included);
            evidence.push_back(
                json { { "file", owner->relative.generic_string() },
                       { "line", include.line },
                       { "includes", target.relative.generic_string() },
                       { "layer", owner->category },
                       { "contexts", state.edges.at(include) } }
            );
        }
        report.edges.push_back(
            json { { "from", pair.from },
                   { "to", pair.to },
                   { "declared",
                     direct           ? "direct"
                         : transitive ? "transitive"
                                      : "none" },
                   { "forbidden_direction", forbidden },
                   { "evidence", evidence } }
        );
        if (!selected(pair.from))
            continue;
        const auto& [first_owner, first_edge] = edge.evidence.front();
        const auto& target = owners.at(first_edge.included);
        if (forbidden) {
            auto finding = finding_for(
                "deps.forbidden_direction", "warning", *first_owner, first_edge,
                target,
                std::string(from_block)
                    .append(" artifact ")
                    .append(pair.from)
                    .append(" includes ")
                    .append(to_block)
                    .append(" artifact ")
                    .append(pair.to)
                    .append("; ")
                    .append(from_block)
                    .append("/ must remain independent of ")
                    .append(to_block)
                    .append("/")
            );
            finding.measurements = { { "from", pair.from },
                                     { "to", pair.to },
                                     { "evidence", edge.evidence.size() } };
            report.findings.push_back(std::move(finding));
        }
        // include/ is the reference layer; another artifact reaching into
        // src/ depends on an implementation detail, declared or not.
        for (const auto& [owner, include] : edge.evidence) {
            const auto& reached = owners.at(include.included);
            if (reached.category != "src")
                continue;
            auto finding = finding_for(
                "deps.private_header", "warning", *owner, include, reached,
                pair.from + " includes a private src/ header of " + pair.to
            );
            finding.measurements = { { "from", pair.from }, { "to", pair.to } };
            report.findings.push_back(std::move(finding));
        }
        if (!direct) {
            auto finding = finding_for(
                "deps.undeclared", "warning", *first_owner, first_edge, target,
                pair.from + " includes " + pair.to
                    + " without a declared direct dependency"
                    + (transitive ? " (reachable only transitively)" : "")
            );
            finding.measurements = { { "from", pair.from },
                                     { "to", pair.to },
                                     { "transitive", transitive },
                                     { "evidence", edge.evidence.size() } };
            report.findings.push_back(std::move(finding));
        }
    }

    for (const auto& members : components(observed)) {
        report.cycles.push_back(members);
        if (requested
            && std::ranges::find(members, format_artifact_ref(*requested))
                == members.end())
            continue;
        // Attribute the cycle to one concrete edge inside it.
        for (const auto& [pair, edge] : lifted) {
            if (std::ranges::find(members, pair.from) == members.end()
                || std::ranges::find(members, pair.to) == members.end())
                continue;
            const auto& [owner, include] = edge.evidence.front();
            std::string names;
            for (const auto& member : members)
                names += (names.empty() ? "" : ", ") + member;
            auto finding = finding_for(
                "deps.cycle", "warning", *owner, include,
                owners.at(include.included),
                "observed include cycle between artifacts: " + names
            );
            finding.measurements = { { "artifacts", members } };
            report.findings.push_back(std::move(finding));
            break;
        }
    }

    // A declared edge without observed includes is only reported when every
    // file of the consumer parsed: absence is not proof under partial coverage.
    json unobserved = json::array();
    for (const auto& [from, targets] : declared) {
        const auto counts = parsed.find(from);
        const bool complete = counts != parsed.end()
            && counts->second.second == 0 && counts->second.first > 0;
        for (const auto& to : targets) {
            if (!artifacts.contains(to) || lifted.contains({ from, to }))
                continue;
            unobserved.push_back(
                json {
                    { "from", from }, { "to", to }, { "complete", complete } }
            );
            if (!complete || !selected(from))
                continue;
            diagnostic_finding finding;
            finding.rule = "deps.unobserved";
            finding.artifact = from;
            finding.file = "manifest.json";
            finding.entity_kind = "dependency";
            finding.entity = to;
            finding.message = std::string(from)
                                  .append(" declares ")
                                  .append(to)
                                  .append(
                                      " but no owned file includes it "
                                      "(link-only or stale edge)"
                                  );
            finding.category = "dependencies";
            finding.severity = "hint";
            finding.measurements = { { "from", from }, { "to", to } };
            report.findings.push_back(std::move(finding));
        }
    }

    // Match the intended subjects of a test by path (full
    // snake_case token prefixes of include/ referents) against the project
    // headers it directly includes and the declarations it calls. A helper's
    // own calls do not become evidence about its caller's focal subject.
    std::multimap<std::string, std::string>
        referents; // stems can recur across roots
    for (const auto& [path, owner] : owners) {
        static_cast<void>(path);
        if (owner.category != "include" || !is_header(owner.relative)
            || owner.relative.extension() == ".tpp")
            continue;
        const auto artifact_root = artifacts.contains(owner.artifact)
            ? fs::path(artifacts.at(owner.artifact)->root)
            : fs::path();
        auto stem = owner.relative.lexically_relative(artifact_root / "include")
                        .replace_extension();
        referents.emplace(
            stem.generic_string(), owner.relative.generic_string()
        );
    }
    std::map<fs::path, std::set<std::string>> included_headers;
    for (const auto& [edge, witnesses] : state.edges) {
        const auto target = owners.find(edge.included);
        if (target != owners.end() && target->second.category == "include")
            included_headers[edge.includer].insert(
                target->second.relative.generic_string()
            );
    }
    for (const auto& [path, owner] : owners) {
        if (owner.category != "tests" || !is_translation_unit(path)
            || !selected(owner.artifact))
            continue;
        const auto artifact_root = artifacts.contains(owner.artifact)
            ? fs::path(artifacts.at(owner.artifact)->root)
            : fs::path();
        auto subject
            = owner.relative.lexically_relative(artifact_root / "tests")
                  .replace_extension()
                  .generic_string();
        if (subject.ends_with("_tests"))
            subject.resize(subject.size() - 6);
        std::vector<std::string> structural;
        for (const auto& [stem, header] : referents)
            if (subject == stem || subject.starts_with(stem + "_"))
                structural.push_back(header);
        const auto& included = included_headers[path];
        const auto& called = called_headers[path];
        std::vector<std::string> agreed;
        std::vector<std::string> matched_calls;
        for (const auto& header : structural) {
            if (included.contains(header))
                agreed.push_back(header);
            if (called.contains(header))
                matched_calls.push_back(header);
        }
        const bool has_evidence = !included.empty() || !called.empty();
        const std::string relation = failed_files.contains(path) ? "incomplete"
            : !agreed.empty() || !matched_calls.empty()          ? "agreement"
            : !structural.empty() && has_evidence                ? "conflict"
            : !structural.empty()                  ? "structural-only"
            : !included.empty() && !called.empty() ? "included-and-called"
            : !called.empty()                      ? "called-only"
            : !included.empty()                    ? "included-only"
                                                   : "unresolved";
        report.focal.push_back(
            json { { "file", owner.relative.generic_string() },
                   { "artifact", owner.artifact },
                   { "subject", subject },
                   { "relation", relation },
                   { "structural", structural },
                   { "included", included },
                   { "matched", agreed },
                   { "called", called },
                   { "matched_calls", matched_calls },
                   { "ambiguous", structural.size() > 1U } }
        );
        if (relation != "conflict"
            && !(
                structural.empty() && has_evidence && relation != "incomplete"
            ))
            continue;
        diagnostic_finding finding;
        finding.rule = relation == "conflict" ? "tests.focal_conflict"
                                              : "tests.focal_unplaced";
        finding.artifact = owner.artifact;
        finding.file = owner.relative.generic_string();
        finding.entity_kind = "test";
        finding.entity = subject;
        finding.message = relation == "conflict"
            ? "test name matches no directly included or called project header"
            : "test name matches no include/ referent for its observed "
              "dependencies";
        finding.category = "tests";
        finding.severity = "hint";
        finding.measurements = { { "structural", structural },
                                 { "included", included },
                                 { "called", called } };
        report.findings.push_back(std::move(finding));
    }

    // A range skipped by every parse entering the file stays
    // visible as unobserved; one skipped only by some parses depends on the
    // configuration. A parse that skipped an enclosing range did not see it.
    json branches = json::array();
    std::size_t unobserved_branches = 0;
    for (const auto& [range, skipped_in] : state.skipped) {
        const auto& owner = owners.at(range.file);
        if (!selected(owner.artifact))
            continue;
        std::vector<unsigned> observed_in;
        for (const auto id : state.entered[range.file]) {
            if (skipped_in.contains(id))
                continue;
            bool enclosed = false;
            for (auto other = state.skipped.lower_bound({ range.file, 0, 0 });
                 other != state.skipped.end() && other->first.file == range.file
                 && !enclosed;
                 ++other)
                enclosed = other->first.line <= range.line
                    && other->first.end_line >= range.end_line
                    && other->second.contains(id);
            if (!enclosed)
                observed_in.push_back(id);
        }
        if (observed_in.empty())
            ++unobserved_branches;
        branches.push_back(
            { { "file", owner.relative.generic_string() },
              { "artifact", owner.artifact },
              { "line", range.line },
              { "end_line", range.end_line },
              { "status",
                observed_in.empty() ? "unobserved"
                                    : "configuration-dependent" },
              { "skipped_in", skipped_in },
              { "observed_in", observed_in } }
        );
    }

    // Match a source file to candidate declaration headers
    // at the deepest path locality that has any (complete snake_case token
    // prefixes), against the headers whose declarations it defines or, without
    // definitions, the headers it includes. Several candidates stay visible.
    std::set<fs::path> entries;
    for (const auto& item : value.artifacts)
        if (item.ownership && !item.ownership->entry.empty())
            entries.insert(
                normalized_path(root / item.root / item.ownership->entry)
            );
    std::map<fs::path, std::set<std::string>> defined_headers;
    for (const auto& [site, witnesses] : state.definitions) {
        static_cast<void>(witnesses);
        const auto& target = owners.at(site.declaration);
        if (target.category == "include")
            defined_headers[site.file].insert(target.relative.generic_string());
    }
    const auto root_of = [&](const std::string& artifact_id) {
        return artifacts.contains(artifact_id)
            ? fs::path(artifacts.at(artifact_id)->root)
            : fs::path();
    };
    std::map<std::string, std::vector<std::pair<fs::path, std::string>>>
        public_headers;
    for (const auto& [path, owner] : owners)
        if (owner.category == "include" && is_header(owner.relative)
            && owner.relative.extension() != ".tpp")
            public_headers[owner.artifact].emplace_back(
                owner.relative
                    .lexically_relative(root_of(owner.artifact) / "include")
                    .replace_extension(),
                owner.relative.generic_string()
            );
    std::map<std::string, int> attachment_counts;
    for (const auto& [path, owner] : owners) {
        if (owner.category != "src" || entries.contains(path)
            || !selected(owner.artifact)
            || !(is_translation_unit(path) || is_header(path)))
            continue;
        const auto subject
            = owner.relative.lexically_relative(root_of(owner.artifact) / "src")
                  .replace_extension();
        const std::vector<fs::path> parts(subject.begin(), subject.end());
        const auto& candidates = public_headers[owner.artifact];
        std::vector<std::string> structural;
        bool exact = false;
        fs::path locality;
        for (std::size_t depth = parts.size(); depth > 0U; --depth) {
            fs::path directory;
            for (std::size_t index = 0; index + 1U < depth; ++index)
                directory /= parts[index];
            const auto name = parts[depth - 1U].generic_string();
            for (const auto& [stem, header] : candidates) {
                const auto token = stem.filename().generic_string();
                if (stem.parent_path() == directory
                    && (name == token || name.starts_with(token + "_"))) {
                    structural.push_back(header);
                    exact = exact || stem == subject;
                }
            }
            locality = directory;
            if (!structural.empty())
                break;
        }
        const auto& defines = defined_headers[path];
        const auto& included = included_headers[path];
        const auto& evidence = defines.empty() ? included : defines;
        std::vector<std::string> matched;
        for (const auto& header : structural)
            if (evidence.contains(header))
                matched.push_back(header);
        const std::string relation = failed_files.contains(path) ? "incomplete"
            : matched.size() == 1U                               ? "agreement"
            : matched.size() > 1U                                ? "ambiguous"
            : !structural.empty() && !evidence.empty()           ? "conflict"
            : structural.size() > 1U                             ? "ambiguous"
            : !structural.empty() ? "structural-only"
            : !evidence.empty()   ? "semantic-only"
                                  : "unresolved";
        ++attachment_counts[relation];
        report.attachments.push_back(
            json { { "file", owner.relative.generic_string() },
                   { "artifact", owner.artifact },
                   { "subject", subject.generic_string() },
                   { "locality",
                     locality.empty() ? "." : locality.generic_string() },
                   { "relation", relation },
                   { "structural", structural },
                   { "exact", exact },
                   { "ambiguous", structural.size() > 1U },
                   { "defines", defines },
                   { "included", included },
                   { "matched", matched } }
        );
    }

    json hint_args = json::array();
    for (const auto& hint : hints)
        hint_args.push_back(hint);
    report.coverage
        = { { "translation_units", translation_units },
            { "header_units", header_units },
            { "contexts", contexts },
            { "failed", failures },
            { "file_edges", state.edges.size() },
            { "intra_artifact_edges", internal_edges },
            { "external_edges", external_edges },
            { "unattached_includes",
              std::vector<std::string>(unattached.begin(), unattached.end()) },
            { "unobserved_declared", unobserved },
            { "hints", hint_args },
            { "branches", branches },
            { "unobserved_branches", unobserved_branches },
            { "attachment", attachment_counts },
            { "compilation_database", context.database != nullptr } };
    std::sort(
        report.findings.begin(), report.findings.end(),
        [](const auto& first, const auto& second) {
            return std::tie(first.file, first.line, first.rule, first.entity)
                < std::tie(
                       second.file, second.line, second.rule, second.entity
                );
        }
    );
    std::sort(report.errors.begin(), report.errors.end());
    report.errors.erase(
        std::unique(report.errors.begin(), report.errors.end()),
        report.errors.end()
    );
    return report;
}

json to_json(const dependency_report& report) {
    json findings = json::array();
    for (const auto& finding : report.findings)
        findings.push_back(to_json(finding));
    json result { { "project", report.project },
                  { "profile", "deps" },
                  { "status",
                    !report.errors.empty()        ? "failed"
                        : report.findings.empty() ? "clean"
                                                  : "findings" },
                  { "findings", findings },
                  { "errors", report.errors },
                  { "edges", report.edges },
                  { "cycles", report.cycles },
                  { "type_relations", report.type_relations },
                  { "call_sites", report.call_sites },
                  { "focal", report.focal },
                  { "attachments", report.attachments },
                  { "coverage", report.coverage } };
    if (report.requested_artifact)
        result["artifact"] = format_artifact_ref(*report.requested_artifact);
    return result;
}

} // namespace ecosystem
