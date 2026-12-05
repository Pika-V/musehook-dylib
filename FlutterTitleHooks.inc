// UIKit callbacks are on the main thread. The binding model is confined to
// gMediaCaptureQueue, before the original Flutter touch-up callback is forwarded.
static NSHashTable *gFlutterSemanticObjects;
static MuseTitleSelection *gFlutterTitleSelection;
static IMP gFlutterTouchesBeganOriginal;
static IMP gFlutterTouchesMovedOriginal;
static IMP gFlutterTouchesEndedOriginal;
static IMP gFlutterTouchesCancelledOriginal;
static IMP gFlutterActivateOriginal;
static __weak UITouch *gFlutterTitleTouch;
static CGPoint gFlutterTitleTouchStart;
static NSTimeInterval gFlutterTitleTouchTime;
static CGFloat gFlutterTitleTouchDistance;
static NSString *gFlutterTouchTitle;
static NSString *gFlutterTouchNode;
static NSString *gFlutterTouchPreviousMedia;
static NSTimeInterval gFlutterTouchBeganAt;
static NSString *gFlutterLastObservedURL;
static NSString *gFlutterTouchMatch; // Main-thread semantic hit diagnostics.

static void muse_title_event(NSString *message) {
    if (!gFlutterTitleEvents) gFlutterTitleEvents = [NSMutableArray array];
    [gFlutterTitleEvents addObject:[NSString stringWithFormat:@"%.2f %@", NSProcessInfo.processInfo.systemUptime, message]];
    while (gFlutterTitleEvents.count > 12) [gFlutterTitleEvents removeObjectAtIndex:0];
    mlog(@"标题配对 %@", message);
}

static NSString *muse_title_for_current_media(NSString *url) {
    if (!gFlutterTitleSelection) gFlutterTitleSelection = [MuseTitleSelection new];
    NSString *before = gFlutterTitleSelection.boundMedia;
    NSString *previous = gFlutterTitleSelection.lastMedia;
    NSString *title = [gFlutterTitleSelection titleForMedia:url at:NSProcessInfo.processInfo.systemUptime];
    gFlutterLastObservedURL = url;
    if (![previous isEqualToString:gFlutterTitleSelection.lastMedia] ||
        (gFlutterTitleSelection.boundMedia && ![before isEqualToString:gFlutterTitleSelection.boundMedia]))
        muse_title_event([NSString stringWithFormat:@"地址 %@ → %@", [NSURLComponents componentsWithString:url].path.lastPathComponent,
                          title ?: @"等待点击标题"]);
    return title;
}

static void muse_commit_flutter_title(NSString *title, NSString *node, NSTimeInterval beganAt, NSString *previousMedia) {
    dispatch_async(gMediaCaptureQueue, ^{
        if (!gFlutterTitleSelection) gFlutterTitleSelection = [MuseTitleSelection new];
        if (!title.length) {
            muse_title_event(@"控件或无标题点击：保留视频标题");
            return;
        }
        [gFlutterTitleSelection selectTitle:title node:node at:beganAt previousMedia:previousMedia];
        gFlutterSelectedTitle = title;
        gFlutterSelectedNode = node;
        atomic_fetch_add(&gFlutterSelectedTitles, 1);
        muse_title_event([NSString stringWithFormat:@"选中节点 %@：%@", node ?: @"无", title]);
        NSString *bound = gFlutterTitleSelection.boundMedia;
        if (bound && [bound isEqualToString:muse_title_media_key(gFlutterLastObservedURL)]) {
            muse_backfill_selected_title(gFlutterLastObservedURL, title);
            muse_title_event(@"播放地址先到：已补回本次点击标题");
        }
    });
}

static BOOL muse_semantic_root_belongs_to_view(id root, UIView *view) {
    id container = root;
    NSMutableSet *visited = [NSMutableSet set];
    for (NSUInteger level = 0; container && level < 64; level++) {
        if ([container isKindOfClass:UIView.class]) {
            UIView *owner = container;
            return owner == view || [owner isDescendantOfView:view];
        }
        NSValue *identity = [NSValue valueWithNonretainedObject:container];
        if ([visited containsObject:identity]) break;
        [visited addObject:identity];
        container = muse_object_property(container, NSSelectorFromString(@"accessibilityContainer"));
    }
    return NO;
}

