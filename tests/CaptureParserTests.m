
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>

static NSMutableArray<NSDictionary *> *testCandidates;
static NSMutableSet<NSString *> *testSeen;

static void add_candidate(NSString *url, NSString *title, NSDictionary *headers, NSString *titleSource) {
    for (NSUInteger index = 0; index < testCandidates.count; index++) {
        NSDictionary *candidate = testCandidates[index];
        if (![candidate[@"url"] isEqualToString:url]) continue;
        if (title.length) {
            NSMutableDictionary *updated = [candidate mutableCopy];
            updated[@"title"] = title;
            updated[@"titleSource"] = titleSource ?: @"";
            testCandidates[index] = updated;
        }
        return;
    }
    [testSeen addObject:url];
    [testCandidates addObject:@{@"url": url, @"title": title ?: @"", @"headers": headers ?: @{},
                                @"titleSource": titleSource ?: @""}];
}

static void mlog(NSString *format, ...) {
    (void)format;
}

#include "CaptureParser.inc"

static void test_require(BOOL condition, NSString *message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message.UTF8String);
        exit(1);
    }
}

static void test_reset(void) {
    for (NSNumber *fd in gCaptureConnections.allKeys) muse_capture_close(fd.intValue);
    [testCandidates removeAllObjects];
    [testSeen removeAllObjects];
    gCaptureHttpMessages = 0;
}

static NSData *test_bytes(NSString *text) {
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

static void test_feed(int fd, NSString *text, BOOL reading) {
    muse_capture_feed(fd, test_bytes(text), reading);
}

static void test_feed_parts(int fd, NSData *data, NSUInteger size, BOOL reading) {
    for (NSUInteger offset = 0; offset < data.length; offset += size) {
        NSUInteger length = MIN(size, data.length - offset);
        muse_capture_feed(fd, [data subdataWithRange:NSMakeRange(offset, length)], reading);
    }
}

static NSDictionary *test_candidate(NSString *url) {
    for (NSDictionary *candidate in testCandidates) {
        if ([candidate[@"url"] isEqualToString:url]) return candidate;
    }
    return nil;
}

static void test_request(int fd, NSString *path, NSString *host, BOOL reading) {
    test_feed(fd, [NSString stringWithFormat:@"GET %@ HTTP/1.1\r\nHost: %@\r\n\r\n", path, host], reading);
}

static NSData *test_response(NSData *body, NSString *extraHeaders) {
    NSString *header = [NSString stringWithFormat:@"HTTP/1.1 200 OK\r\nContent-Length: %lu\r\n%@\r\n",
                        (unsigned long)body.length, extraHeaders ?: @""];
    NSMutableData *message = [test_bytes(header) mutableCopy];
    [message appendData:body];
    return message;
}

static NSData *test_json(id object) {
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:object options:0 error:&error];
    test_require(data != nil, error.localizedDescription);
    return data;
}

static void test_fragmented_signed_url(void) {
    test_reset();
    test_request(10, @"/api/video", @"api.example", NO);
    NSString *url = @"https://cdn.example/index.m3u8?sig=abc%2Fdef+ghi&expires=123";
    NSData *body = test_json(@{@"title": @"Video", @"url": url});
    NSData *message = test_response(body, @"Content-Type: application/json\r\n");
    NSData *marker = test_bytes(@"sig=abc");
    NSRange split = [message rangeOfData:marker options:0 range:NSMakeRange(0, message.length)];
    test_require(split.location != NSNotFound, @"signed URL test marker");
    NSUInteger prefixLength = NSMaxRange(split);
    muse_capture_feed(10, [message subdataWithRange:NSMakeRange(0, prefixLength)], YES);
    test_require(testCandidates.count == 0, @"partial signature was added prematurely");
    test_feed_parts(10, [message subdataWithRange:NSMakeRange(prefixLength, message.length - prefixLength)], 3, YES);
    test_require(testCandidates.count == 1, @"fragmented URL candidate count");
    test_require([test_candidate(url)[@"title"] isEqualToString:@"Video"], @"fragmented URL/title");
}

static void test_escaped_json_title_and_url(void) {
    test_reset();
    test_request(11, @"/api/video", @"api.example", NO);
    NSString *json = @"{\"title\":\"\\u4e2d\\u6587\\\"片名\\\"\",\"url\":\"https:\\u002f\\u002fcdn.example\\u002findex.M3U8?sig=a%2Fb+c\"}";
    NSData *message = test_response(test_bytes(json), @"Content-Type: application/json\r\n");
    test_feed_parts(11, message, 1, YES);
    NSString *url = @"https://cdn.example/index.M3U8?sig=a%2Fb+c";
    test_require(testCandidates.count == 1, @"escaped JSON candidate count");
    test_require([test_candidate(url)[@"title"] isEqualToString:@"中文\"片名\""], @"escaped JSON title decoding");
}

