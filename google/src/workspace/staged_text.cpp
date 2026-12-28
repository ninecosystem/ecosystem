#include "staged_text.hpp"

#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <unistd.h>

namespace fs = std::filesystem;

namespace ecosystem {

staged_text::staged_text(const std::filesystem::path& target)
    : target_(fs::weakly_canonical(fs::absolute(target))) {
    fs::create_directories(target_.parent_path());
    auto pattern = (target_.parent_path() / ".ecosystem-write-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        throw fs::filesystem_error(
            "unable to stage", target_,
            std::error_code(errno, std::generic_category())
        );
    directory_ = std::move(pattern);
}

staged_text::~staged_text() {
    if (!directory_.empty()) {
        std::error_code ignored;
        fs::remove_all(directory_, ignored);
    }
}

void staged_text::prepare(const std::string& contents) {
    const auto status = fs::status(target_);
    if (fs::exists(status) && !fs::is_regular_file(status))
        throw std::runtime_error(
            "output is not a regular file: " + target_.string()
        );
    const auto next = directory_ / "next";
    std::ofstream file(next, std::ios::binary);
    if (!file.is_open())
        throw std::runtime_error("unable to open " + target_.string());
    file << contents;
    file.close();
    if (!file)
        throw std::runtime_error("unable to write " + target_.string());
    if (fs::exists(status))
        fs::permissions(next, status.permissions());
}

void staged_text::backup() {
    if (!fs::exists(target_))
        return;
    const auto previous = directory_ / "previous";
    std::error_code error;
    fs::create_hard_link(target_, previous, error);
    if (error) {
        fs::copy_file(target_, previous);
        fs::last_write_time(previous, fs::last_write_time(target_));
    }
    saved_ = true;
}

void staged_text::publish() { fs::rename(directory_ / "next", target_); }

void staged_text::restore() {
    std::error_code error;
    if (saved_)
        fs::rename(directory_ / "previous", target_, error);
    else
        fs::remove(target_, error);
    if (error) {
        // A failed recovery must keep its before-image available.
        const auto recovery = std::move(directory_);
        directory_.clear();
        throw fs::filesystem_error(
            "unable to restore; recovery directory", target_, recovery, error
        );
    }
}

std::vector<std::string> publish_staged_texts(std::list<staged_text>& staged) {
    std::vector<std::string> errors;
    auto next = staged.begin();
    try {
        for (; next != staged.end(); ++next)
            next->publish();
    } catch (const std::exception& failure) {
        errors.emplace_back(failure.what());
        while (next != staged.begin()) {
            --next;
            try {
                next->restore();
            } catch (const std::exception& recovery) {
                errors.emplace_back(recovery.what());
            }
        }
    }
    return errors;
}

} // namespace ecosystem
