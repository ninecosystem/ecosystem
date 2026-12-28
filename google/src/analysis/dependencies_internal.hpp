#pragma once

#include "clang_internal.hpp"

#include <map>
#include <set>

namespace ecosystem::dependency_support {

namespace fs = std::filesystem;

struct owned_file {
    std::string artifact;
    std::string category;
    fs::path relative;
};

struct include_edge {
    fs::path includer;
    unsigned line = 0;
    fs::path included;
    auto operator<=>(const include_edge&) const = default;
};

struct type_relation {
    fs::path file;
    unsigned line;
    unsigned column;
    std::string kind;
    std::string symbol;
    fs::path declaration;
    unsigned declaration_line;
    std::string type;
    auto operator<=>(const type_relation&) const = default;
};

struct call_site {
    fs::path file;
    unsigned line;
    unsigned column;
    std::string kind;
    fs::path declaration;
    unsigned declaration_line;
    unsigned declaration_column;
    std::string callee;
    auto operator<=>(const call_site&) const = default;
};

/// A preprocessor range one parse skipped (inactive `#if` or `#else` branch).
struct skipped_range {
    fs::path file;
    unsigned line;
    unsigned end_line;
    auto operator<=>(const skipped_range&) const = default;
};

/// A definition in one owned file of a declaration first made in another.
struct definition_site {
    fs::path file;
    fs::path declaration;
    auto operator<=>(const definition_site&) const = default;
};

struct collection {
    const std::map<fs::path, owned_file>& owners;
    std::map<include_edge, std::set<unsigned>> edges;
    std::set<fs::path> reached;
    std::map<type_relation, std::set<unsigned>> relations;
    std::map<call_site, std::set<unsigned>> calls;
    unsigned context_id = 0;
    /// Owned files each successful parse entered, by context ID.
    std::map<fs::path, std::set<unsigned>> entered;
    std::map<skipped_range, std::set<unsigned>> skipped;
    std::map<definition_site, std::set<unsigned>> definitions;

    void record_include(include_edge edge);
};

fs::path file_path(CXFile file);
void collect_declarations(
    CXTranslationUnit unit, collection& state, bool parsed
);

} // namespace ecosystem::dependency_support
