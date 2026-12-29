// A video player asks for landscape and back again, the two ways an App can: with the orientations of the view
// controller on the screen, and with -[UIWindowScene requestGeometryUpdateWithPreferences:errorHandler:].
#import <UIKit/UIKit.h>

// Of iOS 16; the samples are built for iOS 14, and the toolchain has no @available.
@protocol IPAOrientations
- (void)setNeedsUpdateOfSupportedInterfaceOrientations;
- (id)initWithInterfaceOrientations:(UIInterfaceOrientationMask)orientations;
- (void)requestGeometryUpdateWithPreferences:(id)preferences errorHandler:(void (^)(NSError *error))handler;
@end

static UIInterfaceOrientationMask allowed = UIInterfaceOrientationMaskPortrait;

@interface Page : UIViewController
@property(nonatomic, strong) NSArray<UIButton *> *buttons;
@property(nonatomic, strong) UILabel *label;
@end

@implementation Page
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return allowed; }

- (void)report:(NSString *)what {
    const CGSize screen = UIScreen.mainScreen.bounds.size, window = self.view.window.bounds.size, view = self.view.bounds.size;
    const UIEdgeInsets safe = self.view.safeAreaInsets;
    const CGRect button = [self.buttons.firstObject convertRect:self.buttons.firstObject.bounds toView:nil];
    NSLog(@"TURN %@ orientation=%ld screen=%gx%g window=%gx%g view=%gx%g safe=%g,%g,%g,%g first=%g,%g", what,
          (long)self.view.window.windowScene.interfaceOrientation, screen.width, screen.height, window.width, window.height,
          view.width, view.height, safe.top, safe.left, safe.bottom, safe.right, CGRectGetMidX(button), CGRectGetMidY(button));
    self.label.text = [NSString stringWithFormat:@"%@\n%g x %g", what, view.width, view.height];
}

- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemIndigoColor;
    NSArray *names = @[@"supported: landscape", @"supported: portrait", @"request: landscape", @"request: portrait"];
    NSMutableArray *buttons = [NSMutableArray array];
    for (NSUInteger i = 0; i < names.count; i++) {
        UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];
        button.tag = i;
        button.backgroundColor = UIColor.whiteColor;
        [button setTitle:names[i] forState:UIControlStateNormal];
        [button addTarget:self action:@selector(press:) forControlEvents:UIControlEventTouchUpInside];
        [self.view addSubview:button];
        [buttons addObject:button];
    }
    self.buttons = buttons;
    self.label = [UILabel new];
    self.label.textColor = UIColor.whiteColor;
    self.label.numberOfLines = 0;
    [self.view addSubview:self.label];
}

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    const CGRect area = UIEdgeInsetsInsetRect(self.view.bounds, self.view.safeAreaInsets);
    for (UIButton *button in self.buttons)
        button.frame = CGRectMake(CGRectGetMidX(area) - 100, area.origin.y + 20 + 60 * button.tag, 200, 44);
    self.label.frame = CGRectMake(area.origin.x + 10, area.origin.y + 20, 140, 60);
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self report:@"start"];
}

- (void)viewWillTransitionToSize:(CGSize)size withTransitionCoordinator:(id<UIViewControllerTransitionCoordinator>)coordinator {
    [super viewWillTransitionToSize:size withTransitionCoordinator:coordinator];
    NSLog(@"TURN will be %gx%g in %g s", size.width, size.height, coordinator.transitionDuration);
    [coordinator animateAlongsideTransition:nil completion:^(id<UIViewControllerTransitionCoordinatorContext> context) {
        [self report:@"turned"];
    }];
}

- (void)press:(UIButton *)button {
    [self report:button.currentTitle];
    const BOOL landscape = button.tag % 2 == 0;
    if (button.tag < 2) {
        allowed = landscape ? UIInterfaceOrientationMaskLandscapeRight : UIInterfaceOrientationMaskPortrait;
        [(id<IPAOrientations>)self setNeedsUpdateOfSupportedInterfaceOrientations];
        return;
    }
    allowed = UIInterfaceOrientationMaskAllButUpsideDown;
    [(id<IPAOrientations>)self setNeedsUpdateOfSupportedInterfaceOrientations];
    id preferences = [(id<IPAOrientations>)[NSClassFromString(@"UIWindowSceneGeometryPreferencesIOS") alloc]
        initWithInterfaceOrientations:landscape ? UIInterfaceOrientationMaskLandscape : UIInterfaceOrientationMaskPortrait];
    [(id<IPAOrientations>)self.view.window.windowScene requestGeometryUpdateWithPreferences:preferences
                                                                              errorHandler:^(NSError *error) {
        NSLog(@"TURN refused: %@", error);
    }];
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [Page new];
    [self.window makeKeyAndVisible];
}
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AppDelegate
- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *configuration = [[UISceneConfiguration alloc] initWithName:nil sessionRole:session.role];
    configuration.delegateClass = SceneDelegate.class;
    return configuration;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AppDelegate"); }
}
