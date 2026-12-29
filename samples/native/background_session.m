// Downloads and uploads of a background URL session (nsurlsessiond): that they arrive, over a redirection, a broken
// connection and a password, that they can be stopped and continued, and that a later start of the App gets back what
// was not finished. SERVER is the address of the test server (tests/verify_background_session.py), PHASE is 1 or 2.
#import <UIKit/UIKit.h>
#import <CommonCrypto/CommonDigest.h>
#include <stdatomic.h>

static NSString* environment(const char* name) { const char* text = getenv(name); return text ? @(text) : nil; }
static NSString* said(NSError* error) { return error ? [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code] : @"no error"; }
static NSString* digest(NSData* data) {
    unsigned char bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, bytes);
    NSMutableString* text = [NSMutableString new];
    for (int i = 0; i < 6; i++) [text appendFormat:@"%02x", bytes[i]];
    return text;
}

@interface BackgroundSessionDelegate : UIResponder <UIApplicationDelegate, NSURLSessionDownloadDelegate, NSURLSessionDataDelegate>
@property(nonatomic) UIWindow* window;
@property(nonatomic) NSURLSession* session;
@property(nonatomic) NSMutableDictionary<NSNumber*, NSString*>* names;
@property(nonatomic) NSMutableDictionary<NSString*, NSMutableArray<NSString*>*>* told; // what the delegate got, by the name of the task
@property(nonatomic) NSMutableDictionary<NSString*, NSString*>* ended;
@property(nonatomic) NSMutableData* data;
@property(nonatomic) BOOL invalid;
@end

@implementation BackgroundSessionDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    self.names = [NSMutableDictionary new];
    self.told = [NSMutableDictionary new];
    self.ended = [NSMutableDictionary new];
    self.data = [NSMutableData new];
    [self performSelector:@selector(run) withObject:nil afterDelay:.5];
    return YES;
}
- (NSString*)name:(NSURLSessionTask*)task { return task.taskDescription ?: self.names[@(task.taskIdentifier)] ?: @"?"; }
- (void)add:(NSString*)what task:(NSURLSessionTask*)task {
    NSString* name = [self name:task];
    if (!self.told[name]) self.told[name] = [NSMutableArray new];
    if (![self.told[name].lastObject isEqualToString:what]) [self.told[name] addObject:what]; // progress once
}

- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didWriteData:(int64_t)bytes totalBytesWritten:(int64_t)total totalBytesExpectedToWrite:(int64_t)expected {
    [self add:@"data" task:task];
}
- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didResumeAtOffset:(int64_t)offset expectedTotalBytes:(int64_t)expected {
    [self add:offset > 0 && offset < expected ? @"resumed" : @"resumed at a wrong place" task:task];
}
- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didFinishDownloadingToURL:(NSURL*)url {
    NSData* data = [NSData dataWithContentsOfURL:url];
    [self add:[NSString stringWithFormat:@"file %lu %@", (unsigned long)data.length, digest(data)] task:task];
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task willPerformHTTPRedirection:(NSHTTPURLResponse*)response newRequest:(NSURLRequest*)request completionHandler:(void (^)(NSURLRequest*))handler {
    [self add:@"redirected" task:task]; // not sent for a background session on iOS either
    handler(request);
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))handler {
    if (![challenge.protectionSpace.authenticationMethod isEqualToString:NSURLAuthenticationMethodHTTPBasic]) { handler(NSURLSessionAuthChallengePerformDefaultHandling, nil); return; }
    [self add:@"password" task:task];
    handler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialWithUser:@"sample" password:@"sample" persistence:NSURLCredentialPersistenceNone]);
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didSendBodyData:(int64_t)bytes totalBytesSent:(int64_t)sent totalBytesExpectedToSend:(int64_t)expected {
    if (sent == expected) [self add:[NSString stringWithFormat:@"sent %lld", sent] task:task];
}
- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveResponse:(NSURLResponse*)response completionHandler:(void (^)(NSURLSessionResponseDisposition))handler {
    [self add:@"response" task:task];
    handler(NSURLSessionResponseAllow);
}
- (void)URLSession:(NSURLSession*)session dataTask:(NSURLSessionDataTask*)task didReceiveData:(NSData*)data { [self.data appendData:data]; [self add:@"data" task:task]; }
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didFinishCollectingMetrics:(NSURLSessionTaskMetrics*)metrics { [self add:[NSString stringWithFormat:@"metrics %d", metrics.transactionMetrics.count > 0] task:task]; }
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    self.ended[[self name:task]] = [NSString stringWithFormat:@"status %ld, %@", [task.response isKindOfClass:NSHTTPURLResponse.class] ? (long)((NSHTTPURLResponse*)task.response).statusCode : 0, said(error)];
}
- (void)URLSession:(NSURLSession*)session didBecomeInvalidWithError:(NSError*)error { self.invalid = YES; }

