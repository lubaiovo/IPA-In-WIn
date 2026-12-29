// Offline video page for scripts/dev/scroll_bench.py. All content is indexed
// by row, including images that complete after a cell has been recycled.
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <limits.h>

static NSString *const Seen = @"BenchSeen";
static char Offset;
static double awake, elapsed;

static void activity(CFRunLoopObserverRef observer, CFRunLoopActivity event, void *info) {
    double now = CACurrentMediaTime();
    if (event == kCFRunLoopAfterWaiting) awake = now;
    else if (awake) {
        elapsed += now - awake;
        awake = 0;
    }
}

static NSArray<NSData *> *thumbnails(void) {
    NSMutableArray *result = [NSMutableArray array];
    UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat defaultFormat];
    format.scale = 1;
    format.opaque = YES;
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(256, 160) format:format];
    for (int i = 0; i < 12; ++i) {
        [result addObject:[renderer JPEGDataWithCompressionQuality:0.86 actions:^(UIGraphicsImageRendererContext *c) {
            [[UIColor colorWithHue:i/12.0 saturation:0.6 brightness:0.88 alpha:1] setFill];
            [c fillRect:CGRectMake(0, 0, 256, 160)];
            [[UIColor colorWithWhite:1 alpha:0.6] setFill];
            CGContextFillEllipseInRect(c.CGContext, CGRectMake(30+i*12, 22, 56, 56));
            [[UIColor colorWithWhite:0.15 alpha:0.5] setFill];
            for (int j = 0; j < 16; ++j)
                [c fillRect:CGRectMake(j*16, 70+(j*17+i*23)%75, 16, 100)];
        }]];
    }
    return result;
}

@interface BenchCell : UICollectionViewCell
@property(nonatomic) NSUInteger generation;
@property(nonatomic, strong) UIImageView *art;
@property(nonatomic, strong) UILabel *body, *author;
@property(nonatomic, strong) UIButton *button;
@property(nonatomic, strong) CAGradientLayer *shade;
@end

@implementation BenchCell
- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    UIView *card = self.contentView;
    card.backgroundColor = UIColor.whiteColor;
    card.layer.cornerRadius = 11;
    card.layer.shadowOffset = CGSizeMake(0, 2);
    card.layer.shadowRadius = 4;
    card.layer.shadowOpacity = 0.12;
    _art = [UIImageView new];
    _art.contentMode = UIViewContentModeScaleAspectFill;
    _art.clipsToBounds = YES;
    _art.layer.cornerRadius = 8;
    _shade = [CAGradientLayer layer];
    _shade.colors = @[(id)UIColor.clearColor.CGColor, (id)[UIColor colorWithWhite:0 alpha:0.45].CGColor];
    [_art.layer addSublayer:_shade];
    _author = [UILabel new];
    _author.font = [UIFont systemFontOfSize:12 weight:UIFontWeightMedium];
    _author.textColor = UIColor.systemGrayColor;
    _body = [UILabel new];
    _body.numberOfLines = 0;
    _body.font = [UIFont systemFontOfSize:14];
    _button = [UIButton buttonWithType:UIButtonTypeSystem];
    [_button setTitle:@"收藏" forState:UIControlStateNormal];
    [_button setTitle:@"已收藏" forState:UIControlStateSelected];
    [_button addTarget:self action:@selector(save:) forControlEvents:UIControlEventTouchUpInside];
    UIStackView *footer = [[UIStackView alloc] initWithArrangedSubviews:@[_author, _button]];
    UIStackView *text = [[UIStackView alloc] initWithArrangedSubviews:@[_body, footer]];
    text.axis = UILayoutConstraintAxisVertical;
    text.spacing = 3;
    UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:@[_art, text]];
    row.spacing = 10;
    row.alignment = UIStackViewAlignmentCenter;
    row.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:row];
    [NSLayoutConstraint activateConstraints:@[
        [row.leadingAnchor constraintEqualToAnchor:card.leadingAnchor constant:10],
        [row.trailingAnchor constraintEqualToAnchor:card.trailingAnchor constant:-10],
        [row.centerYAnchor constraintEqualToAnchor:card.centerYAnchor],
        [row.heightAnchor constraintLessThanOrEqualToAnchor:card.heightAnchor constant:-10],
        [_art.widthAnchor constraintEqualToConstant:106], [_art.heightAnchor constraintEqualToConstant:80],
        [_button.widthAnchor constraintEqualToConstant:54]
    ]];
    return self;
}
- (void)layoutSubviews {
    [super layoutSubviews];
    self.contentView.layer.shadowPath = [UIBezierPath bezierPathWithRoundedRect:self.contentView.bounds cornerRadius:11].CGPath;
    self.shade.frame = self.art.bounds;
}
- (void)save:(UIButton *)button { button.selected = !button.selected; }
- (void)configure:(NSInteger)i comments:(BOOL)comments {
    self.button.selected = NO;
    self.author.text = [NSString stringWithFormat:@"行旅 %03ld  ·  %ld 赞", (long)i, (long)(17*i%301)];
    NSString *place = @[@"西湖", @"洱海", @"长白山", @"青海湖", @"大理", @"苏州"][i%6];
    NSString *copy = comments ?
        @"沿着湖边走了很久，走到桥头才看见山顶的积雪。\n这段拍摄是在清晨吗？上次经过这里的时候恰好遇到大雾，等了两个小时才看清远处的小船。谢谢分享一路的风景！" :
        @"日出前出发，在第一班车上看沿途的风景";
    NSString *title = [NSString stringWithFormat:@"%@ · 第 %ld 集  %@", place, (long)i+1, copy];
    NSMutableAttributedString *rich = [[NSMutableAttributedString alloc] initWithString:title];
    [rich addAttributes:@{NSForegroundColorAttributeName: UIColor.systemIndigoColor,
                          NSFontAttributeName: [UIFont boldSystemFontOfSize:15]} range:NSMakeRange(0, place.length)];
    self.body.attributedText = rich;
}
@end

