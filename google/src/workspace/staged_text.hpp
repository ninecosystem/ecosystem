#pragma once

#include <filesystem>
#include <list>
#include <string>
#include <vector>

namespace ecosystem {

// Private same-filesystem staging for the native text writer and tracked sync.
class staged_text {
public:
    explicit staged_text(const std::filesystem::path& target);
    ~staged_text();
    staged_text(const staged_text&) = delete;
    staged_text& operator=(const staged_text&) = delete;

    void prepare(const std::string& contents);
    void backup();
    void publish();
    void restore();

private:
    std::filesystem::path target_;
    std::filesystem::path directory_;
    bool saved_ = false;
};

std::vector<std::string> publish_staged_texts(std::list<staged_text>& staged);

} // namespace ecosystem
