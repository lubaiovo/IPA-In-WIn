#import <MapKit/MapKit.h>
#import <UIKit/UIKit.h>

@interface D : UIResponder <UIApplicationDelegate, MKMapViewDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation D
- (BOOL)application:(UIApplication *)a didFinishLaunchingWithOptions:(NSDictionary *)o {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    MKMapView *map = [[MKMapView alloc] initWithFrame:vc.view.bounds];
    map.delegate = self;
    [map setRegion:MKCoordinateRegionMake(CLLocationCoordinate2DMake(31.23, 121.47), MKCoordinateSpanMake(0.05, 0.05))
          animated:NO];
    [vc.view addSubview:map];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    printf("map created\n");
    fflush(stdout);
    return YES;
}
- (void)mapViewWillStartLoadingMap:(MKMapView *)m { printf("map will load\n"); fflush(stdout); }
- (void)mapViewDidFinishLoadingMap:(MKMapView *)m { printf("map finished\n"); fflush(stdout); }
- (void)mapViewDidFailLoadingMap:(MKMapView *)m withError:(NSError *)e {
    printf("map failed %s\n", e.description.UTF8String);
    fflush(stdout);
}
- (void)mapViewDidFinishRenderingMap:(MKMapView *)m fullyRendered:(BOOL)full {
    printf("map rendered full %d\n", full);
    fflush(stdout);
}
@end
int main(int argc, char *argv[]) { @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"D"); } }
