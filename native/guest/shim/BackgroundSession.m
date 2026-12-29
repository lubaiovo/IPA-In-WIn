// com.apple.nsurlsessiond: downloads and uploads of background URL sessions.
//
// On iOS these tasks run in a daemon, nsurlsessiond, so that they go on while the App is suspended. The App only has
// Apple's client (CFNetwork __NSURLBackgroundSession), which asks the daemon for a session and turns the messages of
// the daemon into the callbacks of the delegate. The daemon does not run here: it needs its own sandbox, FrontBoard,
// DuetActivityScheduler and ManagedConfiguration. Without it the client invalidates the session at once and every task
// fails with NSURLErrorDomain -1, which is what the hot update or the offline cache of an App then got.
//
// This is the side of the daemon in the process of the App (LocalService.m), which is not suspended here. The tasks
// are real tasks of an ordinary session of CFNetwork and the client is unchanged, so the files, the callbacks, their
// order and the errors are those of iOS. It follows 21D61 /usr/libexec/nsurlsessiond; the addresses stand at each
// part. As in the daemon:
//   - tasks belong to the session with their identifier, not to the NSURLSession object of the client;
//   - lost connections are tried again, other errors end the task;
//   - unfinished tasks are archived. A later start of the App that makes a session with this identifier gets them back,
//     and a download goes on where its file ends.
// Not done: going on while the App is closed, starting the App when its tasks are finished, and waiting for power and
// Wi-Fi with discretionary tasks (a PC has both).
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

#include "local_service.h"

// The task fails, as one that the daemon refuses does; the App goes on, and the log has the reason.
static void refused(const char *what) { fprintf(stderr, "[background session] not implemented: %s\n", what); }

// The messages to the client: a part of NDBackgroundSessionClient (CFNetwork).
@protocol IPABackgroundClient <NSObject>
- (void)backgroundTaskDidResume:(NSUInteger)task;
- (void)backgroundTaskDidSuspend:(NSUInteger)task;
- (void)backgroundTask:(NSUInteger)task didReceiveResponse:(NSURLResponse *)response transactionMetrics:(id)metrics;
- (void)backgroundTask:(NSUInteger)task didReceiveResponse:(NSURLResponse *)response transactionMetrics:(id)metrics reply:(void (^)(NSInteger disposition))reply;
- (void)backgroundTask:(NSUInteger)task willPerformHTTPRedirection:(NSHTTPURLResponse *)response withNewRequest:(NSURLRequest *)request reply:(void (^)(NSURLRequest *))reply;
- (void)backgroundTask:(NSUInteger)task willBeginDelayedRequest:(NSURLRequest *)request reply:(void (^)(NSInteger disposition, NSURLRequest *))reply;
- (void)backgroundTask:(NSUInteger)task didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge reply:(void (^)(NSInteger disposition, NSURLCredential *, NSXPCListenerEndpoint *key))reply;
- (void)backgroundTask:(NSUInteger)task didSendBodyData:(int64_t)bytes totalBytesSent:(int64_t)sent totalBytesExpectedToSend:(int64_t)expected;
- (void)backgroundTask:(NSUInteger)task didCompleteWithError:(NSError *)error taskMetrics:(id)metrics info:(NSDictionary *)info reply:(void (^)(void))reply;
- (void)backgroundDataTask:(NSUInteger)task didReceiveData:(NSData *)data withReply:(void (^)(void))reply;
- (void)backgroundDataTaskDidBecomeDownloadTask:(NSUInteger)task;
- (void)willRetryBackgroundDataTask:(NSUInteger)task withError:(NSError *)error transactionMetrics:(id)metrics;
- (void)backgroundDownloadTask:(NSUInteger)task didWriteData:(int64_t)bytes totalBytesWritten:(int64_t)written totalBytesExpectedToWrite:(int64_t)expected;
- (void)backgroundDownloadTask:(NSUInteger)task didResumeAtOffset:(int64_t)offset expectedTotalBytes:(int64_t)expected;
- (void)backgroundDownloadTask:(NSUInteger)task didFinishDownloadingToURL:(NSURL *)url response:(NSURLResponse *)response reply:(void (^)(void))reply;
@end

// __NSCFURLSessionTaskInfo: what both sides know about a task. It is passed to the client and archived.
@protocol IPATaskInfo <NSObject>
- (id)initWithDataTask:(id)task uniqueIdentifier:(NSUUID *)identifier bundleID:(NSString *)bundle sessionID:(NSString *)session;
- (id)initWithUploadTask:(id)task uniqueIdentifier:(NSUUID *)identifier bundleID:(NSString *)bundle sessionID:(NSString *)session;
- (id)initWithDownloadTask:(id)task uniqueIdentifier:(NSUUID *)identifier bundleID:(NSString *)bundle sessionID:(NSString *)session;
@property NSUInteger identifier;
@property(copy) NSUUID *uniqueIdentifier;
@property NSInteger taskKind, state, suspendCount, retryCount, basePriority;
@property double creationTime;
@property(copy) NSString *taskDescription, *pathToDownloadTaskFile;
@property(copy) NSURLRequest *originalRequest, *currentRequest;
@property(copy) NSURLResponse *response;
@property(copy) NSURL *fileURL, *downloadFileURL;
@property(copy) NSError *error;
@property(copy) NSDate *earliestBeginDate;
@property int64_t countOfBytesReceived, countOfBytesSent, countOfBytesExpectedToReceive, countOfBytesExpectedToSend;
@property BOOL disablesRetry, expectingResumeCallback;
@end
// taskKind, from these three initializers (CFNetwork 0x18905f3d8, 0x18905f4a0, 0x18905f568).
enum { IPADownloadTask = 0, IPAUploadTask = 1, IPADataTask = 2 };