@interface Bench : UIResponder <UIApplicationDelegate, UICollectionViewDataSource, UICollectionViewDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) AVPlayer *player;
@property(nonatomic, strong) AVPlayerLayer *video;
@property(nonatomic, strong) NSArray<NSLayoutConstraint *> *captions;
@property(nonatomic, strong) UIScrollView *pager;
@property(nonatomic, strong) NSArray<UICollectionView *> *lists;
@property(nonatomic, strong) NSArray<NSData *> *images;
@property(nonatomic, strong) dispatch_queue_t decode;
@property(nonatomic, strong) UIView *bar, *underline;
@property(nonatomic, strong) UILabel *timecode;
@property(nonatomic) NSUInteger seen, decoded;
@end

@implementation Bench
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.images = thumbnails();
    self.decode = dispatch_queue_create("bench.decode", DISPATCH_QUEUE_SERIAL);
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *root = self.window.rootViewController.view;
    root.backgroundColor = UIColor.blackColor;
    [self.window makeKeyAndVisible];
    CGFloat w = root.bounds.size.width, h = root.bounds.size.height, top = floor(h*0.30);
    NSURL *movie = [NSBundle.mainBundle URLForResource:@"clip" withExtension:@"mp4"];
    self.player = [AVPlayer playerWithURL:movie];
    self.player.muted = YES;
    AVPlayerLayer *video = [AVPlayerLayer playerLayerWithPlayer:self.player];
    self.video = video;
    video.frame = CGRectMake(0, 0, w, top);
    video.videoGravity = AVLayerVideoGravityResizeAspectFill;
    [root.layer addSublayer:video];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(replay:)
        name:AVPlayerItemDidPlayToEndTimeNotification object:self.player.currentItem];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(seenCell:) name:Seen object:nil];
    [self.player play];
    // Five short viewer messages per lane, moving on the media timeline.
    NSString *setting = NSProcessInfo.processInfo.environment[@"BENCH_LANES"];
    NSInteger lanes = setting ? MIN(12, MAX(0, setting.integerValue)) : 10;
    NSMutableArray *captions = [NSMutableArray array];
    NSArray *messages = @[@"晨光好美", @"想去这里！", @"一路顺风", @"第一班车", @"周末见", @"收藏了", @"好安静"];
    for (NSInteger i = 0; i < lanes*5; ++i) {
        UILabel *label = [UILabel new];
        label.font = [UIFont boldSystemFontOfSize:14];
        label.text = messages[i%messages.count];
        label.textColor = i%4 ? UIColor.whiteColor : UIColor.systemYellowColor;
        label.shadowColor = [UIColor colorWithWhite:0 alpha:0.65];
        label.shadowOffset = CGSizeMake(1, 1);
        label.translatesAutoresizingMaskIntoConstraints = NO;
        [root addSubview:label];
        NSLayoutConstraint *x = [label.leftAnchor constraintEqualToAnchor:root.leftAnchor constant:w];
        [NSLayoutConstraint activateConstraints:@[x, [label.topAnchor constraintEqualToAnchor:root.topAnchor
                                                                                  constant:40+(i/5)*16]]];
        [captions addObject:x];
    }
    self.captions = captions;
    self.timecode = [[UILabel alloc] initWithFrame:CGRectMake(w-156, top-30, 148, 22)];
    self.timecode.font = [UIFont monospacedDigitSystemFontOfSize:12 weight:UIFontWeightMedium];
    self.timecode.backgroundColor = [UIColor colorWithWhite:0 alpha:0.5];
    self.timecode.textColor = UIColor.whiteColor;
    self.timecode.textAlignment = NSTextAlignmentCenter;
    self.timecode.layer.cornerRadius = 5;
    self.timecode.clipsToBounds = YES;
    [root addSubview:self.timecode];
    self.bar = [[UIView alloc] initWithFrame:CGRectMake(0, top-3, w, 3)];
    self.bar.backgroundColor = UIColor.systemOrangeColor;
    [root addSubview:self.bar];
    for (NSInteger page = 0; page < 2; ++page) {
        UIButton *tab = [UIButton buttonWithType:UIButtonTypeSystem];
        tab.frame = CGRectMake(page*w/2, top, w/2, 38);
        tab.tag = page;
        tab.backgroundColor = UIColor.whiteColor;
        [tab setTitle:page ? @"评论" : @"简介 · 相关推荐" forState:UIControlStateNormal];
        [tab addTarget:self action:@selector(selectPage:) forControlEvents:UIControlEventTouchUpInside];
        [root addSubview:tab];
    }
    self.underline = [[UIView alloc] initWithFrame:CGRectMake(0, top+36, w/2, 2)];
    self.underline.backgroundColor = UIColor.systemIndigoColor;
    [root addSubview:self.underline];
    CGFloat height = h-top-38;
    self.pager = [[UIScrollView alloc] initWithFrame:CGRectMake(0, top+38, w, height)];
    self.pager.pagingEnabled = YES;
    self.pager.contentSize = CGSizeMake(2*w, height);
    self.pager.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    [root addSubview:self.pager];
    NSMutableArray *lists = [NSMutableArray array];
    for (NSInteger page = 0; page < 2; ++page) {
        UICollectionViewFlowLayout *layout = [UICollectionViewFlowLayout new];
        layout.itemSize = CGSizeMake(w-24, page ? 218 : 104);
        layout.sectionInset = UIEdgeInsetsMake(10, 12, 10, 12);
        UICollectionView *list = [[UICollectionView alloc] initWithFrame:CGRectMake(page*w, 0, w, height)
                                                     collectionViewLayout:layout];
        list.tag = page;
        list.backgroundColor = [UIColor colorWithWhite:0.96 alpha:1];
        list.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
        [list registerClass:BenchCell.class forCellWithReuseIdentifier:@"card"];
        list.dataSource = self;
        list.delegate = self;
        [list addObserver:self forKeyPath:@"contentOffset" options:0 context:&Offset];
        [self.pager addSubview:list];
        [lists addObject:list];
    }
    self.lists = lists;
    for (NSString *action in @[@"measure:", @"progress:", @"tabs:"]) {
        CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:NSSelectorFromString(action)];
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    }
    // Bracket the awake part of each run-loop pass, including CA commit.
    for (int i = 0; i < 2; ++i) {
        CFRunLoopObserverRef observer = CFRunLoopObserverCreate(NULL, i ? kCFRunLoopBeforeWaiting : kCFRunLoopAfterWaiting,
                                                               true, i ? LONG_MAX : LONG_MIN, activity, NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(), observer, kCFRunLoopCommonModes);
        CFRelease(observer);
    }
    printf("bench ready %.0f %.0f %ld\n", w, h, (long)lanes);
    fflush(stdout);
    return YES;
}
- (void)selectPage:(UIButton *)button {
    [self.pager setContentOffset:CGPointMake(button.tag*self.pager.bounds.size.width, 0) animated:YES];
}
- (void)replay:(NSNotification *)note {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.player seekToTime:kCMTimeZero];
        [self.player play];
    });
}
- (void)seenCell:(NSNotification *)note { self.seen++; }
- (NSInteger)collectionView:(UICollectionView *)list numberOfItemsInSection:(NSInteger)section { return 500; }
- (UICollectionViewCell *)collectionView:(UICollectionView *)list cellForItemAtIndexPath:(NSIndexPath *)path {
    BenchCell *cell = [list dequeueReusableCellWithReuseIdentifier:@"card" forIndexPath:path];
    [cell configure:path.item comments:list.tag == 1];
    return cell;
}
- (void)collectionView:(UICollectionView *)list willDisplayCell:(BenchCell *)cell forItemAtIndexPath:(NSIndexPath *)path {
    NSUInteger generation = ++cell.generation;
    cell.art.image = nil;
    NSData *data = self.images[path.item % self.images.count];
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:Seen object:path];
    });
    dispatch_async(self.decode, ^{
        @autoreleasepool {
            UIImage *source = [UIImage imageWithData:data];
            // Draw into a bitmap here so setting the image on main doesn't defer JPEG decoding.
            UIGraphicsBeginImageContextWithOptions(source.size, YES, 1);
            [source drawAtPoint:CGPointZero];
            UIImage *image = UIGraphicsGetImageFromCurrentImageContext();
            UIGraphicsEndImageContext();
            dispatch_async(dispatch_get_main_queue(), ^{
                if (cell.generation == generation && image) {
                    cell.art.image = image;
                    self.decoded++;
                }
            });
        }
    });
}
- (void)observeValueForKeyPath:(NSString *)key ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    if (context != &Offset) return [super observeValueForKeyPath:key ofObject:object change:change context:context];
    UICollectionView *list = object;
    for (BenchCell *cell in list.visibleCells) {
        CGFloat distance = fabs(cell.center.y - CGRectGetMidY(list.bounds));
        cell.alpha = 1 - 0.2 * MAX(0, distance / list.bounds.size.height - 0.32);
    }
}
- (void)progress:(CADisplayLink *)link {
    double t = CMTimeGetSeconds(self.player.currentTime);
    if (!isfinite(t)) return;
    CGFloat w = self.window.bounds.size.width;
    self.bar.frame = CGRectMake(0, self.bar.frame.origin.y, w*t/6, 3);
    self.timecode.text = [NSString stringWithFormat:@"00:%05.2f / 00:06.00", t];
    NSInteger i = 0;
    for (NSLayoutConstraint *x in self.captions) {
        double phase = t/6 + (i%5)/5.0 + (i/5)*0.17;
        x.constant = w - fmod(phase, 1)*(w + 96);
        UILabel *caption = x.firstItem;
        caption.alpha = MIN(1, MAX(0, (w - x.constant)/40));
        // One highlighted comment per lane cycles through the accent colors.
        if (i%5 == 0)
            caption.textColor = [UIColor colorWithHue:fmod(phase, 1) saturation:0.65 brightness:1 alpha:1];
        ++i;
    }
}
- (void)tabs:(CADisplayLink *)link {
    self.underline.center = CGPointMake(self.pager.bounds.size.width/4 + self.pager.contentOffset.x/2, self.underline.center.y);
    // Fade secondary controls as they leave the viewport. Check actual
    // visibility through both scroll views, including during page changes.
    for (UICollectionView *list in self.lists) {
        CGRect clip = CGRectIntersection(list.frame, self.pager.bounds);
        if (CGRectIsEmpty(clip)) continue;
        for (BenchCell *cell in list.visibleCells) {
            for (UIView *view in @[cell.button, cell.author, cell.art]) {
                CGRect rect = [view convertRect:view.bounds toView:self.pager];
                CGRect part = CGRectIntersection(clip, rect);
                CGFloat fraction = CGRectIsEmpty(part) ? 0 : CGRectGetHeight(part)/CGRectGetHeight(rect);
                view.alpha = 0.4 + 0.6*fraction;
            }
        }
    }
}
- (void)measure:(CADisplayLink *)link {
    static double last;
    double now = CACurrentMediaTime();
    if (awake) elapsed += now - awake;
    awake = now;
    if (last) {
        printf("bench tick %.6f %.6f %.0f %.0f %.0f %.3f %lu %lu\n", last, elapsed,
               self.pager.contentOffset.x, self.lists[0].contentOffset.y, self.lists[1].contentOffset.y,
               self.video.readyForDisplay ? CMTimeGetSeconds(self.player.currentTime) : 0,
               (unsigned long)self.seen, (unsigned long)self.decoded);
        fflush(stdout);
    }
    last = now;
    elapsed = 0;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Bench.class)); }
}
