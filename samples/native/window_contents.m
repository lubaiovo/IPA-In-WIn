// A UIKit window with one tile for each kind of layer contents, for a
// comparison of QuartzCore's GPU renderer (WindowRenderer.m) with
// renderInContext: (CAContext.m). Six columns of 60-point tiles.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>

static CGImageRef picture(int kind) { // 60x60 pixels: a disc, or a ramp
    enum { N = 60 };
    CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB), gray = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
    CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    CGContextRef c =
        kind == 0 ? CGBitmapContextCreate(NULL,N,N,8,0,rgb,kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little) :
        kind == 1 ? CGBitmapContextCreate(NULL,N,N,8,0,rgb,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big) :
        kind == 2 ? CGBitmapContextCreate(NULL,N,N,8,0,rgb,kCGImageAlphaNoneSkipLast|kCGBitmapByteOrder32Big) :
        kind == 3 ? CGBitmapContextCreate(NULL,N,N,8,0,gray,kCGImageAlphaNone) :
        kind == 4 ? CGBitmapContextCreate(NULL,N,N,8,0,NULL,kCGImageAlphaOnly) :
        kind == 5 ? CGBitmapContextCreate(NULL,N,N,5,0,rgb,kCGImageAlphaNoneSkipFirst|kCGBitmapByteOrder16Little) :
        kind == 6 ? CGBitmapContextCreate(NULL,N,N,16,0,rgb,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder16Little) :
        kind == 7 ? CGBitmapContextCreate(NULL,N,N,16,0,p3,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder16Little|kCGBitmapFloatComponents) :
                    CGBitmapContextCreate(NULL,N,N,8,0,p3,kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big);
    if (!c) { printf("no context %d\n",kind); return NULL; }
    if (kind != 4) { CGContextSetRGBFillColor(c,.9,.95,.6,1); CGContextFillRect(c,CGRectMake(0,0,N,20)); }
    CGContextSetRGBFillColor(c,.1,.5,.8,1);
    CGContextFillEllipseInRect(c,CGRectMake(8,20,44,36));
    CGContextSetRGBFillColor(c,.8,.1,.2,.5);
    CGContextFillRect(c,CGRectMake(20,30,30,20));
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c); CGColorSpaceRelease(rgb); CGColorSpaceRelease(gray); CGColorSpaceRelease(p3);
    return (CGImageRef)CFAutorelease(image);
}
static CGImageRef grayAlpha(int gray, int N) { // 8-bit gray and premultiplied alpha, as PNG files of icons decode to
    NSMutableData *data = [NSMutableData dataWithLength:N*N*2];
    uint8_t *p = data.mutableBytes;
    for (int y=0; y<N; ++y) for (int x=0; x<N; ++x, p+=2) {
        const int a = y < N/3 ? 255 : (x-N/2)*(x-N/2)+(y-N*3/5)*(y-N*3/5) < N*N/12 ? 160 : 0;
        p[0] = gray*a/255*(y < N/3 ? x : N)/N; p[1] = a;
    }
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
    CGDataProviderRef from = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGImageRef image = CGImageCreate(N,N,8,16,N*2,space,(CGBitmapInfo)kCGImageAlphaPremultipliedLast,from,NULL,false,kCGRenderingIntentDefault);
    CGColorSpaceRelease(space); CGDataProviderRelease(from);
    return (CGImageRef)CFAutorelease(image);
}
static UIColor *color(int hex) { return [UIColor colorWithRed:(hex>>16)/255. green:(hex>>8&255)/255. blue:(hex&255)/255. alpha:1]; }