@interface NSObject (IPACFNetwork)
+ (NSXPCInterface *)bgSessionManagerInterface;
- (id)initWithBackgroundTaskInfo:(id)info taskGroup:(id)group;
- (NSDictionary *)createResumeInformation:(NSString *)path;
- (id)_daemon_currentTransactionMetrics;
@end
@interface NSURLSession (IPACFNetwork)
@property(readonly) id defaultTaskGroup;
@end
@interface IPADownloadFile : NSObject // CFNetwork's class for an unfinished file
@property(readonly) NSString *path;
@end
@interface NSURLSessionTask (IPACFNetwork)
- (void)setTaskIdentifier:(NSUInteger)identifier;
- (void)set_uniqueIdentifier:(NSUUID *)identifier;
- (void)set_pathToDownloadTaskFile:(NSString *)path;
- (void)updateCurrentRequest:(NSURLRequest *)request;
- (void)setOriginalRequest:(NSURLRequest *)request;
@property(readonly) IPADownloadFile *downloadFile;
- (id)_metrics;
- (id)_trailers;
- (void)set_metrics:(id)metrics;
- (void)set_loadingPriority:(double)priority;
- (void)set_bytesPerSecondLimit:(int64_t)limit;
- (void)set_expectedProgressTarget:(NSUInteger)target;
- (void)set_TLSMinimumSupportedProtocolVersion:(uint16_t)version;
- (void)set_TLSMaximumSupportedProtocolVersion:(uint16_t)version;
@end
@interface NSURLRequest (IPACFNetwork)
- (BOOL)_isSafeRequestForBackgroundDownload;
@end
@interface NSURLSessionConfiguration (IPACFNetwork)
- (id)_atsContext;
- (void)set_atsContext:(id)context;
- (void)set_directoryForDownloadedFiles:(NSURL *)folder;
- (void)setSkip_download_unlink:(BOOL)skip; // the file stays until the client has taken it
@end

static NSURL *fileOf(NSURLSessionTask *task) { return task.downloadFile.path ? [NSURL fileURLWithPath:task.downloadFile.path isDirectory:NO] : nil; }

static NSString *const TasksKey = @"NDBackgroundSessionManagerRestoredStateKeyTasks";
static NSString *const SessionKey = @"NDBackgroundSessionManagerKeySessionUUID";
static NSString *const InvalidKey = @"kNSURLSessionImmediateInvalidationErrorKey";

// 0x1000389b4. The client keeps the cookies, the cache and the credentials itself and puts the cookies into the request.
static NSURLSessionConfiguration *configurationFor(NSURLSessionConfiguration *client, NSURL *downloads) {
    NSURLSessionConfiguration *own = NSURLSessionConfiguration.defaultSessionConfiguration;
    own.timeoutIntervalForRequest = client.timeoutIntervalForRequest;
    own.timeoutIntervalForResource = client.timeoutIntervalForResource;
    own.connectionProxyDictionary = client.connectionProxyDictionary;
    own.TLSMinimumSupportedProtocolVersion = client.TLSMinimumSupportedProtocolVersion;
    own.TLSMaximumSupportedProtocolVersion = client.TLSMaximumSupportedProtocolVersion;
    own.HTTPAdditionalHeaders = client.HTTPAdditionalHeaders;
    own.HTTPMaximumConnectionsPerHost = client.HTTPMaximumConnectionsPerHost;
    own.networkServiceType = client.networkServiceType;
    own.allowsCellularAccess = client.allowsCellularAccess;
    own.allowsExpensiveNetworkAccess = client.allowsExpensiveNetworkAccess;
    own.allowsConstrainedNetworkAccess = client.allowsConstrainedNetworkAccess;
    own.HTTPCookieStorage = nil;
    own.URLCache = nil;
    own.waitsForConnectivity = NO; // the retry below does this
    [own set_atsContext:client._atsContext];
    [own set_directoryForDownloadedFiles:downloads];
    [own setSkip_download_unlink:YES];
    return own;
}

// 0x100008644: the errors after which a task is tried again. An unknown host or a bad certificate is not among them.
static BOOL connectionWasLost(NSError *error) {
    if (![error.domain isEqualToString:NSURLErrorDomain] && ![error.domain isEqualToString:@"kCFErrorDomainCFNetwork"]) return NO;
    switch (error.code) {
        case NSURLErrorNotConnectedToInternet: case NSURLErrorNetworkConnectionLost:
        case NSURLErrorCannotConnectToHost: case NSURLErrorCallIsActive: return YES;
        case NSURLErrorTimedOut: {
            const NSInteger stream = [error.userInfo[@"_kCFStreamErrorCodeKey"] integerValue];
            return stream < -2106 || stream > -2103 || stream == -2104;
        }
        default: return NO;
    }
}

// 0x100032224. The other user information (the trust of the server, the task) cannot be sent.
static NSError *errorForClient(NSError *error) {
    if (!error) return nil;
    NSMutableDictionary *info = [NSMutableDictionary new];
    [error.userInfo enumerateKeysAndObjectsUsingBlock:^(NSString *key, id value, BOOL *stop) {
        if ([value isKindOfClass:NSString.class] || [value isKindOfClass:NSNumber.class] || [value isKindOfClass:NSURL.class] ||
            [key isEqualToString:NSURLSessionDownloadTaskResumeData]) info[key] = value;
    }];
    return [objc_getClass("NSURLError") errorWithDomain:error.domain code:error.code userInfo:info];
}

@interface IPABackgroundTask : NSObject
@property(nonatomic) id<IPATaskInfo> info;
@property(nonatomic) NSURLSessionTask *task; // nil when it is completed, or restored and not started yet
@property(nonatomic) NSUInteger attempt;     // a start that is delayed belongs to one attempt
@property(nonatomic) BOOL resumable;         // the client has resume data, which need the file
@end
@implementation IPABackgroundTask
@end

// Everything runs on `queue`, except the arrival of the requests of the client.
static dispatch_queue_t queue;

