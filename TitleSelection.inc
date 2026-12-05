// App-owned semantics objects only. A title is selected within the tapped
// subtree; labels elsewhere on the page cannot affect this result.
static NSString *muse_title_in_semantic_subtree(id scope) {
    if (!scope) return nil;
    NSMutableArray *pending = [NSMutableArray arrayWithObject:scope];
    NSMutableSet<NSValue *> *visited = [NSMutableSet set];
    NSMutableSet<NSString *> *titles = [NSMutableSet set];
    while (pending.count) {
        id node = pending.lastObject;
        [pending removeLastObject];
        NSValue *key = [NSValue valueWithNonretainedObject:node];
        if ([visited containsObject:key]) continue;
        [visited addObject:key];
        if (visited.count > 128) return nil;
        NSString *title = muse_capture_semantic_title(muse_object_property(node, NSSelectorFromString(@"accessibilityLabel")));
        if (title) [titles addObject:title];
        if (titles.count > 1) return nil;
        id children = muse_object_property(node, NSSelectorFromString(@"children"));
        if ([children isKindOfClass:NSArray.class]) [pending addObjectsFromArray:children];
    }
    return titles.count == 1 ? titles.anyObject : nil;
}

static NSString *muse_title_at_semantic_hit(id hit) {
    if (muse_semantic_control_label(muse_object_property(hit, NSSelectorFromString(@"accessibilityLabel")))) return nil;
    id scope = hit;
    NSMutableSet<NSValue *> *ancestors = [NSMutableSet set];
    for (NSUInteger level = 0; scope && level < 16; level++) {
        // The root is a whole page, never a selected video card.
        if (!muse_object_property(scope, NSSelectorFromString(@"parent"))) return nil;
        NSValue *identity = [NSValue valueWithNonretainedObject:scope];
        if ([ancestors containsObject:identity]) return nil;
        [ancestors addObject:identity];
        NSMutableArray *pending = [NSMutableArray arrayWithObject:scope];
        NSMutableSet<NSValue *> *visited = [NSMutableSet set];
        NSMutableSet<NSString *> *titles = [NSMutableSet set];
        BOOL bounded = YES;
        while (pending.count) {
            id node = pending.lastObject;
            [pending removeLastObject];
            NSValue *key = [NSValue valueWithNonretainedObject:node];
            if ([visited containsObject:key]) continue;
            [visited addObject:key];
            if (visited.count > 128) { bounded = NO; break; }
            id label = muse_object_property(node, NSSelectorFromString(@"accessibilityLabel"));
            NSString *title = muse_capture_semantic_title(label);
            if (title) [titles addObject:title];
            if (titles.count > 1) return nil; // This scope spans multiple videos.
            id children = muse_object_property(node, NSSelectorFromString(@"children"));
            if ([children isKindOfClass:NSArray.class]) [pending addObjectsFromArray:children];
        }
        if (!bounded) return nil;
        if (titles.count == 1) return titles.anyObject;
        scope = muse_object_property(scope, NSSelectorFromString(@"parent"));
    }
    return nil;
}

static BOOL muse_title_is_tap(double maximumDistance, NSTimeInterval duration) {
    return maximumDistance >= 0 && maximumDistance <= 14.0 && duration >= 0 && duration <= 1.5;
}

@interface MuseTitleSelection : NSObject
@property (nonatomic, copy) NSString *pendingTitle;
@property (nonatomic, copy) NSString *pendingNode;
@property (nonatomic, copy) NSString *excludedMedia;
@property (nonatomic, copy) NSString *boundMedia;
@property (nonatomic, copy) NSString *lastMedia;
@property (nonatomic, assign) NSTimeInterval lastMediaChangedAt;
@property (nonatomic, assign) NSTimeInterval selectedAt;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSString *> *titles;
- (void)selectTitle:(NSString *)title node:(NSString *)node at:(NSTimeInterval)now;
- (void)selectTitle:(NSString *)title node:(NSString *)node at:(NSTimeInterval)beganAt previousMedia:(NSString *)previousMedia;
- (NSString *)titleForMedia:(NSString *)url at:(NSTimeInterval)now;
@end

static NSString *muse_title_media_key(NSString *url) {
    NSURLComponents *parts = [NSURLComponents componentsWithString:url];
    if (!parts.host.length) return nil;
    // A loopback parser may wrap a signed URL. Keep proxy topic IDs distinct.
    for (NSURLQueryItem *item in parts.queryItems) {
        if ([item.name.lowercaseString isEqualToString:@"url"] &&
            [item.value rangeOfString:@"://"].location != NSNotFound) {
            NSURLComponents *inner = [NSURLComponents componentsWithString:item.value];
            if (inner.host.length) { parts = inner; break; }
        }
    }
    // Preserve video IDs even on shared /index.m3u8 endpoints. Only known
    // authentication/expiry fields may be ignored when identifying a resource.
    NSSet *ephemeral = [NSSet setWithArray:@[@"token", @"sign", @"signature", @"sig",
        @"expires", @"expire", @"auth_key", @"authkey"]];
    NSMutableArray *identityQuery = [NSMutableArray array];
    for (NSURLQueryItem *item in parts.queryItems)
        if (![ephemeral containsObject:item.name.lowercaseString]) [identityQuery addObject:item];
    if (identityQuery.count != parts.queryItems.count)
        parts.queryItems = identityQuery.count ? identityQuery : nil;
    parts.fragment = nil;
    return parts.string;
}

@implementation MuseTitleSelection
- (instancetype)init {
    if ((self = [super init])) _titles = [NSMutableDictionary dictionary];
    return self;
}
- (void)selectTitle:(NSString *)title node:(NSString *)node at:(NSTimeInterval)now {
    [self selectTitle:title node:node at:now previousMedia:self.lastMedia];
}
- (void)selectTitle:(NSString *)title node:(NSString *)node at:(NSTimeInterval)beganAt previousMedia:(NSString *)previousMedia {
    NSString *validTitle = muse_capture_semantic_title(title);
    // Playback controls, empty hit results and opening the overlay must not
    // erase a video selection that is still waiting for its player source.
    if (!validTitle) return;
    self.pendingTitle = validTitle;
    self.pendingNode = node;
    self.selectedAt = beganAt;
    self.excludedMedia = previousMedia;
    self.boundMedia = nil;
    // Flutter can create the player on pointer-down, before UIKit touch-up.
    // Only backfill a resource that changed during this exact gesture.
    if (self.lastMedia && ![self.lastMedia isEqualToString:previousMedia] &&
        self.lastMediaChangedAt >= beganAt && self.lastMediaChangedAt - beganAt <= 20.0)
        [self titleForMedia:self.lastMedia at:self.lastMediaChangedAt];
}
- (NSString *)titleForMedia:(NSString *)url at:(NSTimeInterval)now {
    NSString *key = muse_title_media_key(url);
    if (!key) return nil;
    if (![self.lastMedia isEqualToString:key]) {
        self.lastMedia = key;
        self.lastMediaChangedAt = now;
    }
    if (self.pendingTitle.length && now >= self.selectedAt && now - self.selectedAt <= 20.0 &&
        ![key isEqualToString:self.excludedMedia] &&
        (!self.boundMedia || [key isEqualToString:self.boundMedia])) {
        self.boundMedia = key;
        if (self.titles.count >= 256 && !self.titles[key]) [self.titles removeAllObjects];
        self.titles[key] = self.pendingTitle;
    }
    return self.titles[key];
}
@end
