// A separate navigation workload. Use the push_bench driver and timing markers.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>

static void mark(NSInteger item, const char *event) {
    fprintf(stderr, "pushbench %ld %s %.6f\n", (long)item, event, CACurrentMediaTime());
}

@interface Forecast : UITableViewController
@property(nonatomic) NSInteger item;
@property(nonatomic) BOOL laidOut;
@end
@implementation Forecast
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = self.item ? @"Shore" : @"Ridge";
    UIView *header = [[UIView alloc] initWithFrame:CGRectMake(0, 0, self.view.bounds.size.width, 270)];
    CAGradientLayer *day = [CAGradientLayer layer];
    day.frame = header.bounds;
    day.colors = @[(id)UIColor.systemBlueColor.CGColor, (id)UIColor.cyanColor.CGColor];
    [header.layer addSublayer:day];
    UIBezierPath *curve = [UIBezierPath bezierPath];
    [curve moveToPoint:CGPointMake(0, 218)];
    [curve addCurveToPoint:CGPointMake(400, 106) controlPoint1:CGPointMake(136, 234) controlPoint2:CGPointMake(180, 40)];
    CAShapeLayer *graph = [CAShapeLayer layer];
    graph.frame = header.bounds;
    graph.path = curve.CGPath;
    graph.fillColor = UIColor.clearColor.CGColor;
    graph.strokeColor = UIColor.whiteColor.CGColor;
    graph.lineWidth = 4;
    [header.layer addSublayer:graph];
    UILabel *summary = [[UILabel alloc] initWithFrame:CGRectMake(20, 20, 230, 88)];
    summary.textColor = UIColor.whiteColor;
    summary.font = [UIFont systemFontOfSize:58 weight:UIFontWeightLight];
    summary.text = self.item ? @"19°" : @"12°";
    [header addSubview:summary];
    UIVisualEffectView *note = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleLight]];
    note.frame = CGRectMake(146, 174, 190, 72);
    note.layer.cornerRadius = 24;
    note.clipsToBounds = YES;
    UILabel *message = [[UILabel alloc] initWithFrame:CGRectMake(14, 5, 162, 62)];
    message.text = @"Afternoon showers";
    [note.contentView addSubview:message];
    [header addSubview:note];
    self.tableView.tableHeaderView = header;
    self.tableView.rowHeight = 56;
}
- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section { return 24; }
- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)index {
    UITableViewCell *cell = [table dequeueReusableCellWithIdentifier:@"hour"];
    if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"hour"];
    cell.textLabel.text = [NSString stringWithFormat:@"%02ld:00", (long)index.row];
    cell.detailTextLabel.text = [NSString stringWithFormat:@"%ld°", 12L+index.row%7+7*self.item];
    cell.imageView.image = [UIImage systemImageNamed:index.row%2 ? @"cloud.rain" : @"cloud.sun"];
    return cell;
}
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    if (self.view.window && !self.laidOut) {
        self.laidOut = YES;
        mark(self.item, "layout");
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    mark(self.item, "appeared");
    mark(self.item, "paused");
}
@end

@interface Places : UIViewController
@end
@implementation Places
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Stations";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    for (int i=0; i<2; ++i) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        b.frame = CGRectMake(19+i*191, 123, 160, 80);
        b.tag = i;
        b.backgroundColor = UIColor.secondarySystemBackgroundColor;
        b.layer.cornerRadius = 16;
        [b setTitle:i ? @"Shore" : @"Ridge" forState:UIControlStateNormal];
        [b addTarget:self action:@selector(showStation:) forControlEvents:UIControlEventTouchUpInside];
        [self.view addSubview:b];
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(ready:)];
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)ready:(CADisplayLink *)link { [link invalidate]; mark(-1, "home"); }
- (void)showStation:(UIButton *)button {
    mark(button.tag, "select");
    Forecast *f = [Forecast new];
    f.item = button.tag;
    [self.navigationController pushViewController:f animated:YES];
}
@end

@interface Weather : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Weather
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:[Places new]];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Weather.class)); }
}
