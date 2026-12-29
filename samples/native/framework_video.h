// Offline VideoToolbox / AVFoundation round trips for the video survey.
#import <VideoToolbox/VideoToolbox.h>

enum { BarFrames = 60 };
static int BarWidth = 192, BarHeight = 128;
static const uint8_t bars[8][3] = {
    {235,128,128}, {210,16,146}, {170,166,16}, {145,54,34},
    {106,202,222}, {81,90,240}, {41,240,110}, {16,128,128}
};

static CMTime frameTime(int i) { return CMTimeMake(13 + 2*i, 60); }

static uint8_t barValue(int i, int plane, int x, int y) {
    int column = ((x / (BarWidth / 8)) + i / 6) % 8;
    if ((plane ? y*2 : y) < 16) column = i % 8;
    return bars[column][plane ? 1 + (x&1) : 0];
}

static CVPixelBufferRef barImage(OSType type, int i) {
    CVPixelBufferRef image = NULL;
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    CVReturn rc = CVPixelBufferCreate(NULL, BarWidth, BarHeight, type, (__bridge CFDictionaryRef)attrs, &image);
    if (rc || !image) return NULL;
    CVPixelBufferLockBaseAddress(image, 0);
    for (int plane = 0; plane < 2; ++plane) {
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        for (int y = 0; y < (BarHeight >> plane); ++y)
            for (int x = 0; x < BarWidth; ++x) {
                int v = barValue(i, plane, x, y);
                if (type == '420f') v = (v-16)*255/(plane ? 224 : 219);
                base[y*pitch+x] = v;
            }
    }
    CVPixelBufferUnlockBaseAddress(image, 0);
    return image;
}

typedef struct {
    CMSampleBufferRef samples[BarFrames];
    int encoded, decoded, errors;
    OSStatus failure;
    double minimum;
} RoundTrip;

static void compressed(void *opaque, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    RoundTrip *result = opaque;
    int i = (int)(intptr_t)source - 1;
    if (status || !sample || i < 0 || i >= BarFrames || result->samples[i]) {
        result->failure = status;
        printf("compression callback %d status=%d flags=%u\n", i, (int)status, (unsigned)flags);
        result->errors++;
        return;
    }
    result->samples[i] = (CMSampleBufferRef)CFRetain(sample);
    result->encoded++;
}

static void decompressed(void *opaque, void *source, OSStatus status, VTDecodeInfoFlags flags,
                         CVImageBufferRef image, CMTime pts, CMTime duration) {
    RoundTrip *result = opaque;
    int i = (int)(intptr_t)source - 1;
    if (status || !image || i != result->decoded || CMTimeCompare(pts, frameTime(i)) ||
        CVPixelBufferGetWidth(image) != BarWidth || CVPixelBufferGetHeight(image) != BarHeight ||
        CVPixelBufferGetPixelFormatType(image) != '420v') {
        printf("decompression callback %d status=%d pts=%lld/%d\n", i, (int)status, pts.value, pts.timescale);
        result->errors++;
        return;
    }
    result->decoded++;
    uint64_t error = 0;
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    for (int plane = 0; plane < 2; ++plane) {
        const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        for (int y = 0; y < (BarHeight >> plane); ++y)
            for (int x = 0; x < BarWidth; ++x) {
                int d = (int)base[y*pitch+x] - barValue(i, plane, x, y);
                error += d*d;
            }
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    double psnr = error ? 10 * log10(255.0*255*BarWidth*BarHeight*1.5/error) : 100;
    printf("bar %d pts=%lld/%d psnr=%.2f\n", i, pts.value, pts.timescale, psnr);
    result->minimum = MIN(psnr, result->minimum);
    if (psnr < 32) result->errors++;
}

static void releaseSamples(RoundTrip *r) {
    for (int i = 0; i < BarFrames; ++i) if (r->samples[i]) CFRelease(r->samples[i]);
}

static OSStatus makeEncoder(VTCompressionSessionRef *session, RoundTrip *r, int w, int h, OSType codec) {
    return VTCompressionSessionCreate(NULL, w, h, codec, NULL, NULL, NULL, compressed, r, session);
}

static void closeEncoder(VTCompressionSessionRef s) {
    if (s) {
        VTCompressionSessionInvalidate(s);
        CFRelease(s);
    }
}

static OSStatus sendBar(VTCompressionSessionRef s, int i, OSType type) {
    CVPixelBufferRef image = barImage(type, i);
    if (!image) return -1;
    NSDictionary *options = i == 7 ? @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame:@YES} : nil;
    OSStatus rc = VTCompressionSessionEncodeFrame(s, image, frameTime(i), CMTimeMake(1, 30),
        (__bridge CFDictionaryRef)options, (void *)(intptr_t)(i+1), NULL);
    CVPixelBufferRelease(image);
    return rc;
}

