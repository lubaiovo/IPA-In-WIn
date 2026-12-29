// QLPreviewController without the QuickLook extension.
//
// Text, pages, documents and most other files are shown by an extension process, com.apple.quicklook.extension.previewUI,
// which pkd finds and starts. pkd does not run here, so +[QLPreviewCollection(Remote) quickLookExtension] is nil. The message
// that asks it for a view (21D61 QuickLook 0x1fab2011c) then goes to nil, nobody calls the completion, and the controller stays
// in the middle of its presentation: it is empty, cannot be closed, and the App below gets no touches. The same happened to
// -[UIDocumentInteractionController presentPreviewAnimated:], which shows this controller.
//
// QuickLook has the viewer in the framework too and uses it in the process of the App for the files that need no
// protection, such as pictures: +[QLPreviewCollection previewCollectionUsingRemoteViewController:NO ...] 0x1fab65130. Here every
// file is shown that way when there is no extension.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <os/lock.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface NSObject (IPAQuickLook)
+ (id)quickLookExtension;
@end

static BOOL (*shouldBeRemote)(Class, SEL, id);
static BOOL isRemote(Class item, SEL command, id store) {
    return [objc_lookUpClass("QLPreviewCollection") quickLookExtension] ? shouldBeRemote(item, command, store) : NO;
}

static void install(void) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    Class item = objc_lookUpClass("QLItem"), controller = objc_lookUpClass("QLPreviewController");
    if (!item || !controller) return;
    os_unfair_lock_lock(&lock);
    if (!shouldBeRemote) {
        Method method = class_getClassMethod(item, sel_registerName("shouldUseRemoteCollection:"));
        if (method) {
            shouldBeRemote = (BOOL (*)(Class, SEL, id))method_getImplementation(method);
            method_setImplementation(method, (IMP)isRemote);
        } else ipa_bridge(2, (uintptr_t)"+[QLItem shouldUseRemoteCollection:]", 0, 0);
    }
    os_unfair_lock_unlock(&lock);
}

// QuickLook is often loaded late, by UIKit or by the App. -[QLPreviewController initWithNibName:bundle:] sends this one to itself
// (0x1faaf6118), long before it looks for its viewer. Few other view controllers do.
static void (*setCaptures)(id, SEL, BOOL);
static void capturesStatusBar(id controller, SEL command, BOOL captures) {
    if (!shouldBeRemote) install();
    setCaptures(controller, command, captures);
}

void ipa_install_quick_look(void) {
    Class controller = objc_lookUpClass("UIViewController");
    if (!controller) return; // no UIKit
    Method method = class_getInstanceMethod(controller, sel_registerName("setModalPresentationCapturesStatusBarAppearance:"));
    if (!method) {
        ipa_bridge(2, (uintptr_t)"-[UIViewController setModalPresentationCapturesStatusBarAppearance:]", 0, 0);
        return;
    }
    setCaptures = (void (*)(id, SEL, BOOL))method_getImplementation(method);
    method_setImplementation(method, (IMP)capturesStatusBar);
}
