// A source first asks the system service. If there is no drag ID, offer
// an external session while the same host mouse contact is still down.
// See -[_UIDruidSourceConnection beginDragWithConfiguration:completion:]
// (21D61 0x18a81d404) and its caller's completion (0x18a81834c).
@protocol IPAExternalSourceSession
+ (NSArray *)activeSessions;
- (id)_internalDragSession;
- (id)druidConnection;
- (void)setDruidConnection:(id)connection;
- (void)_sendHandedOffDragImage;
- (NSArray<UIDragItem *> *)items;
@end

@protocol IPAExternalRepresentation
- (NSInteger)visibility;
@end
@interface NSItemProvider (IPAExternalRepresentation)
- (id<IPAExternalRepresentation>)_representationConformingToType:(NSString *)type;
@end

@interface IPAExternalSource : NSObject
@property(nonatomic) uint64_t token;
@property(nonatomic) NSUInteger operations;
@property(nonatomic, copy) void (^dragCompletionBlock)(NSUInteger, NSUInteger);
@property(nonatomic, copy) void (^dataTransferFinishedBlock)(void);
@property(nonatomic, copy) id dragPreviewProviderBlock, canHandOffCancelledItemsBlock, handOffCancelledItemsBlock;
@end

static IPAExternalSource *outgoing;

static void dragEnded(BOOL copied) {
    IPAExternalSource *source = outgoing;
    outgoing = nil;
    // 0x18a818d14 maps 0/1/2 to succeeded/cancelled/failed. A successful
    // transfer keeps the session until the second callback (0x18a818da8).
    if (source.dragCompletionBlock) source.dragCompletionBlock(copied ? 0 : 1, copied ? 1 : 0);
    if (copied && source.dataTransferFinishedBlock) source.dataTransferFinishedBlock();
}

@implementation IPAExternalSource
- (void)cancelDrag {
    if (self != outgoing) return;
    dropCall(IPADragCancel, (IPADropCall){_token});
    dragEnded(NO);
}
- (void)takeInsideAppSourceOperationMask:(NSUInteger)inside outsideAppSourceOperationMask:(NSUInteger)outside
                prefersFullSizePreview:(BOOL)fullSize { _operations = outside; }
- (void)dirtyItems:(id)items { [self cancelDrag]; }
- (void)addItems:(id)items withOldItemCollection:(id)collection { [self cancelDrag]; }
- (void)dragDidExitApp {}
@end

typedef void (^IPADragReply)(uint32_t, id);
static void (*beginExternal)(id, SEL, id, IPADragReply);
static void tryExternal(id connection, SEL cmd, id configuration, IPADragReply answer) {
    // Reserve the current stroke before going to XPC. A failure reply may
    // arrive during a later button press, which must not inherit this drag.
    uint64_t token = dropCall(IPADragClaim, (IPADropCall){0});
    if (!token) { beginExternal(connection, cmd, configuration, answer); return; }
    beginExternal(connection, cmd, configuration, ^(uint32_t identifier, id routing) {
        if (identifier) {
            dropCall(IPADragCancel, (IPADropCall){token});
            answer(identifier, routing);
            return;
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            id<IPAExternalSourceSession> source = nil;
            NSItemProvider *provider = nil;
            for (id<IPAExternalSourceSession> session in [(Class<IPAExternalSourceSession>)CLASS(_UIDragSessionImpl) activeSessions]) {
                id<IPAExternalSourceSession> internal = [session _internalDragSession];
                if ([internal druidConnection] == connection && session.items.count == 1) {
                    provider = session.items.firstObject.itemProvider;
                    source = internal;
                    break;
                }
            }
            NSString *type = nil;
            if ([provider respondsToSelector:@selector(_representationConformingToType:)]) {
                for (NSString *candidate in @[@"public.png", @"public.utf8-plain-text"]) {
                    // Foundation 0x187464c98 selects this representation.
                    id<IPAExternalRepresentation> rep = [provider _representationConformingToType:candidate];
                    if (rep && [rep visibility] == NSItemProviderRepresentationVisibilityAll) {
                        type = candidate;
                        break;
                    }
                }
            }
            if (!type || outgoing || !dropCall(IPADragActive, (IPADropCall){token})) {
                dropCall(IPADragCancel, (IPADropCall){token});
                answer(0, routing);
                return;
            }
            IPAExternalSource *adapter = [IPAExternalSource new];
            adapter.token = token;
            outgoing = adapter;
            [source setDruidConnection:adapter];
            answer((uint32_t)token, nil);
            if (!(adapter.operations & 1)) { [adapter cancelDrag]; return; } // only inside the App
            [source _sendHandedOffDragImage];
            [provider loadDataRepresentationForTypeIdentifier:type completionHandler:^(NSData *data, NSError *error) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (adapter != outgoing) return;
                    IPADropCall call = {token, (uintptr_t)data.bytes, data.length,
                        [type isEqual:@"public.png"] ? IPADropPNG : IPADropText};
                    if (!data.length || !dropCall(IPADragOffer, call)) [adapter cancelDrag];
                });
            }];
        });
    });
}