- (BOOL)wait:(BOOL (^)(void))done {
    NSDate* end = [NSDate dateWithTimeIntervalSinceNow:20];
    while (!done() && end.timeIntervalSinceNow > 0) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.02]];
    return done();
}
- (void)report:(NSString*)name {
    BOOL done = [self wait:^{ return (BOOL)(self.ended[name] != nil); }];
    printf("%s: %s; %s\n", name.UTF8String, done ? self.ended[name].UTF8String : "no callback", [self.told[name] componentsJoinedByString:@", "].UTF8String ?: "");
}
- (NSURL*)url:(NSString*)path { return [NSURL URLWithString:[environment("SERVER") stringByAppendingString:path]]; }
- (NSURLSessionTask*)start:(NSURLSessionTask*)task as:(NSString*)name { task.taskDescription = name; self.names[@(task.taskIdentifier)] = name; [task resume]; return task; }
- (void)download:(NSString*)path { [self start:[self.session downloadTaskWithURL:[self url:path]] as:path]; }
- (void)make { self.session = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration backgroundSessionConfigurationWithIdentifier:@"sample/background"] delegate:self delegateQueue:NSOperationQueue.mainQueue]; }

- (void)run {
    [self make];
    if ([environment("PHASE") isEqualToString:@"2"]) {
        __block NSArray<NSURLSessionTask*>* tasks = nil;
        [self.session getAllTasksWithCompletionHandler:^(NSArray* all) { dispatch_async(dispatch_get_main_queue(), ^{ tasks = all; }); }];
        [self wait:^{ return (BOOL)(tasks != nil); }];
        for (NSURLSessionTask* task in [tasks sortedArrayUsingDescriptors:@[[NSSortDescriptor sortDescriptorWithKey:@"taskDescription" ascending:YES]]])
            printf("came back: %s, state %ld\n", [self name:task].UTF8String, (long)task.state);
        for (NSURLSessionTask* task in tasks) if (task.state == NSURLSessionTaskStateSuspended) [task resume];
        [self report:@"/slow?big"];
        [self report:@"/file?later"];
        [self.session finishTasksAndInvalidate];
        printf("invalid: %d\n", [self wait:^{ return self.invalid; }]);
        printf("background session finished\n");
        fflush(stdout);
        exit(0);
    }
    for (NSString* path in @[@"/file", @"/moved", @"/missing", @"/private", @"/drops"]) { [self download:path]; [self report:path]; }

    NSURL* file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"upload"]];
    [[NSMutableData dataWithLength:2500000] writeToURL:file atomically:YES];
    NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:[self url:@"/upload"]];
    request.HTTPMethod = @"POST";
    [self start:[self.session uploadTaskWithRequest:request fromFile:file] as:@"/upload"];
    [NSFileManager.defaultManager removeItemAtURL:file error:nil]; // the task has its own copy
    [self report:@"/upload"];
    printf("the server said: %s\n", [[NSString alloc] initWithData:self.data encoding:NSUTF8StringEncoding].UTF8String);

    self.data = [NSMutableData new];
    [self start:[self.session dataTaskWithURL:[self url:@"/file?data"]] as:@"/file?data"];
    [self report:@"/file?data"];
    printf("the data: %lu %s\n", (unsigned long)self.data.length, digest(self.data).UTF8String);

    // Stopped by the App in the middle and continued with what it got.
    NSURLSessionDownloadTask* task = (NSURLSessionDownloadTask*)[self start:[self.session downloadTaskWithURL:[self url:@"/slow?stop"]] as:@"/slow?stop"];
    [self wait:^{ return (BOOL)(task.countOfBytesReceived > 500000); }];
    __block NSData* resume = nil;
    __block BOOL answered = NO;
    [task cancelByProducingResumeData:^(NSData* data) { dispatch_async(dispatch_get_main_queue(), ^{ resume = data; answered = YES; }); }];
    [self wait:^{ return answered; }];
    [self report:@"/slow?stop"];
    printf("resume data: %d\n", resume != nil);
    if (resume) { [self start:[self.session downloadTaskWithResumeData:resume] as:@"/slow?continued"]; [self report:@"/slow?continued"]; }

    [[self start:[self.session downloadTaskWithURL:[self url:@"/slow?cancel"]] as:@"/slow?cancel"] cancel];
    [self report:@"/slow?cancel"];

    // Asked for a session with this identifier again, NSURLSession gives the one that is there.
    NSURLSession* second = [NSURLSession sessionWithConfiguration:self.session.configuration delegate:nil delegateQueue:NSOperationQueue.mainQueue];
    printf("the same identifier again: the same session %d\n", second == self.session);

    // Left over for the next start: one that runs and one that waits.
    task = (NSURLSessionDownloadTask*)[self start:[self.session downloadTaskWithURL:[self url:@"/slow?big"]] as:@"/slow?big"];
    NSURLSessionDownloadTask* later = [self.session downloadTaskWithURL:[self url:@"/file?later"]];
    later.taskDescription = @"/file?later";
    [self wait:^{ return (BOOL)(task.countOfBytesReceived > 1000000); }];
    printf("left with %d of the file\n", task.countOfBytesReceived > 0 && task.countOfBytesReceived < 3000000);
    fflush(stdout);
    _exit(0);
}
@end

int main(int argc, char** argv) { @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(BackgroundSessionDelegate.class)); } }
