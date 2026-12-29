// Offline navigation workload for scripts/dev/push_bench.py.
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <mach-o/ldsyms.h>
#include <unistd.h>

static NSArray<UIImage *> *covers;
static UIImage *face;

static void mark(NSString *event, NSInteger item) {
    fprintf(stderr, "pushbench %ld %s %.6f\n", (long)item, event.UTF8String, CACurrentMediaTime());
}

static UIImage *cover(int n) {
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(180, 100)];
    return [r imageWithActions:^(UIGraphicsImageRendererContext *c) {
        [[UIColor colorWithHue:(n+1)/13.0 saturation:.45 brightness:.86 alpha:1] setFill];
        [c fillRect:CGRectMake(0, 0, 180, 100)];
        [UIColor.systemYellowColor setFill];
        CGContextFillEllipseInRect(c.CGContext, CGRectMake(12+n*9, 10, 36, 36));
        for (int i=0; i<15; ++i) {
            [[UIColor colorWithWhite:.12 alpha:.35+(i%3)*.16] setFill];
            [c fillRect:CGRectMake(i*12, 44+(n*31+i*13)%44, 12, 60)];
        }
    }];
}

static UILabel *label(CGFloat size) {
    UILabel *l = [UILabel new];
    l.font = [UIFont systemFontOfSize:size];
    l.numberOfLines = 0;
    return l;
}

static void fill(UIView *parent, UIView *view, CGFloat inset) {
    [parent addSubview:view];
    view.translatesAutoresizingMaskIntoConstraints = NO;
    [NSLayoutConstraint activateConstraints:@[
        [view.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor constant:inset],
        [view.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor constant:-inset],
        [view.topAnchor constraintEqualToAnchor:parent.topAnchor constant:inset],
        [view.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor constant:-inset]
    ]];
}

static UIStackView *stack(NSArray *views, BOOL vertical) {
    UIStackView *s = [[UIStackView alloc] initWithArrangedSubviews:views];
    s.axis = vertical ? UILayoutConstraintAxisVertical : UILayoutConstraintAxisHorizontal;
    s.spacing = 6;
    return s;
}

@interface Card : UICollectionViewCell
@property(nonatomic, strong) UIImageView *art;
@property(nonatomic, strong) UILabel *title, *badge;
@end

@implementation Card
- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    _art = [UIImageView new];
    _art.clipsToBounds = YES;
    _art.layer.cornerRadius = 9;
    _title = label(14);
    _title.numberOfLines = 2;
    _badge = label(11);
    _badge.textColor = UIColor.whiteColor;
    _badge.backgroundColor = [UIColor colorWithWhite:0 alpha:.6];
    _badge.textAlignment = NSTextAlignmentCenter;
    for (UIView *v in @[_art, _title, _badge]) [self.contentView addSubview:v];
    return self;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat w = self.contentView.bounds.size.width;
    _art.frame = CGRectMake(0, 0, w, 100);
    _badge.frame = CGRectMake(w-54, 74, 48, 20);
    _title.frame = CGRectMake(2, 104, w-4, 40);
}
@end

// Each row kind builds its own model and view. Both lists prepare all models
// before the transition. UITableView allocates cells only as they become visible.
@interface Byline : UIView
@property(nonatomic, strong) UIImageView *avatar;
@property(nonatomic, strong) UILabel *name;
- (void)configure:(NSInteger)i;
@end
@implementation Byline
- (void)configure:(NSInteger)i {
    if (!_avatar) {
        _avatar = [UIImageView new];
        _avatar.layer.cornerRadius = 11;
        _avatar.clipsToBounds = YES;
        [_avatar.widthAnchor constraintEqualToConstant:22].active = YES;
        [_avatar.heightAnchor constraintEqualToConstant:22].active = YES;
        _name = label(12);
        _name.textColor = self.tintColor;
        fill(self, stack(@[_avatar, _name], NO), 0);
    }
    _avatar.image = covers[i%12];
    _name.text = [NSString stringWithFormat:@"行旅手记 %02ld   ·   %ld 分钟前", (long)i, (long)i+1];
}
@end

