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

static NSString *muse_title_for_current_media(NSString *url) {
    if (!gFlutterTitleSelection) gFlutterTitleSelection = [MuseTitleSelection new];
    return [gFlutterTitleSelection titleForMedia:url at:NSProcessInfo.processInfo.systemUptime];
}

static void muse_commit_flutter_title(NSString *title, NSString *node) {
    NSTimeInterval selectedAt = NSProcessInfo.processInfo.systemUptime;
    dispatch_async(gMediaCaptureQueue, ^{
        if (!gFlutterTitleSelection) gFlutterTitleSelection = [MuseTitleSelection new];
        [gFlutterTitleSelection selectTitle:title node:node at:selectedAt];
        gFlutterSelectedTitle = title;
        gFlutterSelectedNode = node;
        if (title) atomic_fetch_add(&gFlutterSelectedTitles, 1);
        mlog(@"点击节点 %@，标题 %@", node ?: @"未命中", title ?: @"无明确视频标题");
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

static void muse_clear_flutter_touch(void) {
    gFlutterTitleTouch = nil;
    gFlutterTouchTitle = nil;
    gFlutterTouchNode = nil;
    gFlutterTitleTouchDistance = 0;
}

static void muse_flutter_touches_began(id object, SEL selector, NSSet<UITouch *> *touches, UIEvent *event) {
    @try {
        muse_clear_flutter_touch();
        if (gReady && touches.count == 1 && event.allTouches.count == 1) {
            UITouch *touch = touches.anyObject;
            id node = muse_flutter_node_at_touch(object, touch);
            // Freeze the title at touch-down, before Flutter can replace the route.
            gFlutterTouchTitle = muse_title_at_semantic_hit(node);
            gFlutterTouchNode = muse_flutter_node_id(node);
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
                muse_commit_flutter_title(gFlutterTouchTitle, gFlutterTouchNode);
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
    @try { if (gReady) muse_commit_flutter_title(muse_title_at_semantic_hit(object), muse_flutter_node_id(object)); }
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