@interface IPABackgroundSession : NSObject <NSURLSessionDataDelegate, NSURLSessionDownloadDelegate>
@property(nonatomic) NSURLSessionConfiguration *configuration;
@property(nonatomic) NSDictionary *options;          // which methods the delegate of the client has
@property(nonatomic) id<IPABackgroundClient> client; // nil while the App has no NSURLSession with this identifier
@end
static NSMutableDictionary<NSString *, IPABackgroundSession *> *sessions;

@implementation IPABackgroundSession {
    NSString *_identifier, *_folder;
    NSMutableDictionary<NSNumber *, IPABackgroundTask *> *_tasks;
    NSMutableArray<void (^)(void)> *_pending; // callbacks for a client that is not there or not ready
    NSURLSession *_session;
    void (^_invalidated)(void);
    id _path;
    BOOL _saving, _ready;
}

- (instancetype)initWithIdentifier:(NSString *)identifier caches:(NSURL *)caches {
    self = [super init];
    _identifier = [identifier copy];
    _tasks = [NSMutableDictionary new];
    _pending = [NSMutableArray new];
    _folder = [[caches URLByAppendingPathComponent:@"com.apple.nsurlsessiond/Sessions"].path stringByAppendingPathComponent:
        [identifier stringByAddingPercentEncodingWithAllowedCharacters:NSCharacterSet.alphanumericCharacterSet] ?: @"_"];
    [self restore];
    return self;
}
- (NSURL *)downloads { // setupDownloadDirectory 0x100036c60
    NSString *path = [[_folder.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Downloads"]
        stringByAppendingPathComponent:NSBundle.mainBundle.bundleIdentifier ?: @"_"];
    [NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES attributes:nil error:nil];
    return [NSURL fileURLWithPath:path isDirectory:YES];
}
- (NSURLSession *)session {
    if (!_session) {
        NSOperationQueue *callbacks = [NSOperationQueue new];
        callbacks.maxConcurrentOperationCount = 1;
        callbacks.underlyingQueue = queue;
        _session = [NSURLSession sessionWithConfiguration:configurationFor(_configuration, self.downloads) delegate:self delegateQueue:callbacks];
    }
    return _session;
}

#pragma mark The archive

- (NSString *)archive { return [_folder stringByAppendingPathComponent:@"tasks.plist"]; }
- (void)save {
    // An App may add hundreds of files at once, and each of them changes the archive.
    if (_saving) return;
    _saving = YES;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 4), queue, ^{
        self->_saving = NO;
        if (!self->_tasks.count) { [NSFileManager.defaultManager removeItemAtPath:self->_folder error:nil]; return; }
        NSMutableArray *infos = [NSMutableArray new];
        for (IPABackgroundTask *entry in self->_tasks.allValues) [infos addObject:entry.info];
        NSError *error = nil;
        NSData *data = [NSKeyedArchiver archivedDataWithRootObject:infos requiringSecureCoding:YES error:&error];
        [NSFileManager.defaultManager createDirectoryAtPath:self->_folder withIntermediateDirectories:YES attributes:nil error:nil];
        if (![data writeToFile:self.archive options:NSDataWritingAtomic error:&error]) NSLog(@"background URL session: the tasks are not saved: %@", error);
    });
}
- (void)restore { // restoreTasksFromArchivedInfo:
    NSData *data = [NSData dataWithContentsOfFile:self.archive];
    Class class = objc_getClass("__NSCFURLSessionTaskInfo");
    if (!data || !class) return;
    NSError *error = nil;
    // The information reads some of its parts without a class of their own (CFNetwork 0x18905da38), so the classes of these parts stand here.
    NSSet *classes = [NSSet setWithObjects:NSArray.class, class, NSData.class, NSDictionary.class, NSString.class, NSNumber.class, NSDate.class, NSURL.class, NSUUID.class, NSError.class, nil];
    NSArray<id<IPATaskInfo>> *infos = [NSKeyedUnarchiver unarchivedObjectOfClasses:classes fromData:data error:&error];
    if (!infos) NSLog(@"background URL session: the saved tasks are lost: %@", error);
    for (id<IPATaskInfo> info in infos) {
        IPABackgroundTask *entry = [IPABackgroundTask new];
        entry.info = info;
        _tasks[@(info.identifier)] = entry;
        if (info.state != NSURLSessionTaskStateCompleted) continue;
        // restoreCompletedTask: 0x100033d00: the client was gone before it took the result.
        if (info.taskKind == IPADownloadTask && !info.error && [NSFileManager.defaultManager fileExistsAtPath:info.downloadFileURL.path])
            [self finish:entry file:info.downloadFileURL response:info.response];
        [self end:entry metrics:nil trailers:nil];
    }
}

#pragma mark The client

- (void)setClient:(id<IPABackgroundClient>)client {
    _client = client;
    _ready = NO;
    if (client) return;
    _options = nil;
    // Nobody can receive the data any more (0x100023f60).
    for (IPABackgroundTask *entry in _tasks.allValues) if (entry.info.taskKind == IPADataTask) [entry.task cancel];
}
// The callbacks that end a task wait for a client that has made its tasks again.
- (void)deliver:(void (^)(void))callback { if (_client && _ready) callback(); else [_pending addObject:[callback copy]]; }
- (void)deliverPending {
    _ready = YES;
    NSArray *pending = _pending;
    _pending = [NSMutableArray new];
    for (void (^callback)(void) in pending) callback();
    for (IPABackgroundTask *entry in _tasks.allValues) if (!entry.task && entry.info.state == NSURLSessionTaskStateRunning) [self make:entry]; // restored
}
- (NSDictionary *)tasksForClient { // getTasksForReconnection 0x100030240
    NSMutableDictionary *tasks = [NSMutableDictionary new];
    [_tasks enumerateKeysAndObjectsUsingBlock:^(NSNumber *identifier, IPABackgroundTask *entry, BOOL *stop) {
        if (entry.task) {
            entry.info.countOfBytesReceived = entry.task.countOfBytesReceived;
            entry.info.countOfBytesSent = entry.task.countOfBytesSent;
            entry.info.countOfBytesExpectedToReceive = entry.task.countOfBytesExpectedToReceive;
            entry.info.countOfBytesExpectedToSend = entry.task.countOfBytesExpectedToSend;
        }
        tasks[identifier] = entry.info;
    }];
    _ready = !tasks.count; // with tasks the client asks for the pending callbacks when it is ready
    return tasks;
}

