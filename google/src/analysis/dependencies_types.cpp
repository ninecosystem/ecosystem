#include "dependencies_internal.hpp"

namespace ecosystem::dependency_support {
namespace {

    // CXFile handles are only valid for one translation unit.
    struct visitor {
        collection& state;
        bool parsed;
        std::map<CXFile, fs::path> paths;

        const fs::path& path(CXFile file) {
            auto [entry, inserted] = paths.try_emplace(file);
            if (inserted && file)
                entry->second = file_path(file);
            return entry->second;
        }

        void record_call(
            CXCursor cursor, const fs::path& from, unsigned line,
            unsigned column
        ) {
            const auto callee
                = clang_getCanonicalCursor(clang_getCursorReferenced(cursor));
            const auto kind = clang_getCursorKind(callee);
            switch (kind) {
            case CXCursor_FunctionDecl:
            case CXCursor_CXXMethod:
            case CXCursor_FunctionTemplate:
            case CXCursor_Constructor:
            case CXCursor_Destructor:
            case CXCursor_ConversionFunction:
                break;
            default:
                // Indirect and unresolved calls have no known function
                // declaration.
                return;
            }
            CXFile file = nullptr;
            unsigned target_line = 0, target_column = 0;
            clang_getExpansionLocation(
                clang_getCursorLocation(callee), &file, &target_line,
                &target_column, nullptr
            );
            const auto& target = path(file);
            if (from != target && state.owners.contains(target)) {
                call_site site {
                    from,
                    line,
                    column,
                    kind == CXCursor_Constructor ? "constructs" : "calls",
                    target,
                    target_line,
                    target_column,
                    analysis_support::to_string(clang_getCursorDisplayName(callee))
                };
                state.calls[std::move(site)].insert(state.context_id);
            }
        }

        // An out-of-line definition ties a source to the header that first
        // declared it: semantic evidence for source attachment.
        void record_definition(
            CXCursor cursor, CXCursorKind kind, const fs::path& from
        ) {
            switch (kind) {
            case CXCursor_FunctionDecl:
            case CXCursor_CXXMethod:
            case CXCursor_FunctionTemplate:
            case CXCursor_Constructor:
            case CXCursor_Destructor:
            case CXCursor_ConversionFunction:
            case CXCursor_VarDecl:
                break;
            default:
                return;
            }
            if (!clang_isCursorDefinition(cursor))
                return;
            CXFile file = nullptr;
            clang_getExpansionLocation(
                clang_getCursorLocation(clang_getCanonicalCursor(cursor)),
                &file, nullptr, nullptr, nullptr
            );
            const auto& target = path(file);
            if (from != target && state.owners.contains(target))
                state.definitions[{ from, target }].insert(state.context_id);
        }
    };

    CXType object_type(CXType type) {
        type = clang_getCanonicalType(type);
        while (true) {
            switch (type.kind) {
            case CXType_Pointer:
            case CXType_LValueReference:
            case CXType_RValueReference:
                type = clang_getPointeeType(type);
                break;
            case CXType_ConstantArray:
            case CXType_IncompleteArray:
                type = clang_getArrayElementType(type);
                break;
            default:
                return type;
            }
        }
    }

    CXChildVisitResult
    inspect(CXCursor cursor, CXCursor parent, CXClientData data) {
        const auto kind = clang_getCursorKind(cursor);
        if (!clang_isDeclaration(kind) && kind != CXCursor_CXXBaseSpecifier
            && kind != CXCursor_InclusionDirective
            && kind != CXCursor_LinkageSpec && !clang_isStatement(kind)
            && !clang_isExpression(kind))
            return CXChildVisit_Continue;

        auto& visit = *static_cast<visitor*>(data);
        CXFile file = nullptr;
        unsigned line = 0, column = 0;
        clang_getExpansionLocation(
            clang_getCursorLocation(cursor), &file, &line, &column, nullptr
        );
        const auto& path = visit.path(file);
        if (!visit.state.owners.contains(path))
            return CXChildVisit_Continue;
        if (kind == CXCursor_InclusionDirective) {
            // A direct directive can resolve even if an earlier include guard
            // prevented entry into the header a second time.
            if (const auto included = clang_getIncludedFile(cursor))
                visit.state.record_include(
                    { path, line, visit.path(included) }
                );
            return CXChildVisit_Continue;
        }
        if (!visit.parsed)
            return CXChildVisit_Continue;
        if (clang_isExpression(kind) || clang_isStatement(kind)) {
            if (kind == CXCursor_CallExpr)
                visit.record_call(cursor, path, line, column);
            return CXChildVisit_Recurse;
        }

        visit.record_definition(cursor, kind, path);
        CXType type = clang_getCursorType(cursor);
        const char* relation = nullptr;
        if (kind == CXCursor_CXXBaseSpecifier)
            relation = "inherits";
        else if (kind == CXCursor_FieldDecl)
            relation = "field_type";
        else if (kind == CXCursor_ParmDecl)
            relation = "parameter_type";
        else if (
            kind == CXCursor_FunctionDecl || kind == CXCursor_CXXMethod
            || kind == CXCursor_FunctionTemplate
            || kind == CXCursor_ConversionFunction
        ) {
            relation = "return_type";
            type = clang_getCursorResultType(cursor);
        }
        if (relation) {
            const auto symbol
                = kind == CXCursor_CXXBaseSpecifier ? parent : cursor;
            const auto record = [&](const char* edge, CXType spelling,
                                    CXType object) {
                CXFile target = nullptr;
                unsigned target_line = 0;
                clang_getExpansionLocation(
                    clang_getCursorLocation(clang_getTypeDeclaration(object)),
                    &target, &target_line, nullptr, nullptr
                );
                const auto& target_path = visit.path(target);
                if (path != target_path
                    && visit.state.owners.contains(target_path)) {
                    type_relation use { path,
                                        line,
                                        column,
                                        edge,
                                        analysis_support::to_string(
                                            clang_getCursorSpelling(symbol)
                                        ),
                                        target_path,
                                        target_line,
                                        analysis_support::to_string(
                                            clang_getTypeSpelling(spelling)
                                        ) };
                    visit.state.relations[std::move(use)].insert(
                        visit.state.context_id
                    );
                }
            };
            const auto object = object_type(type);
            record(relation, type, object);
            const auto count = clang_Type_getNumTemplateArguments(object);
            for (int i = 0; i < count; ++i) {
                const auto argument = clang_Type_getTemplateArgumentAsType(
                    object, static_cast<unsigned>(i)
                );
                if (argument.kind != CXType_Invalid)
                    record(
                        "template_argument", argument, object_type(argument)
                    );
            }
        }
        return CXChildVisit_Recurse;
    }

} // namespace

void collect_declarations(
    CXTranslationUnit unit, collection& state, bool parsed
) {
    visitor visit { state, parsed, {} };
    clang_visitChildren(clang_getTranslationUnitCursor(unit), inspect, &visit);
}

} // namespace ecosystem::dependency_support
