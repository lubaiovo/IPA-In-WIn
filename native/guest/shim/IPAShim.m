// IPAShim: guest-side replacement layer for the hardware / system-service
// client boundary (see native/README.md "图形与显示路线" and the 替换清单).
//
// Loaded by the real dyld through DYLD_INSERT_LIBRARIES; it never patches
// Apple or App bytes. It talks to the host only through the bridge:
//     x16 = operation, x0.. = arguments, `svc #0x1338`, result in x0.
// Every replaced entry point must be listed in the README's 替换清单.
#include <stdint.h>
#include <time.h>

enum {
    kBridgeAttach = 0,  // (abi_version) -> host abi version, 0 if incompatible
    kBridgeProcessClock = 4,
    kBridgeInserted = 12, // () -> 1 inserted at exec, 2 inserted in a render-slot daemon, 0 loaded as Metal's driver bundle
};

static const uint64_t kShimAbiVersion = 31; // bridge.h kBridgeAbiVersion

uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x16 __asm__("x16") = op;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "memory");
    return x0;
}

uint64_t IPAShimAbiVersion = 0;
uint64_t IPAShimCapabilities;
// 21D61 libsystem_c clock (0x18fe223dc..0x18fe22448): the sum of
// RUSAGE_SELF user and system CPU time, in microseconds.
_Static_assert(CLOCKS_PER_SEC == 1000000, "Darwin clock units");
static clock_t ipa_process_clock(void) {
    return (clock_t)ipa_bridge(kBridgeProcessClock, 0, 0, 0);
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void* replacement; const void* original; } clock_binding = {
    (const void*)ipa_process_clock, (const void*)clock
};
extern void ipa_install_display(void);
extern void ipa_install_display_link(void);
extern void ipa_install_metal_layer(void);
extern void ipa_install_vendor_identifier(void);
extern void ipa_install_context(void);
extern void ipa_install_audio_session(void);
extern void ipa_install_audio_output(void);
extern void ipa_install_keychain(void);
extern void ipa_install_trust(void);
extern void ipa_install_name_service(void);
extern void ipa_install_network_information(void);
extern void ipa_install_background_session(void); // BackgroundSession.m
extern void ipa_install_quick_look(void); // QuickLook.m
extern void ipa_install_hardware(void); // Hardware.m
extern void ipa_install_local_authentication(void); // LocalAuthentication.m
extern void ipa_install_store(void); // Store.m
extern void ipa_install_notifications(void); // Notifications.m
extern void ipa_install_game_center(void); // GameCenter.m
extern void ipa_install_gamepad(void); // Gamepad.m
extern void ipa_install_device_class(void);
extern void ipa_install_metal_driver(void);
extern void ipa_install_render_slot_daemon(void);
extern void ipa_install_paste_client(void); // PasteClient.m
extern void ipa_install_picked_folders(void); // PickedFolder.m

__attribute__((constructor)) static void ipa_shim_attach(void) {
    uint64_t capabilities = 0;
    IPAShimAbiVersion = ipa_bridge(kBridgeAttach, kShimAbiVersion, (uintptr_t)&capabilities, sizeof capabilities);
    IPAShimCapabilities = capabilities;
    if (IPAShimAbiVersion != kShimAbiVersion) return;
    const uint64_t role = ipa_bridge(kBridgeInserted, 0, 0, 0);
    // pasted: how it knows its clients (PasteClient.m), and the pictures of
    // its paste buttons (RenderSlots.m).
    if (role == 3) {
        ipa_install_paste_client(); ipa_install_render_slot_daemon(); return;
    }
    ipa_install_device_class();
    ipa_install_metal_driver();
    // Loaded by Metal as the GPU driver bundle (MTLRegisterDevices) in a
    // process the runner did not insert the shim into. That process may
    // create a remote CAContext to be hosted in an application's window.
    // MediaToolbox also queries the owning display of a remote layer
    // before the context is hosted. Use the same panel as the client.
    if (role == 0) {
        ipa_install_display();
        ipa_install_context();
    }
    // A LaunchDaemon that shows pictures through render-server slots
    // (RenderSlots.m): only that boundary.
    if (role == 2) {
        ipa_install_render_slot_daemon(); return;
    }
    if (role == 1) {
        ipa_install_picked_folders(); // bookmarks can be resolved before the first window
        ipa_install_display();
        ipa_install_display_link();
        ipa_install_metal_layer();
        ipa_install_vendor_identifier();
        ipa_install_context();
        ipa_install_audio_session();
        ipa_install_audio_output();
        ipa_install_keychain();
        ipa_install_trust();
        ipa_install_name_service();
        ipa_install_network_information();
        ipa_install_background_session();
        ipa_install_quick_look();
        ipa_install_hardware();
        ipa_install_local_authentication();
        ipa_install_store();
        ipa_install_notifications();
        ipa_install_game_center();
        @autoreleasepool { ipa_install_gamepad(); }
    }
}