@interface Entry : UITableViewCell
+ (NSAttributedString *)model:(NSInteger)i comment:(BOOL)comment;
+ (Byline *)author:(NSInteger)i;
@property(nonatomic, strong) UILabel *body;
@property(nonatomic, strong) UIImageView *picture;
@property(nonatomic, strong) Byline *byline;
@end

@implementation Entry
+ (NSAttributedString *)model:(NSInteger)i comment:(BOOL)comment {
    NSString *s = comment ? [@"很喜欢落日时分的城市，下一站会去哪里呢？" stringByPaddingToLength:12+i%4*18
                            withString:@" 一直想去看看这里的夜景。" startingAtIndex:0] :
                            [NSString stringWithFormat:@"沿着河岸散步，寻找城市里被遗忘的街角 · 第 %ld 集", (long)i+1];
    NSMutableAttributedString *m = [[NSMutableAttributedString alloc] initWithString:s
                                                   attributes:@{NSFontAttributeName:[UIFont systemFontOfSize:14]}];
    if (comment) {
        NSTextAttachment *a = [NSTextAttachment new];
        a.image = face;
        a.bounds = CGRectMake(0, -3, 18, 18);
        [m appendAttributedString:[NSAttributedString attributedStringWithAttachment:a]];
    }
    return m;
}
+ (Byline *)author:(NSInteger)i { return [Byline new]; }
- (void)bind:(NSAttributedString *)model row:(NSInteger)i comment:(BOOL)comment {
    if (!_body) {
        self.selectionStyle = UITableViewCellSelectionStyleNone;
        _body = label(14);
        _byline = [self.class author:i];
        UIStackView *text = stack(@[_byline, _body], YES);
        _picture = [UIImageView new];
        _picture.layer.cornerRadius = 6;
        _picture.clipsToBounds = YES;
        if (!comment) {
            [_picture.widthAnchor constraintEqualToConstant:108].active = YES;
            [_picture.heightAnchor constraintEqualToConstant:64].active = YES;
        }
        UIStackView *row = stack(comment ? @[text] : @[_picture, text], NO);
        row.alignment = UIStackViewAlignmentCenter;
        fill(self.contentView, row, 12);
    }
    [_byline configure:i];
    _body.attributedText = model;
    if (!comment) _picture.image = covers[i%12];
}
@end

#define KINDS(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) \
                 X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) \
                 X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) \
                 X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39)
