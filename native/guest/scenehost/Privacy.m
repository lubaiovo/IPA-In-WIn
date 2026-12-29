// The privacy service of tccd (com.apple.tccd): what the user lets an App use.
//
// 21D61 TCC.framework sends an XPC dictionary: "function" TCCAccessRequest, "service", and "preflight" or the prompt policy 2
// when it only asks for the state (tcc_server_message_request_authorization 0x1a858acb0, TCCAccessRequest 0x1a858bd18). It
// reads "result", "restricted", "preflight_unknown" and "do_not_cache" (0x1a8589c30), or "auth_value", "auth_reason" and
// "auth_version" (0x1a8589798). Services ask about their clients the same way, with the audit token of the client.
//
// The user is asked about the photo library, which holds one folder of the PC (photo_library.h), and, when the runner says
// so, about its microphone or camera. Everything else that a device protects does not exist here, which is the answer
// of a user who does not allow it.
#include "HostCall.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary, _xpc_type_array;
extern const struct _xpc_dictionary_s _xpc_error_connection_invalid;
int csops_audittoken(pid_t pid, unsigned int ops, void* address, size_t size, audit_token_t* token);
int proc_pidpath(int pid, void* buffer, uint32_t size);
typedef void (^xpc_handler_t)(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char* name, dispatch_queue_t queue, uint64_t flags);
void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue);
void xpc_connection_resume(xpc_connection_t connection);
void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
pid_t xpc_connection_get_pid(xpc_connection_t connection);
void xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t* token);
xpc_type_t xpc_get_type(xpc_object_t object);
xpc_object_t xpc_retain(xpc_object_t object);
void xpc_release(xpc_object_t object);
char* xpc_copy_description(xpc_object_t object);
xpc_object_t xpc_copy_entitlement_for_token(const char* name, audit_token_t* token);
size_t xpc_array_get_count(xpc_object_t array);
const char* xpc_array_get_string(xpc_object_t array, size_t index);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char* key);
const char* xpc_dictionary_get_string(xpc_object_t dictionary, const char* key);
const void* xpc_dictionary_get_data(xpc_object_t dictionary, const char* key, size_t* size);
uint64_t xpc_dictionary_get_uint64(xpc_object_t dictionary, const char* key);
bool xpc_dictionary_get_bool(xpc_object_t dictionary, const char* key);
void xpc_dictionary_set_uint64(xpc_object_t dictionary, const char* key, uint64_t value);
void xpc_dictionary_set_bool(xpc_object_t dictionary, const char* key, bool value);

enum { kDenied = 0, kUnknown = 1, kAllowed = 2 };              // auth_value
enum { kUserConsent = 2, kPreflightUnknown = 10, kEntitled = 11 }; // auth_reason

typedef struct {
    xpc_connection_t peer;
    xpc_object_t reply;
    int what; // IPAAccess
} Waiting;
static Waiting waiting[32]; // for the user, on the queue of the service
static unsigned waiting_count;
static mach_port_t answered;
static bool microphone, camera; // enabled by the runner for this App

