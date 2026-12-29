// Pictures, videos and files that the user chooses on the PC: every picker of iOS, one after the other. PICK holds the
// steps to take, with commas between them; the answers come from --picker-files of the runner, one for each request.
#import <AVFoundation/AVFoundation.h>
#import <Photos/Photos.h>
#import <PhotosUI/PhotosUI.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <WebKit/WebKit.h>
#import <objc/message.h>
#include <mach/mach.h>
#include <stdio.h>
#include <zlib.h>

#define SAY(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static double megabytes(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
    return info.phys_footprint / 1048576.0;
}

static NSString *describeImage(UIImage *image) {
    if (!image) return @"no image";
    unsigned char dot[4] = {0};
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(dot, 1, 1, 8, 4, colors, kCGBitmapByteOrder32Big | (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(colors);
    CGContextDrawImage(context, CGRectMake(0, 0, 1, 1), image.CGImage);
    CGContextRelease(context);
    return [NSString stringWithFormat:@"%.0fx%.0f %02x%02x%02x", image.size.width * image.scale, image.size.height * image.scale, dot[0] & 0xf0, dot[1] & 0xf0, dot[2] & 0xf0];
}

static NSString *describeFile(NSURL *url) {
    NSFileHandle *file = [NSFileHandle fileHandleForReadingFromURL:url error:NULL];
    if (!file) return @"cannot be read";
    unsigned long long size = 0;
    uLong sum = crc32(0, NULL, 0);
    for (;;) @autoreleasepool {
        NSData *data = [file readDataUpToLength:1 << 20 error:NULL];
        if (!data.length) break;
        sum = crc32(sum, data.bytes, (uInt)data.length);
        size += data.length;
    }
    NSDate *date = nil;
    [url getResourceValue:&date forKey:NSURLContentModificationDateKey error:NULL];
    return [NSString stringWithFormat:@"%@ %llu bytes %08lx %.0f", url.lastPathComponent, size, sum, date.timeIntervalSince1970];
}

// An instance variable of WebKit, a RetainPtr: one pointer.
static id held(id object, const char *name) {
    Ivar place = object ? class_getInstanceVariable(object_getClass(object), name) : NULL;
    return place ? (__bridge id)*(void **)((char *)(__bridge void *)object + ivar_getOffset(place)) : nil;
}

@interface Root : UIViewController <PHPickerViewControllerDelegate, UIImagePickerControllerDelegate, UINavigationControllerDelegate, UIDocumentPickerDelegate, WKNavigationDelegate, WKScriptMessageHandler>
@property (nonatomic) NSMutableArray<NSString *> *steps;
@property (nonatomic) NSString *step;
@property (nonatomic) WKWebView *web;
@end

@implementation Root
- (void)viewDidLoad { [super viewDidLoad]; self.view.backgroundColor = UIColor.systemTealColor; }
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        self.steps = [[@(getenv("PICK") ?: "photo") componentsSeparatedByString:@","] mutableCopy];
        [self next];
    });
}

- (void)next {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 5), dispatch_get_main_queue(), ^{
        self.step = self.steps.firstObject;
        if (!self.step) {
            SAY("pickers done, presented=%d", self.presentedViewController != nil);
            if (!getenv("PICK_STAY")) exit(0);
            return;
        }
        [self.steps removeObjectAtIndex:0];
        [self open:self.step];
    });
}

- (void)close {
    if (self.presentedViewController) [self dismissViewControllerAnimated:YES completion:^{ [self next]; }];
    else [self next];
}

