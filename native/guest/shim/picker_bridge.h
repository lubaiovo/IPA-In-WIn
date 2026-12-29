#pragma once
#include <stdint.h>

// The file dialogs of the PC, in place of the photo library and the files of a device (Picker.m, file_picker.cpp).
// One request at a time. The App never learns a path of the PC: it gets names, and reads or writes the files that the
// user chose by their number.
enum {
    IPAPickBegin = 143, // a0 = IPAPickRequest, a1 = its size, a2 = receive right that gets one message when there is an
                        // answer: the number of the request, or 0 while another one is open
    IPAPickAnswer,      // a0 = buffer, a1 = its size, a2 = the request: bytes of an IPAPickFile for each chosen file,
                        // 0 when the user cancelled, IPAPickWaiting. Nothing is written when it does not fit.
    IPAPickBytes,       // a0 = IPAPickBlock, a1 = its size: bytes read from or written to a chosen file, 0 at its end,
                        // or a negative errno
    IPAPickEnd,         // a0 = 1 keeps the files that were written, a1 = the request: 1 when they are in their places.
                        // Closes a dialog that is still open.
    IPAPickScope = 158, // a0 = IPAPickScopeCall, a1 = its size: bytes returned, or a negative Darwin errno
};
#define IPAPickWaiting UINT64_MAX

enum { IPAPickOpen = 1, IPAPickSave, IPAPickUnsupported, IPAPickFolder }; // Folder answers carry guest paths.
enum { IPAScopeStart, IPAScopeStop, IPAScopeBookmark, IPAScopeResolve };
#define IPA_SCOPE_PREFIX "/IPASelected/"
typedef struct {
    uint64_t operation;
    uint64_t input, length; // guest path in UTF-8, or the opaque bookmark for Resolve
    uint64_t output, capacity; // bookmark or guest path, without a terminator
} IPAPickScopeCall;
enum { IPAPickAnyFile, IPAPickPictures, IPAPickVideos, IPAPickPicturesAndVideos }; // IPAPickRequest.content

typedef struct {
    uint32_t kind;
    uint32_t content;   // names the list of extensions in the dialog
    uint32_t limit;     // files that may be chosen, 0 for any number
    uint32_t text_size;
    uint64_t text;      // UTF-8, each with a 0 after it. Open: the extensions that may be chosen, none for every file.
                        // Save: the names of the files. Unsupported: what the App asked for, for the log.
} IPAPickRequest;

typedef struct { // followed by its name in UTF-8, filled with 0 to a multiple of 8 bytes
    uint64_t size;
    int64_t modified;    // seconds since 1970
    uint32_t name_bytes; // without the zeros
    uint32_t reserved;
} IPAPickFile;

typedef struct {
    uint32_t request, file;
    uint64_t bytes, size;
} IPAPickBlock;