static void test_raw_fragmented_quoted_url(void) {
    test_reset();
    test_feed(12, @"{\"url\":\"https:\\/\\/cdn.example\\/index.m3u8?sig=a\\u0042", YES);
    test_require(testCandidates.count == 0, @"unterminated quoted URL was added");
    test_feed(12, @"%2Fc+z\"}", YES);
    NSString *url = @"https://cdn.example/index.m3u8?sig=aB%2Fc+z";
    test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"raw escaped fragmented URL");
    test_reset();
    test_feed(13, @"{\"url\":\"https://cdn.example/index.m3u8?sig=partial", YES);
    muse_capture_close(13);
    test_require(testCandidates.count == 0, @"close accepted an unterminated JSON URL");
    test_reset();
    test_feed(14, @"{\"title\":\"Waiting Title\",\"url\":\"https://cdn.example/wait.m3u8?sig=a%2Fb+c\"", YES);
    test_require(testCandidates.count == 0, @"raw JSON URL was added before the enclosing object completed");
    test_feed(14, @"}", YES);
    test_require([test_candidate(@"https://cdn.example/wait.m3u8?sig=a%2Fb+c")[@"title"] isEqualToString:@"Waiting Title"],
                 @"raw JSON title was lost when the URL string arrived first");
}

static void test_two_connections_and_object_titles(void) {
    test_reset();
    test_request(20, @"/first", @"api.example", NO);
    test_request(21, @"/second", @"api.example", NO);
    NSString *firstURL = @"https://one.example/a.m3u8?key=one";
    NSString *secondURL = @"https://two.example/b.m3u8?key=two";
    NSData *first = test_response(test_json(@{@"title": @"First", @"url": firstURL}), nil);
    NSData *second = test_response(test_json(@{@"title": @"Second", @"url": secondURL}), nil);
    NSUInteger firstSplit = first.length / 2;
    muse_capture_feed(20, [first subdataWithRange:NSMakeRange(0, firstSplit)], YES);
    test_feed_parts(21, second, 5, YES);
    muse_capture_feed(20, [first subdataWithRange:NSMakeRange(firstSplit, first.length - firstSplit)], YES);
    test_require([test_candidate(firstURL)[@"title"] isEqualToString:@"First"], @"first fd title");
    test_require([test_candidate(secondURL)[@"title"] isEqualToString:@"Second"], @"second fd title");
    test_request(22, @"/nested", @"api.example", NO);
    NSString *childURL = @"https://cdn.example/child.m3u8";
    NSString *albumURL = @"https://cdn.example/album.m3u8";
    NSDictionary *nested = @{@"title": @"Album", @"items": @[
        @{@"title": @"Child", @"url": childURL}, @{@"url": albumURL}
    ]};
    muse_capture_feed(22, test_response(test_json(nested), nil), YES);
    test_require([test_candidate(childURL)[@"title"] isEqualToString:@"Child"], @"same-object title");
    test_require([test_candidate(albumURL)[@"title"] isEqualToString:@"Album"], @"inherited parent title");
}

static void test_direct_mp4_and_flutter_title_fields(void) {
    test_reset();
    NSString *url = @"https://46e9nz.example/one/original/LXT/MIDV-530-LXT.mp4";
    NSString *title = @"[LTX]新有菜 黑丝封神之作";
    add_candidate(url, nil, nil, nil); // The AVPlayer URL may arrive before its API response.
    test_request(24, @"/api/video/detail", @"api.example", NO);
    NSDictionary *video = @{@"video_title": title, @"title": @"generic fallback",
                            @"video_name": @"MIDV-530-LXT", @"video_url": url};
    muse_capture_feed(24, test_response(test_json(video), @"Content-Type: application/json\r\n"), YES);
    test_require(testCandidates.count == 1, @"direct MP4 response updates the existing AVPlayer candidate");
    test_require([test_candidate(url)[@"title"] isEqualToString:title], @"video_title has priority over generic title and video_name");
    test_require([test_candidate(url)[@"titleSource"] isEqualToString:@"Flutter HTTP JSON"], @"HTTP title source recorded");

    test_reset();
    NSString *fallbackURL = @"https://cdn.example/backup.m4v";
    test_request(25, @"/api/video/alternate", @"api.example", NO);
    muse_capture_feed(25, test_response(test_json(@{@"video_name": @"备用片名", @"url": fallbackURL}), nil), YES);
    test_require([test_candidate(fallbackURL)[@"title"] isEqualToString:@"备用片名"], @"video_name is used when video_title is absent");
}

