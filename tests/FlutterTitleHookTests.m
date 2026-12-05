#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <zlib.h>

// Exercise the actual hook functions with UIKit-shaped objects on a macOS
// runner. The Flutter/iOS ABI is also compiled by the device build step.
@interface UIView : NSObject
@property (nonatomic, strong) id window;
@property (nonatomic, weak) UIView *superview;
- (BOOL)isDescendantOfView:(UIView *)view;
@end
@implementation UIView
- (BOOL)isDescendantOfView:(UIView *)view {
    for (UIView *p = self; p; p = p.superview) if (p == view) return YES;
    return NO;
}
@end

@interface UIViewController : NSObject
@property (nonatomic, strong) UIView *viewIfLoaded;
@end
@implementation UIViewController
@end

@interface UITouch : NSObject
@property (nonatomic, assign) NSTimeInterval timestamp;
@property (nonatomic, assign) CGPoint position;
- (CGPoint)locationInView:(UIView *)view;
@end
@implementation UITouch
- (CGPoint)locationInView:(UIView *)view { return self.position; }
@end

@interface UIEvent : NSObject
@property (nonatomic, copy) NSSet<UITouch *> *allTouches;
@end
@implementation UIEvent
@end

static CGRect UIAccessibilityConvertFrameToScreenCoordinates(CGRect rect, UIView *view) {
    // Nonzero offset verifies that hit-testing uses global coordinates.
    return CGRectOffset(rect, 20, 40);
}

@interface SemanticsObject : NSObject
@property (nonatomic, copy) NSString *accessibilityLabel;
@property (nonatomic, weak) SemanticsObject *parent;
@property (nonatomic, copy) NSArray<SemanticsObject *> *children;
@property (nonatomic, strong) id accessibilityContainer;
@property (nonatomic, assign) int32_t uid;
@property (nonatomic, assign) CGRect frame;
@property (nonatomic, readonly) CGRect accessibilityFrame;
- (void)setSemanticsNode:(const void *)node;
- (id)search:(CGPoint)point;
- (BOOL)accessibilityActivate;
@end
static NSUInteger originalNodeUpdates;
static NSUInteger originalActivations;
static BOOL nativeSearchDisabled;
@implementation SemanticsObject
- (CGRect)accessibilityFrame { return self.frame; }
- (void)setSemanticsNode:(const void *)node { originalNodeUpdates++; }
- (id)search:(CGPoint)point {
    if (nativeSearchDisabled) return nil;
    if (!CGRectContainsPoint(self.frame, point)) return nil;
    for (SemanticsObject *child in self.children) {
        id hit = [child search:point];
        if (hit) return hit;
    }
    return self;
}
- (BOOL)accessibilityActivate { originalActivations++; return YES; }
@end

@interface FlutterViewController : UIViewController
- (void)touchesBegan:(NSSet *)touches withEvent:(UIEvent *)event;
- (void)touchesMoved:(NSSet *)touches withEvent:(UIEvent *)event;
- (void)touchesEnded:(NSSet *)touches withEvent:(UIEvent *)event;
- (void)touchesCancelled:(NSSet *)touches withEvent:(UIEvent *)event;
@end
static NSUInteger originalBegan, originalMoved, originalEnded, originalCancelled;
@implementation FlutterViewController
- (void)touchesBegan:(NSSet *)touches withEvent:(UIEvent *)event { originalBegan++; }
- (void)touchesMoved:(NSSet *)touches withEvent:(UIEvent *)event { originalMoved++; }
- (void)touchesEnded:(NSSet *)touches withEvent:(UIEvent *)event { originalEnded++; }
- (void)touchesCancelled:(NSSet *)touches withEvent:(UIEvent *)event { originalCancelled++; }
@end