static OSStatus decodeBars(RoundTrip *r, int count) {
    if (r->errors || r->encoded != count || !r->samples[0]) return -1;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(r->samples[0]);
    const uint8_t *sps = NULL;
    size_t size = 0, sets = 0;
    int length = 0;
    OSStatus rc = CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, &sps, &size, &sets, &length);
    if (rc || sets < 2 || length != 4 || size < 4) return rc ?: -2;
    if (count == BarFrames && (sps[1] != 77 || sps[3] != 31)) return -6;
    printf("avcC profile=%u level=%u sets=%zu\n", sps[1], sps[3], sets);
    VTDecompressionSessionRef decoder = NULL;
    VTDecompressionOutputCallbackRecord callback = {decompressed, r};
    NSDictionary *attributes = @{(id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    rc = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)attributes, &callback, &decoder);
    int last = -1;
    size_t sizes[BarFrames] = {0};
    for (int i = 0; !rc && i < count; i++) {
        CMSampleBufferRef sample = r->samples[i];
        CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample), dts = CMSampleBufferGetDecodeTimeStamp(sample);
        NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
        NSDictionary *flags = attachments.firstObject;
        BOOL sync = ![flags[(id)kCMSampleAttachmentKey_NotSync] boolValue];
        if (sync) last = i;
        sizes[i] = CMSampleBufferGetTotalSampleSize(sample);
        if (count == BarFrames) {
            size_t total = 0;
            for (int j = i; j >= 0 && i-j < 30; --j) {
                total += sizes[j];
                if (total > (i-j < 15 ? 100000 : 180000)) { r->errors++; break; }
            }
        }
        if (CMTimeCompare(pts, frameTime(i)) || CMTimeCompare(CMSampleBufferGetDuration(sample), CMTimeMake(1, 30)) ||
            (CMTIME_IS_NUMERIC(dts) && CMTimeCompare(dts, pts)) || !flags ||
            [flags[(id)kCMSampleAttachmentKey_DependsOnOthers] boolValue] == sync ||
            (i == 0 && !sync) || (count == BarFrames && ((i == 7 && !sync) || i-last >= 12))) {
            printf("timing or sync mismatch %d pts=%lld/%d dts=%lld/%d flags=%s\n", i, pts.value, pts.timescale,
                   dts.value, dts.timescale, flags.description.UTF8String);
            r->errors++;
        }
        if (sync) printf("sync frame %d\n", i);
        rc = VTDecompressionSessionDecodeFrame(decoder, sample, 0, (void *)(intptr_t)(i+1), NULL);
    }
    if (decoder) {
        OSStatus drain = VTDecompressionSessionFinishDelayedFrames(decoder);
        VTDecompressionSessionWaitForAsynchronousFrames(decoder);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
        if (!rc) rc = drain;
    }
    return rc;
}

