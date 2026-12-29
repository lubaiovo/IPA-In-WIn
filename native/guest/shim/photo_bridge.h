#pragma once
#include <stdint.h>

// What the services of this device need from the PC for alerts and for the photo library: Alerts.m and Privacy.m in the
// scene host, PhotoFolder.m, and alert.cpp and photo_library.cpp in the runner. And the files of the device, for
// Containers.m.
enum {
    IPAAlertShow = 147, // a0 = IPAAlert, a1 = its size, a2 = receive right that gets a message when it is answered: its
                        // number
    IPAAlertAnswer,     // a0 = its number, a1 = 1 takes it away: its button, IPAAlertClosed or IPAAlertOpen
    IPAPhotoAccess,     // a0 = 1 for adding only, a1 = 0, or the receive right that gets a message once the user has been
                        // asked: one of the enumeration below. a0 = IPAAccessMicrophone asks for the microphone, only of
                        // a runner that has set IPA_MICROPHONE for the scene host. For IPAAccessCamera, first check
                        // for the driver with a1 = 0 and a2 = IPACameraPresent. Older runners return a photo state.
    // Only for PhotoFolder.
    IPAPhotoFiles,      // a0 = buffer, a1 = its size, a2 = 0, or the receive right that hears of changes from now on: bytes
                        // of an IPAPhotoList and its files. Nothing is written when it does not fit; 0 when the folder cannot
                        // be read.
    IPAPhotoRead,       // a0 = IPAPhotoBlock, a1 = its size: bytes read, 0 at the end, or a negative errno
    IPAPhotoSave,       // a0 = IPAPhotoNew, a1 = its size: by step, or a negative errno
    IPAPhotoProgress,   // a0 = files that are in the library, a1 = files that will be
    IPAPhotoGone,       // a0 = a path below the folder, a1 = its bytes: 1 when no file of that name is there any more, 0 when
                        // there is one or nobody can tell, for example because the drive is not connected
    // Only for the scene host.
    IPADeviceFiles,     // a0 = IPADeviceFile, a1 = its size: by step, or a negative errno
    IPADeviceApp,       // the process number of the App
};
#define IPAAlertClosed 3 // kCFUserNotificationCancelResponse, CFUserNotification.h
#define IPAAlertOpen UINT64_MAX

enum { IPAPhotosUnknown, IPAPhotosDenied, IPAPhotosAllowed };
enum { IPAAccessPictures, IPAAccessAddPictures, IPAAccessMicrophone, IPAAccessCamera };
#define IPACameraPresent 0x43414d31u // CAM1: echoed only for a paired scene host with a mounted driver

typedef struct {
    uint64_t text;      // UTF-8, each with a 0 after it: heading, message, and one to three buttons
    uint32_t text_size;
    uint32_t reserved;
} IPAAlert;

typedef struct { // Not every file has to be in the list: IPAPhotoGone tells of one that is not.
    uint32_t count;
    uint32_t import;    // 0: the App may only add, and nothing of the folder goes into its library
    uint8_t folder[24]; // which folder it is, whatever its path: the volume and the number of the file
    uint64_t place;     // the same number for the same path
} IPAPhotoList;

enum { IPAPhotoPicture = 1, IPAPhotoVideo }; // IPAPhotoFile.kind

typedef struct { // the newest one first, each followed by its path below the folder in UTF-8, filled with 0 to 8 bytes
    uint64_t size;
    int64_t modified;    // nanoseconds since 1970
    uint32_t name_bytes; // without the zeros
    uint32_t kind;
} IPAPhotoFile;

typedef struct { // ESTALE when the file is not the one of the list any more
    uint64_t name;
    uint32_t name_bytes, reserved;
    uint64_t size;
    int64_t modified;
    uint64_t offset;
    uint64_t bytes, count;
} IPAPhotoBlock;

enum { IPAPhotoBegin, IPAPhotoWrite, IPAPhotoKeep, IPAPhotoDrop }; // IPAPhotoNew.step

typedef struct {
    uint32_t step;
    uint32_t file;       // Begin returns it
    uint64_t name;       // Begin: the name it had on the device. EFTYPE when it is not the one of a picture or video
    uint32_t name_bytes, reserved;
    uint64_t bytes, count; // Write: what follows. Keep: room for an IPAPhotoFile with the name it got; returns its bytes
    int64_t modified;    // Keep
} IPAPhotoNew;

enum { IPADeviceRead, IPADeviceList, IPADeviceWrite, IPADeviceMake }; // IPADeviceFile.step

typedef struct { // a file or directory below /private/var of the device, where the App and the daemons run
    uint32_t step;
    uint32_t path_bytes;
    uint64_t path;         // UTF-8, without links
    uint64_t bytes, count; // Read: room for what is in the file. List: room for the names, each with a 0 after it. Both return
                           // how much there is, and nothing is written when it does not fit. Write: what will be in the file
    uint32_t mode, owner;  // Write. Make: also of the directories above it that are missing
} IPADeviceFile;
