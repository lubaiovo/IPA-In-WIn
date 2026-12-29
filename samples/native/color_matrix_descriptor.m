#import "../../native/guest/shim/backdrop_matrix.h"
#include <stdio.h>
#include <stdlib.h>

// A controlled KVC source tests malformed values that CAFilter may coerce.
@interface MatrixDescriptorFixture : NSObject
@property(nonatomic,strong) NSString *type;
@property(nonatomic,strong) id inputColorMatrix;
@property(nonatomic,strong) id inputPremultipliedValues;
@property(nonatomic,strong) id inputRadius;
@property(nonatomic,strong) id inputAmount;
@property(nonatomic,strong) id inputNormalizeEdges;
@property(nonatomic) BOOL enabled;
@property(nonatomic) BOOL throwOnRead;
- (BOOL)isEnabled;
@end
@implementation MatrixDescriptorFixture
- (BOOL)isEnabled { return self.enabled; }
- (id)valueForKey:(NSString *)key {
    if (self.throwOnRead && [key isEqual:@"inputColorMatrix"])
        [NSException raise:@"MatrixReadFailure" format:@"fixture"];
    return [super valueForKey:key];
}
@end

static unsigned checks;
static void require(BOOL value, const char *label) {
    if (!value) { fprintf(stderr,"FAIL matrix descriptor %s\n",label); exit(1); }
    ++checks;
}
static MatrixDescriptorFixture *fixture(NSString *type) {
    MatrixDescriptorFixture *f = [MatrixDescriptorFixture new];
    f.type = type; f.enabled = YES;
    return f;
}
static NSValue *box(float m[20]) {
    return [NSValue valueWithBytes:m objCType:"{CAColorMatrix=ffffffffffffffffffff}"];
}
static int describe(NSArray *filters, IPABackdropMatrixDescription *out) {
    const char *reason = NULL;
    int result = ipa_describe_backdrop_matrix(filters,out,&reason);
    require(reason != NULL,"reason present");
    return result;
}
int main(void) {
    @autoreleasepool {
        IPABackdropMatrixDescription d;
        MatrixDescriptorFixture *m = fixture(@"colorMatrix"), *b = fixture(@"gaussianBlur");
        require(describe(@[],&d)==0,"empty");
        require(describe(@[b],&d)==0,"legacy blur unchanged");
        require(describe(@[m],&d)==1,"nil is identity");
        for (unsigned i=0;i<12;++i) require(d.rows[i] == (float)(i==0 || i==5 || i==10),"identity rows");
        float values[20] = { .5f,.25f,.125f,0,.03125f, .125f,.5f,.25f,0,.0625f,
                            .25f,.125f,.5f,0,.09375f, 0,0,0,1,0 };
        m.inputColorMatrix=box(values);
        for (id flag in @[@NO,@YES,@2]) {
            m.inputPremultipliedValues=flag;
            require(describe(@[m],&d)==1,"alpha identity supports either flag");
            for (unsigned r=0;r<3;++r) for (unsigned c=0;c<4;++c)
                require(d.rows[r*4+c]==values[r*5+(c==3?4:c)],"all rows and bias");
        }
        m.inputPremultipliedValues=nil;
        b.inputRadius=@4; b.inputNormalizeEdges=@YES;
        require(describe(@[b,m],&d)==1 && d.radius==4 && d.normalize,"blur then matrix");
        require(describe(@[m,b],&d)==-1,"matrix before blur");
        require(describe(@[b,b,m],&d)==-1,"repeated blur");
        require(describe(@[m,m],&d)==-1,"repeated matrix");
        for (NSString *type in @[@"colorSaturate",@"colorBrightness",@"luminanceCurveMap",@"unknown"]) {
            MatrixDescriptorFixture *other=fixture(type);
            require(describe(@[other,m],&d)==([type isEqual:@"colorSaturate"] ? 1 : -1),"only saturation before");
            require(describe(@[m,other],&d)==-1,"mixed after");
            other.enabled=NO;
            require(describe(@[other,m],&d)==1,"disabled ignored");
        }
        // The dark keyboard: blur, saturation, then a matrix that changes alpha.
        MatrixDescriptorFixture *s=fixture(@"colorSaturate");
        s.inputAmount=@2;
        require(describe(@[b,s,m],&d)==1 && d.radius==4,"blur, saturation, matrix");
        const float weight[3]={.2126f,.7152f,.0722f};
        for (unsigned r=0;r<3;++r) {
            const float *in=values+r*5;
            for (unsigned c=0;c<3;++c)
                require(fabsf(d.rows[r*4+c]-(2*in[c]-weight[c]*(in[0]+in[1]+in[2])))<1e-6f,"saturation in the rows");
            require(d.rows[r*4+3]==in[4],"saturation leaves the bias");
        }
        require(describe(@[s,b,m],&d)==-1,"saturation before blur");
        s.inputAmount=@"2"; require(describe(@[s,m],&d)==-1,"invalid saturation");
        s.inputAmount=@(NAN); require(describe(@[s,m],&d)==-1,"nonfinite saturation");
        values[18]=.25f; values[19]=.75f; m.inputColorMatrix=box(values);
        require(describe(@[m],&d)==2 && d.alpha[0]==.25f && d.alpha[1]==.75f,"alpha scale and bias");
        m.inputPremultipliedValues=@YES;
        require(describe(@[m],&d)==-1,"premultiplied alpha form");
        m.inputPremultipliedValues=nil;
        values[18]=1; values[19]=0; m.inputColorMatrix=box(values);
        for (NSNumber *index in @[@3,@8,@13,@15,@16,@17]) {
            unsigned i=index.unsignedIntValue;
            float old=values[i]; values[i]=old+.125f; m.inputColorMatrix=box(values);
            require(describe(@[m],&d)==-1,"all alpha conditions"); values[i]=old;
        }
        for (unsigned i=0;i<20;++i) {
            float old=values[i]; values[i]=i%2 ? INFINITY : NAN; m.inputColorMatrix=box(values);
            require(describe(@[m],&d)==-1,"all nonfinite elements"); values[i]=old;
        }
        values[3]=-0.f; m.inputColorMatrix=box(values);
        require(describe(@[m],&d)==1,"negative zero");
        for (id invalid in @[@2,@"bad",[NSValue valueWithBytes:values objCType:"{Wrong=ffffffffffffffffffff}"],
                             [NSValue valueWithBytes:values objCType:"{CAColorMatrix=ffff}"]]) {
            m.inputColorMatrix=invalid; require(describe(@[m],&d)==-1,"invalid encoding or object");
        }
        m.inputColorMatrix=box(values);
        for (id invalid in @[@"yes",@(NAN),@(INFINITY)]) {
            m.inputPremultipliedValues=invalid; require(describe(@[m],&d)==-1,"invalid flag");
        }
        m.inputPremultipliedValues=nil;
        for (id invalid in @[@(-1),@(NAN),@(INFINITY),@"4"]) {
            b.inputRadius=invalid; require(describe(@[b,m],&d)==-1,"invalid radius");
        }
        m.throwOnRead=YES; require(describe(@[m],&d)==-1,"exception retained as unsupported");
        m.enabled=NO; require(describe(@[b,m],&d)==0,"disabled bad matrix leaves legacy");
        id real=((id (*)(id,SEL,id))objc_msgSend)(NSClassFromString(@"CAFilter"),NSSelectorFromString(@"filterWithType:"),@"colorMatrix");
        require(real != nil && describe(@[real],&d)==1,"real CAFilter default");
        [real setValue:box(values) forKey:@"inputColorMatrix"];
        require(describe(@[real],&d)==1,"real CAFilter NSValue");
        printf("PASS colorMatrix descriptor %u checks\n",checks);
    }
    return 0;
}
