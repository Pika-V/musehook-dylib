#import <Foundation/Foundation.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdarg.h>

static _Atomic(BOOL) gReady;
static NSLock *gLock;
static NSMutableArray<NSDictionary *> *gCands;
static NSMutableSet<NSString *> *gTestURLs;

static void add_candidate(NSString *url, NSString *title, NSDictionary *headers, NSString *titleSource) {
    [gLock lock];
    for (NSUInteger index = 0; index < gCands.count; index++) {
        NSDictionary *candidate = gCands[index];
        if (![candidate[@"url"] isEqualToString:url]) continue;
        if (title.length) {
            NSMutableDictionary *updated = [candidate mutableCopy];
            updated[@"title"] = title;
            updated[@"titleSource"] = titleSource ?: @"";
            gCands[index] = updated;
        }
        [gLock unlock];
        return;
    }
    [gTestURLs addObject:url];
    [gCands addObject:@{@"url": url, @"title": title ?: @"", @"headers": headers ?: @{},
                        @"titleSource": titleSource ?: @""}];
    [gLock unlock];
}

static void mlog(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *message = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    (void)message;
}

#include "../CaptureParser.inc"
#include "../CaptureHooks.inc"

void muse_test_start(void) {
    @autoreleasepool {
        gLock = [NSLock new];
        gCands = [NSMutableArray new];
        gTestURLs = [NSMutableSet new];
        muse_capture_start();
        gReady = YES;
    }
}

unsigned long muse_test_count(void) {
    __block NSUInteger count = 0;
    dispatch_sync(gCaptureQueue, ^{ count = gCands.count; });
    return (unsigned long)count;
}

unsigned int muse_test_calls(void) {
    unsigned int mask = 0;
    for (NSUInteger index = 0; index < MuseIoCount; index++) {
        if (atomic_load(&gCaptureIoCalls[index])) mask |= 1u << index;
    }
    return mask;
}
