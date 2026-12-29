#pragma once
#include <stdint.h>

// The keyboard and the input method of the PC. The host queues text and keys; one Mach message wakes the
// guest's main run loop for each pending batch, as for the pointer (pointer_bridge.h).
enum {
    IPATextSubscribe = 138, // a0 = receive right: 1 when the window delivers keys
    IPATextNext,            // a0 = buffer, a1 = its size: bytes of the next event, 0 when none. Nothing is
                            // taken from the queue when it does not fit.
    IPATextFocus,           // a0 = IPATextFocusFlags, a1 = IPATextCaret or 0
    IPATextCopied,          // a0 = what the App copied, a1 = its bytes: UTF-16 text, or with a2 = 1 an IPACopiedPicture.
                            // 0 bytes: the user asked for a copy with nothing selected
};

enum { IPATextCopiedLimit = 64 << 20 }; // bytes of a text; more stays in the App
enum { IPATextInsert = 1, IPATextKey, IPATextAskCaret, IPATextPicture };
enum { IPATextFocusEditing = 1, IPATextFocusSecure = 2 };
enum { IPAKeyDown = 1 }; // flags of IPATextKey, else the key goes up

typedef struct {
    uint32_t kind;
    uint32_t usage;  // HID usage page 7; the width of a picture
    uint32_t flags;  //                   its height
    uint32_t length; // UTF-16 units after this header. A picture has rows of B, G, R, X bytes, the top one first, or
                     // without a width and a height a PNG file and one unit with the bytes of its last unit.
    uint64_t timestamp; // guest mach_absolute_time units
} IPATextEvent;

typedef struct {
    uint64_t pixels, png, png_size; // the pixels on white, as in IPATextPicture, and the file with what is transparent
    uint32_t width, height;
} IPACopiedPicture;

typedef struct { // of the picture, origin at its top left, 0 to 1
    double x, y, width, height;
} IPATextCaret;
