#pragma once
#include "key_map.h"

namespace ipa {
// An owned, click-through window. All input still arrives on the frame
// or its picture. The overlay is never part of the presentation path.
class KeyOverlay {
public:
    KeyOverlay(HWND picture, bool hidden, std::filesystem::path folder, std::shared_ptr<const KeyMap> map);
    ~KeyOverlay();
    bool editing() const;
    std::shared_ptr<const KeyMap> current() const;
    void layout(bool ready);
    void tooltip(bool show, int x);
    void toggle();
    void pad(unsigned key);
    bool message(HWND, UINT, WPARAM, LPARAM);

private:
    struct Editor;
    std::unique_ptr<Editor> editor;
};

unsigned mouse_key(UINT message, WPARAM wp);
unsigned keyboard_key(WPARAM wp, LPARAM lp);
} // namespace ipa