static void checkBars(void) {
    RoundTrip r = {.minimum=100};
    VTCompressionSessionRef s = NULL;
    OSStatus rc = makeEncoder(&s, &r, BarWidth, BarHeight, 'avc1');
    NSDictionary *properties = @{(id)kVTCompressionPropertyKey_AverageBitRate:@600000,
        (id)kVTCompressionPropertyKey_DataRateLimits:@[@180000, @1.0, @100000, @0.5],
        (id)kVTCompressionPropertyKey_MaxKeyFrameInterval:@15,
        (id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration:@0.4,
        (id)kVTCompressionPropertyKey_ProfileLevel:(id)kVTProfileLevel_H264_Main_3_1,
        (id)kVTCompressionPropertyKey_RealTime:@YES, (id)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
        (id)kVTCompressionPropertyKey_ExpectedFrameRate:@30};
    for (NSString *key in properties) {
        if (rc) break;
        rc = VTSessionSetProperty(s, (__bridge CFStringRef)key, (__bridge CFTypeRef)properties[key]);
        CFTypeRef value = NULL;
        if (!rc) rc = VTSessionCopyProperty(s, (__bridge CFStringRef)key, NULL, &value);
        if (!rc && (!value || !CFEqual(value, (__bridge CFTypeRef)properties[key]))) rc = -3;
        if (value) CFRelease(value);
        if (rc) printf("property %s status=%d\n", key.UTF8String, (int)rc);
    }
    if (!rc && VTSessionSetProperty(s, CFSTR("UnknownVideoProperty"), kCFBooleanTrue) != kVTPropertyNotSupportedErr) rc = -4;
    if (!rc) rc = VTCompressionSessionPrepareToEncodeFrames(s);
    for (int i = 0; !rc && i < BarFrames; ++i) {
        rc = sendBar(s, i, '420v');
        if (!rc && i == 29) {
            rc = VTCompressionSessionCompleteFrames(s, frameTime(29));
            if (!rc && r.encoded != 30) rc = -5;
        }
    }
    if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    closeEncoder(s);
    if (!rc) rc = decodeBars(&r, BarFrames);
    releaseSamples(&r);
    answer(@"bars", fmt(@"rc=%d encoded=%d decoded=%d errors=%d minPSNR=%.2f", (int)rc, r.encoded, r.decoded, r.errors, r.minimum));
}

// Sizes that are no multiple of a macroblock, by both kinds of encoder.
static void checkSizes(void) {
    static const int sizes[][2] = {{1080, 1920}, {886, 1920}, {360, 640}};
    const int width = BarWidth, height = BarHeight;
    int good = 0;
    for (int n = 0; n < 6; ++n) {
        RoundTrip r = {.minimum=100};
        VTCompressionSessionRef s = NULL;
        BarWidth = sizes[n/2][0];
        BarHeight = sizes[n/2][1];
        OSStatus rc = makeEncoder(&s, &r, BarWidth, BarHeight, 'avc1');
        if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@12000000);
        if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, n & 1 ? kCFBooleanTrue : kCFBooleanFalse);
        for (int i = 0; !rc && i < 3; ++i) rc = sendBar(s, i, '420v');
        if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
        closeEncoder(s);
        if (!rc) rc = decodeBars(&r, 3);
        releaseSamples(&r);
        printf("size %dx%d realtime=%d rc=%d encoded=%d decoded=%d errors=%d minPSNR=%.2f\n", BarWidth, BarHeight, n & 1,
               (int)rc, r.encoded, r.decoded, r.errors, r.minimum);
        good += !rc && !r.errors && r.decoded == 3;
    }
    BarWidth = width;
    BarHeight = height;
    answer(@"sizes", fmt(@"good=%d", good));
}

// Threads that share a session: every call is accepted, every frame comes out.
static void counted(void *opaque, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    __atomic_add_fetch((int *)opaque + (status || !sample), 1, __ATOMIC_RELAXED);
}