static id muse_flutter_node_at_touch(UIViewController *controller, UITouch *touch) {
    UIView *view = controller.viewIfLoaded;
    if (!view.window) return nil;
    CGPoint point = [touch locationInView:view];
    CGPoint globalPoint = UIAccessibilityConvertFrameToScreenCoordinates(
        CGRectMake(point.x, point.y, 0, 0), view).origin;
    Class semanticsClass = NSClassFromString(@"SemanticsObject");
    SEL search = NSSelectorFromString(@"search:");
    NSMutableSet *visitedRoots = [NSMutableSet set];
    for (id observed in gFlutterSemanticObjects.allObjects) {
        id root = observed;
        for (NSUInteger level = 0; root && level < 64; level++) {
            id parent = muse_object_property(root, NSSelectorFromString(@"parent"));
            if (!parent) break;
            root = parent;
        }
        NSValue *rootIdentity = [NSValue valueWithNonretainedObject:root];
        if ([visitedRoots containsObject:rootIdentity]) continue;
        [visitedRoots addObject:rootIdentity];
        if (![root respondsToSelector:search] || !muse_semantic_root_belongs_to_view(root, view)) continue;
        id hit = ((id (*)(id, SEL, CGPoint))objc_msgSend)(root, search, globalPoint);
        if (![hit isKindOfClass:semanticsClass])
            hit = muse_object_property(hit, NSSelectorFromString(@"semanticsObject"));
        if ([hit isKindOfClass:semanticsClass]) return hit;
    }
    return nil;
}

static NSString *muse_flutter_node_id(id node) {
    SEL uid = NSSelectorFromString(@"uid");
    if (![node respondsToSelector:uid]) return nil;
    return [NSString stringWithFormat:@"%d", ((int32_t (*)(id, SEL))objc_msgSend)(node, uid)];
}

static id muse_semantic_root(id object) {
    NSMutableSet *visited = [NSMutableSet set];
    for (NSUInteger depth = 0; object && depth < 64; depth++) {
        NSValue *key = [NSValue valueWithNonretainedObject:object];
        if ([visited containsObject:key]) return nil;
        [visited addObject:key];
        id parent = muse_object_property(object, NSSelectorFromString(@"parent"));
        if (!parent) return object;
        object = parent;
    }
    return nil;
}

static NSArray *muse_flutter_live_semantic_nodes(UIView *view) {
    NSMutableArray *pending = [NSMutableArray array];
    NSMutableSet *roots = [NSMutableSet set];
    for (id object in gFlutterSemanticObjects.allObjects) {
        id root = muse_semantic_root(object);
        NSValue *identity = [NSValue valueWithNonretainedObject:root];
        if (root && ![roots containsObject:identity] && muse_semantic_root_belongs_to_view(root, view)) {
            [roots addObject:identity];
            [pending addObject:root];
        }
    }
    // The weak registry records updates, not tree membership. Walk the current
    // children so reused cards and unchanged labels on later routes are read too.
    NSMutableSet *visited = [NSMutableSet set];
    NSMutableArray *nodes = [NSMutableArray array];
    while (pending.count && nodes.count < 4096) {
        id object = pending.lastObject; [pending removeLastObject];
        NSValue *identity = [NSValue valueWithNonretainedObject:object];
        if ([visited containsObject:identity]) continue;
        [visited addObject:identity];
        [nodes addObject:object];
        id children = muse_object_property(object, NSSelectorFromString(@"children"));
        if ([children isKindOfClass:NSArray.class]) [pending addObjectsFromArray:children];
    }
    return nodes;
}

