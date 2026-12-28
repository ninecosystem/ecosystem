#pragma once

#include "manifest.hpp"

#include <filesystem>
#include <vector>

namespace ecosystem {

struct mutation_report {
    bool changed_manifest = false;
    std::vector<std::filesystem::path> written_files;
    string_list errors;
};

/// Serializes the authored-state mutations of one project and makes their
/// scaffold writes recoverable. While a transaction is active,
/// each file or directory a scaffold creates is first journaled in
/// .ecosystem/mutation.journal. rollback() removes the journaled entries that
/// nobody changed since. A later transaction rolls back an interrupted one,
/// unless that one's manifest change was already saved. The lock is an
/// advisory flock: the system releases it when the process exits.
class mutation_transaction {
public:
    explicit mutation_transaction(const std::filesystem::path& project_root);
    ~mutation_transaction();
    mutation_transaction(const mutation_transaction&) = delete;
    mutation_transaction& operator=(const mutation_transaction&) = delete;

    /// Empty when this transaction holds the project's mutation lock.
    [[nodiscard]] const string_list& errors() const { return errors_; }

    /// Outcome of rolling back an earlier interrupted mutation.
    [[nodiscard]] const string_list& recovered() const { return recovered_; }

    /// False when manifest.json changed since the transaction began.
    [[nodiscard]] bool manifest_unchanged() const;
    /// Removes unchanged journaled entries; reports each removed or kept one.
    string_list rollback();
    /// Accepts the journaled entries once the mutation is complete.
    bool commit(std::string* error_message);

    /// Journals a file before a scaffold creates it.
    bool record_file(
        const std::filesystem::path& path, const std::string& contents,
        std::string* error_message
    );
    /// Journals the topmost missing ancestor of a directory to be created.
    bool record_directory(
        const std::filesystem::path& path, std::string* error_message
    );

private:
    struct entry {
        std::string hash; // empty for a directory
        std::filesystem::path path;
        std::filesystem::path created_directory;
    };

    std::filesystem::path root_;
    int lock_ = -1;
    std::string manifest_hash_;
    std::vector<entry> entries_;
    string_list errors_;
    string_list recovered_;

    bool save_journal(std::string* error_message) const;
    [[nodiscard]] string_list undo(const std::vector<entry>& entries) const;
};

struct add_component_options {
    std::string template_kind = "static_lib";
    std::string artifact_id;
    std::vector<artifact_ref> artifact_links;
};

mutation_report add_component(
    const std::filesystem::path& project_root, manifest* value,
    const std::string& component_id
);
mutation_report add_component(
    const std::filesystem::path& project_root, manifest* value,
    const std::string& component_id, const std::string& template_kind
);
mutation_report add_component(
    const std::filesystem::path& project_root, manifest* value,
    const std::string& component_id, const add_component_options& options
);
mutation_report add_module(
    const std::filesystem::path& project_root, manifest* value,
    const std::string& component_id, const std::string& module_path
);
mutation_report add_files(
    const std::filesystem::path& project_root, const manifest& value,
    const std::string& component_id, const std::string& module_path
);
mutation_report add_file_unit(
    const std::filesystem::path& project_root, manifest* value,
    const std::string& component_id, const std::string& unit_id,
    const std::string& kind
);
mutation_report
set_facade_entry(manifest* value, const artifact_ref& entry_ref);

} // namespace ecosystem
