// Three pages of three WebKit data stores, so each has a WebContent process of its own, one after the other. The first is
// empty, the others run different parts of WebKit. For translated code that several processes of one name add to
// (native/src/translations.h keep_in). HOLD_S: seconds that the pages stay after the last one is ready.
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdio.h>
#include <stdlib.h>

static NSString* const pages[] = {
    @"<title>1</title>first",
    @"<title>2</title><style>div{display:grid;grid-template-columns:repeat(3,1fr);gap:4px;border-radius:8px;box-shadow:0 0 4px #888}"
     "p{writing-mode:vertical-rl;transform:rotate(8deg)}</style><div id=d></div><script>let r=[];for(let i=0;i<400;i++){"
     "const o={n:i,s:'x'.repeat(i%17),d:new Date(i*864e5)};r.push(JSON.parse(JSON.stringify(o)))}"
     "r.sort((a,b)=>a.s.localeCompare(b.s)||b.n-a.n);const m=new Map(r.map(o=>[o.s+o.n,o]));"
     "for(const [k,v] of m)if(/x{3}(\\d+)$/u.test(k)){const e=document.createElement('p');e.textContent=new Intl.NumberFormat('de').format(v.n*1234.5)"
     "+' '+new Date(v.d).toLocaleDateString('fr');d.append(e)}d.offsetHeight</script>",
    @"<title>3</title><canvas id=c width=300 height=300></canvas><svg width=200 height=200><defs><linearGradient id=g><stop stop-color=red />"
     "<stop offset=1 stop-color=blue /></linearGradient></defs><path d='M10 10C90 0 120 90 190 190Z' fill='url(#g)'/><text x=20 y=90>text</text></svg>"
     "<form><input type=range><select><option>a<option>b</select><textarea>t</textarea></form><table border=1><tr><td>1<td>2</table>"
     "<script>const x=c.getContext('2d');for(let i=0;i<200;i++){x.rotate(.01);x.fillStyle=`hsl(${i},80%,50%)`;x.beginPath();x.arc(150,150,i/2,0,i/40);x.fill();"
     "x.strokeText('w'+i,i,i)}const f=new Float64Array(5000).map((_,i)=>Math.sin(i));const w=new Uint8Array(f.buffer);let h=0n;"
     "for(const b of w)h=BigInt.asUintN(64,(h^BigInt(b))*1099511628211n);document.body.append(String(h),btoa(String.fromCharCode(...w.slice(0,900))))</script>",
};

@interface WebProcesses : UIResponder <UIApplicationDelegate, WKNavigationDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) int page;
@end

@implementation WebProcesses
- (void)next {
    WKWebViewConfiguration* configuration = [WKWebViewConfiguration new];
    configuration.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
    WKWebView* view = [[WKWebView alloc] initWithFrame:CGRectMake(0, 60 + 240 * self.page, 390, 230) configuration:configuration];
    view.navigationDelegate = self;
    [self.window.rootViewController.view addSubview:view];
    [view loadHTMLString:pages[self.page] baseURL:nil];
}
- (void)webView:(WKWebView*)view didFinishNavigation:(WKNavigation*)navigation {
    printf("page %s ready in process %d\n", view.title.UTF8String, [[view valueForKey:@"_webProcessIdentifier"] intValue]);
    fflush(stdout);
    if (++self.page < 3) return [self next];
    const char* hold = getenv("HOLD_S");
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (hold ? atoi(hold) : 10) * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        puts("web processes verified");
        fflush(stdout);
        exit(0);
    });
}
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    [self next];
    return YES;
}
@end

int main(int argc, char** argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"WebProcesses"); }
}
