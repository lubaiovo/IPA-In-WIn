#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ipa {
struct Process;

// What was dropped on the window, to be copied. No paths cross the bridge. The open handles pin both the selection
// and the descendants of selected folders, and none of them keeps another program from using its file.
struct DroppedFile {
    std::shared_ptr<void> handle;
    std::string name;
    uint64_t size;
    int64_t modified;
    uint32_t parent;
    bool directory;
};
// Why it cannot be taken, in the language of the user.
struct DropProblem {
    enum { Content, Place, Link, Name, Count, Read, Changed } why = Content;
    std::wstring name;
    uint32_t error = 0; // of Windows
    std::wstring text() const;
};
bool open_dropped(Process&, const std::filesystem::path&, std::vector<DroppedFile>&, DropProblem&);
bool confirm_dropped(Process&, const std::vector<std::wstring>&, std::vector<DroppedFile>&, DropProblem&);
bool expand_dropped(Process&, std::vector<DroppedFile>&, DropProblem&);

// The Open and Save dialogs of Windows for the pickers of an App (picker_bridge.h). The dialog has a thread of its own:
// neither the window nor the guest waits for it.
class FilePicker {
public:
    struct Request {
        uint32_t kind = 0, content = 0, limit = 0;
        std::vector<std::string> text; // UTF-8
    };
    struct Dialog;

    explicit FilePicker(Process&);
    ~FilePicker(); // closes the dialog

    uint32_t begin(Request); // its number, 0 while another one is open; Kernel::subscribe_picker first
    // False while the user has not answered. No records: cancelled.
    bool answer(uint32_t request, std::vector<uint8_t>& records);
    bool writes(uint32_t request); // the chosen files are for saving
    int64_t read(uint32_t request, uint32_t file, void* bytes, size_t size); // a negative errno of Darwin on failure
    int64_t write(uint32_t request, uint32_t file, const void* bytes, size_t size);
    bool end(uint32_t request, bool keep); // whether every file that was written is in its place
    void dismiss(); // the window of the App is closing

private:
    bool asks_user() const; // else the tests answer
    std::shared_ptr<Dialog> current(uint32_t request);
    Process& process_;
    std::mutex mutex_;
    std::shared_ptr<Dialog> dialog_, last_;
    uint32_t number_ = 0; // of the last request
    size_t asked_ = 0;    // those that a user answers
    bool closed_ = false;
};
}