#pragma mark Tasks

- (IPABackgroundTask *)find:(NSURLSessionTask *)task {
    IPABackgroundTask *entry = _tasks[@(task.taskIdentifier)];
    return entry.task == task ? entry : nil;
}
- (void)configure:(IPABackgroundTask *)entry {
    if (entry.info.taskKind == IPADownloadTask) entry.info.downloadFileURL = fileOf(entry.task) ?: entry.info.downloadFileURL;
    entry.task.taskIdentifier = entry.info.identifier;
    [entry.task set_uniqueIdentifier:entry.info.uniqueIdentifier];
    if (entry.info.pathToDownloadTaskFile) [entry.task set_pathToDownloadTaskFile:entry.info.pathToDownloadTaskFile];
    if (entry.info.originalRequest) entry.task.originalRequest = entry.info.originalRequest;
    entry.task.taskDescription = entry.info.taskDescription;
}
// performCommonSetupForTask:taskInfo:identifier:discretionaryStatus: 0x10002ba40
- (BOOL)add:(NSURLSessionTask *)task info:(id<IPATaskInfo>)info identifier:(NSUInteger)identifier {
    if (!task || !info) return NO;
    IPABackgroundTask *entry = [IPABackgroundTask new];
    entry.info = info;
    entry.task = task;
    info.identifier = identifier;
    info.creationTime = NSDate.timeIntervalSinceReferenceDate;
    info.suspendCount = 1;
    [self configure:entry];
    _tasks[@(identifier)] = entry;
    [self save];
    return YES;
}
- (id<IPATaskInfo>)newInfo NS_RETURNS_NOT_RETAINED { return [objc_getClass("__NSCFURLSessionTaskInfo") alloc]; }

// A task that was interrupted. A download goes on where its file ends, if the server can do this and says that it is
// still the same file (restoreInProgressTask: 0x1000342c8, createNewTaskFromInfo: 0x1000348b0).
- (NSURLSessionTask *)taskAgain:(id<IPATaskInfo>)info {
    if (info.taskKind == IPADownloadTask && info.response && info.downloadFileURL) {
        NSDictionary *resume = nil;
        @try {
            id old = [[objc_getClass("__NSCFLocalDownloadTask") alloc] initWithBackgroundTaskInfo:info taskGroup:self.session.defaultTaskGroup];
            [old updateCurrentRequest:info.currentRequest];
            resume = [old createResumeInformation:info.downloadFileURL.path];
        } @catch (NSException *exception) { // 0x100034740
            NSLog(@"background URL session: no resume information: %@", exception);
        }
        if (resume) {
            NSKeyedArchiver *archiver = [[NSKeyedArchiver alloc] initRequiringSecureCoding:NO];
            [archiver encodeObject:resume forKey:@"NSKeyedArchiveRootObjectKey"];
            NSURLSessionDownloadTask *task = [self.session downloadTaskWithResumeData:archiver.encodedData];
            if (task) return task;
        }
    }
    info.response = nil;
    if (!info.currentRequest) return nil;
    switch (info.taskKind) {
        case IPADataTask: return [self.session dataTaskWithRequest:info.currentRequest];
        case IPAUploadTask: return info.fileURL ? [self.session uploadTaskWithRequest:info.currentRequest fromFile:info.fileURL] : nil;
        default:
            if (info.downloadFileURL) unlink(info.downloadFileURL.fileSystemRepresentation);
            return [self.session downloadTaskWithRequest:info.currentRequest];
    }
}
- (void)make:(IPABackgroundTask *)entry {
    entry.task = [self taskAgain:entry.info];
    [self configure:entry];
    if (entry.task) [self begin:entry];
    else [self complete:entry error:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorUnknown userInfo:nil]];
}
// retryTask:originalError:transactionMetrics: 0x1000318cc: after 1, 2, 4 ... seconds, at most 1800, or when the network
// changes.
- (BOOL)retry:(IPABackgroundTask *)entry after:(NSError *)error {
    id<IPATaskInfo> info = entry.info;
    id metrics = entry.task._metrics;
    NSURLSessionTask *task = [self taskAgain:info];
    if (!task) return NO;
    entry.task = task;
    [self configure:entry];
    if (metrics) [task set_metrics:metrics];
    [self save];
    if (info.taskKind == IPADataTask) [_client willRetryBackgroundDataTask:info.identifier withError:errorForClient(error) transactionMetrics:[metrics _daemon_currentTransactionMetrics]];
    const double delay = fmin(exp2(info.retryCount++), 1800);
    const NSUInteger attempt = ++entry.attempt;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay * NSEC_PER_SEC)), queue, ^{ if (entry.attempt == attempt) [task resume]; });
    [self watchNetwork];
    return YES;
}
- (void)watchNetwork {
    if (_path) return;
    // The C interface of Network.framework, which every process with CFNetwork has.
    id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "nw_path_monitor_create");
    void (*setQueue)(id, dispatch_queue_t) = (void (*)(id, dispatch_queue_t))dlsym(RTLD_DEFAULT, "nw_path_monitor_set_queue");
    void (*setHandler)(id, void (^)(id)) = (void (*)(id, void (^)(id)))dlsym(RTLD_DEFAULT, "nw_path_monitor_set_update_handler");
    void (*start)(id) = (void (*)(id))dlsym(RTLD_DEFAULT, "nw_path_monitor_start");
    if (!create || !setQueue || !setHandler || !start) return;
    _path = create();
    __weak IPABackgroundSession *weak = self;
    __block BOOL present = YES;
    setQueue(_path, queue);
    setHandler(_path, ^(id path) {
        if (present) { present = NO; return; } // the state at the start
        IPABackgroundSession *session = weak;
        if (session) for (IPABackgroundTask *entry in session->_tasks.allValues)
            if (entry.info.retryCount && entry.info.state == NSURLSessionTaskStateRunning && entry.task.state == NSURLSessionTaskStateSuspended) {
                entry.attempt++;
                [entry.task resume];
            }
    });
    start(_path);
}
// taskShouldResume: 0x10002dfa0. A task may have a date before which it does not start. The client may then change its
// request or drop it.
- (void)begin:(IPABackgroundTask *)entry {
    if (!entry.info.earliestBeginDate) { [entry.task resume]; return; }
    const NSUInteger attempt = ++entry.attempt;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(fmax(entry.info.earliestBeginDate.timeIntervalSinceNow, 0) * NSEC_PER_SEC)), queue, ^{
        if (entry.attempt != attempt) return;
        entry.info.earliestBeginDate = nil;
        [self save];
        if (!self->_client || ![self->_options[@"NSURLSessionDelegateImplementsWillBeginDelayedRequestKey"] boolValue]) { [entry.task resume]; return; }
        [self->_client backgroundTask:entry.info.identifier willBeginDelayedRequest:entry.info.currentRequest reply:^(NSInteger disposition, NSURLRequest *request) {
            dispatch_async(queue, ^{
                if (entry.attempt != attempt) return;
                if (disposition == NSURLSessionDelayedRequestCancel) { [self cancel:entry with:nil]; return; }
                if (disposition == NSURLSessionDelayedRequestUseNewRequest && request) {
                    entry.info.currentRequest = request;
                    [entry.task updateCurrentRequest:request];
                }
                [entry.task resume];
            });
        }];
    });
}
- (void)complete:(IPABackgroundTask *)entry error:(NSError *)error { // URLSession:task:didCompleteWithError: 0x100024a68
    id metrics = entry.task._metrics;
    NSDictionary *trailers = entry.task._trailers;
    entry.task = nil;
    entry.attempt++;
    entry.info.state = NSURLSessionTaskStateCompleted;
    entry.info.error = errorForClient(error);
    if (error.userInfo[NSURLSessionDownloadTaskResumeData]) entry.resumable = YES;
    if (entry.info.taskKind == IPAUploadTask && entry.info.fileURL) unlink(entry.info.fileURL.fileSystemRepresentation);
    [self save];
    [self end:entry metrics:metrics trailers:trailers];
}
// The client answers both when it has told the delegate. Until then the archive has the task.
- (void)finish:(IPABackgroundTask *)entry file:(NSURL *)file response:(NSURLResponse *)response {
    [self deliver:^{
        [self->_client backgroundDownloadTask:entry.info.identifier didFinishDownloadingToURL:file response:response reply:^{}];
    }];
}
- (void)end:(IPABackgroundTask *)entry metrics:(id)metrics trailers:(NSDictionary *)trailers {
    [self deliver:^{
        [self->_client backgroundTask:entry.info.identifier didCompleteWithError:entry.info.error taskMetrics:metrics info:trailers ? @{@"trailers": trailers} : @{} reply:^{
            dispatch_async(queue, ^{
                // The file that the delegate did not move. With an error the App may have got resume data for it.
                if (entry.info.downloadFileURL && (!entry.info.error || !entry.resumable)) unlink(entry.info.downloadFileURL.fileSystemRepresentation);
                [self->_tasks removeObjectForKey:@(entry.info.identifier)];
                [self save];
                [self finishInvalidation];
            });
        }];
    }];
}

