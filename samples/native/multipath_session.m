#import <Foundation/Foundation.h>
#import <Network/Network.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 64;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block int result = 1;
        if (!strcmp(argv[1], "nw")) {
            nw_parameters_t p = nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL,
                                                                NW_PARAMETERS_DEFAULT_CONFIGURATION);
            nw_parameters_set_multipath_service(p, nw_multipath_service_handover);
            nw_connection_t c = nw_connection_create(nw_endpoint_create_host("127.0.0.1", argv[2]), p);
            nw_connection_set_queue(c, dispatch_queue_create("test.connection", DISPATCH_QUEUE_SERIAL));
            nw_connection_set_state_changed_handler(c, ^(nw_connection_state_t state, nw_error_t error) {
                if (state == nw_connection_state_failed) dispatch_semaphore_signal(done);
                if (state != nw_connection_state_ready) return;
                static const char request[] = "GET / HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
                dispatch_data_t data = dispatch_data_create(request, sizeof request-1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                nw_connection_send(c, data, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t send_error) {
                    if (send_error) { dispatch_semaphore_signal(done); return; }
                    nw_connection_receive_message(c, ^(dispatch_data_t reply, nw_content_context_t context,
                                                       bool complete, nw_error_t receive_error) {
                        const void *bytes = NULL; size_t size = 0;
                        dispatch_data_t mapped = reply ? dispatch_data_create_map(reply, &bytes, &size) : nil;
                        result = receive_error || !complete || !mapped || size < 5 || memcmp((const char *)bytes+size-5, "hello", 5);
                        printf("nw handover hello=%d\n", !result);
                        dispatch_semaphore_signal(done);
                    });
                });
            });
            nw_connection_start(c);
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC))) return 2;
            nw_connection_cancel(c);
        } else {
            NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
            cfg.multipathServiceType = NSURLSessionMultipathServiceTypeHandover;
            NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%s/", argv[2]]];
            [[[NSURLSession sessionWithConfiguration:cfg] dataTaskWithURL:url
                completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
                    long status = [(NSHTTPURLResponse *)response statusCode];
                    result = error || status != 200 || data.length != 5 || memcmp(data.bytes, "hello", 5);
                    printf("session handover status=%ld hello=%d error=%ld\n", status, !result, (long)error.code);
                    dispatch_semaphore_signal(done);
                }] resume];
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC))) return 2;
        }
        return result;
    }
}