- (NSURL *)fileNamed:(NSString *)name holding:(NSString *)text {
    NSURL *url = [[NSURL fileURLWithPath:NSTemporaryDirectory()] URLByAppendingPathComponent:name];
    [text writeToURL:url atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    return url;
}

- (void)open:(NSString *)step {
    UIViewController *picker = nil;
    if ([step hasPrefix:@"photo"]) {
        PHPickerConfiguration *configuration = [PHPickerConfiguration new];
        if ([step isEqual:@"photos"]) configuration.selectionLimit = 0;
        if ([step isEqual:@"photo-two"]) configuration.selectionLimit = 2;
        configuration.filter = [step isEqual:@"photo-video"] ? PHPickerFilter.videosFilter : [step isEqual:@"photo-live"] ? PHPickerFilter.livePhotosFilter :
                               [step isEqual:@"photo-any"] ? nil : [step isEqual:@"photo-screenshot"] ? [(id)PHPickerFilter.class valueForKey:@"screenshotsFilter"] : PHPickerFilter.imagesFilter;
        PHPickerViewController *photos = [[PHPickerViewController alloc] initWithConfiguration:configuration];
        photos.delegate = self;
        picker = photos;
    } else if ([step hasPrefix:@"image"]) {
        UIImagePickerController *images = [UIImagePickerController new];
        images.sourceType = [step isEqual:@"image-saved"] ? UIImagePickerControllerSourceTypeSavedPhotosAlbum : UIImagePickerControllerSourceTypePhotoLibrary;
        if ([step isEqual:@"image-video"]) images.mediaTypes = @[UTTypeMovie.identifier];
        images.allowsEditing = [step isEqual:@"image-edit"];
        images.delegate = self;
        picker = images;
    } else if ([step hasPrefix:@"file"]) {
        NSArray<UTType *> *types = [step isEqual:@"file-folder"] ? @[UTTypeFolder] : [step isEqual:@"file-pdf"] ? @[UTTypePDF] :
                                   [step isEqual:@"file-text"] ? @[UTTypeText, UTTypeImage] : @[UTTypeItem];
        const BOOL copy = ![step isEqual:@"file-place"] && ![step isEqual:@"file-folder"];
        UIDocumentPickerViewController *files = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types asCopy:copy];
        files.allowsMultipleSelection = [step isEqual:@"files"];
        files.delegate = self;
        picker = files;
    } else if ([step hasPrefix:@"save"]) {
        NSMutableArray *urls = [NSMutableArray arrayWithObject:[self fileNamed:@"成绩 1.txt" holding:@"第一个文件"]];
        if ([step isEqual:@"saves"]) [urls addObject:[self fileNamed:@"two: b.txt" holding:@"second"]];
        UIDocumentPickerViewController *files = [[UIDocumentPickerViewController alloc] initForExportingURLs:urls asCopy:![step hasPrefix:@"save-move"]];
        files.delegate = self;
        picker = files;
    } else if ([step isEqual:@"library"]) {
        SAY("library before %ld", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite]);
        [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite handler:^(PHAuthorizationStatus status) {
            SAY("library answers %ld", (long)status);
            SAY("library holds %lu", (unsigned long)[PHAsset fetchAssetsWithOptions:nil].count);
            dispatch_async(dispatch_get_main_queue(), ^{ [self next]; });
        }];
        return;
    } else if ([step isEqual:@"camera"]) {
        SAY("camera %d", [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera]);
        [self next];
        return;
    } else if ([step hasPrefix:@"web"]) {
        [self openWeb];
        return;
    } else if ([step isEqual:@"withdraw"]) { // an App that takes its picker away again
        PHPickerViewController *photos = [[PHPickerViewController alloc] initWithConfiguration:[PHPickerConfiguration new]];
        photos.delegate = self;
        [self presentViewController:photos animated:NO completion:^{ [self dismissViewControllerAnimated:NO completion:^{ SAY("withdrawn"); [self next]; }]; }];
        return;
    }
    SAY("open %s", step.UTF8String);
    [self presentViewController:picker animated:YES completion:^{ SAY("presented %s", object_getClassName(picker)); }];
}

// --- the answers ---
- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results {
    SAY("%s: %lu results", self.step.UTF8String, (unsigned long)results.count);
    dispatch_group_t group = dispatch_group_create();
    for (PHPickerResult *result in results) {
        NSItemProvider *provider = result.itemProvider;
        NSString *type = provider.registeredTypeIdentifiers.firstObject;
        SAY("  %s [%s] image=%d movie=%d id=%s", provider.suggestedName.UTF8String, [provider.registeredTypeIdentifiers componentsJoinedByString:@" "].UTF8String,
            [provider hasItemConformingToTypeIdentifier:@"public.image"], [provider hasItemConformingToTypeIdentifier:@"public.movie"], result.assetIdentifier.UTF8String);
        dispatch_group_enter(group);
        [provider loadFileRepresentationForTypeIdentifier:type completionHandler:^(NSURL *url, NSError *error) {
            SAY("  file %s", url ? describeFile(url).UTF8String : error.description.UTF8String);
            dispatch_group_leave(group);
        }];
        if (strstr(self.step.UTF8String, "large")) continue;
        dispatch_group_enter(group);
        [provider loadDataRepresentationForTypeIdentifier:type completionHandler:^(NSData *data, NSError *error) {
            SAY("  data %s %lu bytes %08lx", provider.suggestedName.UTF8String, (unsigned long)data.length, crc32(0, data.bytes, (uInt)data.length));
            dispatch_group_leave(group);
        }];
        if (![provider canLoadObjectOfClass:UIImage.class]) { SAY("  no UIImage from %s", provider.suggestedName.UTF8String); continue; }
        dispatch_group_enter(group);
        [provider loadObjectOfClass:UIImage.class completionHandler:^(UIImage *image, NSError *error) {
            SAY("  object %s %s", provider.suggestedName.UTF8String, image ? describeImage(image).UTF8String : error.description.UTF8String);
            dispatch_group_leave(group);
        }];
    }
    dispatch_group_notify(group, dispatch_get_main_queue(), ^{
        SAY("  footprint %.0f MB", megabytes());
        [self close];
    });
}

