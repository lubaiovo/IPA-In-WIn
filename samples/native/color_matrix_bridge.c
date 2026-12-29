#include "../../native/guest/shim/metal_bridge.h"
#include "attached_abi.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned long long bridge(unsigned long long op, unsigned long long a,
                                  unsigned long long b) {
    register unsigned long long x0 __asm__("x0")=a, x1 __asm__("x1")=b, x2 __asm__("x2")=0;
    register unsigned long long x16 __asm__("x16")=op;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1),"r"(x2),"r"(x16) : "memory");
    return x0;
}
int main(int argc,char **argv) {
    const char *test=argc>1?argv[1]:"valid";
    const uint64_t abi = attached_abi();
    if (!abi || bridge(0,abi,0)!=abi) return 2;
    IPAFilteredOverlayLayer planes[128]={0};
    const unsigned char white[4]={255,255,255,255};
    for (unsigned i=0;i<128;++i) {
        IPAFilteredOverlayLayer *p=&planes[i];
        p->plane.bitmap=(IPAMetalOverlayBitmap){(uint64_t)white,1,1};
        p->plane.width=p->plane.height=1;
        p->saturation=1; p->backdrop=1;
        p->color_matrix[0]=p->color_matrix[5]=p->color_matrix[10]=1;
        p->color_matrix_mode=1;
    }
    unsigned count=1;
    if (!strcmp(test,"128")) count=128;
    else if (!strcmp(test,"zero")) count=0;
    else if (!strcmp(test,"129")) count=129;
    else if (!strcmp(test,"mode")) planes[0].color_matrix_mode=3;
    else if (!strcmp(test,"reserved")) planes[0].reserved=1;
    else if (!strcmp(test,"plain")) planes[0].backdrop=0;
    else if (!strcmp(test,"saturation")) planes[0].saturation=.5f;
    else if (!strcmp(test,"curve")) planes[0].curve_amount=1;
    else if (!strcmp(test,"brightness")) planes[0].brightness=1;
    else if (!strncmp(test,"nan",3)) planes[0].color_matrix[atoi(test+3)]=NAN;
    const uint64_t address=!strcmp(test,"address") ? 1 : (uint64_t)planes;
    unsigned long long result=bridge(IPAMetalFilteredOverlayLayers,address,count);
    if (strcmp(test,"valid") && strcmp(test,"128")) {
        fprintf(stderr,"FAIL invalid descriptor accepted %s result=%llu\n",test,result); return 3;
    }
    // The overlay operation is void, represented by a zero bridge result.
    if (result!=0) return 4;
    // Reuse the same slots without the matrix. Both mode and coefficients
    // must be overwritten even when the coverage bitmap is reused.
    for (unsigned i=0;i<count;++i) {
        planes[i].color_matrix_mode=0;
        memset(planes[i].color_matrix,0,sizeof planes[i].color_matrix);
        planes[i].plane.bitmap.bytes=0;
    }
    if (bridge(IPAMetalFilteredOverlayLayers,(uint64_t)planes,count)!=0) return 5;
    printf("PASS matrix bridge %s layout=%zu count=%u\n",test,sizeof planes[0],count);
    return 0;
}
