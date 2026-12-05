// ───────────────────────── 网络调用 ─────────────────────────
enum {
    MuseIoRead, MuseIoWrite, MuseIoRecv, MuseIoRecvFrom,
    MuseIoRecvMsg, MuseIoSend, MuseIoSendTo, MuseIoSendMsg, MuseIoCount
};
static _Atomic(unsigned long long) gCaptureIoCalls[MuseIoCount];
static _Atomic(size_t) gCaptureQueuedBytes;
static __thread unsigned int gCaptureDepth;
static dispatch_queue_t gCaptureQueue;
static dispatch_source_t gCaptureTimer;
static const size_t kCaptureQueueBudget = 8 * 1024 * 1024;

static void muse_capture_vectors(int fd, const struct iovec *vectors, size_t count,
                                 size_t length, BOOL reading) {
    if (!length || length > kCaptureQueueBudget || !vectors || !gCaptureQueue) return;
    int type = 0;
    socklen_t typeLength = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &typeLength) != 0 || type != SOCK_STREAM) return;
    size_t queued = atomic_fetch_add(&gCaptureQueuedBytes, length);
    if (queued > kCaptureQueueBudget - length) {
        atomic_fetch_sub(&gCaptureQueuedBytes, length);
        return;
    }
    @try {
        @autoreleasepool {
            NSMutableData *data = [NSMutableData dataWithCapacity:length];
            size_t remaining = length;
            for (size_t i = 0; i < count && remaining; i++) {
                size_t part = MIN(vectors[i].iov_len, remaining);
                if (part) [data appendBytes:vectors[i].iov_base length:part];
                remaining -= part;
            }
            if (remaining) {
                atomic_fetch_sub(&gCaptureQueuedBytes, length);
                return;
            }
            dispatch_async(gCaptureQueue, ^{
                @autoreleasepool {
                    gCaptureDepth++;
                    @try {
                        muse_capture_feed(fd, data, reading);
                    } @catch (NSException *exception) {
                        muse_capture_close(fd);
                        mlog(@"抓取解析异常: %@", exception.name);
                    } @finally {
                        gCaptureDepth--;
                        atomic_fetch_sub(&gCaptureQueuedBytes, length);
                    }
                }
            });
        }
    } @catch (__unused NSException *exception) {
        atomic_fetch_sub(&gCaptureQueuedBytes, length);
    }
}

static void muse_capture_bytes(int fd, const void *bytes, size_t length, BOOL reading) {
    struct iovec vector = { .iov_base = (void *)bytes, .iov_len = length };
    muse_capture_vectors(fd, &vector, 1, length, reading);
}

static void muse_capture_start(void) {
    gCaptureQueue = dispatch_queue_create("MuseHook.capture", DISPATCH_QUEUE_SERIAL);
    gCaptureTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gCaptureQueue);
    dispatch_source_set_timer(gCaptureTimer, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC),
                              10 * NSEC_PER_SEC, NSEC_PER_SEC);
    dispatch_source_set_event_handler(gCaptureTimer, ^{
        @autoreleasepool {
            gCaptureDepth++;
            [gLock lock];
            NSUInteger candidates = gCands.count;
            [gLock unlock];
            mlog(@"网络抓取 read=%llu write=%llu recv=%llu recvfrom=%llu recvmsg=%llu "
                  "send=%llu sendto=%llu sendmsg=%llu HTTP=%lu 候选=%lu",
                 atomic_load(&gCaptureIoCalls[MuseIoRead]), atomic_load(&gCaptureIoCalls[MuseIoWrite]),
                 atomic_load(&gCaptureIoCalls[MuseIoRecv]), atomic_load(&gCaptureIoCalls[MuseIoRecvFrom]),
                 atomic_load(&gCaptureIoCalls[MuseIoRecvMsg]), atomic_load(&gCaptureIoCalls[MuseIoSend]),
                 atomic_load(&gCaptureIoCalls[MuseIoSendTo]), atomic_load(&gCaptureIoCalls[MuseIoSendMsg]),
                 (unsigned long)gCaptureHttpMessages, (unsigned long)candidates);
            gCaptureDepth--;
        }
    });
    dispatch_resume(gCaptureTimer);
}