#define KIND(N) \
@interface Byline##N : Byline @end \
@implementation Byline##N \
- (instancetype)initWithFrame:(CGRect)f { \
    if ((self = [super initWithFrame:f])) self.tintColor = [UIColor colorWithHue:N/40. saturation:.64 brightness:.56 alpha:1]; \
    return self; \
} \
@end \
@interface Entry##N : Entry @end \
@implementation Entry##N \
+ (Byline *)author:(NSInteger)i { return [Byline##N new]; } \
+ (NSAttributedString *)model:(NSInteger)i comment:(BOOL)comment { \
    NSMutableAttributedString *m = [[super model:i comment:comment] mutableCopy]; \
    [m addAttribute:NSForegroundColorAttributeName value:[UIColor colorWithHue:N/40. saturation:.55 brightness:.52 alpha:1] \
              range:NSMakeRange(0, 2+N%5)]; \
    return m; \
} \
@end
KINDS(KIND)

@interface Feed : UITableView <UITableViewDataSource>
@property(nonatomic) BOOL comments;
@property(nonatomic, strong) NSArray *models, *keys;
@end

@implementation Feed
- (instancetype)initWithComments:(BOOL)comments item:(NSInteger)item {
    if (!(self = [super initWithFrame:CGRectZero style:UITableViewStylePlain])) return nil;
    self.comments = comments;
    self.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    self.rowHeight = UITableViewAutomaticDimension;
    self.estimatedRowHeight = 92;
#define TYPE(N) Entry##N.class,
    NSArray *types = @[KINDS(TYPE)];
    NSMutableArray *models = [NSMutableArray array], *keys = [NSMutableArray array];
    for (int i=0; i<(comments ? 50 : 20); ++i) {
        Class type = types[(i+(comments ? 20 : 0))%types.count];
        NSString *key = NSStringFromClass(type);
        if (i < types.count) [self registerClass:type forCellReuseIdentifier:key];
        [keys addObject:key];
        [models addObject:[type model:i+item comment:comments]];
    }
    self.models = models;
    self.keys = keys;
    self.dataSource = self;
    return self;
}
- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section { return self.models.count; }
- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)path {
    Entry *cell = [table dequeueReusableCellWithIdentifier:self.keys[path.row] forIndexPath:path];
    [cell bind:self.models[path.row] row:path.row comment:self.comments];
    return cell;
}
@end

static UIView *intro(CGFloat width, NSInteger item) {
    UIView *header = [[UIView alloc] initWithFrame:CGRectMake(0, 0, width, 190)];
    UILabel *title = label(18);
    NSMutableAttributedString *rich = [[NSMutableAttributedString alloc] initWithString:
        [NSString stringWithFormat:@"城市散步 %02ld  在日落之前赶到海边\n实地拍摄  ·  4.2 万次观看  ·  本周更新", (long)item+1]
        attributes:@{NSFontAttributeName:[UIFont systemFontOfSize:18 weight:UIFontWeightSemibold]}];
    NSRange note = [rich.string rangeOfString:@"实地拍摄  ·  4.2 万次观看  ·  本周更新"];
    [rich addAttributes:@{NSFontAttributeName:[UIFont systemFontOfSize:13],
                          NSForegroundColorAttributeName:UIColor.secondaryLabelColor} range:note];
    title.attributedText = rich;
    Byline *author = [Byline new];
    [author configure:item];
    UIStackView *actions = stack(@[], NO);
    actions.distribution = UIStackViewDistributionFillEqually;
    for (NSString *name in @[@"点赞", @"收藏", @"分享", @"关注"]) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        [b setTitle:name forState:UIControlStateNormal];
        [actions addArrangedSubview:b];
    }
    UILabel *more = label(15);
    more.text = @"接下来播放";
    UIStackView *body = stack(@[author, title, actions, more], YES);
    body.distribution = UIStackViewDistributionEqualSpacing;
    fill(header, body, 14);
    return header;
}

@interface Detail : UIViewController <UIScrollViewDelegate>
@property(nonatomic) NSInteger item;
@property(nonatomic, strong) AVPlayerLayer *movie;
@property(nonatomic, strong) UISegmentedControl *tabs;
@property(nonatomic, strong) UIScrollView *pages;
@property(nonatomic, strong) Feed *about, *comments;
@property(nonatomic) BOOL laidOut;
@end

