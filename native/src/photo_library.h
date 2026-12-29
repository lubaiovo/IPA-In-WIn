#pragma once
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ipa {
struct Process;
struct LaunchdDaemon;
class Alert;
class SystemAlerts;

enum class PhotoAccess : uint8_t { Deny, Ask, Allow }; // --photo-access

// What the App says it wants something for, in the language of the device: Info.plist and its InfoPlist.strings.
std::wstring usage_description(const Process& app, const char* key);

// The photo library of this device: that of iOS (assetsd), kept in the data volume of the App, with the pictures and videos
// of one folder of the PC in it. PhotoFolder.m, a job of its own beside assetsd, carries them over in both directions.
// Here is what it needs from the PC, and whether the App may use the library, which only the user decides.
class PhotoLibrary {
public:
    static constexpr const char* kFolderJob = "dev.ipaworkbench.photofolder";

    // `start` launches the job after a while; it may be called from any thread.
    PhotoLibrary(Process& app, SystemAlerts& alerts, std::function<void(std::chrono::milliseconds)> start);
    ~PhotoLibrary();

    enum class State : uint8_t { Unknown, Denied, Allowed };
    State access(bool add_only);
    // Asks the user unless that has happened; `answered` when there is an answer, not under a lock.
    State ask(bool add_only, std::function<void()> answered);

    void library_started();            // assetsd runs
    void folder_ended(bool failed);    // the job of the folder does not run any more
    void stop();                       // the App is gone: nothing waits for a slow drive any more
    void progress(size_t done, size_t wanted);
    bool carrying(); // files are on their way into the library: what assetsd does not survive now is one of them

    bool files(std::vector<uint8_t>& records); // false when the folder cannot be read
    void watch(std::function<void()> changed);
    bool gone(const std::string& name);
    int64_t read(const std::string& name, uint64_t size, int64_t modified, uint64_t offset, void* bytes, size_t count);
    int64_t begin(const std::string& name);
    int64_t write(uint32_t file, const void* bytes, size_t size);
    int64_t keep(uint32_t file, int64_t modified, std::vector<uint8_t>& record);
    int64_t drop(uint32_t file);

private:
    struct Watch;
    struct Saved;
    struct Working;
    State stored(bool add_only) const; // under the lock
    void store(bool add_only, bool allowed);
    void start_folder(std::chrono::milliseconds delay);
    void got_ready();
    void next_question();
    void finish_question();
    std::filesystem::path inside(const std::string& name) const; // empty when it is not a path below the folder

    Process& app_;
    SystemAlerts& alerts_;
    std::function<void(std::chrono::milliseconds)> start_;
    std::filesystem::path folder_, store_;
    std::mutex mutex_;
    std::optional<State> answers_[2]; // of this run
    struct Question {
        bool add_only;
        std::function<void()> answered;
    };
    std::deque<Question> questions_; // the first one is on the screen
    std::shared_ptr<Alert> waiting_; // tells that the pictures are on their way
    bool allowed_now_ = false;       // the user has said yes and waits for them
    bool started_ = false, ready_ = false, carrying_ = false;
    std::chrono::steady_clock::time_point carried_{}; // when the last ones had come in
    bool imports_ = false; // the job knows that the App may see what is in the folder
    int restarts_ = 0;
    std::mutex working_mutex_;
    std::vector<void*> working_; // threads that wait for a drive
    bool stopping_ = false;
    std::mutex files_mutex_;
    std::unique_ptr<Watch> watch_;
    std::vector<std::unique_ptr<Saved>> saved_;
    struct Open;
    std::unique_ptr<Open> open_; // the file that was read last
    std::vector<uint8_t> folder_id_; // of the last list
};
}
