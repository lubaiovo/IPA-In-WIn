// Test-only SceneHost translation unit. Use the same FrontBoard scene
// transitions as on close, but return to the foreground instead of exiting.
#include "../native/guest/scenehost/SceneHost.m"
#include <notify.h>

static void updateVisibility(BOOL foreground) {
    IPAWorkspaceClient *client = g_host.clients.lastObject;
    if (!client.sceneCreated) exit(80);
    id settings = [client.settings mutableCopy];
    [settings setForeground:foreground];
    id diff = [require_class("FBSSceneSettingsDiff") diffFromSettings:client.settings toSettings:settings];
    client.settings = [settings copy];
    if (foreground) {
        id display = [[require_class("UISDisplayContext") defaultContext] displayConfiguration];
        publish_scene(default_scene(), display, [display bounds], [settings interfaceOrientation]);
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            [g_visible invalidate];
            g_visible = nil;
        });
    }
    [[client.connection remoteTarget] sceneID:client.identity updateWithSettingsDiff:diff
                            transitionContext:[require_class("UIApplicationSceneTransitionContext") transitionContext]
                                   completion:^(id response, NSError* error) {
        if (error) exit(81);
    }];
}

__attribute__((constructor)) static void observeTest(void) {
    dispatch_async(dispatch_get_main_queue(), ^{
        static int hide, show;
        if (notify_register_dispatch("dev.ipaworkbench.test.hide", &hide, g_queue, ^(int token) { updateVisibility(NO); }) ||
            notify_register_dispatch("dev.ipaworkbench.test.show", &show, g_queue, ^(int token) { updateVisibility(YES); }))
            exit(82);
    });
}