static void test_flutter_semantics_title(void) {
    test_reset();
    NSString *url = @"https://46e9nz.example/one/original/LXT/MIDV-530-LXT.mp4";
    NSString *title = @"[LTX]新有菜 黑丝封神之作";
    test_require([muse_capture_semantic_title(title) isEqualToString:title], @"Flutter semantics title is read as app text");
    test_require(muse_capture_semantic_title_score(title) >
                 muse_capture_semantic_title_score(@"播放列表中有很多其他内容以及视频相关的推荐片段"),
                 @"tagged video title is preferred to surrounding page copy");
    test_require(muse_capture_semantic_title(@"播放按钮") == nil, @"player controls are not titles");
    test_require(muse_capture_semantic_title(@"MIDV-530-LXT.mp4") == nil, @"filename is not used as a semantic title");
    add_candidate(url, nil, nil, nil);
    add_candidate(url, muse_capture_semantic_title(title), nil, @"Flutter 语义树");
    test_require(testCandidates.count == 1, @"Flutter semantic title updates existing player URL");
    test_require([test_candidate(url)[@"title"] isEqualToString:title], @"semantic title is retained for download naming");
    test_require([test_candidate(url)[@"titleSource"] isEqualToString:@"Flutter 语义树"], @"semantic source is diagnosed");
}

static void test_chunked_split_url(void) {
    test_reset();
    test_request(23, @"/api/list", @"api.example", NO);
    NSString *url = @"https://cdn.example/index.m3u8?sig=first%2Fsecond+third";
    NSData *body = test_json(@{@"title": @"Chunked", @"url": url});
    NSMutableData *message = [test_bytes(@"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: application/json\r\n\r\n") mutableCopy];
    for (NSUInteger offset = 0; offset < body.length; offset += 11) {
        NSUInteger count = MIN((NSUInteger)11, body.length - offset);
        [message appendData:test_bytes([NSString stringWithFormat:@"%lx;part=yes\r\n", (unsigned long)count])];
        [message appendData:[body subdataWithRange:NSMakeRange(offset, count)]];
        [message appendData:test_bytes(@"\r\n")];
    }
    [message appendData:test_bytes(@"0\r\nChecksum: ignored\r\n\r\n")];
    test_feed_parts(23, message, 2, YES);
    test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"dechunked URL");
    test_require([test_candidate(url)[@"title"] isEqualToString:@"Chunked"], @"dechunked title");
}

static void test_loopback_query_and_server_direction(void) {
    test_reset();
    NSString *path = @"/parse?url=https%3A%2F%2Fcdn.example%2Findex.m3u8%3Fsig%3Da%252Fb%2Bc";
    NSString *url = @"https://cdn.example/index.m3u8?sig=a%2Fb+c";
    NSString *request = [NSString stringWithFormat:@"GET %@ HTTP/1.1\r\nHost: localhost:6001\r\n\r\n", path];
    test_feed_parts(30, test_bytes(request), 3, YES);
    test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"outer query decode/signature preservation");
    test_reset();
    test_request(31, @"/parse?topicId=123", @"localhost:6006", YES);
    test_require(testCandidates.count == 0, @"topicId request was added before an HLS response");
    muse_capture_feed(31, test_response(test_bytes(@"{\"ok\":true}"), nil), NO);
    test_require(testCandidates.count == 0, @"non-HLS topicId response was added");
    test_request(31, @"/parse?topicId=123", @"localhost:6006", YES);
    test_feed_parts(31, test_response(test_bytes(@"#EXTM3U\n#EXTINF:5,\nsegment.ts\n"), @"Content-Type: application/vnd.apple.mpegurl\r\n"), 4, NO);
    test_require(testCandidates.count == 1 &&
                 test_candidate(@"http://localhost:6006/parse?topicId=123") != nil, @"server-direction HLS response association");
}

static void test_close_delimited(void) {
    test_reset();
    test_request(40, @"/api/video", @"api.example", NO);
    NSString *url = @"https://cdn.example/close.m3u8?sig=complete";
    NSMutableData *message = [test_bytes(@"HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n\r\n") mutableCopy];
    [message appendData:test_json(@{@"title": @"Closed", @"url": url})];
    test_feed_parts(40, message, 7, YES);
    test_require(testCandidates.count == 0, @"close-delimited body completed before close");
    muse_capture_close(40);
    test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"close-delimited capture");
}

static NSData *test_compress(NSData *data, int windowBits) {
    z_stream stream = {0};
    test_require(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, windowBits, 8, Z_DEFAULT_STRATEGY) == Z_OK,
                 @"compression initialization");
    NSMutableData *output = [NSMutableData dataWithLength:deflateBound(&stream, data.length)];
    stream.next_in = (Bytef *)data.bytes;
    stream.avail_in = (uInt)data.length;
    stream.next_out = output.mutableBytes;
    stream.avail_out = (uInt)output.length;
    int status = deflate(&stream, Z_FINISH);
    test_require(status == Z_STREAM_END, @"compression completion");
    output.length = stream.total_out;
    deflateEnd(&stream);
    return output;
}