// 同一 dylib 内的原始符号调用由 dyld 保留，深度计数处理 libSystem 内部的嵌套调用。
static ssize_t my_read(int fd, void *buffer, size_t length) {
    if (!gReady) return read(fd, buffer, length);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = read(fd, buffer, length);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoRead], 1);
        if (result > 0) muse_capture_bytes(fd, buffer, (size_t)result, YES);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_write(int fd, const void *buffer, size_t length) {
    if (!gReady) return write(fd, buffer, length);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = write(fd, buffer, length);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoWrite], 1);
        if (result > 0) muse_capture_bytes(fd, buffer, (size_t)result, NO);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_recv(int fd, void *buffer, size_t length, int flags) {
    if (!gReady) return recv(fd, buffer, length, flags);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = recv(fd, buffer, length, flags);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoRecv], 1);
        if (result > 0 && !(flags & MSG_PEEK)) muse_capture_bytes(fd, buffer, (size_t)result, YES);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_recvfrom(int fd, void *buffer, size_t length, int flags,
                           struct sockaddr *address, socklen_t *addressLength) {
    if (!gReady) return recvfrom(fd, buffer, length, flags, address, addressLength);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = recvfrom(fd, buffer, length, flags, address, addressLength);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoRecvFrom], 1);
        if (result > 0 && !(flags & MSG_PEEK)) muse_capture_bytes(fd, buffer, (size_t)result, YES);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_recvmsg(int fd, struct msghdr *message, int flags) {
    if (!gReady) return recvmsg(fd, message, flags);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = recvmsg(fd, message, flags);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoRecvMsg], 1);
        if (result > 0 && !(flags & MSG_PEEK))
            muse_capture_vectors(fd, message->msg_iov, (size_t)message->msg_iovlen, (size_t)result, YES);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_send(int fd, const void *buffer, size_t length, int flags) {
    if (!gReady) return send(fd, buffer, length, flags);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = send(fd, buffer, length, flags);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoSend], 1);
        if (result > 0) muse_capture_bytes(fd, buffer, (size_t)result, NO);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_sendto(int fd, const void *buffer, size_t length, int flags,
                         const struct sockaddr *address, socklen_t addressLength) {
    if (!gReady) return sendto(fd, buffer, length, flags, address, addressLength);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = sendto(fd, buffer, length, flags, address, addressLength);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoSendTo], 1);
        if (result > 0) muse_capture_bytes(fd, buffer, (size_t)result, NO);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static ssize_t my_sendmsg(int fd, const struct msghdr *message, int flags) {
    if (!gReady) return sendmsg(fd, message, flags);
    BOOL outer = ++gCaptureDepth == 1;
    ssize_t result = sendmsg(fd, message, flags);
    int savedErrno = errno;
    if (outer) {
        atomic_fetch_add(&gCaptureIoCalls[MuseIoSendMsg], 1);
        if (result > 0)
            muse_capture_vectors(fd, message->msg_iov, (size_t)message->msg_iovlen, (size_t)result, NO);
    }
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

static int my_close(int fd) {
    if (!gReady) return close(fd);
    BOOL outer = ++gCaptureDepth == 1;
    int result = close(fd);
    int savedErrno = errno;
    if (outer && result == 0 && gCaptureQueue)
        dispatch_async(gCaptureQueue, ^{
            @autoreleasepool {
                gCaptureDepth++;
                @try { muse_capture_close(fd); }
                @catch (__unused NSException *exception) {}
                gCaptureDepth--;
            }
        });
    gCaptureDepth--;
    errno = savedErrno;
    return result;
}

#define DYLD_INTERPOSE(_replacement, _replacee)                                   \
    __attribute__((used)) static struct {                                         \
        const void *replacement;                                                  \
        const void *replacee;                                                     \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {     \
        (const void *)(unsigned long)&_replacement,                               \
        (const void *)(unsigned long)&_replacee};

DYLD_INTERPOSE(my_read, read)
DYLD_INTERPOSE(my_write, write)
DYLD_INTERPOSE(my_recv, recv)
DYLD_INTERPOSE(my_recvfrom, recvfrom)
DYLD_INTERPOSE(my_recvmsg, recvmsg)
DYLD_INTERPOSE(my_send, send)
DYLD_INTERPOSE(my_sendto, sendto)
DYLD_INTERPOSE(my_sendmsg, sendmsg)
DYLD_INTERPOSE(my_close, close)