static void checkThreads(void) {
    __block int next = 0, refused = 0;
    int result[2] = {0};
    VTCompressionSessionRef s = NULL;
    OSStatus rc = VTCompressionSessionCreate(NULL, 1280, 720, 'avc1', NULL, NULL, NULL, counted, result, &s);
    CVPixelBufferRef image = NULL;
    if (!rc) rc = CVPixelBufferCreate(NULL, 1280, 720, '420v',
        (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}}, &image);
    if (!rc) dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t thread) {
        for (int k = 0; k < 8; ++k) {
            int i = __atomic_fetch_add(&next, 1, __ATOMIC_RELAXED);
            OSStatus e = VTCompressionSessionEncodeFrame(s, image, frameTime(i), CMTimeMake(1, 30), NULL, NULL, NULL);
            if (e) {
                printf("thread %zu frame %d status=%d\n", thread, i, (int)e);
                __atomic_add_fetch(&refused, 1, __ATOMIC_RELAXED);
            }
        }
    });
    if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    closeEncoder(s);
    if (image) CVPixelBufferRelease(image);
    answer(@"threads", fmt(@"rc=%d refused=%d encoded=%d failed=%d", (int)rc, refused, result[0], result[1]));
}

static void checkDual(void) {
    RoundTrip a = {.minimum=100}, b = {.minimum=100};
    VTCompressionSessionRef x = NULL, y = NULL;
    OSStatus rc = makeEncoder(&x, &a, BarWidth, BarHeight, 'avc1');
    if (!rc) rc = makeEncoder(&y, &b, BarWidth, BarHeight, 'avc1');
    if (!rc) rc = VTSessionSetProperty(y, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    if (!rc) rc = VTSessionSetProperty(x, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@4);
    for (int i = 0; !rc && i < 8; ++i) {
        rc = sendBar(x, i, '420v');
        if (!rc) rc = sendBar(y, i, '420f');
    }
    if (!rc) rc = VTCompressionSessionCompleteFrames(y, kCMTimeInvalid);
    if (!rc) rc = VTCompressionSessionCompleteFrames(x, kCMTimeInvalid);
    closeEncoder(x);
    closeEncoder(y);
    if (!rc && a.samples[4]) {
        NSArray *flags = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(a.samples[4], false);
        if ([flags.firstObject[(id)kCMSampleAttachmentKey_NotSync] boolValue]) ++a.errors;
    }
    if (!rc) rc = decodeBars(&a, 8);
    if (!rc) rc = decodeBars(&b, 8);
    releaseSamples(&a);
    releaseSamples(&b);
    answer(@"dual", fmt(@"rc=%d v=%d f=%d errors=%d", (int)rc, a.decoded, b.decoded, a.errors+b.errors));
}

static int probeEncoder(int w, int h, OSType codec) {
    VTCompressionSessionRef s = NULL;
    RoundTrip r = {0};
    OSStatus rc = makeEncoder(&s, &r, w, h, codec);
    printf("create %dx%d %08x status=%d\n", w, h, (unsigned)codec, (int)rc);
    if (!rc) rc = VTCompressionSessionPrepareToEncodeFrames(s);
    printf("prepare %dx%d status=%d\n", w, h, (int)rc);
    if (!rc && codec == 'hvc1') {
        rc = sendBar(s, 0, '420v');
        if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
        if (!rc && r.encoded != 1) rc = -1;
    } else if (codec == 'avc1') {
        // The remote proxy can defer setup until the first frame.
        CFDictionaryRef supported = NULL;
        OSStatus lookup = VTCopySupportedPropertyDictionaryForEncoder(w, h, codec, NULL, NULL, &supported);
        printf("lookup %dx%d status=%d properties=%ld\n", w, h, (int)lookup,
               (long)(supported ? CFDictionaryGetCount(supported) : 0));
        if (supported) CFRelease(supported);
        if (!rc) rc = lookup;
        if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        printf("set %dx%d status=%d\n", w, h, (int)rc);
        if (!rc) {
            CVPixelBufferRef probe = NULL;
            NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
            CVReturn cv = CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_32BGRA,
                                              (__bridge CFDictionaryRef)attrs, &probe);
            if (cv) rc = cv;
            else {
                rc = VTCompressionSessionEncodeFrame(s, probe, kCMTimeZero, CMTimeMake(1,30), NULL, (void *)1, NULL);
                printf("encode %dx%d status=%d\n", w, h, (int)rc);
                if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
                CVPixelBufferRelease(probe);
            }
        }
    }
    closeEncoder(s);
    printf("result %dx%d codec=%08x callback=%d complete=%d\n", w, h, (unsigned)codec, (int)r.failure, (int)rc);
    releaseSamples(&r);
    return (int)rc;
}