static void test_gzip_and_deflate(void) {
    for (NSNumber *windowBits in @[@(15 + 16), @15, @(-15)]) {
        test_reset();
        test_request(41, @"/api/video", @"api.example", NO);
        NSString *url = @"https://cdn.example/compressed.m3u8?sig=a%2Fb+c";
        NSData *compressed = test_compress(test_json(@{@"title": @"Compressed", @"url": url}), windowBits.intValue);
        NSString *encoding = windowBits.intValue == 31 ? @"gzip" : @"deflate";
        NSString *headers = [NSString stringWithFormat:@"Content-Type: application/json\r\nContent-Encoding: %@\r\n", encoding];
        test_feed_parts(41, test_response(compressed, headers), 7, YES);
        test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"compressed response capture");
    }
}

static void test_request_fragment_and_redirect(void) {
    test_reset();
    test_feed(50, @"GET /index.m3u8?sig=first", NO);
    test_require(testCandidates.count == 0, @"request target completed before headers");
    test_feed(50, @"%2Fsecond+third HTTP/1.1\r\nHost: cdn.example\r\n\r\n", NO);
    NSString *url = @"http://cdn.example/index.m3u8?sig=first%2Fsecond+third";
    test_require(testCandidates.count == 1 && test_candidate(url) != nil, @"relative request URL reconstruction");
    test_reset();
    test_request(51, @"/old/page", @"cdn.example", NO);
    test_feed(51, @"HTTP/1.1 302 Found\r\nLocation: ../video/index.m3u8?sig=a%2Fb+c\r\nContent-Length: 0\r\n\r\n", YES);
    test_require(test_candidate(@"http://cdn.example/video/index.m3u8?sig=a%2Fb+c") != nil, @"relative Location URL");
    test_reset();
    NSString *matrixPath = @"/session;id=7/index.m3u8;token=abc%2Fdef+ghi";
    test_request(52, matrixPath, @"cdn.example", NO);
    test_require(test_candidate(@"http://cdn.example/session;id=7/index.m3u8;token=abc%2Fdef+ghi") != nil,
                 @"HLS matrix parameters were rejected or modified");
}

static void test_binary_and_memory_bounds(void) {
    test_reset();
    NSMutableData *tls = [NSMutableData dataWithLength:16384];
    ((unsigned char *)tls.mutableBytes)[0] = 0x17;
    for (NSUInteger index = 0; index < 64; index++) muse_capture_feed(60, tls, YES);
    MuseCaptureConnection *connection = gCaptureConnections[@60];
    test_require(connection->reading->buffer.length == 0 && connection->reading->body.length == 0,
                 @"TLS bytes retained as text");
    for (int fd = 100; fd < 140; fd++) test_feed(fd, @"GET ", NO);
    test_require(gCaptureConnections.count <= kCaptureConnectionLimit, @"connection limit");
    test_reset();
    test_request(61, @"/large.ts", @"cdn.example", NO);
    NSUInteger length = kCaptureBodyLimit + 128;
    test_feed(61, [NSString stringWithFormat:@"HTTP/1.1 200 OK\r\nContent-Length: %lu\r\n\r\n", (unsigned long)length], YES);
    NSMutableData *large = [NSMutableData dataWithLength:length];
    memset(large.mutableBytes, 0x47, large.length);
    test_feed_parts(61, large, 16384, YES);
    test_require(testCandidates.count == 0, @"binary body generated a candidate");
    test_request(61, @"/api/next", @"cdn.example", NO);
    NSString *url = @"https://cdn.example/next.m3u8";
    muse_capture_feed(61, test_response(test_json(@{@"url": url}), nil), YES);
    test_require(test_candidate(url) != nil, @"large-body discard lost subsequent message framing");
}

int main(void) {
    @autoreleasepool {
        testCandidates = [NSMutableArray array];
        testSeen = [NSMutableSet set];
        test_fragmented_signed_url();
        test_escaped_json_title_and_url();
        test_raw_fragmented_quoted_url();
        test_two_connections_and_object_titles();
        test_direct_mp4_and_flutter_title_fields();
        test_flutter_semantics_title();
        test_chunked_split_url();
        test_loopback_query_and_server_direction();
        test_close_delimited();
        test_gzip_and_deflate();
        test_request_fragment_and_redirect();
        test_binary_and_memory_bounds();
        test_reset();
        printf("capture parser tests passed (11 groups)\n");
    }
    return 0;
}