static NSString *muse_flutter_title_for_touch(UIViewController *controller, UITouch *touch, id hit, NSString **nodeID) {
    gFlutterTouchMatch = @"原生节点";
    if (muse_semantic_control_label(muse_object_property(hit, NSSelectorFromString(@"accessibilityLabel")))) {
        gFlutterTouchMatch = @"控件"; return nil;
    }
    NSString *title = muse_title_at_semantic_hit(hit);
    if (title) { if (nodeID) *nodeID = muse_flutter_node_id(hit); return title; }

    // Flutter may flatten a card's image and title into sibling nodes of the
    // list. Use the app's own semantic rectangles to find only the touched
    // text/card or the title immediately below that image, within its column.
    UIView *view = controller.viewIfLoaded;
    CGPoint local = [touch locationInView:view];
    CGPoint point = UIAccessibilityConvertFrameToScreenCoordinates(CGRectMake(local.x, local.y, 0, 0), view).origin;
    NSMutableArray *nodes = [NSMutableArray array];
    NSMutableSet<NSString *> *directTitles = [NSMutableSet set];
    NSString *directNode = nil;
    NSMutableSet<NSString *> *cardTitles = [NSMutableSet set];
    NSString *cardNode = nil;
    CGFloat cardArea = CGFLOAT_MAX;
    BOOL controlHit = NO;
    NSUInteger titleCount = 0;
    CGRect imageFrame = CGRectNull;
    CGFloat imageArea = CGFLOAT_MAX;
    id imageRoot = nil;
    for (id object in muse_flutter_live_semantic_nodes(view)) {
        id root = muse_semantic_root(object);
        if (!root || !muse_semantic_root_belongs_to_view(root, view) ||
            ![object respondsToSelector:NSSelectorFromString(@"accessibilityFrame")]) continue;
        CGRect frame = [object accessibilityFrame];
        if (CGRectIsEmpty(frame) || CGRectIsNull(frame) || CGRectIsInfinite(frame)) continue;
        [nodes addObject:object];
        NSString *rawLabel = muse_object_property(object, NSSelectorFromString(@"accessibilityLabel"));
        NSString *label = muse_capture_semantic_title(rawLabel);
        if (label) titleCount++;
        if (CGRectContainsPoint(frame, point) && muse_semantic_control_label(rawLabel)) controlHit = YES;
        if (label && CGRectContainsPoint(frame, point)) {
            [directTitles addObject:label];
            directNode = muse_flutter_node_id(object);
        }
        if (!label && object != root && CGRectContainsPoint(frame, point) &&
            frame.size.width >= 60 && frame.size.height >= 50 && frame.size.width <= 600 && frame.size.height <= 480) {
            CGFloat area = frame.size.width * frame.size.height;
            // Flutter's VoiceOver search can return nil over a card's image:
            // only its text child is focusable. Read the exact containing card,
            // never expand this search to a whole page or a nearby video.
            NSString *containedTitle = muse_title_in_semantic_subtree(object);
            if (containedTitle && area <= cardArea + 0.5) {
                if (area < cardArea - 0.5) [cardTitles removeAllObjects];
                cardArea = MIN(cardArea, area);
                [cardTitles addObject:containedTitle];
                cardNode = muse_flutter_node_id(object);
            }
            if (area < imageArea) {
                imageFrame = frame; imageArea = area; imageRoot = root;
            }
        }
    }
    gFlutterTouchMatch = [NSString stringWithFormat:@"位置 %.0f,%.0f，活动节点 %lu，标题 %lu",
        point.x, point.y, (unsigned long)nodes.count, (unsigned long)titleCount];
    if (controlHit) { gFlutterTouchMatch = [gFlutterTouchMatch stringByAppendingString:@"，控件"]; return nil; }
    if (directTitles.count > 1) return nil;
    if (directTitles.count == 1) {
        gFlutterTouchMatch = @"标题范围";
        if (nodeID) *nodeID = directNode; return directTitles.anyObject;
    }
    if (cardTitles.count > 1) return nil;
    if (cardTitles.count == 1) {
        gFlutterTouchMatch = @"卡片范围";
        if (nodeID) *nodeID = cardNode; return cardTitles.anyObject;
    }
    if (CGRectIsNull(imageFrame)) return nil;
    NSMutableSet<NSString *> *belowTitles = [NSMutableSet set];
    NSString *belowNode = nil;
    for (id object in nodes) {
        if (muse_semantic_root(object) != imageRoot) continue;
        NSString *label = muse_capture_semantic_title(muse_object_property(object, NSSelectorFromString(@"accessibilityLabel")));
        if (!label) continue;
        CGRect frame = [object accessibilityFrame];
        CGFloat gap = CGRectGetMinY(frame) - CGRectGetMaxY(imageFrame);
        CGFloat overlap = MIN(CGRectGetMaxX(frame), CGRectGetMaxX(imageFrame)) - MAX(CGRectGetMinX(frame), CGRectGetMinX(imageFrame));
        if (gap >= -2 && gap <= 36 && frame.size.height <= 100 &&
            overlap >= MIN(frame.size.width, imageFrame.size.width) * 0.8 &&
            fabs(CGRectGetMidX(frame) - CGRectGetMidX(imageFrame)) <= imageFrame.size.width * 0.25) {
            [belowTitles addObject:label];
            belowNode = muse_flutter_node_id(object);
        }
    }
    if (belowTitles.count != 1) return nil;
    gFlutterTouchMatch = @"图片与标题";
    if (nodeID) *nodeID = belowNode;
    return belowTitles.anyObject;
}