static void checkCodecs(void) {
    CFArrayRef list = NULL;
    OSStatus rc = VTCopyVideoEncoderList(NULL, &list);
    for (NSDictionary *e in (__bridge NSArray *)list) {
        OSType codec = [e[(id)kVTVideoEncoderList_CodecType] unsignedIntValue];
        if (codec == 'avc1' || codec == 'hvc1') printf("encoder %s\n", e.description.UTF8String);
    }
    if (list) CFRelease(list);
    int hevc = probeEncoder(BarWidth, BarHeight, 'hvc1');
    int odd = probeEncoder(191, 127, 'avc1'), large = probeEncoder(8192, 128, 'avc1');
    answer(@"codecs", fmt(@"list=%d hevc=%d odd=%d large=%d", (int)rc, hevc, odd, large));
}

// Read compressed samples back through AVAssetReader. The independent VT
// round trip above tests decoding and compares all visible bytes.
static NSString *inspectMovie(NSURL *url, BOOL audio) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    AVAssetTrack *video = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    AVAssetTrack *sound = [asset tracksWithMediaType:AVMediaTypeAudio].firstObject;
    if (!video || (audio && !sound)) return @"missing track";
    NSError *error = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:video outputSettings:nil];
    [reader addOutput:out];
    AVAssetReaderTrackOutput *other = nil;
    if (sound) {
        other = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:sound outputSettings:nil];
        [reader addOutput:other];
    }
    if (![reader startReading]) return fmt(@"read %@", errorText(error ?: reader.error));
    CMSampleBufferRef sample;
    int count = 0, sounds = 0;
    CMVideoDimensions dim = {0};
    while ((sample = [out copyNextSampleBuffer])) {
        CMFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
        // AVAssetReader also returns zero-sample track boundary markers.
        if (CMSampleBufferGetNumSamples(sample) == 0) {
            CFRelease(sample);
            continue;
        }
        if (!desc) {
            CFRelease(sample);
            return @"no format";
        }
        dim = CMVideoFormatDescriptionGetDimensions(desc);
        if (CMFormatDescriptionGetMediaSubType(desc) != 'avc1' || !CMSampleBufferGetTotalSampleSize(sample)) {
            CFRelease(sample);
            return @"invalid AVC";
        }
        count += (int)CMSampleBufferGetNumSamples(sample);
        CFRelease(sample);
    }
    while (other && (sample = [other copyNextSampleBuffer])) {
        if (CMSampleBufferGetTotalSampleSize(sample)) ++sounds;
        CFRelease(sample);
    }
    if (reader.status != AVAssetReaderStatusCompleted) return fmt(@"incomplete %@", errorText(reader.error));
    return fmt(@"frames=%d duration=%.3f size=%dx%d audio=%d", count, CMTimeGetSeconds(video.timeRange.duration),
               dim.width, dim.height, sounds);
}