@interface ContentsDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ContentsDelegate {
    int _count;
}
- (UIView *)tile:(UIView *)view {
    const int i = _count++;
    const char *only = getenv("IPA_TILES"); // a diagnostic subset: bits of the tiles to show
    if (only && !(strtoull(only,NULL,16) >> i & 1)) view.hidden = YES;
    view.frame = CGRectMake(3+64*(i%6),60+70*(i/6),60,60);
    [self.window.rootViewController.view addSubview:view];
    return view;
}
- (UILabel *)label:(NSString *)text color:(UIColor *)ink back:(UIColor *)back {
    UILabel *l = [UILabel new]; l.text = text; l.textColor = ink; l.backgroundColor = back; l.textAlignment = NSTextAlignmentCenter;
    l.font = [UIFont boldSystemFontOfSize:20];
    return (UILabel *)[self tile:l];
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.overrideUserInterfaceStyle = UIUserInterfaceStyleLight;
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = color(0xdde4ea);
    for (int kind=0; kind<9; ++kind) { // 0..8: image formats
        UIImage *image = [UIImage imageWithCGImage:picture(kind)];
        [self tile:[[UIImageView alloc] initWithImage:image]];
    }
    for (int kind=0; kind<3; ++kind) { // 9..11: tinted templates
        UIImage *image = [[UIImage imageWithCGImage:picture(kind == 2 ? 4 : kind)] imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
        UIImageView *v = [[UIImageView alloc] initWithImage:image]; v.tintColor = color(0x207040);
        [self tile:v];
    }
    [self label:@"搜索" color:UIColor.whiteColor back:color(0xff5000)]; // 12..17: text
    [self label:@"搜索" color:UIColor.whiteColor back:UIColor.clearColor].layer.backgroundColor = color(0xff5000).CGColor;
    [self label:@"搜索" color:UIColor.blackColor back:UIColor.clearColor];
    [self label:@"搜索" color:color(0xff5000) back:nil];
    [self label:@"😀搜" color:UIColor.blackColor back:nil];
    [self label:@"搜索" color:[UIColor colorWithDisplayP3Red:1 green:0 blue:0 alpha:1] back:nil];
    UIImageView *symbol = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"house.fill"]]; // 18
    symbol.tintColor = color(0x883311); symbol.contentMode = UIViewContentModeScaleAspectFit; [self tile:symbol];
    UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem]; [button setTitle:@"按钮" forState:UIControlStateNormal]; [self tile:button]; // 19
    UIButton *filled = [UIButton buttonWithType:UIButtonTypeCustom]; filled.backgroundColor = color(0xff5000); filled.layer.cornerRadius = 12; // 20
    [filled setTitle:@"搜索" forState:UIControlStateNormal]; [self tile:filled];
    UIView *stretched = [UIView new]; stretched.layer.contents = (__bridge id)picture(1); stretched.layer.contentsCenter = CGRectMake(.4,.4,.2,.2); // 21
    [self tile:stretched]; stretched.layer.contentsScale = 2;
    UIView *part = [UIView new]; part.layer.contents = (__bridge id)picture(1); part.layer.contentsRect = CGRectMake(.25,.25,.5,.5); [self tile:part]; // 22
    UIImageView *fit = [[UIImageView alloc] initWithImage:[UIImage imageWithCGImage:picture(0)]]; fit.contentMode = UIViewContentModeScaleAspectFill; // 23
    fit.clipsToBounds = YES; fit.layer.cornerRadius = 30; [self tile:fit];
    UISwitch *on = [UISwitch new]; on.on = YES; [self tile:on]; // 24
    UIProgressView *bar = [UIProgressView new]; bar.progress = .4; [self tile:bar];
    UIPageControl *pages = [UIPageControl new]; pages.numberOfPages = 3; pages.backgroundColor = UIColor.grayColor; [self tile:pages];
    UITextField *field = [UITextField new]; field.borderStyle = UITextBorderStyleRoundedRect; field.text = @"文字"; [self tile:field];
    UIVisualEffectView *blur = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleLight]]; [self tile:blur];
    CAGradientLayer *ramp = [CAGradientLayer layer]; ramp.colors = @[(id)UIColor.redColor.CGColor,(id)UIColor.blueColor.CGColor]; ramp.frame = CGRectMake(0,0,60,60); // 29
    UIView *gradient = [UIView new]; [gradient.layer addSublayer:ramp];
    CATextLayer *word = [CATextLayer layer]; word.string = @"CA"; word.fontSize = 30; word.frame = CGRectMake(0,10,60,40); word.contentsScale = 3; [gradient.layer addSublayer:word];
    [self tile:gradient];
    UIPageControl *wide = [UIPageControl new]; wide.numberOfPages = 4; wide.currentPage = 1; wide.backgroundColor = UIColor.grayColor; // 30
    [self tile:wide]; wide.frame = CGRectMake(3,410,200,40);
    for (int i=0; i<2; ++i) { // 31, 32: black and white icons
        [self tile:[[UIImageView alloc] initWithImage:[UIImage imageWithCGImage:grayAlpha(i ? 255 : 0,60)]]].frame = CGRectMake(210+64*i,410,60,60);
    }
    for (int i=0; i<6; ++i) { // 33..38: the same at 3x, as pixels, as a PNG file and prepared for display
        UIImage *icon = [UIImage imageWithCGImage:grayAlpha(i & 1 ? 255 : 0,156) scale:3 orientation:UIImageOrientationUp];
        if (i >= 2) icon = [UIImage imageWithData:UIImagePNGRepresentation(icon) scale:3];
        if (i >= 4) icon = [icon valueForKey:@"imageByPreparingForDisplay"]; // iOS 15
        UIImageView *v = [[UIImageView alloc] initWithImage:icon]; v.contentMode = UIViewContentModeScaleAspectFit;
        [self tile:v].frame = CGRectMake(3+64*i,480,60,60);
    }
    [self.window makeKeyAndVisible];
    printf("window contents %d tiles\n",_count);
    return YES;
}
@end
int main(int argc, char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(ContentsDelegate.class)); }
}