- (void)imagePickerController:(UIImagePickerController *)picker didFinishPickingMediaWithInfo:(NSDictionary *)info {
    SAY("%s: %s [%s]", self.step.UTF8String, [info[UIImagePickerControllerMediaType] UTF8String],
        [[info.allKeys sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@" "].UTF8String);
    if (info[UIImagePickerControllerOriginalImage]) SAY("  original %s", describeImage(info[UIImagePickerControllerOriginalImage]).UTF8String);
    if (info[UIImagePickerControllerEditedImage]) SAY("  edited %s", describeImage(info[UIImagePickerControllerEditedImage]).UTF8String);
    if (info[UIImagePickerControllerImageURL]) SAY("  file %s", describeFile(info[UIImagePickerControllerImageURL]).UTF8String);
    if (info[UIImagePickerControllerMediaURL]) {
        AVURLAsset *asset = [AVURLAsset assetWithURL:info[UIImagePickerControllerMediaURL]];
        SAY("  video %s, %.1f s", describeFile(info[UIImagePickerControllerMediaURL]).UTF8String, CMTimeGetSeconds(asset.duration));
    }
    [self close];
}
- (void)imagePickerControllerDidCancel:(UIImagePickerController *)picker { SAY("%s: cancelled", self.step.UTF8String); [self close]; }

- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    SAY("%s: %lu files", self.step.UTF8String, (unsigned long)urls.count);
    for (NSURL *url in urls) {
        const BOOL scoped = [url startAccessingSecurityScopedResource];
        SAY("  scoped=%d %s", scoped, describeFile(url).UTF8String);
        if (scoped) [url stopAccessingSecurityScopedResource];
    }
    if ([self.step hasPrefix:@"save"]) [self saySource];
    SAY("  footprint %.0f MB", megabytes());
    [self next]; // this picker goes away by itself
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker {
    SAY("%s: cancelled", self.step.UTF8String);
    if ([self.step hasPrefix:@"save"]) [self saySource];
    [self next];
}
- (void)saySource {
    SAY("  source left=%d", [NSFileManager.defaultManager fileExistsAtPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"成绩 1.txt"]]);
}

// --- <input type=file> ---
- (void)openWeb {
    SAY("open %s", self.step.UTF8String);
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
    [configuration.userContentController addScriptMessageHandler:self name:@"say"];
    [self.web removeFromSuperview];
    self.web = [[WKWebView alloc] initWithFrame:self.view.bounds configuration:configuration];
    self.web.navigationDelegate = self;
    [self.view addSubview:self.web];
    NSString *attributes = [self.step isEqual:@"web-image"] ? @"accept='image/*' multiple" : [self.step isEqual:@"web-pdf"] ? @"accept='application/pdf'" : @"";
    [self.web loadHTMLString:[NSString stringWithFormat:@"<meta name=viewport content='width=device-width'><input type=file id=f %@ style='position:absolute;left:20px;top:200px;width:300px;height:60px'><script>"
        "f.onchange = async () => { let out = [];"
        " for (const x of f.files) { const b = new Uint8Array(await x.arrayBuffer()); let s = 0; for (const v of b) s = (s * 31 + v) >>> 0;"
        " let size = ''; if (x.type.startsWith('image/')) try { const i = await createImageBitmap(x); size = ` ${i.width}x${i.height}` } catch (e) { size = ' ' + e }"
        " out.push(`${x.name} ${x.type} ${x.size} ${s.toString(16)}${size}`) }"
        " webkit.messageHandlers.say.postMessage(out) };"
        "f.oncancel = () => webkit.messageHandlers.say.postMessage(['cancelled']);</script>", attributes] baseURL:[NSURL URLWithString:@"https://pickers.test/"]];
}
- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)navigation {
    SAY("page ready");
    if ([self.step hasSuffix:@"-tap"]) return; // someone clicks on the page
    [web evaluateJavaScript:@"f.click()" completionHandler:nil];
    [self chooseInMenu:0];
}
// Chooses in the menu that WebKit shows, as UIKit does for a tap: the menu goes, and the action of the item runs
// (WKFileUploadPanel, 21D61 0x19d0eb704). A page that takes no pictures gets the document picker without a menu.
- (void)chooseInMenu:(int)tries {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 5), dispatch_get_main_queue(), ^{
        id content = held(self.web, "_contentView"), panel = held(content, "_fileUploadPanel");
        if (!panel) { if (tries < 25) [self chooseInMenu:tries + 1]; else { SAY("no file panel"); [self next]; } return; }
        SAY("panel offers %s", [[panel valueForKey:@"currentAvailableActionTitles"] componentsJoinedByString:@", "].UTF8String);
        UIContextMenuInteraction *interaction = held(panel, "_documentContextMenuInteraction");
        if (!interaction) return;
        UIContextMenuConfiguration *menu = [panel contextMenuInteraction:interaction configurationForMenuAtLocation:CGPointZero];
        UIMenu *(^items)(NSArray *) = [menu valueForKey:@"actionProvider"];
        NSString *wanted = [self.step isEqual:@"web-image"] ? @"photo" : @"choose";
        for (UIAction *item in items(@[]).children)
            if ([item.identifier isEqual:wanted]) {
                [interaction dismissMenu];
                [item performWithSender:nil target:nil];
            }
    });
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    SAY("%s: page got %lu", self.step.UTF8String, (unsigned long)[message.body count]);
    for (NSString *line in message.body) SAY("  %s", line.UTF8String);
    [self next];
}
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [Root new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