#pragma mark The end of the session

- (void)finishInvalidation {
    if (!_invalidated || _tasks.count) return;
    void (^reply)(void) = _invalidated;
    [self obliterate];
    reply();
}
- (void)obliterate {
    _invalidated = nil;
    [_session invalidateAndCancel];
    _session = nil;
    [_tasks removeAllObjects];
    [_pending removeAllObjects];
    [NSFileManager.defaultManager removeItemAtPath:_folder error:nil];
    if (sessions[_identifier] == self) [sessions removeObjectForKey:_identifier];
}

#pragma mark Requests of the client (NDBackgroundSessionProtocol)

- (void)invalidateWithReply:(void (^)(void))reply { dispatch_async(queue, ^{ self->_invalidated = reply; [self finishInvalidation]; }); } // 0x100027bd0
- (void)resetStorageWithReply:(void (^)(void))reply { dispatch_async(queue, ^{ if (self->_session) [self->_session resetWithCompletionHandler:reply]; else reply(); }); }
- (void)pingForXPCObjectValidityWithReply:(void (^)(void))reply { reply(); }
- (void)setTLSSessionCachePrefix:(NSString *)prefix {} // to share TLS sessions with another NSURLSession

- (void)dataTaskWithRequest:(NSURLRequest *)request originalRequest:(NSURLRequest *)original identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique reply:(void (^)(BOOL))reply {
    dispatch_async(queue, ^{
        NSURLSessionTask *task = [self.session dataTaskWithRequest:request];
        id<IPATaskInfo> info = [self.newInfo initWithDataTask:task uniqueIdentifier:unique bundleID:NSBundle.mainBundle.bundleIdentifier sessionID:self->_identifier];
        info.originalRequest = original;
        reply([self add:task info:info identifier:identifier]);
    });
}
- (void)downloadTaskWithRequest:(NSURLRequest *)request originalRequest:(NSURLRequest *)original downloadFilePath:(NSString *)path identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique
                          reply:(void (^)(BOOL))reply {
    dispatch_async(queue, ^{
        // `path` is only for a daemon that may not write into the container (0x10002b31c).
        NSURLSessionDownloadTask *task = request._isSafeRequestForBackgroundDownload ? [self.session downloadTaskWithRequest:request] : nil;
        id<IPATaskInfo> info = [self.newInfo initWithDownloadTask:task uniqueIdentifier:unique bundleID:NSBundle.mainBundle.bundleIdentifier sessionID:self->_identifier];
        info.originalRequest = original;
        reply([self add:task info:info identifier:identifier]);
    });
}
- (void)downloadTaskWithResumeData:(NSData *)data identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique reply:(void (^)(BOOL))reply { // 0x10002b680
    dispatch_async(queue, ^{
        NSURLSessionDownloadTask *task = data ? [self.session downloadTaskWithResumeData:data] : nil;
        id<IPATaskInfo> info = task ? [self.newInfo initWithDownloadTask:task uniqueIdentifier:unique bundleID:NSBundle.mainBundle.bundleIdentifier sessionID:self->_identifier] : nil;
        info.expectingResumeCallback = YES;
        reply([self add:task info:info identifier:identifier]);
    });
}
- (void)uploadTaskWithRequest:(NSURLRequest *)request originalRequest:(NSURLRequest *)original fromFile:(NSFileHandle *)file sandboxExtensionData:(NSData *)extension
                   identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique potentialCredentials:(NSDictionary *)credentials reply:(void (^)(BOOL))reply { // 0x10002a420
    dispatch_async(queue, ^{
        if (!file) { reply(NO); return; } // NSURLSession itself refuses a background upload that is not from a file
        // The App may change or remove the file now, so the task has a copy (makeTempUploadFile:withExtensionData:).
        NSString *path = [[self->_folder stringByAppendingPathComponent:@"Uploads"] stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
        [NSFileManager.defaultManager createDirectoryAtPath:path.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
        [NSFileManager.defaultManager createFileAtPath:path contents:nil attributes:nil];
        NSFileHandle *copy = [NSFileHandle fileHandleForWritingAtPath:path];
        NSError *error = copy ? nil : [NSError errorWithDomain:NSPOSIXErrorDomain code:EIO userInfo:nil];
        for (BOOL more = YES; more && !error;) @autoreleasepool {
            NSData *part = [file readDataUpToLength:1 << 20 error:&error];
            more = part.length != 0;
            if (more) [copy writeData:part error:&error];
        }
        [copy closeFile];
        if (error) { unlink(path.fileSystemRepresentation); reply(NO); return; }
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:NO];
        NSURLSessionUploadTask *task = [self.session uploadTaskWithRequest:request fromFile:url];
        id<IPATaskInfo> info = [self.newInfo initWithUploadTask:task uniqueIdentifier:unique bundleID:NSBundle.mainBundle.bundleIdentifier sessionID:self->_identifier];
        info.originalRequest = original;
        info.fileURL = url;
        reply([self add:task info:info identifier:identifier]);
    });
}
- (void)uploadTaskWithResumableUploadState:(id)state request:(NSURLRequest *)request originalRequest:(NSURLRequest *)original fromFile:(NSFileHandle *)file sandboxExtensionData:(NSData *)extension
                                identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique potentialCredentials:(NSDictionary *)credentials reply:(void (^)(BOOL))reply {
    refused("a resumable upload");
    reply(NO);
}
// Streams for later use (AVAssetDownloadURLSession). In the daemon AVFoundation loads them.
- (void)avAssetDownloadTaskWithDownloadToken:(NSUInteger)token URL:(NSURL *)url destinationURL:(NSURL *)destination temporaryDestinationURL:(NSURL *)temporary assetTitle:(NSString *)title
                            assetArtworkData:(NSData *)artwork options:(NSDictionary *)options assetOptions:(NSDictionary *)assetOptions identifier:(NSUInteger)identifier uniqueIdentifier:(NSUUID *)unique
                                    taskKind:(NSInteger)kind enableSPIDelegateCallbacks:(BOOL)callbacks reply:(void (^)(BOOL))reply {
    refused("AVAssetDownloadTask");
    reply(NO);
}
- (void)avAggregateAssetDownloadTaskWithDownloadToken:(NSUInteger)token serializedMediaSelections:(NSArray *)selections assetTitle:(NSString *)title assetArtworkData:(NSData *)artwork
                                              options:(NSDictionary *)options assetOptions:(NSDictionary *)assetOptions childDownloadSessionIdentifier:(NSString *)child identifier:(NSUInteger)identifier
                                     uniqueIdentifier:(NSUUID *)unique reply:(void (^)(BOOL))reply {
    refused("AVAggregateAssetDownloadTask");
    reply(NO);
}

- (void)with:(NSUInteger)identifier do:(void (^)(IPABackgroundTask *))block {
    dispatch_async(queue, ^{ IPABackgroundTask *entry = self->_tasks[@(identifier)]; if (entry) block(entry); });
}
- (void)resumeTaskWithIdentifier:(NSUInteger)identifier withProperties:(NSDictionary *)properties { // 0x100029460
    [self with:identifier do:^(IPABackgroundTask *entry) {
        id<IPATaskInfo> info = entry.info;
        if (info.state >= NSURLSessionTaskStateCanceling || !info.suspendCount || --info.suspendCount) return;
        info.state = NSURLSessionTaskStateRunning;
        // 0x100064d24. The effective configuration is the one of the session, unless the App uses private properties.
        if (properties[@"EarliestBeginDate"]) info.earliestBeginDate = properties[@"EarliestBeginDate"];
        if (properties[@"pathToDownloadTaskFile"]) info.pathToDownloadTaskFile = properties[@"pathToDownloadTaskFile"];
        if (entry.task) info.currentRequest = entry.task.currentRequest;
        [self->_client backgroundTaskDidResume:identifier];
        [self save];
        if (entry.task) [self begin:entry]; else [self make:entry]; // restored while it was suspended
    }];
}
- (void)suspendTaskWithIdentifier:(NSUInteger)identifier { // 0x100029820
    [self with:identifier do:^(IPABackgroundTask *entry) {
        if (entry.info.state >= NSURLSessionTaskStateCanceling || entry.info.suspendCount++) return;
        entry.info.state = NSURLSessionTaskStateSuspended;
        entry.attempt++;
        [self->_client backgroundTaskDidSuspend:identifier];
        [entry.task suspend];
        [self save];
    }];
}
- (void)cancel:(IPABackgroundTask *)entry with:(void (^)(NSData *))resume {
    if (entry.info.state == NSURLSessionTaskStateCompleted) { if (resume) resume(nil); return; }
    entry.info.state = NSURLSessionTaskStateCanceling;
    entry.attempt++;
    if (resume && [entry.task isKindOfClass:NSURLSessionDownloadTask.class]) {
        [(NSURLSessionDownloadTask *)entry.task cancelByProducingResumeData:^(NSData *data) { entry.resumable = data != nil; resume(data); }];
        return;
    }
    if (entry.task) [entry.task cancel];
    else [self complete:entry error:[NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorCancelled userInfo:nil]]; // restored
    if (resume) resume(nil);
}
- (void)cancelTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [self cancel:entry with:nil]; }]; }
- (void)cancelTaskWithIdentifier:(NSUInteger)identifier byProducingResumeData:(void (^)(NSData *))reply { // 0x100029bd0
    dispatch_async(queue, ^{
        IPABackgroundTask *entry = self->_tasks[@(identifier)];
        if (entry) [self cancel:entry with:reply]; else reply(nil);
    });
}
- (void)setDescription:(NSString *)text forTask:(NSUInteger)identifier {
    [self with:identifier do:^(IPABackgroundTask *entry) { entry.info.taskDescription = text; entry.task.taskDescription = text; [self save]; }];
}
- (void)setPriority:(int64_t)priority forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { entry.info.basePriority = priority; }]; }
- (void)setLoadingPoolPriority:(double)priority forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [entry.task set_loadingPriority:priority]; }]; }
- (void)setBytesPerSecondLimit:(int64_t)limit forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [entry.task set_bytesPerSecondLimit:limit]; }]; }
- (void)setExpectedProgressTarget:(NSUInteger)target forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [entry.task set_expectedProgressTarget:target]; }]; }
- (void)setDiscretionaryOverride:(int64_t)value forTaskWithIdentifier:(NSUInteger)identifier {}
- (void)setTLSMinimumSupportedProtocolVersion:(uint16_t)version forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [entry.task set_TLSMinimumSupportedProtocolVersion:version]; }]; }
- (void)setTLSMaximumSupportedProtocolVersion:(uint16_t)version forTaskWithIdentifier:(NSUInteger)identifier { [self with:identifier do:^(IPABackgroundTask *entry) { [entry.task set_TLSMaximumSupportedProtocolVersion:version]; }]; }
- (void)setPropertyOnStreamWithIdentifier:(NSUInteger)identifier propDict:(NSDictionary *)properties propKey:(NSString *)key withReply:(void (^)(BOOL))reply { reply(NO); }