static _Atomic(BOOL) gReady;
static dispatch_queue_t gMediaCaptureQueue;
static IMP gFlutterSemanticsSetNodeOriginal;
static _Atomic(BOOL) gFlutterSemanticsHookInstalled;
static _Atomic(BOOL) gFlutterTouchHooksInstalled;
static _Atomic(NSUInteger) gFlutterSemanticsTitlesCaptured;
static _Atomic(NSUInteger) gFlutterSelectedTitles;
static NSString *gFlutterSelectedTitle, *gFlutterSelectedNode;
static NSString *gFlutterLastHit;
static NSMutableArray<NSString *> *gFlutterTitleEvents;
static NSMutableDictionary *backfilledTitles;
static void muse_backfill_selected_title(NSString *url, NSString *title) {
    if (!backfilledTitles) backfilledTitles = [NSMutableDictionary dictionary];
    backfilledTitles[url] = title;
}
static void add_candidate(NSString *url, NSString *title, NSDictionary *headers, NSString *source) {}
static void mlog(NSString *format, ...) {}
#include "CaptureParser.inc"
static id muse_object_property(id object, SEL selector) {
    if (!object || ![object respondsToSelector:selector]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(object, selector);
}
#include "TitleSelection.inc"

static BOOL muse_install_media_hook(NSString *name, NSString *methodName, unsigned int arguments,
                                    char resultType, IMP replacement, IMP *original) {
    if (*original) return YES;
    Class cls = NSClassFromString(name);
    SEL selector = NSSelectorFromString(methodName);
    Method method = class_getInstanceMethod(cls, selector);
    if (!method || method_getNumberOfArguments(method) != arguments) return NO;
    char *type = method_copyReturnType(method);
    BOOL valid = type && type[0] == resultType;
    free(type);
    for (unsigned int index = 2; valid && index < arguments; index++) {
        char *argument = method_copyArgumentType(method, index);
        valid = argument && argument[0] == '@';
        free(argument);
    }
    if (!valid) return NO;
    *original = method_getImplementation(method);
    class_replaceMethod(cls, selector, replacement, method_getTypeEncoding(method));
    return YES;
}
#include "FlutterTitleHooks.inc"

static void require(BOOL ok, NSString *message) {
    if (!ok) { fprintf(stderr, "FAIL: %s\n", message.UTF8String); exit(1); }
}
static void flush(void) { dispatch_sync(gMediaCaptureQueue, ^{}); }
static SemanticsObject *node(NSString *label, CGRect frame, NSArray *children) {
    static int32_t nextId;
    SemanticsObject *object = [SemanticsObject new];
    object.uid = ++nextId;
    object.frame = frame;
    object.accessibilityLabel = label;
    object.children = children ?: @[];
    for (SemanticsObject *child in children) child.parent = object;
    return object;
}
static void register_nodes(SemanticsObject *object) {
    [object setSemanticsNode:NULL];
    for (SemanticsObject *child in object.children) register_nodes(child);
}

int main(void) {
    @autoreleasepool {
        gMediaCaptureQueue = dispatch_queue_create("test.title", DISPATCH_QUEUE_SERIAL);
        gReady = YES;
        muse_retry_flutter_semantics_hook(0);
        require(atomic_load(&gFlutterSemanticsHookInstalled) && atomic_load(&gFlutterTouchHooksInstalled),
                @"native semantics and all touch hooks installed");
        require(gFlutterActivateOriginal != NULL, @"accessibility activation hook installed");
        FlutterViewController *controller = [FlutterViewController new];
        UIView *view = [UIView new]; view.window = [NSObject new]; controller.viewIfLoaded = view;
        NSString *first = @"桥本有菜[LTX]SNIS-632 新人NO.1STYLE 桥本有菜AV出道";
        NSString *clicked = @"[LTX]新有菜 黑丝封神之作";
        SemanticsObject *firstCard = node(first, CGRectMake(20, 40, 200, 110), nil);
        SemanticsObject *image = node(nil, CGRectMake(20, 180, 200, 70), nil);
        SemanticsObject *title = node(clicked, CGRectMake(20, 250, 200, 40), nil);
        SemanticsObject *card = node(nil, CGRectMake(20, 180, 200, 110), @[image, title]);
        SemanticsObject *root = node(nil, CGRectMake(20, 40, 200, 400), @[firstCard, card]);
        root.accessibilityContainer = view;
        register_nodes(root);
        require(originalNodeUpdates == 5 && atomic_load(&gFlutterSemanticsTitlesCaptured) == 2,
                @"node updates preserved and registered");
        flush();
        require(gFlutterSelectedTitle == nil, @"page load alone never selects the first title");

        UITouch *touch = [UITouch new]; touch.position = CGPointMake(60, 170); touch.timestamp = 1;
        NSSet *touches = [NSSet setWithObject:touch]; UIEvent *event = [UIEvent new]; event.allTouches = touches;
        [controller touchesBegan:touches withEvent:event];
        // Simulate Flutter updating/reordering the list before touch-up.
        root.children = @[card, firstCard];
        firstCard.accessibilityLabel = @"[LTX]刷新后的第一条视频 仍然不是点击的视频";
        [firstCard setSemanticsNode:NULL];
        touch.timestamp = 1.2;
        [controller touchesEnded:touches withEvent:event];
        flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"image tap selects second video despite first title and list refresh");
        __block NSString *bound;
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(@"https://cdn.example/MIDV-530-LXT.mp4"); });
        require([bound isEqualToString:clicked], @"clicked title is bound to actual next media");

        // A scroll beginning over the first card must not select its title.
        touch.position = CGPointMake(60, 20); touch.timestamp = 2;
        [controller touchesBegan:touches withEvent:event];
        touch.position = CGPointMake(60, 65); touch.timestamp = 2.1;
        [controller touchesMoved:touches withEvent:event];
        touch.timestamp = 2.2; [controller touchesEnded:touches withEvent:event]; flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"scroll does not select first card");
        touch.position = CGPointMake(60, 20); touch.timestamp = 3;
        [controller touchesBegan:touches withEvent:event];
        [controller touchesCancelled:touches withEvent:event]; flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"cancelled gesture leaves clicked title unchanged");
        require(originalBegan == 3 && originalMoved == 1 && originalEnded == 2 && originalCancelled == 1,
                @"original Flutter touch callbacks preserved exactly once");
        require([title accessibilityActivate] && originalActivations == 1, @"original accessibility activation preserved");
        flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"accessibility activation uses the selected node");

        // Reproduce r2: an empty/control tap between selection and AVPlayer
        // cleared the valid title. The retained title must survive this tap.
        dispatch_sync(gMediaCaptureQueue, ^{ gFlutterTitleSelection = [MuseTitleSelection new]; });
        touch.position = CGPointMake(60, 170); touch.timestamp = 4;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 4.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        touch.position = CGPointMake(180, 350); touch.timestamp = 5;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 5.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"empty/control tap cannot erase captured video title");
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(@"https://cdn.example/after-controls.mp4"); });
        require([bound isEqualToString:clicked], @"player source after a control tap still binds clicked title");

        // Reproduce a player created before touch-up: it has already been seen
        // by the model, but the title must be backfilled for that exact gesture.
        NSString *earlyURL = @"https://cdn.example/early-player.mp4";
        touch.position = CGPointMake(60, 170); touch.timestamp = 6;
        [controller touchesBegan:touches withEvent:event];
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(earlyURL); });
        require(bound == nil, @"uncommitted tap does not label an early player yet");
        touch.timestamp = 6.1; [controller touchesEnded:touches withEvent:event]; flush();
        require([backfilledTitles[earlyURL] isEqualToString:clicked], @"touch-up backfills the player that changed during this tap");
        require([gFlutterTitleEvents.lastObject containsString:@"已补回"], @"race recovery is diagnosed");

        // Flattened Flutter semantics: image/title can be sibling list nodes,
        // without a native card parent. The title must stay in the tapped column.
        SemanticsObject *leftImage = node(nil, CGRectMake(20, 40, 90, 70), nil);
        SemanticsObject *leftTitle = node(@"[LTX]左边另外一条视频", CGRectMake(20, 110, 90, 35), nil);
        SemanticsObject *rightImage = node(nil, CGRectMake(130, 40, 90, 70), nil);
        SemanticsObject *rightTitle = node(clicked, CGRectMake(130, 110, 90, 35), nil);
        SemanticsObject *flatRoot = node(nil, CGRectMake(20, 40, 200, 400), @[leftImage, leftTitle, rightImage, rightTitle]);
        flatRoot.accessibilityContainer = view;
        gFlutterSemanticObjects = [NSHashTable weakObjectsHashTable]; register_nodes(flatRoot);
        touch.position = CGPointMake(140, 20); touch.timestamp = 7;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 7.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        require([gFlutterSelectedTitle isEqualToString:clicked], @"flattened image/title siblings use the tapped right column");
        touch.position = CGPointMake(140, 80); touch.timestamp = 8;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 8.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        require([gFlutterSelectedNode isEqualToString:muse_flutter_node_id(rightTitle)], @"direct title tap selects exact text node");

        // Reproduce the r3 phone report: the first title bound to MIDV-530,
        // then the next image touch returned no VoiceOver node. A card can
        // contain its title while its image has no separate semantics node.
        NSString *secondTitle = @"[LTX]第二个视频自己的标题";
        SemanticsObject *firstText = node(clicked, CGRectMake(20, 135, 90, 35), nil);
        SemanticsObject *secondText = node(secondTitle, CGRectMake(130, 135, 90, 35), nil);
        SemanticsObject *rawFirstCard = node(nil, CGRectMake(20, 40, 90, 130), @[firstText]);
        SemanticsObject *rawSecondCard = node(nil, CGRectMake(130, 40, 90, 130), @[secondText]);
        SemanticsObject *rawRoot = node(nil, CGRectMake(20, 40, 200, 650), @[rawFirstCard, rawSecondCard]);
        rawRoot.accessibilityContainer = view;
        // Only the root updated: children must come from the live tree, not
        // from which individual setSemanticsNode callbacks happened to run.
        gFlutterSemanticObjects = [NSHashTable weakObjectsHashTable]; [rawRoot setSemanticsNode:NULL];
        nativeSearchDisabled = YES;
        touch.position = CGPointMake(145, 30); touch.timestamp = 9;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 9.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        require([gFlutterSelectedTitle isEqualToString:secondTitle], @"second card image without native hit reads its own contained title");
        require([gFlutterTouchMatch isEqualToString:@"卡片范围"], @"exact card fallback is diagnosed");
        NSString *secondURL = @"https://cdn.example/MIDV-592-LXT.mp4";
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(secondURL); });
        require([bound isEqualToString:secondTitle], @"MIDV-592 gets the second selected title instead of candidate 2 or MIDV-530 title");

        // A no-node tap in blank page space must never choose the first/nearest
        // title. A search/control node inside a card must also be rejected.
        NSString *selectedNode = nil;
        touch.position = CGPointMake(145, 240);
        require(muse_flutter_title_for_touch(controller, touch, nil, &selectedNode) == nil, @"blank space does not select a nearby title");
        SemanticsObject *search = node(@"输入你想搜索的内容", CGRectMake(130, 40, 90, 40), nil);
        search.parent = rawSecondCard; rawSecondCard.children = @[secondText, search];
        touch.position = CGPointMake(145, 20);
        require(muse_flutter_title_for_touch(controller, touch, nil, &selectedNode) == nil, @"search field overlap blocks card fallback");
        require(muse_capture_semantic_title(search.accessibilityLabel) == nil, @"device search placeholder is filtered");

        // When an existing card is reused for another video without updating
        // the registry, capture its current text and bind the next address.
        rawSecondCard.children = @[secondText];
        NSString *thirdTitle = @"[LTX]复用卡片后的第三个视频";
        secondText.accessibilityLabel = thirdTitle;
        touch.position = CGPointMake(145, 30); touch.timestamp = 10;
        [controller touchesBegan:touches withEvent:event]; touch.timestamp = 10.1;
        [controller touchesEnded:touches withEvent:event]; flush();
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(@"https://cdn.example/MIDV-600-LXT.mp4"); });
        require([bound isEqualToString:thirdTitle], @"later reused card reads fresh title on each click");
        dispatch_sync(gMediaCaptureQueue, ^{ bound = muse_title_for_current_media(secondURL); });
        require([bound isEqualToString:secondTitle], @"switching again preserves the second video's own title");
        require(gFlutterTitleEvents.count <= 12, @"diagnostic history is bounded");
        puts("PASS: sequential video titles, nil native image hit, live/reused cards, search rejection, control retention, early source and original callbacks");
    }
    return 0;
}