static void muse_clear_flutter_touch(void) {
    gFlutterTitleTouch = nil;
    gFlutterTouchTitle = nil;
    gFlutterTouchNode = nil;
    gFlutterTouchPreviousMedia = nil;
    gFlutterTouchBeganAt = 0;
    gFlutterTitleTouchDistance = 0;
}

static void muse_flutter_touches_began(id object, SEL selector, NSSet<UITouch *> *touches, UIEvent *event) {
    @try {
        muse_clear_flutter_touch();
        if (gReady && touches.count == 1 && event.allTouches.count == 1) {
            // Flutter can disable semantics after an accessibility-state change.
            // Keep requesting the app-owned tree when the user interacts.
            id engine = muse_object_property(object, NSSelectorFromString(@"engine"));
            SEL ensure = NSSelectorFromString(@"ensureSemanticsEnabled");
            if ([engine respondsToSelector:ensure]) ((void (*)(id, SEL))objc_msgSend)(engine, ensure);
            UITouch *touch = touches.anyObject;
            id node = muse_flutter_node_at_touch(object, touch);
            // Freeze the title at touch-down, before Flutter can replace the route.
            NSString *selectedNode = nil;
            gFlutterTouchTitle = muse_flutter_title_for_touch(object, touch, node, &selectedNode);
            gFlutterTouchNode = selectedNode ?: muse_flutter_node_id(node);
            gFlutterTouchBeganAt = NSProcessInfo.processInfo.systemUptime;
            __block NSString *previousMedia = nil;
            dispatch_sync(gMediaCaptureQueue, ^{ previousMedia = gFlutterTitleSelection.lastMedia; });
            gFlutterTouchPreviousMedia = previousMedia;
            NSString *summary = [NSString stringWithFormat:@"%@ / %@ 节点 %@：%@", gFlutterTouchMatch,
                NSStringFromClass([node class]) ?: @"无原生命中",
                gFlutterTouchNode ?: @"无", gFlutterTouchTitle ?: @"没有卡片标题"];
            dispatch_async(gMediaCaptureQueue, ^{ gFlutterLastHit = summary; });
            gFlutterTitleTouch = touch;
            gFlutterTitleTouchStart = [touch locationInView:nil];
            gFlutterTitleTouchTime = touch.timestamp;
        }
    } @catch (__unused NSException *exception) { muse_clear_flutter_touch(); }
    ((void (*)(id, SEL, id, id))gFlutterTouchesBeganOriginal)(object, selector, touches, event);
}

static void muse_update_flutter_touch_distance(UITouch *touch) {
    CGPoint point = [touch locationInView:nil];
    CGFloat dx = point.x - gFlutterTitleTouchStart.x;
    CGFloat dy = point.y - gFlutterTitleTouchStart.y;
    gFlutterTitleTouchDistance = MAX(gFlutterTitleTouchDistance, hypot(dx, dy));
}

static void muse_flutter_touches_moved(id object, SEL selector, NSSet<UITouch *> *touches, UIEvent *event) {
    @try {
        UITouch *touch = gFlutterTitleTouch;
        if (touch && [touches containsObject:touch]) muse_update_flutter_touch_distance(touch);
        if (event.allTouches.count > 1) muse_clear_flutter_touch();
    } @catch (__unused NSException *exception) { muse_clear_flutter_touch(); }
    ((void (*)(id, SEL, id, id))gFlutterTouchesMovedOriginal)(object, selector, touches, event);
}

static void muse_flutter_touches_ended(id object, SEL selector, NSSet<UITouch *> *touches, UIEvent *event) {
    @try {
        UITouch *touch = gFlutterTitleTouch;
        if (touch && [touches containsObject:touch]) {
            muse_update_flutter_touch_distance(touch);
            if (muse_title_is_tap(gFlutterTitleTouchDistance, touch.timestamp - gFlutterTitleTouchTime))
                muse_commit_flutter_title(gFlutterTouchTitle, gFlutterTouchNode, gFlutterTouchBeganAt, gFlutterTouchPreviousMedia);
        }
    } @catch (__unused NSException *exception) {}
    muse_clear_flutter_touch();
    ((void (*)(id, SEL, id, id))gFlutterTouchesEndedOriginal)(object, selector, touches, event);
}

