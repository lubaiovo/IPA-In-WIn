// 网页里的画布：2D、WebGL 1 和 WebGL 2。由 WebKit 的 GPU 进程（ANGLE）经 Metal 画出；
// 页面自己读回像素核对，最后截图看画布有没有合成到页面上。
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdio.h>
#include <stdlib.h>

static NSString *const page = @""
"<!doctype html><meta name='viewport' content='width=device-width,initial-scale=1'>"
"<style>body{margin:0;background:#fff}canvas{position:fixed;left:0;width:100vw;height:20vh}</style>"
"<canvas id=flat width=256 height=128 style='top:0'></canvas>"
"<canvas id=gl1 width=256 height=128 style='top:20vh'></canvas>"
"<canvas id=gl2 width=256 height=128 style='top:40vh'></canvas>"
"<script>\n"
"const say=(m)=>window.webkit.messageHandlers.gl.postMessage(m);\n"
"let bad=0;\n"
"const near=(a,b,d=2)=>a.length>=b.length&&b.every((v,i)=>Math.abs(v-a[i])<=d);\n"
"const check=(name,got,want,d)=>{const ok=near(got,want,d);if(!ok)bad++;say((ok?'ok ':'FAIL ')+name+(ok?'':' '+Array.from(got).slice(0,8)+' want '+want));};\n"
"window.onerror=(m,s,l)=>{bad++;say('FAIL script '+m+' line '+l);};\n"
"function program(gl,vs,fs,prepare){const p=gl.createProgram();for(const [t,s] of [[gl.VERTEX_SHADER,vs],[gl.FRAGMENT_SHADER,fs]]){\n"
" const o=gl.createShader(t);gl.shaderSource(o,s);gl.compileShader(o);if(!gl.getShaderParameter(o,gl.COMPILE_STATUS))throw Error(gl.getShaderInfoLog(o));gl.attachShader(p,o);}\n"
" if(prepare)prepare(p);gl.linkProgram(p);if(!gl.getProgramParameter(p,gl.LINK_STATUS))throw Error(gl.getProgramInfoLog(p));return p;}\n"
"const timed=async(name,f)=>{const b=performance.now();await frames(60,f);say(name+' 60 frames '+Math.round(performance.now()-b)+' ms');};\n"
"const at=(gl,x,y)=>{const b=new Uint8Array(4);gl.readPixels(x,y,1,1,gl.RGBA,gl.UNSIGNED_BYTE,b);return b;};\n"
"const frames=(n,f)=>new Promise(r=>{let k=0;const s=()=>{f(k);++k<n?requestAnimationFrame(s):r();};requestAnimationFrame(s);});\n"
"async function flat(){const c=document.getElementById('flat').getContext('2d');const g=c.createLinearGradient(0,0,256,0);\n"
" g.addColorStop(0,'#000');g.addColorStop(1,'#fff');c.fillStyle=g;c.fillRect(0,0,256,64);c.fillStyle='#2060a0';c.fillRect(0,64,256,64);\n"
" c.globalAlpha=.5;c.fillStyle='#fff';c.fillRect(128,64,128,64);\n"
" check('canvas 2d fill',c.getImageData(20,100,1,1).data,[32,96,160,255]);check('canvas 2d blend',c.getImageData(200,100,1,1).data,[143,175,207,255]);\n"
" check('canvas 2d gradient',c.getImageData(128,20,1,1).data,[128,128,128,255],3);}\n"
"async function one(){const e=document.getElementById('gl1');const gl=e.getContext('webgl');if(!gl)throw Error('no webgl');\n"
" say('webgl '+gl.getParameter(gl.VERSION)+' / '+gl.getParameter(gl.RENDERER)+' / '+gl.getSupportedExtensions().length+' extensions');\n"
" gl.clearColor(.25,.5,.75,1);gl.clear(gl.COLOR_BUFFER_BIT);check('webgl clear',at(gl,5,5),[64,128,191,255]);\n"
" const p=program(gl,'attribute vec2 a;varying vec2 v;uniform float s;void main(){v=a*.5+.5;gl_Position=vec4(a*s,0.,1.);}',\n"
"  'precision mediump float;varying vec2 v;uniform sampler2D t;void main(){gl_FragColor=texture2D(t,v);}');\n"
" gl.useProgram(p);const b=gl.createBuffer();gl.bindBuffer(gl.ARRAY_BUFFER,b);gl.bufferData(gl.ARRAY_BUFFER,new Float32Array([-1,-1,1,-1,-1,1,1,1]),gl.STATIC_DRAW);\n"
" const i=gl.createBuffer();gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER,i);gl.bufferData(gl.ELEMENT_ARRAY_BUFFER,new Uint8Array([0,1,2,2,1,3]),gl.STATIC_DRAW);\n"
" gl.enableVertexAttribArray(0);gl.bindAttribLocation(p,0,'a');gl.vertexAttribPointer(gl.getAttribLocation(p,'a'),2,gl.FLOAT,false,0,0);\n"
" const t=gl.createTexture();gl.bindTexture(gl.TEXTURE_2D,t);gl.texImage2D(gl.TEXTURE_2D,0,gl.RGBA,2,2,0,gl.RGBA,gl.UNSIGNED_BYTE,new Uint8Array([200,0,0,255,0,200,0,255,0,0,200,255,200,200,0,255]));\n"
" gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_MIN_FILTER,gl.NEAREST);gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_MAG_FILTER,gl.NEAREST);\n"
" const s=gl.getUniformLocation(p,'s');gl.uniform1f(s,1);gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);\n"
" check('webgl texture lower left',at(gl,10,10),[200,0,0,255]);check('webgl texture upper right',at(gl,250,120),[200,200,0,255]);\n"
" gl.enable(gl.BLEND);gl.blendFunc(gl.CONSTANT_ALPHA,gl.ONE_MINUS_CONSTANT_ALPHA);gl.blendColor(0,0,0,.5);gl.clear(gl.COLOR_BUFFER_BIT);gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);\n"
" check('webgl blend',at(gl,10,10),[132,64,96,255],3);gl.disable(gl.BLEND);\n"
" const f=gl.createFramebuffer(),r=gl.createTexture();gl.bindTexture(gl.TEXTURE_2D,r);gl.texImage2D(gl.TEXTURE_2D,0,gl.RGBA,64,64,0,gl.RGBA,gl.UNSIGNED_BYTE,null);\n"
" gl.texParameteri(gl.TEXTURE_2D,gl.TEXTURE_MIN_FILTER,gl.LINEAR);const d=gl.createRenderbuffer();gl.bindRenderbuffer(gl.RENDERBUFFER,d);gl.renderbufferStorage(gl.RENDERBUFFER,gl.DEPTH_STENCIL,64,64);\n"
" gl.bindFramebuffer(gl.FRAMEBUFFER,f);gl.framebufferTexture2D(gl.FRAMEBUFFER,gl.COLOR_ATTACHMENT0,gl.TEXTURE_2D,r,0);gl.framebufferRenderbuffer(gl.FRAMEBUFFER,gl.DEPTH_STENCIL_ATTACHMENT,gl.RENDERBUFFER,d);\n"
" if(gl.checkFramebufferStatus(gl.FRAMEBUFFER)!==gl.FRAMEBUFFER_COMPLETE)throw Error('framebuffer');gl.viewport(0,0,64,64);gl.enable(gl.DEPTH_TEST);gl.depthFunc(gl.GREATER);\n"
" gl.clearDepth(.9);gl.clearColor(0,0,1,1);gl.clear(gl.COLOR_BUFFER_BIT|gl.DEPTH_BUFFER_BIT);gl.bindTexture(gl.TEXTURE_2D,t);gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);\n"
" check('webgl depth test',at(gl,10,10),[0,0,255,255]);gl.depthFunc(gl.LESS);gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);check('webgl framebuffer',at(gl,10,50),[0,0,200,255]);\n"
" gl.bindTexture(gl.TEXTURE_2D,r);gl.generateMipmap(gl.TEXTURE_2D);gl.disable(gl.DEPTH_TEST);gl.bindFramebuffer(gl.FRAMEBUFFER,null);gl.viewport(0,0,256,128);\n"
" gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);check('webgl drawn texture',at(gl,10,120),[0,0,200,255]);\n"
" gl.bindTexture(gl.TEXTURE_2D,t);gl.texImage2D(gl.TEXTURE_2D,0,gl.RGBA,gl.RGBA,gl.UNSIGNED_BYTE,document.getElementById('flat'));gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);\n"
" check('webgl texture from a 2d canvas',at(gl,20,100),[32,96,160,255]);\n"
" await timed('empty',()=>{});await timed('webgl',(k)=>{gl.clearColor(k/60,0,1-k/60,1);gl.clear(gl.COLOR_BUFFER_BIT);gl.uniform1f(s,.5+k/200);gl.drawElements(gl.TRIANGLES,6,gl.UNSIGNED_BYTE,0);});\n"
" gl.clearColor(.8,.2,.4,1);gl.clear(gl.COLOR_BUFFER_BIT);const u=e.toDataURL();check('webgl toDataURL',[u.length>200?1:0],[1],0);\n"
" await frames(2,()=>{gl.clear(gl.COLOR_BUFFER_BIT);});check('webgl error',[gl.getError()],[0],0);}\n"
"async function two(){const e=document.getElementById('gl2');const gl=e.getContext('webgl2',{antialias:true,preserveDrawingBuffer:true});if(!gl)throw Error('no webgl2');\n"
" say('webgl2 '+gl.getParameter(gl.VERSION)+' / '+gl.getSupportedExtensions().length+' extensions / max samples '+gl.getParameter(gl.MAX_SAMPLES));\n"
" const p=program(gl,'#version 300 es\\nlayout(location=0) in vec2 a;layout(location=1) in vec2 o;flat out int n;uniform U{vec4 tint;vec4 k[2];};void main(){n=gl_InstanceID;gl_Position=vec4(a*.25+o,0,1);}',\n"
"  '#version 300 es\\nprecision highp float;precision highp sampler3D;flat in int n;uniform U{vec4 tint;vec4 k[2];};uniform sampler3D t;layout(location=0) out vec4 c;layout(location=1) out uvec4 i;void main(){c=tint*k[n]+texture(t,vec3(.5,.5,.75));i=uvec4(n+1,7,8,9);}');\n"
" gl.useProgram(p);const v=gl.createVertexArray();gl.bindVertexArray(v);const b=gl.createBuffer();gl.bindBuffer(gl.ARRAY_BUFFER,b);\n"
" gl.bufferData(gl.ARRAY_BUFFER,new Float32Array([-1,-1,1,-1,-1,1,1,1,-.5,0,.5,0]),gl.STATIC_DRAW);gl.enableVertexAttribArray(0);gl.vertexAttribPointer(0,2,gl.FLOAT,false,0,0);\n"
" gl.enableVertexAttribArray(1);gl.vertexAttribPointer(1,2,gl.FLOAT,false,0,32);gl.vertexAttribDivisor(1,1);\n"
" const u=gl.createBuffer();gl.bindBufferBase(gl.UNIFORM_BUFFER,0,u);gl.bufferData(gl.UNIFORM_BUFFER,new Float32Array([1,1,1,1,.2,.4,.6,1,.6,.4,.2,1]),gl.DYNAMIC_DRAW);gl.uniformBlockBinding(p,gl.getUniformBlockIndex(p,'U'),0);\n"
" const t=gl.createTexture();gl.bindTexture(gl.TEXTURE_3D,t);gl.texImage3D(gl.TEXTURE_3D,0,gl.RGBA8,1,1,2,0,gl.RGBA,gl.UNSIGNED_BYTE,new Uint8Array([255,255,255,0,51,0,0,0]));\n"
" gl.texParameteri(gl.TEXTURE_3D,gl.TEXTURE_MIN_FILTER,gl.NEAREST);gl.texParameteri(gl.TEXTURE_3D,gl.TEXTURE_MAG_FILTER,gl.NEAREST);\n"
" const f=gl.createFramebuffer();gl.bindFramebuffer(gl.FRAMEBUFFER,f);const tex=(k,format)=>{const x=gl.createTexture();gl.bindTexture(gl.TEXTURE_2D,x);gl.texStorage2D(gl.TEXTURE_2D,1,format,64,64);gl.framebufferTexture2D(gl.FRAMEBUFFER,gl.COLOR_ATTACHMENT0+k,gl.TEXTURE_2D,x,0);};\n"
" tex(0,gl.RGBA16F);tex(1,gl.RGBA8UI);gl.drawBuffers([gl.COLOR_ATTACHMENT0,gl.COLOR_ATTACHMENT1]);\n"
" const half=!!gl.getExtension('EXT_color_buffer_float')||!!gl.getExtension('EXT_color_buffer_half_float');say('webgl2 float targets '+half);\n"
" if(gl.checkFramebufferStatus(gl.FRAMEBUFFER)!==gl.FRAMEBUFFER_COMPLETE)throw Error('framebuffer 2');gl.viewport(0,0,64,64);\n"
" gl.clearBufferfv(gl.COLOR,0,[0,0,0,0]);gl.clearBufferuiv(gl.COLOR,1,[0,0,0,0]);gl.drawArraysInstanced(gl.TRIANGLE_STRIP,0,4,2);\n"
" const x=new Float32Array(4);gl.readBuffer(gl.COLOR_ATTACHMENT0);gl.readPixels(16,32,1,1,gl.RGBA,gl.FLOAT,x);check('webgl2 uniform block, instance, 3d texture',x.map(q=>q*100),[40,40,60,100],1);\n"
" const n=new Uint32Array(4);gl.readBuffer(gl.COLOR_ATTACHMENT1);gl.readPixels(48,32,1,1,gl.RGBA_INTEGER,gl.UNSIGNED_INT,n);check('webgl2 integer target',n,[2,7,8,9],0);\n"
" gl.bindFramebuffer(gl.FRAMEBUFFER,null);gl.viewport(0,0,256,128);\n"
" const m=program(gl,'#version 300 es\\nin vec2 a;out vec4 w;void main(){w=vec4(a*2.,a.x+a.y,1.);gl_Position=vec4(a,0,1);}','#version 300 es\\nprecision mediump float;out vec4 c;void main(){c=vec4(0,.6,.3,1);}',(q)=>gl.transformFeedbackVaryings(q,['w'],gl.INTERLEAVED_ATTRIBS));\n"
" gl.useProgram(m);const w=gl.createBuffer();gl.bindBuffer(gl.TRANSFORM_FEEDBACK_BUFFER,w);gl.bufferData(gl.TRANSFORM_FEEDBACK_BUFFER,64,gl.DYNAMIC_READ);const tf=gl.createTransformFeedback();gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK,tf);gl.bindBufferBase(gl.TRANSFORM_FEEDBACK_BUFFER,0,w);\n"
" const plain=gl.createVertexArray();gl.bindVertexArray(plain);gl.bindBuffer(gl.ARRAY_BUFFER,b);const l=gl.getAttribLocation(m,'a');gl.enableVertexAttribArray(l);gl.vertexAttribPointer(l,2,gl.FLOAT,false,0,0);\n"
" gl.bindBuffer(gl.ARRAY_BUFFER,null);gl.enable(gl.RASTERIZER_DISCARD);gl.beginTransformFeedback(gl.POINTS);gl.drawArrays(gl.POINTS,0,4);gl.endTransformFeedback();gl.disable(gl.RASTERIZER_DISCARD);gl.bindTransformFeedback(gl.TRANSFORM_FEEDBACK,null);\n"
" const sync=gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE,0);gl.flush();let waited=0;while(gl.clientWaitSync(sync,0,0)===gl.TIMEOUT_EXPIRED&&waited++<200)await new Promise(r=>setTimeout(r,5));check('webgl2 fence',[waited<200?1:0],[1],0);\n"
" gl.bindBuffer(gl.COPY_READ_BUFFER,w);const z=new Float32Array(16);gl.getBufferSubData(gl.COPY_READ_BUFFER,0,z);check('webgl2 transform feedback',z,[-2,-2,-2,1,2,-2,0,1],0);\n"
" gl.clearColor(0,0,0,1);gl.clear(gl.COLOR_BUFFER_BIT);gl.drawArrays(gl.TRIANGLE_STRIP,0,4);check('webgl2 multisampled canvas',at(gl,100,60),[0,153,77,255]);\n"
" const q=gl.createQuery();gl.beginQuery(gl.ANY_SAMPLES_PASSED,q);gl.drawArrays(gl.TRIANGLE_STRIP,0,4);gl.endQuery(gl.ANY_SAMPLES_PASSED);waited=0;while(!gl.getQueryParameter(q,gl.QUERY_RESULT_AVAILABLE)&&waited++<200)await new Promise(r=>setTimeout(r,5));\n"
" check('webgl2 occlusion query',[gl.getQueryParameter(q,gl.QUERY_RESULT)?1:0],[1],0);\n"
" const levels=(kind,type,size)=>{const k=program(gl,'#version 300 es\\nin vec2 a;void main(){gl_Position=vec4(a,0,1);}','#version 300 es\\nprecision highp float;precision highp sampler3D;uniform '+type+' s;uniform vec4 d;out vec4 c;void main(){c=textureLod(s,d.xyz,d.w);}',(o)=>gl.bindAttribLocation(o,l,'a'));\n"
"  gl.useProgram(k);gl.bindTexture(kind,gl.createTexture());gl.texParameteri(kind,gl.TEXTURE_MIN_FILTER,gl.NEAREST_MIPMAP_NEAREST);gl.texParameteri(kind,gl.TEXTURE_MAG_FILTER,gl.NEAREST);const d=gl.getUniformLocation(k,'d');\n"
"  return (x,y,z,lod)=>{gl.uniform4f(d,x,y,z,lod);gl.drawArrays(gl.TRIANGLE_STRIP,0,4);return at(gl,100,60);};};\n"
" const cube=levels(gl.TEXTURE_CUBE_MAP,'samplerCube');\n"
" for(let i=0;i<6;i++){const y=new Uint8Array(256);for(let j=0;j<64;j++)y.set([j%8<4?40:200,i*40,j<32?20:100,255],j*4);gl.texImage2D(gl.TEXTURE_CUBE_MAP_POSITIVE_X+i,0,gl.RGBA,8,8,0,gl.RGBA,gl.UNSIGNED_BYTE,y);}\n"
" gl.generateMipmap(gl.TEXTURE_CUBE_MAP);const way=[(u,v)=>[1,-v,-u],(u,v)=>[-1,-v,u],(u,v)=>[u,1,v],(u,v)=>[u,-1,-v],(u,v)=>[u,-v,1],(u,v)=>[-u,-v,-1]];\n"
" for(const lod of [1,2,3]){const got=[],want=[];for(let i=0;i<6;i++){got.push(...cube(...way[i](-.5,.5),lod));want.push(...(lod<3?[40,i*40,100,255]:[120,i*40,60,255]));}check('webgl2 cube mipmap level '+lod,got,want);}\n"
" const solid=levels(gl.TEXTURE_3D,'sampler3D');const y=new Uint8Array(2048);for(let j=0;j<512;j++)y.set([j%8<4?40:200,j%64<32?20:100,j<256?60:180,255],j*4);\n"
" gl.texImage3D(gl.TEXTURE_3D,0,gl.RGBA8,8,8,8,0,gl.RGBA,gl.UNSIGNED_BYTE,y);gl.generateMipmap(gl.TEXTURE_3D);\n"
" for(const lod of [1,2,3])check('webgl2 3d mipmap level '+lod,solid(.25,.75,.75,lod),lod<3?[40,100,180,255]:[120,60,120,255]);\n"
" gl.useProgram(m);gl.drawArrays(gl.TRIANGLE_STRIP,0,4);check('webgl2 error',[gl.getError()],[0],0);}\n"
"(async()=>{for(const f of [flat,one,two]){try{await f();}catch(e){bad++;say('FAIL '+f.name+' '+e.message);}}await new Promise(r=>setTimeout(r,300));say('done '+bad);})();\n"
"</script>";