@implementation Detail
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"视频详情";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    AVPlayer *p = [AVPlayer playerWithURL:[NSBundle.mainBundle URLForResource:@"clip" withExtension:@"mp4"]];
    self.movie = [AVPlayerLayer playerLayerWithPlayer:p];
    self.movie.videoGravity = AVLayerVideoGravityResizeAspectFill;
    self.movie.masksToBounds = YES;
    [self.view.layer addSublayer:self.movie];
    self.tabs = [[UISegmentedControl alloc] initWithItems:@[@"简介", @"评论 50"]];
    self.tabs.selectedSegmentIndex = 0;
    [self.tabs addTarget:self action:@selector(selectTab) forControlEvents:UIControlEventValueChanged];
    [self.view addSubview:self.tabs];
    self.pages = [UIScrollView new];
    self.pages.pagingEnabled = YES;
    self.pages.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    self.pages.delegate = self;
    [self.view addSubview:self.pages];
    self.about = [[Feed alloc] initWithComments:NO item:self.item];
    self.comments = [[Feed alloc] initWithComments:YES item:self.item];
    [self.pages addSubview:self.about];
    [self.pages addSubview:self.comments];
    [p play];
}
- (void)selectTab {
    [self.pages setContentOffset:CGPointMake(self.tabs.selectedSegmentIndex*self.pages.bounds.size.width, 0) animated:YES];
}
- (void)scrollViewDidEndDecelerating:(UIScrollView *)scrollView {
    self.tabs.selectedSegmentIndex = lround(scrollView.contentOffset.x/scrollView.bounds.size.width);
}
- (void)scrollViewDidEndScrollingAnimation:(UIScrollView *)scrollView {
    if (scrollView.contentOffset.x == scrollView.bounds.size.width && self.comments.visibleCells.count)
        mark(@"comments", self.item);
}
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    CGSize size = self.view.bounds.size;
    CGFloat w = size.width, y = self.view.safeAreaInsets.top, h = round(w*9/16);
    self.movie.frame = CGRectMake(0, y, w, h);
    self.tabs.frame = CGRectMake(12, y+h+6, w-24, 32);
    h = size.height-y-h-44;
    self.pages.frame = CGRectMake(0, size.height-h, w, h);
    self.pages.contentSize = CGSizeMake(w*2, h);
    self.about.frame = CGRectMake(0, 0, w, h);
    self.comments.frame = CGRectMake(w, 0, w, h);
    if (self.about.tableHeaderView.bounds.size.width != w) self.about.tableHeaderView = intro(w, self.item);
    if (!self.laidOut && self.view.window) {
        self.laidOut = YES;
        mark(@"layout", self.item);
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    mark(@"appeared", self.item);
    [self checkVideo];
}
- (void)checkVideo {
    if (!self.view.window) return;
    if (!self.movie.readyForDisplay || !(CMTimeGetSeconds(self.movie.player.currentTime) > 0) ||
        !self.about.visibleCells.count) {
        [self performSelector:@selector(checkVideo) withObject:nil afterDelay:.04];
        return;
    }
    // Stop the only continuous motion. Wait for outstanding pictures on the host.
    [self.movie.player pause];
    mark(@"paused", self.item);
}
@end

@interface Home : UICollectionViewController
@end
@implementation Home
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"今日推荐";
    [self.collectionView registerClass:Card.class forCellWithReuseIdentifier:@"card"];
}
- (NSInteger)collectionView:(UICollectionView *)list numberOfItemsInSection:(NSInteger)section { return 48; }
- (UICollectionViewCell *)collectionView:(UICollectionView *)list cellForItemAtIndexPath:(NSIndexPath *)path {
    Card *cell = [list dequeueReusableCellWithReuseIdentifier:@"card" forIndexPath:path];
    cell.art.image = covers[path.item%12];
    cell.title.text = [NSString stringWithFormat:@"城市散步 %02ld  在日落之前赶到海边，寻找旧时光", (long)path.item+1];
    cell.badge.text = [NSString stringWithFormat:@"%02ld:06", (long)path.item+1];
    return cell;
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    // Give WindowRenderer a nonzero mainStep even on an idle home screen.
    // Its independent replays always use zero, including during a long layout.
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(ready:)];
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)ready:(CADisplayLink *)link {
    [link invalidate];
    mark(@"home", -1);
}
- (void)collectionView:(UICollectionView *)list didSelectItemAtIndexPath:(NSIndexPath *)path {
    mark(@"select", path.item);
    Detail *page = [Detail new];
    page.item = path.item;
    [self.navigationController pushViewController:page animated:YES];
}
@end

@interface PushBench : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation PushBench
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    fprintf(stderr, "pushbench pid=%d base=%p\n", getpid(), &_mh_execute_header);
    NSMutableArray *images = [NSMutableArray array];
    for (int i=0; i<12; ++i) [images addObject:cover(i)];
    covers = images;
    face = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(22, 22)] imageWithActions:^(UIGraphicsImageRendererContext *c) {
        [@"😊" drawAtPoint:CGPointZero withAttributes:@{NSFontAttributeName:[UIFont systemFontOfSize:18]}];
    }];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UICollectionViewFlowLayout *flow = [UICollectionViewFlowLayout new];
    flow.itemSize = CGSizeMake(178, 148);
    flow.sectionInset = UIEdgeInsetsMake(12, 12, 12, 12);
    Home *home = [[Home alloc] initWithCollectionViewLayout:flow];
    self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:home];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(PushBench.class)); }
}
