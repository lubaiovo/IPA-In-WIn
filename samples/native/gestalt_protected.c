// What a device does not tell an App: its serial number, its hardware addresses and the identifier made from them.
// libMobileGestalt (21D61 0x1a117dacc) asks the sandbox for system-info net.link.addr first. System libraries call it
// inside the shared cache, where IPAShim does not answer for it: StoreKit, Game Center, the icon of a file.
#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int sandbox_check(pid_t, const char *operation, int type, ...);
extern const int SANDBOX_CHECK_NO_REPORT;
extern CFStringRef MGGetStringAnswer(CFStringRef question); // calls the original inside its own library
extern CFTypeRef MGCopyAnswer(CFStringRef question);

int main(void) {
    if (sandbox_check(getpid(), "system-info", 8 | SANDBOX_CHECK_NO_REPORT, "net.link.addr") != 1) return 1;
    if (sandbox_check(getpid(), "file-read-data", 0)) return 2;
    const CFStringRef withheld[] = {CFSTR("UniqueDeviceID"), CFSTR("WifiAddress"), CFSTR("BluetoothAddress"), CFSTR("SerialNumber")};
    for (int i = 0; i < 4; ++i) {
        const uint64_t begin = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const CFStringRef answer = MGGetStringAnswer(withheld[i]);
        const uint64_t took = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - begin) / 1000000;
        char text[128] = "no answer";
        if (answer) CFStringGetCString(answer, text, sizeof text, kCFStringEncodingUTF8);
        printf("question %d: %s after %llu ms\n", i, text, took);
        // UniqueDeviceID: the library's own forty f for an App without access.
        if (took > 2000 || (answer && strspn(text, "f") != strlen(text)) || (!i && strlen(text) != 40)) return 3;
    }
    const CFStringRef build = MGGetStringAnswer(CFSTR("BuildVersion"));
    if (!build || !CFEqual(build, CFSTR("21D61"))) return 4;
    const CFStringRef own = MGCopyAnswer(CFSTR("UniqueDeviceID")); // the App's own call: the identity of this device
    if (!own || CFStringGetLength(own) != 25) return 5;
    puts("protected answers withheld without waiting");
    return 0;
}
