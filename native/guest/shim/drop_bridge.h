#pragma once
#include <stdint.h>

// Optional extension of IPAPointerEnabled, with this tag in x0, the operation in x1 and its argument in x2. A host with
// --drag-drop sets IPADropAvailable in its answer to the query without arguments. Any other host returns 0 or 1 there,
// and then a shim does nothing of what follows.
#define IPA_DROP_TAG UINT64_C(0x44524f500001)
enum { IPADropAvailable = 2 };
enum { IPADropSubscribe, IPADropNext, IPADropReply, IPADropRead, IPADropRelease };
enum { IPADragClaim = 5, IPADragOffer, IPADragCancel, IPADragActive };
enum { IPADropHover = 1, IPADropLeave, IPADropPerform, IPADragEnded };
enum { IPADropFile = 1, IPADropFolder, IPADropPNG, IPADropBMP, IPADropURL, IPADropHTML, IPADropText };

typedef struct {
    uint64_t sequence, session;
    double x, y;
    uint32_t phase, count;
} IPADropEvent;

// Followed by UTF-8 (without a terminator), padded to 8 bytes. Only
// extensions during hover. Non-files are representations of one item.
typedef struct {
    uint32_t kind, nameBytes;
    uint64_t size;
    int64_t modified;
    uint32_t parent; // one-based index of the containing folder or zero
    uint32_t reserved;
} IPADropEntry;

typedef struct {
    uint64_t session;
    uint64_t bytes, capacity;
    uint64_t index;  // file/representation number, or sequence for Reply
    uint64_t offset; // Read: where in it. The host keeps no position, so a transfer can start over
} IPADropCall;
