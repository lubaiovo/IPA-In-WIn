static BOOL checkPhoto(CGImageRef image) {
#ifdef IPA_CAMERA_MAX
    const int w = 1280, h = 720;
#else
    const int w = 640, h = 480;
#endif
    if (!image || CGImageGetWidth(image) != w || CGImageGetHeight(image) != h) return NO;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(NULL, w, h, 8, w*4, space,
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (!context) return NO;
    CGContextDrawImage(context, CGRectMake(0, 0, w, h), image);
    const uint8_t *rgba = CGBitmapContextGetData(context);
    const int digits[] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717};
    int64_t n = 0;
    for (int i = 0; i < 10; i++) {
        int shape = 0;
        for (int y = 0; y < 5; y++)
            for (int x = 0; x < 3; x++)
                shape = 2*shape + (rgba[4*(w*((h-480)/2+396+12*y)+(w-640)/2+78+i*48+x*12)] > 128);
        int d = 0;
        while (d < 10 && digits[d] != shape) ++d;
        if (d == 10) { n = -1; break; }
        n = n*10 + d;
    }
    BOOL ok = n >= 0;
    const int masks[] = {2, 4, 1};
    for (int bar = 0; ok && bar < 8; ++bar) {
        int x = (bar*w/8 + w/16 + w - 2*(n%(w/2))) % w;
        for (int c = 0; c < 3; ++c)
            ok &= abs(rgba[4*(w*32+x)+c] - ((7-bar)&masks[c] ? 255 : 0)) < 48;
    }
    CGContextRelease(context);
    printf("camera photo frame=%lld bars=%d\n", n, ok);
    return ok;
}