static void answer(xpc_connection_t peer, xpc_object_t reply, uint64_t value, uint64_t reason) {
    xpc_dictionary_set_bool(reply, "result", value == kAllowed);
    xpc_dictionary_set_uint64(reply, "auth_value", value);
    xpc_dictionary_set_uint64(reply, "auth_reason", reason);
    xpc_dictionary_set_uint64(reply, "auth_version", 1);
    if (value == kUnknown) {
        xpc_dictionary_set_bool(reply, "preflight_unknown", true);
        xpc_dictionary_set_bool(reply, "do_not_cache", true);
    }
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

static uint64_t decision(int what, mach_port_t ask) {
    const uint64_t access = ipa_host(IPAPhotoAccess, what, ask, 0);
    return access == IPAPhotosAllowed ? kAllowed : access == IPAPhotosDenied ? kDenied : kUnknown;
}

static void user_answered(void) {
    unsigned left = 0;
    for (unsigned i = 0; i < waiting_count; ++i) {
        const Waiting each = waiting[i];
        const uint64_t value = decision(each.what, 0);
        if (value == kUnknown) {
            waiting[left++] = each;
            continue;
        }
        answer(each.peer, each.reply, value, kUserConsent);
        xpc_release(each.peer);
    }
    waiting_count = left;
}

// A program of iOS, or PhotoFolder. An App may have signed itself with anything.
static bool of_this_device(audit_token_t* token) {
    const pid_t pid = (pid_t)token->val[5];
    uint32_t flags = 0;
    if (!csops_audittoken(pid, 0 /* CS_OPS_STATUS */, &flags, sizeof flags, token) && (flags & 0x4000000 /* CS_PLATFORM_BINARY */)) return true;
    char path[1024] = "";
    return proc_pidpath(pid, path, sizeof path) > 0 && !strcmp(path, "/usr/libexec/photofolder");
}

// Whom it is about: the client itself, or the one that a service names.
static audit_token_t subject_of(xpc_connection_t peer, xpc_object_t request) {
    audit_token_t token;
    size_t size = 0;
    xpc_object_t subject = xpc_dictionary_get_value(request, "TCC_MSG_REQUEST_AUTHORIZATION_SUBJECT_CREDENTIAL_DICTIONARY_KEY");
    const void* about = subject ? xpc_dictionary_get_data(subject, "TCCD_MSG_CREDENTIAL_AUTHENTICATOR_AUDIT_TOKEN_KEY", &size) : NULL;
    if (!about) about = xpc_dictionary_get_data(request, "target_token", &size);
    if (about && size == sizeof token) memcpy(&token, about, size);
    else xpc_connection_get_audit_token(peer, &token);
    return token;
}

// The services of iOS are let in by their signature.
static bool entitled(xpc_connection_t peer, xpc_object_t request, const char* service) {
    audit_token_t token = subject_of(peer, request);
    if (!of_this_device(&token)) return false;
    xpc_object_t allowed = xpc_copy_entitlement_for_token("com.apple.private.tcc.allow", &token);
    bool found = false;
    if (allowed && xpc_get_type(allowed) == &_xpc_type_array)
        for (size_t i = 0; i < xpc_array_get_count(allowed) && !found; ++i) {
            const char* each = xpc_array_get_string(allowed, i);
            found = each && !strcmp(each, service);
        }
    if (allowed) xpc_release(allowed);
    return found;
}

static void request(xpc_connection_t peer, xpc_object_t message) {
    const char *function = xpc_dictionary_get_string(message, "function"), *service = xpc_dictionary_get_string(message, "service");
    if (getenv("IPA_TRACE_PRIVACY")) {
        char* text = xpc_copy_description(message);
        fprintf(stderr, "[privacy] pid %d: %s\n", xpc_connection_get_pid(peer), text);
        free(text);
    }
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply) return; // the client expects none
    const int what = !service ? -1 : !strcmp(service, "kTCCServicePhotos") ? IPAAccessPictures :
        !strcmp(service, "kTCCServicePhotosAdd") ? IPAAccessAddPictures :
        microphone && !strcmp(service, "kTCCServiceMicrophone") ? IPAAccessMicrophone :
        camera && !strcmp(service, "kTCCServiceCamera") ? IPAAccessCamera : -1;
    // The question about a sensor names the App. Nobody else gets it with that answer, and no service of iOS without.
    const bool sensor = what == IPAAccessMicrophone || what == IPAAccessCamera;
    if (!function || strcmp(function, "TCCAccessRequest") || what < 0 || (sensor &&
        subject_of(peer, message).val[5] != ipa_host(IPADeviceApp, 0, 0, 0))) {
        answer(peer, reply, kDenied, kUserConsent);
        return;
    }
    if (!sensor && entitled(peer, message, service)) {
        answer(peer, reply, kAllowed, kEntitled);
        return;
    }
    const bool only_state = xpc_dictionary_get_bool(message, "preflight") ||
        xpc_dictionary_get_uint64(message, "TCCD_MSG_MESSAGE_OPTION_REQUEST_PROMPT_POLICY_KEY") == 2;
    const bool room = waiting_count < sizeof waiting / sizeof *waiting;
    const unsigned before = waiting_count;
    if (!only_state && room) waiting[waiting_count++] = (Waiting){xpc_retain(peer), reply, what}; // the answer may come at once
    const uint64_t value = decision(what, only_state || !room ? 0 : answered);
    if (value == kUnknown && !only_state && room) return;
    if (waiting_count > before) {
        waiting_count = before;
        xpc_release(peer);
    }
    answer(peer, reply, value, value == kUnknown ? kPreflightUnknown : kUserConsent);
}

bool ipa_start_privacy(void) {
    static xpc_connection_t listener;
    static dispatch_queue_t queue;
    microphone = getenv("IPA_MICROPHONE") != NULL;
    camera = ipa_host(IPAPhotoAccess, IPAAccessCamera, 0, IPACameraPresent) == IPACameraPresent;
    queue = dispatch_queue_create("privacy", DISPATCH_QUEUE_SERIAL); // the main thread may be waiting for a service that asks
    answered = ipa_host_port(queue, ^{ user_answered(); });
    listener = xpc_connection_create_mach_service("com.apple.tccd", queue, 1); // a listener
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != &_xpc_type_connection) return;
        xpc_connection_t client = xpc_retain(peer);
        xpc_connection_set_target_queue(client, queue); // the ones that wait for the user are in one list
        xpc_connection_set_event_handler(client, ^(xpc_object_t event) {
            if (xpc_get_type(event) == &_xpc_type_dictionary) request(client, event);
            else if (event == &_xpc_error_connection_invalid) xpc_release(client); // the last event
        });
        xpc_connection_resume(client);
    });
    xpc_connection_resume(listener);
    return camera;
}