@interface GLApp : UIResponder <UIApplicationDelegate, WKScriptMessageHandler, WKNavigationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) WKWebView *web;
@end
@implementation GLApp {
    unsigned _ticks;
}
- (void)tick:(CADisplayLink *)link { ++_ticks; }
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
    [configuration.userContentController addScriptMessageHandler:self name:@"gl"];
    self.web = [[WKWebView alloc] initWithFrame:controller.view.bounds configuration:configuration];
    self.web.navigationDelegate = self;
    [controller.view addSubview:self.web];
    [self.web loadHTMLString:page baseURL:nil];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)web { puts("FAIL web content process ended"); fflush(stdout); exit(3); }
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    NSString *text = [message.body description];
    printf("%s [%u ticks]\n", text.UTF8String, _ticks);
    fflush(stdout);
    if (![text hasPrefix:@"done "]) return;
    const int bad = [text substringFromIndex:5].intValue;
    [self.web takeSnapshotWithConfiguration:nil completionHandler:^(UIImage *image, NSError *error) {
        // 三张画布在页面上的位置：左下角一带。
        const double heights[] = {0.18, 0.30, 0.50};
        const char *names[] = {"2d", "webgl", "webgl2"};
        const uint8_t wanted[][3] = {{32, 96, 160}, {204, 51, 102}, {0, 153, 77}};
        int wrong = 0;
        for (int k = 0; k < 3; ++k) {
            const size_t width = CGImageGetWidth(image.CGImage), height = CGImageGetHeight(image.CGImage);
            uint8_t rgba[4] = {0};
            CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef context = CGBitmapContextCreate(rgba, 1, 1, 8, 4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
            CGImageRef pixel = CGImageCreateWithImageInRect(image.CGImage, CGRectMake(width / 4, (size_t)(height * heights[k]), 1, 1));
            if (pixel) CGContextDrawImage(context, CGRectMake(0, 0, 1, 1), pixel);
            BOOL ok = pixel != NULL;
            for (int c = 0; c < 3; ++c) ok &= abs(rgba[c] - wanted[k][c]) <= 4;
            printf("%s %s canvas on the page RGBA=%u,%u,%u,%u\n", ok ? "ok" : "FAIL", names[k], rgba[0], rgba[1], rgba[2], rgba[3]);
            wrong += !ok;
            CGImageRelease(pixel); CGContextRelease(context); CGColorSpaceRelease(space);
        }
        printf("web gl %s\n", bad || wrong ? "FAILED" : "passed");
        fflush(stdout);
        exit(bad || wrong ? 1 : 0);
    }];
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(GLApp.class)); }
}