static void writeMovie(NSString *step) {
    const BOOL audio = [step isEqual:@"soundMP4"];
    const BOOL export = [step isEqual:@"export720"];
    const BOOL cancel = [step isEqual:@"cancelVideo"];
    const int width = export ? 1536 : 192, height = export ? 864 : 128;
    NSError *error = nil;
    NSURL *url = file([step stringByAppendingString:@".mp4"]);
    AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:&error];
    AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
        outputSettings:@{AVVideoCodecKey:AVVideoCodecTypeH264, AVVideoWidthKey:@(width), AVVideoHeightKey:@(height)}];
    AVAssetWriterInputPixelBufferAdaptor *pixels = [AVAssetWriterInputPixelBufferAdaptor
        assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input sourcePixelBufferAttributes:
        @{(id)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferWidthKey:@(width),
          (id)kCVPixelBufferHeightKey:@(height), (id)kCVPixelBufferIOSurfacePropertiesKey:@{}}];
    if (![writer canAddInput:input]) return answer(step, fmt(@"video %@", errorText(error)));
    [writer addInput:input];

    AVAssetReader *source = nil;
    AVAssetReaderTrackOutput *tone = nil;
    AVAssetWriterInput *sound = nil;
    if (audio) {
        NSURL *wav = [NSBundle.mainBundle URLForResource:@"tone" withExtension:@"wav"];
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:wav options:nil];
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeAudio].firstObject;
        if (!track) return answer(step, @"no tone");
        source = [[AVAssetReader alloc] initWithAsset:asset error:&error];
        tone = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
            outputSettings:@{AVFormatIDKey:@(kAudioFormatLinearPCM)}];
        [source addOutput:tone];
        sound = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio
            outputSettings:@{AVFormatIDKey:@(kAudioFormatMPEG4AAC), AVSampleRateKey:@44100, AVNumberOfChannelsKey:@1,
                             AVEncoderBitRateKey:@64000}];
        if (![writer canAddInput:sound] || ![source startReading]) return answer(step, fmt(@"audio %@", errorText(source.error)));
        [writer addInput:sound];
    }
    if (![writer startWriting]) return answer(step, fmt(@"start %@", errorText(writer.error)));
    [writer startSessionAtSourceTime:kCMTimeZero];
    dispatch_queue_t queue = dispatch_queue_create("survey.movie", DISPATCH_QUEUE_SERIAL);
    __block int i = 0;
    __block BOOL soundDone = !audio, videoDone = NO, finished = NO;
    void (^finish)(void) = ^{
        if (finished || !videoDone || !soundDone) return;
        finished = YES;
        [writer endSessionAtSourceTime:CMTimeMake(6, 24)];
        [writer finishWritingWithCompletionHandler:^{
            if (writer.status != AVAssetWriterStatusCompleted) return answer(step, fmt(@"finish %@", errorText(writer.error)));
            if (!export) return answer(step, inspectMovie(url, audio));
            AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
            AVAssetExportSession *session = [[AVAssetExportSession alloc] initWithAsset:asset presetName:AVAssetExportPreset1280x720];
            if (!session) return answer(step, @"no exporter");
            session.outputURL = file(@"converted.mp4");
            session.outputFileType = AVFileTypeMPEG4;
            [session exportAsynchronouslyWithCompletionHandler:^{
                answer(step, session.status == AVAssetExportSessionStatusCompleted ? inspectMovie(session.outputURL, NO) :
                    fmt(@"export=%ld %@", (long)session.status, errorText(session.error)));
            }];
        }];
    };
    if (audio) [sound requestMediaDataWhenReadyOnQueue:queue usingBlock:^{
        while (!finished && !soundDone && sound.readyForMoreMediaData) {
            CMSampleBufferRef sample = [tone copyNextSampleBuffer];
            if (!sample) {
                soundDone = YES;
                [sound markAsFinished];
                if (source.status == AVAssetReaderStatusFailed) return answer(step, errorText(source.error));
                finish();
                return;
            }
            BOOL ok = [sound appendSampleBuffer:sample];
            CFRelease(sample);
            if (!ok) {
                finished = YES;
                [writer cancelWriting];
                return answer(step, fmt(@"audio append %@", errorText(writer.error)));
            }
        }
    }];
    [input requestMediaDataWhenReadyOnQueue:queue usingBlock:^{
        while (!finished && !videoDone && input.readyForMoreMediaData) {
            CVPixelBufferRef image = NULL;
            CVReturn rc = CVPixelBufferPoolCreatePixelBuffer(NULL, pixels.pixelBufferPool, &image);
            if (image) {
                CVPixelBufferLockBaseAddress(image, 0);
                for (int plane = 0; plane < 2; ++plane) {
                    uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
                    size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
                    for (int y = 0; y < height >> plane; ++y)
                        memset(base + y*pitch, plane ? 128 : 32+i*30, width);
                }
                CVPixelBufferUnlockBaseAddress(image, 0);
            }
            BOOL ok = image && [pixels appendPixelBuffer:image withPresentationTime:CMTimeMake(i, 24)];
            if (image) CVPixelBufferRelease(image);
            if (!ok) {
                finished = YES;
                [writer cancelWriting];
                return answer(step, fmt(@"append=%d cv=%d %@", i, (int)rc, errorText(writer.error)));
            }
            if (++i == 3 && cancel) {
                finished = YES;
                [writer cancelWriting];
                return answer(step, fmt(@"status=%ld frames=%d", (long)writer.status, i));
            }
            if (i == 6) {
                videoDone = YES;
                [input markAsFinished];
                finish();
            }
        }
    }];
}

