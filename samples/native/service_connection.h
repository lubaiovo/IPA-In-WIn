#pragma once

// Trigger the libxpc connection handshake on the previously looked-up
// listener. Looking up the UUID alone must not spawn the process.
extern xpc_object_t xpc_connection_create(const char *, dispatch_queue_t);
extern void xpc_connection_set_event_handler(xpc_object_t,void (^)(xpc_object_t));
extern void xpc_connection_resume(xpc_object_t);
extern void xpc_connection_send_barrier(xpc_object_t,dispatch_block_t);
extern void xpc_connection_send_message(xpc_object_t,xpc_object_t);

static int web_bootstrap(const char *name) {
    int (*service)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_service_routine");
    if (!service) return -1;
    xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
    xpc_dictionary_set_uint64(req,"type",5);
    xpc_dictionary_set_uint64(req,"handle",getpid());
    xpc_dictionary_set_string(req,"name",name);
    xpc_object_t info=xpc_dictionary_create(NULL,NULL,0), env=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_string(env,"TMPDIR",[NSTemporaryDirectory() UTF8String]);
    xpc_dictionary_set_value(info,"ContainerEnvironmentVariables",env);
    xpc_dictionary_set_value(req,"bootstrap",info);
    xpc_release(env); xpc_release(info);
    int error=service(710,req,&reply);
    if (reply) xpc_release(reply);
    xpc_release(req);
    return error;
}

static int connect_instance(const char *name, const unsigned char *uuid) {
    void (*instance)(xpc_object_t,const unsigned char *)=dlsym(RTLD_DEFAULT,"xpc_connection_set_instance");
    if (!instance) return -1;
    xpc_object_t peer=xpc_connection_create(name,NULL);
    if (!peer) return -1;
    instance(peer,uuid);
    xpc_connection_set_event_handler(peer,^(xpc_object_t event){ (void)event; });
    xpc_connection_resume(peer);
    dispatch_semaphore_t sent=dispatch_semaphore_create(0);
    xpc_object_t message=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_string(message,"message-name","probe");
    xpc_connection_send_message(peer,message);
    xpc_release(message);
    xpc_connection_send_barrier(peer,^{dispatch_semaphore_signal(sent);});
    int result=dispatch_semaphore_wait(sent,dispatch_time(DISPATCH_TIME_NOW,4*NSEC_PER_SEC));
    dispatch_release(sent);
    xpc_release(peer);
    return result;
}
