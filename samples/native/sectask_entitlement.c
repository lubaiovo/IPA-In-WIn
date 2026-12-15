// Security.framework SecTaskCopyValueForEntitlement on the calling task:
// frameworks (Intents INThisProcessHasEntitlement, for example) read the
// app's own entitlements this way before they offer an API.
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>

typedef struct __SecTask *SecTaskRef;
extern SecTaskRef SecTaskCreateFromSelf(CFAllocatorRef allocator);
extern CFTypeRef SecTaskCopyValueForEntitlement(SecTaskRef task, CFStringRef entitlement, CFErrorRef *error);

static int value(SecTaskRef task, const char *name) {
    CFStringRef key = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    CFErrorRef error = NULL;
    CFTypeRef v = SecTaskCopyValueForEntitlement(task, key, &error);
    CFRelease(key);
    int result = -1;
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) result = CFBooleanGetValue(v);
    else if (!v) result = error ? -(int)CFErrorGetCode(error) - 1000 : 0;
    if (v) CFRelease(v);
    if (error) CFRelease(error);
    return result;
}

int main(void) {
    SecTaskRef task = SecTaskCreateFromSelf(NULL);
    if (!task) return 1;
    printf("sample=%d missing=%d\n", value(task, "dev.ipaworkbench.sample"), value(task, "dev.ipaworkbench.missing"));
    CFRelease(task);
    return 0;
}