// Exercise multiple IODataQueue entries in a single access unit.
static void checkFragments(void) {
    const int width = 640, height = 352;
    RoundTrip r = {0};
    VTCompressionSessionRef s = NULL;
    OSStatus rc = makeEncoder(&s, &r, width, height, 'avc1');
    if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@12000000);
    CVPixelBufferRef image = NULL;
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    if (!rc) rc = CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_32BGRA,
                                       (__bridge CFDictionaryRef)attrs, &image);
    if (image) {
        CVPixelBufferLockBaseAddress(image, 0);
        uint8_t *base = CVPixelBufferGetBaseAddress(image);
        size_t pitch = CVPixelBufferGetBytesPerRow(image);
        uint32_t state = 9;
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                state = state * 1664525u + 1013904223u;
                uint32_t rgb = state | 0xff000000u;
                memcpy(base + y*pitch + 4*x, &rgb, 4);
            }
        }
        CVPixelBufferUnlockBaseAddress(image, 0);
        rc = VTCompressionSessionEncodeFrame(s, image, kCMTimeZero, CMTimeMake(1,30), NULL, (void *)1, NULL);
        CVPixelBufferRelease(image);
        if (!rc) rc = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    }
    closeEncoder(s);
    size_t size = r.samples[0] ? CMSampleBufferGetTotalSampleSize(r.samples[0]) : 0;
    printf("fragment bytes=%zu\n", size);
    releaseSamples(&r);
    answer(@"fragments", fmt(@"rc=%d encoded=%d errors=%d split=%d", (int)rc, r.encoded, r.errors, size > 16384));
}

// A limit smaller than a single access unit cannot be met. The frame still
// arrives: a recording must not end because one picture is over its budget.
static void checkLimit(void) {
    RoundTrip r = {0};
    VTCompressionSessionRef s = NULL;
    OSStatus rc = makeEncoder(&s, &r, BarWidth, BarHeight, 'avc1');
    NSArray *limits = @[@64, @0.001];
    if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_DataRateLimits, (__bridge CFArrayRef)limits);
    if (!rc) rc = sendBar(s, 0, '420v');
    OSStatus complete = rc ?: VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    closeEncoder(s);
    releaseSamples(&r);
    answer(@"limit", fmt(@"submit=%d complete=%d callback=%d encoded=%d", (int)rc, (int)complete, (int)r.failure, r.encoded));
}

static void videoSteps(void) {
    ask(@"limit", ^{ checkLimit(); });
    ask(@"fragments", ^{ checkFragments(); });
    ask(@"codecs", ^{ checkCodecs(); });
    ask(@"bars", ^{ checkBars(); });
    ask(@"sizes", ^{ checkSizes(); });
    ask(@"threads", ^{ checkThreads(); });
    ask(@"dual", ^{ checkDual(); });
    for (NSString *name in @[@"writer420", @"soundMP4", @"cancelVideo", @"export720"])
        ask(name, ^{ writeMovie(name); });
}
