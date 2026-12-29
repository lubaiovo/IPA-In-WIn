#include "service_history.h"
#include <algorithm>
#include <cctype>
#include <fstream>
namespace ipa {
namespace {
constexpr const char* kTitle = "services 1";
// A daemon is up within a second or two; what an App asks for after its launch depends on what its user does.
constexpr int64_t kLead = 2000, kSettled = 5000; // milliseconds
constexpr int kForgotten = 3;                      // launches without it: starting it for nothing delays the App
}
ServiceHistory::ServiceHistory(std::filesystem::path file) : file_(std::move(file)) {
    std::ifstream in(file_);
    std::string line;
    if (!std::getline(in, line) || line != kTitle) return;
    std::string label;
    Entry entry;
    const auto name = [](const std::string& s) {
        return !s.empty() && s.size() <= 128 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '.' || c == '-' || c == '_';
        });
    };
    while (entries_.size() < 64 && in >> label >> entry.after >> entry.unused) {
        if (!name(label) || entry.after < 0 || entry.unused < 0) { entries_.clear(); return; } // not a file of ours
        entries_.emplace(label, entry);
    }
}
std::vector<ServiceHistory::Wanted> ServiceHistory::wanted() const {
    std::lock_guard lock(mutex_);
    std::vector<std::pair<int64_t, std::string>> order;
    for (const auto& [label, entry] : entries_) order.emplace_back(entry.after, label);
    std::sort(order.begin(), order.end());
    std::vector<Wanted> out;
    for (auto& [after, label] : order) out.push_back({std::move(label), std::chrono::milliseconds(std::clamp<int64_t>(after - kLead, 0, kSettled))});
    return out;
}
void ServiceHistory::used(const std::string& label) {
    std::lock_guard lock(mutex_);
    auto& entry = entries_[label];
    if (std::exchange(entry.used, true)) return;
    entry.after = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began_).count();
}
void ServiceHistory::save() const {
    std::lock_guard lock(mutex_);
    // A short launch says nothing about what the App did not ask for.
    const bool full = Clock::now() - began_ > std::chrono::seconds(30);
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    auto part = file_;
    part += ".part";
    {
        std::ofstream out(part, std::ios::trunc);
        out << kTitle << '\n';
        for (const auto& [label, entry] : entries_) {
            const int unused = entry.used ? 0 : entry.unused + full;
            if (unused < kForgotten) out << label << ' ' << entry.after << ' ' << unused << '\n';
        }
        if (!out.flush()) return;
    }
    std::filesystem::rename(part, file_, ec);
}
}