#pragma mark Callbacks of the tasks

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
 completionHandler:(void (^)(NSURLRequest *))handler { // 0x100026100
    IPABackgroundTask *entry = [self find:task];
    entry.info.currentRequest = request;
    [self save];
    if (!entry || !_client) { handler(request); return; }
    [_client backgroundTask:entry.info.identifier willPerformHTTPRedirection:response withNewRequest:request reply:^(NSURLRequest *chosen) {
        dispatch_async(queue, ^{ if (chosen) entry.info.currentRequest = chosen; handler(chosen); });
    }];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didReceiveChallenge:(NSURLAuthenticationChallenge *)challenge
 completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential *))handler { // 0x100026dac
    IPABackgroundTask *entry = [self find:task];
    NSString *method = challenge.protectionSpace.authenticationMethod;
    // The four that belong to the connection go to the method of the session delegate too (0x1000277bc).
    const BOOL connection = [method isEqualToString:NSURLAuthenticationMethodServerTrust] || [method isEqualToString:NSURLAuthenticationMethodClientCertificate] ||
        [method isEqualToString:NSURLAuthenticationMethodNegotiate] || [method isEqualToString:NSURLAuthenticationMethodNTLM];
    const BOOL asked = [_options[@"NSURLSessionDelegateImplementsTaskAuthChallengeKey"] boolValue] ||
        (connection && [_options[@"NSURLSessionDelegateImplementsSessionAuthChallengeKey"] boolValue]);
    if (!entry || !_client || !asked) { handler(NSURLSessionAuthChallengePerformDefaultHandling, nil); return; }
    [_client backgroundTask:entry.info.identifier didReceiveChallenge:challenge reply:^(NSInteger disposition, NSURLCredential *credential, NSXPCListenerEndpoint *key) {
        if (key) refused("a client certificate"); // its key stays with the client, behind this endpoint
        dispatch_async(queue, ^{ if (key) handler(NSURLSessionAuthChallengePerformDefaultHandling, nil); else handler(disposition, credential); });
    }];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didSendBodyData:(int64_t)bytes totalBytesSent:(int64_t)sent totalBytesExpectedToSend:(int64_t)expected {
    IPABackgroundTask *entry = [self find:task];
    if (entry) [_client backgroundTask:entry.info.identifier didSendBodyData:bytes totalBytesSent:sent totalBytesExpectedToSend:expected];
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didReceiveResponse:(NSURLResponse *)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))handler { // 0x100024210
    IPABackgroundTask *entry = [self find:task];
    entry.info.response = response;
    [self save];
    id metrics = [task._metrics _daemon_currentTransactionMetrics];
    if (!entry || !_client) handler(entry.info.taskKind == IPAUploadTask ? NSURLSessionResponseAllow : NSURLSessionResponseCancel);
    else [_client backgroundTask:entry.info.identifier didReceiveResponse:response transactionMetrics:metrics reply:^(NSInteger disposition) { dispatch_async(queue, ^{ handler(disposition); }); }];
}
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task didBecomeDownloadTask:(NSURLSessionDownloadTask *)download { // 0x100023974
    IPABackgroundTask *entry = [self find:task];
    if (!entry) return;
    entry.task = download;
    download.taskIdentifier = entry.info.identifier;
    entry.info.taskKind = IPADownloadTask;
    entry.info.downloadFileURL = fileOf(download);
    [_client backgroundDataTaskDidBecomeDownloadTask:entry.info.identifier];
    [self save];
}
// This one has a handler, so a fast server does not fill the memory while the delegate is busy.
- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)task _didReceiveData:(NSData *)data completionHandler:(void (^)(void))handler { // 0x100023c64
    IPABackgroundTask *entry = [self find:task];
    if (entry && _client) [_client backgroundDataTask:entry.info.identifier didReceiveData:data withReply:^{ dispatch_async(queue, handler); }];
    else handler();
}
- (void)_URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didReceiveResponse:(NSURLResponse *)response { // 0x1000224e8
    IPABackgroundTask *entry = [self find:task];
    if (!entry) return;
    entry.info.response = response;
    entry.info.currentRequest = task.currentRequest;
    [self save];
    [_client backgroundTask:entry.info.identifier didReceiveResponse:response transactionMetrics:[task._metrics _daemon_currentTransactionMetrics]];
}
- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didWriteData:(int64_t)bytes totalBytesWritten:(int64_t)written totalBytesExpectedToWrite:(int64_t)expected {
    IPABackgroundTask *entry = [self find:task];
    entry.info.retryCount = 0; // the connection works again
    if (entry) [_client backgroundDownloadTask:entry.info.identifier didWriteData:bytes totalBytesWritten:written totalBytesExpectedToWrite:expected];
}
- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didResumeAtOffset:(int64_t)offset expectedTotalBytes:(int64_t)expected { // 0x1000234a8
    IPABackgroundTask *entry = [self find:task];
    if (!entry.info.expectingResumeCallback) return; // set by downloadTaskWithResumeData:, not by a retry
    entry.info.expectingResumeCallback = NO;
    [_client backgroundDownloadTask:entry.info.identifier didResumeAtOffset:offset expectedTotalBytes:expected];
}
- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didFinishDownloadingToURL:(NSURL *)url { // 0x1000236c0
    IPABackgroundTask *entry = [self find:task];
    if (entry) [self finish:entry file:url response:task.response];
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error { // 0x100024a68
    IPABackgroundTask *entry = [self find:task];
    if (!entry) return;
    if (error && entry.info.state == NSURLSessionTaskStateRunning && !entry.info.disablesRetry && connectionWasLost(error)) {
        const NSTimeInterval age = NSDate.timeIntervalSinceReferenceDate - entry.info.creationTime;
        if (age >= _configuration.timeoutIntervalForResource) error = [NSError errorWithDomain:NSURLErrorDomain code:NSURLErrorTimedOut userInfo:error.userInfo];
        else if ([self retry:entry after:error]) return;
    }
    [self complete:entry error:error];
}
@end

// NDBackgroundSessionManagerProtocol: what a new connection gets.
@interface IPABackgroundManager : NSObject
@end
@implementation IPABackgroundManager
- (void)boost {} // the priority of the daemon
- (void)dropBoost {}
- (void)createSessionWithConfiguration:(NSURLSessionConfiguration *)configuration clientProxy:(id)client cachesDirectory:(NSURL *)caches options:(NSDictionary *)options
                                 reply:(void (^)(id session, NSDictionary *state, BOOL))reply { // 0x10001ed34
    NSXPCConnection *connection = NSXPCConnection.currentConnection;
    dispatch_async(queue, ^{
        IPABackgroundSession *session = sessions[configuration.identifier];
        if (session.client) { // another NSURLSession of the App has this identifier (0x10001eed4)
            reply(nil, @{InvalidKey: [objc_getClass("NSURLError") errorWithDomain:NSURLErrorDomain code:NSURLErrorBackgroundSessionInUseByAnotherProcess userInfo:nil]}, NO);
            return;
        }
        if (!session) {
            if (!sessions) sessions = [NSMutableDictionary new];
            session = [[IPABackgroundSession alloc] initWithIdentifier:configuration.identifier
                caches:caches ?: [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject];
            sessions[configuration.identifier] = session;
        }
        session.configuration = configuration;
        session.options = options;
        session.client = client;
        __weak IPABackgroundSession *weak = session;
        connection.invalidationHandler = ^{ dispatch_async(queue, ^{ if (weak.client == client) weak.client = nil; }); };
        NSMutableDictionary *state = [NSMutableDictionary new];
        state[TasksKey] = [session tasksForClient];
        state[SessionKey] = options[SessionKey];
        reply(session, state, NO);
    });
}
- (void)obliterateAllSessionsWithReply:(void (^)(void))reply { dispatch_async(queue, ^{ for (IPABackgroundSession *session in sessions.allValues) [session obliterate]; reply(); }); }
- (void)getActiveSessionIdentifiersWithReply:(void (^)(NSArray *))reply { dispatch_async(queue, ^{ reply(sessions.allKeys ?: @[]); }); }
- (void)sendPendingCallbacksForIdentifier:(NSString *)identifier reply:(void (^)(void))reply { dispatch_async(queue, ^{ [sessions[identifier] deliverPending]; reply(); }); }
- (void)okayToSendPendingCallbacksForIdentifier:(NSString *)identifier reply:(void (^)(void))reply { [self sendPendingCallbacksForIdentifier:identifier reply:reply]; }
- (void)releaseAssertionForSession:(NSString *)identifier reply:(void (^)(void))reply { reply(); } // it kept the App awake
@end

void ipa_install_background_session(void) {
    ipa_provide_local_service(@"com.apple.nsurlsessiond", ^(NSXPCConnection *connection) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{ queue = dispatch_queue_create("com.apple.nsurlsessiond", DISPATCH_QUEUE_SERIAL); });
        connection.exportedInterface = [objc_getClass("__NSCFURLSessionXPC") bgSessionManagerInterface];
        connection.exportedObject = [IPABackgroundManager new];
    });
}