static void muse_flutter_touches_cancelled(id object, SEL selector, NSSet<UITouch *> *touches, UIEvent *event) {
    muse_clear_flutter_touch();
    ((void (*)(id, SEL, id, id))gFlutterTouchesCancelledOriginal)(object, selector, touches, event);
}

static BOOL muse_flutter_semantics_activate(id object, SEL selector) {
    @try {
        if (gReady) {
            NSTimeInterval beganAt = NSProcessInfo.processInfo.systemUptime;
            __block NSString *previousMedia = nil;
            dispatch_sync(gMediaCaptureQueue, ^{ previousMedia = gFlutterTitleSelection.lastMedia; });
            muse_commit_flutter_title(muse_title_at_semantic_hit(object), muse_flutter_node_id(object), beganAt, previousMedia);
        }
    }
    @catch (__unused NSException *exception) {}
    return ((BOOL (*)(id, SEL))gFlutterActivateOriginal)(object, selector);
}

static void muse_flutter_semantics_set_node(id object, SEL selector, const void *node) {
    ((void (*)(id, SEL, const void *))gFlutterSemanticsSetNodeOriginal)(object, selector, node);
    @try {
        // Updates register live nodes; they never choose or overwrite a video title.
        if (NSThread.isMainThread) {
            if (!gFlutterSemanticObjects) gFlutterSemanticObjects = [NSHashTable weakObjectsHashTable];
            [gFlutterSemanticObjects addObject:object];
            if (muse_capture_semantic_title(muse_object_property(object, NSSelectorFromString(@"accessibilityLabel"))))
                atomic_fetch_add(&gFlutterSemanticsTitlesCaptured, 1);
        }
    } @catch (__unused NSException *exception) {}
}

static void muse_retry_flutter_semantics_hook(NSUInteger retry) {
    if (!gFlutterSemanticsSetNodeOriginal) {
        Class cls = NSClassFromString(@"SemanticsObject");
        SEL selector = NSSelectorFromString(@"setSemanticsNode:");
        Method method = class_getInstanceMethod(cls, selector);
        if (method && method_getNumberOfArguments(method) == 3) {
            char *type = method_copyReturnType(method);
            char *argument = method_copyArgumentType(method, 2);
            BOOL valid = type && type[0] == 'v' && argument && strchr(argument, '^');
            free(type); free(argument);
            if (valid) {
                gFlutterSemanticsSetNodeOriginal = method_getImplementation(method);
                class_replaceMethod(cls, selector, (IMP)muse_flutter_semantics_set_node, method_getTypeEncoding(method));
                atomic_store(&gFlutterSemanticsHookInstalled, YES);
            }
        }
    }
    BOOL touches = YES;
    touches &= muse_install_media_hook(@"FlutterViewController", @"touchesBegan:withEvent:",
                                      4, 'v', (IMP)muse_flutter_touches_began, &gFlutterTouchesBeganOriginal);
    touches &= muse_install_media_hook(@"FlutterViewController", @"touchesMoved:withEvent:",
                                      4, 'v', (IMP)muse_flutter_touches_moved, &gFlutterTouchesMovedOriginal);
    touches &= muse_install_media_hook(@"FlutterViewController", @"touchesEnded:withEvent:",
                                      4, 'v', (IMP)muse_flutter_touches_ended, &gFlutterTouchesEndedOriginal);
    touches &= muse_install_media_hook(@"FlutterViewController", @"touchesCancelled:withEvent:",
                                      4, 'v', (IMP)muse_flutter_touches_cancelled, &gFlutterTouchesCancelledOriginal);
    atomic_store(&gFlutterTouchHooksInstalled, touches);
    if (!muse_install_media_hook(@"SemanticsObject", @"accessibilityActivate", 2, 'B',
                                 (IMP)muse_flutter_semantics_activate, &gFlutterActivateOriginal))
        muse_install_media_hook(@"SemanticsObject", @"accessibilityActivate", 2, 'c',
                                (IMP)muse_flutter_semantics_activate, &gFlutterActivateOriginal);
    if ((!gFlutterSemanticsSetNodeOriginal || !touches) && retry < 10)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            muse_retry_flutter_semantics_hook(retry + 1);
        });
}
