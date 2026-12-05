// ───────────────────────── 流量抓取 ─────────────────────────
// HTTP capture state is owned by the caller's serial capture queue.
#include <zlib.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const NSUInteger kCaptureHeaderLimit = 64 * 1024;
static const NSUInteger kCaptureBodyLimit = 2 * 1024 * 1024;
static const NSUInteger kCaptureDecodedLimit = 4 * 1024 * 1024;
static const NSUInteger kCaptureRawTextLimit = 256 * 1024;
static const NSUInteger kCaptureConnectionLimit = 32;
static const NSUInteger kCaptureRequestLimit = 8;
static const NSUInteger kCaptureMemoryLimit = 8 * 1024 * 1024;
static NSUInteger gCaptureHttpMessages = 0;

typedef NS_ENUM(NSUInteger, MuseCaptureBodyMode) {
    MuseCaptureHeaders,
    MuseCaptureLengthBody,
    MuseCaptureChunkedBody,
    MuseCaptureCloseBody
};

@interface MuseCaptureStream : NSObject {
@public
    NSMutableData *buffer;
    NSMutableData *body;
    NSDictionary<NSString *, NSString *> *headers;
    NSString *url;
    MuseCaptureBodyMode mode;
    NSUInteger remaining;
    NSUInteger chunkRemaining;
    BOOL needsChunkCRLF;
    BOOL trailers;
    BOOL discardBody;
    BOOL unframed;
}
@end

@implementation MuseCaptureStream
- (instancetype)init {
    if ((self = [super init])) {
        buffer = [NSMutableData data];
        body = [NSMutableData data];
    }
    return self;
}
@end

@interface MuseCaptureConnection : NSObject {
@public
    MuseCaptureStream *reading;
    MuseCaptureStream *writing;
    NSMutableArray<NSDictionary *> *readingRequests;
    NSMutableArray<NSDictionary *> *writingRequests;
    NSUInteger lastUse;
}
@end

@implementation MuseCaptureConnection
- (instancetype)init {
    if ((self = [super init])) {
        reading = [MuseCaptureStream new];
        writing = [MuseCaptureStream new];
        readingRequests = [NSMutableArray array];
        writingRequests = [NSMutableArray array];
    }
    return self;
}
@end

static NSMutableDictionary<NSNumber *, MuseCaptureConnection *> *gCaptureConnections;
static NSUInteger gCaptureUseSequence;

static NSRange muse_capture_find(NSData *data, const char *needle, NSUInteger length) {
    return [data rangeOfData:[NSData dataWithBytes:needle length:length]
                    options:0 range:NSMakeRange(0, data.length)];
}

static void muse_capture_consume(NSMutableData *data, NSUInteger length) {
    [data replaceBytesInRange:NSMakeRange(0, length) withBytes:NULL length:0];
}

static BOOL muse_capture_http_prefix(NSData *data) {
    static const char *prefixes[] = {
        "HTTP/1.", "GET ", "POST ", "HEAD ", "PUT ", "PATCH ",
        "DELETE ", "OPTIONS ", "CONNECT ", "TRACE "
    };
    for (NSUInteger i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        NSUInteger length = MIN(data.length, strlen(prefixes[i]));
        if (length && memcmp(data.bytes, prefixes[i], length) == 0) return YES;
    }
    return NO;
}

static BOOL muse_capture_text_prefix(NSData *data) {
    const unsigned char *bytes = data.bytes;
    NSUInteger offset = 0;
    while (offset < data.length &&
           (bytes[offset] == ' ' || bytes[offset] == '\r' ||
            bytes[offset] == '\n' || bytes[offset] == '\t')) offset++;
    if (offset == data.length) return YES;
    unsigned char first = bytes[offset];
    if (first == '{' || first == '[' || first == '"' || first == '<' || first == '#') return YES;
    static const char *prefixes[] = {"http://", "https://"};
    for (NSUInteger i = 0; i < 2; i++) {
        NSUInteger length = MIN(data.length - offset, strlen(prefixes[i]));
        if (strncasecmp((const char *)bytes + offset, prefixes[i], length) == 0) return YES;
    }
    return NO;
}

static BOOL muse_capture_valid_url(NSString *value) {
    if (value.length == 0 || value.length > 8192) return NO;
    NSURLComponents *parts = [NSURLComponents componentsWithString:value];
    NSString *scheme = parts.scheme.lowercaseString;
    return parts.host.length && ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"]);
}

static BOOL muse_capture_hls_url(NSString *value) {
    if (!muse_capture_valid_url(value)) return NO;
    NSURLComponents *parts = [NSURLComponents componentsWithString:value];
    NSString *filename = [parts.percentEncodedPath.lastPathComponent componentsSeparatedByString:@";"].firstObject;
    return [filename.pathExtension.lowercaseString isEqualToString:@"m3u8"];
}

static BOOL muse_capture_video_url(NSString *value) {
    if (!muse_capture_valid_url(value)) return NO;
    NSURLComponents *parts = [NSURLComponents componentsWithString:value];
    NSString *filename = [parts.percentEncodedPath.lastPathComponent componentsSeparatedByString:@";"].firstObject;
    NSString *extension = filename.pathExtension.lowercaseString;
    return [@[@"m3u8", @"mp4", @"m4v", @"mov", @"mkv", @"flv", @"webm"] containsObject:extension];
}

static NSString *muse_capture_inner_url(NSString *value) {
    if (!muse_capture_valid_url(value)) return nil;
    NSURLComponents *parts = [NSURLComponents componentsWithString:value];
    NSString *host = parts.host.lowercaseString;
    BOOL loopback = [host isEqualToString:@"localhost"] || [host isEqualToString:@"127.0.0.1"] ||
                    [host isEqualToString:@"::1"] || [host isEqualToString:@"[::1]"];
    if (!loopback || ![parts.path isEqualToString:@"/parse"]) return nil;
    for (NSURLQueryItem *item in parts.queryItems) {
        // queryItems decodes the outer query once and preserves literal '+'.
        if ([item.name isEqualToString:@"url"] && muse_capture_valid_url(item.value)) return item.value;
    }
    return nil;
}

static void muse_capture_url(NSString *value, NSString *title) {
    NSString *cleanTitle = title;
    if ([cleanTitle isKindOfClass:[NSString class]]) {
        cleanTitle = [cleanTitle stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!cleanTitle.length || [cleanTitle rangeOfString:@"^候选\\s*[0-9]+$"
                                                      options:NSRegularExpressionSearch].location != NSNotFound)
            cleanTitle = nil;
    }
    if (muse_capture_video_url(value))
        add_candidate(value, cleanTitle, nil, cleanTitle.length ? @"Flutter HTTP JSON" : nil);
    NSString *inner = muse_capture_inner_url(value);
    if (muse_capture_video_url(inner))
        add_candidate(inner, cleanTitle, nil, cleanTitle.length ? @"Flutter HTTP JSON" : nil);
}

static NSString *muse_capture_json_title(NSDictionary *object) {
    NSArray<NSString *> *preferredKeys = @[@"videotitle", @"title", @"videoname", @"name"];
    for (NSString *preferred in preferredKeys) {
        for (id rawKey in object) {
            if (![rawKey isKindOfClass:[NSString class]]) continue;
            NSString *key = [[(NSString *)rawKey lowercaseString] stringByReplacingOccurrencesOfString:@"_" withString:@""];
            key = [key stringByReplacingOccurrencesOfString:@"-" withString:@""];
            if (![key isEqualToString:preferred]) continue;
            id rawValue = object[rawKey];
            if (![rawValue isKindOfClass:[NSString class]]) continue;
            NSString *value = [(NSString *)rawValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if (value.length && [value rangeOfString:@"^候选\\s*[0-9]+$"
                                             options:NSRegularExpressionSearch].location == NSNotFound)
                return value;
        }
    }
    return nil;
}

// Read labels emitted by Flutter's native semantics tree. This is structured
// text supplied by the app, not text inferred from pixels.
static NSString *muse_capture_semantic_title(NSString *text) {
    if (![text isKindOfClass:[NSString class]]) return nil;
    NSString *value = [[text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]
                       componentsJoinedByString:@" "];
    value = [value stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (value.length < 6 || value.length > 120 ||
        [value rangeOfString:@"://"].location != NSNotFound) return nil;

    NSUInteger cjk = 0;
    for (NSUInteger index = 0; index < value.length; index++) {
        unichar ch = [value characterAtIndex:index];
        if ((ch >= 0x3400 && ch <= 0x4DBF) || (ch >= 0x4E00 && ch <= 0x9FFF) ||
            (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0x3040 && ch <= 0x30FF)) cjk++;
    }
    if (cjk < 4) return nil;

    NSString *control = [value stringByReplacingOccurrencesOfString:@"按钮" withString:@""];
    static NSSet<NSString *> *controls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        controls = [NSSet setWithArray:@[@"播放", @"暂停", @"返回", @"下载", @"收藏", @"分享",
                                         @"全屏", @"清晰度", @"选集", @"下一集", @"上一集", @"倍速", @"弹幕"]];
    });
    if ([controls containsObject:control]) return nil;
    return value;
}

static NSUInteger muse_capture_semantic_title_score(NSString *text) {
    NSString *title = muse_capture_semantic_title(text);
    if (!title) return 0;
    NSUInteger cjk = 0;
    for (NSUInteger index = 0; index < title.length; index++) {
        unichar ch = [title characterAtIndex:index];
        if ((ch >= 0x3400 && ch <= 0x4DBF) || (ch >= 0x4E00 && ch <= 0x9FFF) ||
            (ch >= 0xF900 && ch <= 0xFAFF) || (ch >= 0x3040 && ch <= 0x30FF)) cjk++;
    }
    NSUInteger score = MIN(cjk, (NSUInteger)12) * 10 + MIN(title.length, (NSUInteger)40);
    if (([title containsString:@"["] && [title containsString:@"]"]) ||
        ([title containsString:@"【"] && [title containsString:@"】"])) score += 80;
    return score;
}

static NSString *muse_capture_decode_json_string(NSString *token) {
    id decoded = [NSJSONSerialization JSONObjectWithData:[token dataUsingEncoding:NSUTF8StringEncoding]
                                                options:NSJSONReadingFragmentsAllowed error:NULL];
    return [decoded isKindOfClass:[NSString class]] ? decoded : nil;
}

static BOOL muse_capture_inside_quote(NSString *text, NSUInteger location) {
    BOOL quoted = NO;
    BOOL escaped = NO;
    for (NSUInteger index = 0; index < location; index++) {
        unichar character = [text characterAtIndex:index];
        if (escaped) escaped = NO;
        else if (character == '\\') escaped = YES;
        else if (character == '"') quoted = !quoted;
    }
    return quoted;
}

static void muse_capture_scan_text(NSString *text, NSString *title, BOOL complete) {
    if (!text.length) return;
    static NSRegularExpression *quoted;
    static NSRegularExpression *plainURLs;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        quoted = [NSRegularExpression regularExpressionWithPattern:@"\"(?:[^\"\\\\]|\\\\.)*\""
                                                           options:0 error:NULL];
        plainURLs = [NSRegularExpression regularExpressionWithPattern:@"https?://[^\\s\"'<>\\\\]+"
                                                              options:NSRegularExpressionCaseInsensitive error:NULL];
    });
    for (NSTextCheckingResult *match in [quoted matchesInString:text options:0 range:NSMakeRange(0, text.length)]) {
        NSString *decoded = muse_capture_decode_json_string([text substringWithRange:match.range]);
        if (decoded) muse_capture_url(decoded, title);
    }
    NSString *normalized = [text stringByReplacingOccurrencesOfString:@"\\/" withString:@"/"];
    for (NSTextCheckingResult *match in [plainURLs matchesInString:normalized options:0
                                                           range:NSMakeRange(0, normalized.length)]) {
        if (muse_capture_inside_quote(normalized, match.range.location)) continue;
        if (NSMaxRange(match.range) < normalized.length &&
            [normalized characterAtIndex:NSMaxRange(match.range)] == '\\') continue;
        // A URL reaching a live buffer's end may still be receiving its signature.
        if (!complete && NSMaxRange(match.range) == normalized.length) continue;
        muse_capture_url([normalized substringWithRange:match.range], title);
    }
}

static void muse_capture_walk_json(id object, NSString *title, NSUInteger depth) {
    if (depth > 32) return;
    if ([object isKindOfClass:[NSDictionary class]]) {
        NSString *matchingTitle = muse_capture_json_title(object) ?: title;
        for (id value in [object allValues]) muse_capture_walk_json(value, matchingTitle, depth + 1);
    } else if ([object isKindOfClass:[NSArray class]]) {
        for (id value in object) muse_capture_walk_json(value, title, depth + 1);
    } else if ([object isKindOfClass:[NSString class]]) {
        muse_capture_url(object, title);
        muse_capture_scan_text(object, title, YES);
    }
}

static NSData *muse_capture_inflate(NSData *input, int windowBits) {
    if (!input.length || input.length > kCaptureBodyLimit) return nil;
    z_stream stream = {0};
    stream.next_in = (Bytef *)input.bytes;
    stream.avail_in = (uInt)input.length;
    if (inflateInit2(&stream, windowBits) != Z_OK) return nil;
    NSMutableData *output = [NSMutableData data];
    unsigned char chunk[16384];
    int status = Z_OK;
    while (status == Z_OK) {
        stream.next_out = chunk;
        stream.avail_out = sizeof(chunk);
        status = inflate(&stream, Z_NO_FLUSH);
        NSUInteger produced = sizeof(chunk) - stream.avail_out;
        if (produced > kCaptureDecodedLimit - output.length) {
            status = Z_MEM_ERROR;
            break;
        }
        [output appendBytes:chunk length:produced];
        if (status == Z_OK && produced == 0 && stream.avail_in == 0) {
            status = Z_DATA_ERROR;
            break;
        }
    }
    inflateEnd(&stream);
    return status == Z_STREAM_END ? output : nil;
}

static NSData *muse_capture_decode_body(NSData *body, NSString *encoding) {
    NSString *name = [[encoding lowercaseString] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (!name.length || [name isEqualToString:@"identity"]) return body;
    if ([name isEqualToString:@"gzip"] || [name isEqualToString:@"x-gzip"]) return muse_capture_inflate(body, 15 + 16);
    if ([name isEqualToString:@"deflate"]) {
        NSData *decoded = muse_capture_inflate(body, 15);
        return decoded ?: muse_capture_inflate(body, -15);
    }
    return nil;
}

static void muse_capture_scan_body(NSData *encodedBody, NSDictionary *headers, NSString *requestURL) {
    NSData *decodedBody = muse_capture_decode_body(encodedBody, headers[@"content-encoding"]);
    if (!decodedBody.length) return;
    id json = [NSJSONSerialization JSONObjectWithData:decodedBody options:NSJSONReadingFragmentsAllowed error:NULL];
    if (json) {
        muse_capture_walk_json(json, nil, 0);
        return;
    }
    NSString *text = [[NSString alloc] initWithData:decodedBody encoding:NSUTF8StringEncoding];
    if (!text) return;
    NSString *trimmed = [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if ([trimmed hasPrefix:@"#EXTM3U"] && muse_capture_valid_url(requestURL)) {
        NSString *inner = muse_capture_inner_url(requestURL);
        // An extensionless parse/topicId endpoint is accepted only after this HLS response.
        add_candidate(muse_capture_hls_url(inner) ? inner : requestURL, nil, nil, nil);
    }
    muse_capture_scan_text(text, nil, YES);
}

static void muse_capture_reset_message(MuseCaptureStream *stream) {
    stream->body.length = 0;
    stream->headers = nil;
    stream->url = nil;
    stream->mode = MuseCaptureHeaders;
    stream->remaining = 0;
    stream->chunkRemaining = 0;
    stream->needsChunkCRLF = NO;
    stream->trailers = NO;
    stream->discardBody = NO;
    stream->unframed = NO;
}

static void muse_capture_finish_message(MuseCaptureStream *stream) {
    if (!stream->discardBody) muse_capture_scan_body(stream->body, stream->headers, stream->url);
    gCaptureHttpMessages++;
    muse_capture_reset_message(stream);
}

static void muse_capture_append_body(MuseCaptureStream *stream, const void *bytes, NSUInteger length) {
    if (stream->discardBody) return;
    if (length > kCaptureBodyLimit - stream->body.length) {
        stream->body.length = 0;
        stream->discardBody = YES;
        return;
    }
    [stream->body appendBytes:bytes length:length];
}

static BOOL muse_capture_unsigned(NSString *value, int base, NSUInteger *result) {
    if (!value.length) return NO;
    const char *start = value.UTF8String;
    if (!start || *start == '-' || *start == '+') return NO;
    errno = 0;
    char *end = NULL;
    unsigned long long number = strtoull(start, &end, base);
    if (errno || !end || end == start || *end || number > NSUIntegerMax) return NO;
    *result = (NSUInteger)number;
    return YES;
}

static BOOL muse_capture_begin_message(MuseCaptureConnection *connection, MuseCaptureStream *stream, BOOL reading) {
    NSRange end = muse_capture_find(stream->buffer, "\r\n\r\n", 4);
    if (end.location == NSNotFound) return NO;
    NSData *headerData = [stream->buffer subdataWithRange:NSMakeRange(0, end.location)];
    NSString *headerText = [[NSString alloc] initWithData:headerData encoding:NSISOLatin1StringEncoding];
    NSArray<NSString *> *lines = [headerText componentsSeparatedByString:@"\r\n"];
    NSArray<NSString *> *parts = [[lines.firstObject componentsSeparatedByString:@" "]
                                filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
    if (parts.count < 2) {
        stream->buffer.length = 0;
        return NO;
    }
    NSMutableDictionary *parsedHeaders = [NSMutableDictionary dictionary];
    for (NSUInteger index = 1; index < lines.count; index++) {
        NSRange colon = [lines[index] rangeOfString:@":"];
        if (colon.location == NSNotFound) continue;
        NSString *name = [[lines[index] substringToIndex:colon.location] lowercaseString];
        NSString *value = [[lines[index] substringFromIndex:colon.location + 1]
                           stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        parsedHeaders[name] = value;
    }
    muse_capture_consume(stream->buffer, NSMaxRange(end));
    stream->headers = parsedHeaders;
    BOOL response = [parts[0] hasPrefix:@"HTTP/1."];
    BOOL noBody = NO;
    if (response) {
        NSInteger status = [parts[1] integerValue];
        NSMutableArray *requests = reading ? connection->readingRequests : connection->writingRequests;
        NSDictionary *request = requests.firstObject;
        stream->url = request[@"url"];
        BOOL informational = status >= 100 && status < 200;
        noBody = informational || status == 204 || status == 304 || [request[@"method"] isEqualToString:@"HEAD"] ||
                 ([request[@"method"] isEqualToString:@"CONNECT"] && status >= 200 && status < 300);
        if (!informational && requests.count) [requests removeObjectAtIndex:0];
        NSString *location = parsedHeaders[@"location"];
        if (location.length) {
            NSURL *base = stream->url.length ? [NSURL URLWithString:stream->url] : nil;
            NSString *redirect = [NSURL URLWithString:location relativeToURL:base].absoluteString;
            muse_capture_url(redirect, nil);
        }
    } else {
        NSString *target = parts[1];
        NSString *host = parsedHeaders[@"host"];
        if (muse_capture_valid_url(target)) stream->url = target;
        else if ([target hasPrefix:@"/"] && host.length) stream->url = [NSString stringWithFormat:@"http://%@%@", host, target];
        if (!muse_capture_valid_url(stream->url)) stream->url = nil;
        NSMutableArray *requests = reading ? connection->writingRequests : connection->readingRequests;
        if (requests.count >= kCaptureRequestLimit) [requests removeObjectAtIndex:0];
        [requests addObject:@{@"url": stream->url ?: @"", @"method": parts[0]}];
        muse_capture_url(stream->url, nil);
    }
    NSString *transfer = [parsedHeaders[@"transfer-encoding"] lowercaseString];
    NSUInteger length = 0;
    if (noBody) {
        muse_capture_finish_message(stream);
    } else if (transfer.length && [transfer rangeOfString:@"chunked"].location != NSNotFound) {
        stream->mode = MuseCaptureChunkedBody;
    } else if (parsedHeaders[@"content-length"]) {
        if (!muse_capture_unsigned(parsedHeaders[@"content-length"], 10, &length)) {
            stream->buffer.length = 0;
            muse_capture_reset_message(stream);
            return NO;
        }
        stream->remaining = length;
        stream->mode = MuseCaptureLengthBody;
        if (!length) muse_capture_finish_message(stream);
    } else if (response) {
        stream->mode = MuseCaptureCloseBody;
    } else {
        muse_capture_finish_message(stream);
    }
    return YES;
}

static void muse_capture_raw_text(MuseCaptureStream *stream, BOOL complete) {
    NSString *text = [[NSString alloc] initWithData:stream->buffer encoding:NSUTF8StringEncoding];
    if (!text) return;
    id json = [NSJSONSerialization JSONObjectWithData:stream->buffer options:NSJSONReadingFragmentsAllowed error:NULL];
    if (json) {
        muse_capture_walk_json(json, nil, 0);
        stream->buffer.length = 0;
        stream->unframed = NO;
    } else {
        NSString *trimmed = [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!complete && ([trimmed hasPrefix:@"{"] || [trimmed hasPrefix:@"["])) return;
        muse_capture_scan_text(text, nil, complete);
    }
}

static void muse_capture_process(MuseCaptureConnection *connection, MuseCaptureStream *stream, BOOL reading) {
    while (stream->buffer.length) {
        if (stream->mode == MuseCaptureHeaders) {
            if (stream->unframed || !muse_capture_http_prefix(stream->buffer)) {
                if (!stream->unframed && !muse_capture_text_prefix(stream->buffer)) {
                    stream->buffer.length = 0;
                    return;
                }
                stream->unframed = YES;
                muse_capture_raw_text(stream, NO);
                if (stream->buffer.length > kCaptureRawTextLimit) {
                    muse_capture_consume(stream->buffer, stream->buffer.length - 8192);
                }
                return;
            }
            NSRange headerEnd = muse_capture_find(stream->buffer, "\r\n\r\n", 4);
            if (headerEnd.location == NSNotFound) {
                if (stream->buffer.length > kCaptureHeaderLimit) stream->buffer.length = 0;
                return;
            }
            if (NSMaxRange(headerEnd) > kCaptureHeaderLimit) {
                stream->buffer.length = 0;
                return;
            }
            if (!muse_capture_begin_message(connection, stream, reading)) return;
        } else if (stream->mode == MuseCaptureLengthBody) {
            NSUInteger count = MIN(stream->remaining, stream->buffer.length);
            muse_capture_append_body(stream, stream->buffer.bytes, count);
            muse_capture_consume(stream->buffer, count);
            stream->remaining -= count;
            if (!stream->remaining) muse_capture_finish_message(stream);
        } else if (stream->mode == MuseCaptureCloseBody) {
            muse_capture_append_body(stream, stream->buffer.bytes, stream->buffer.length);
            stream->buffer.length = 0;
        } else if (stream->trailers) {
            if (stream->buffer.length >= 2 && memcmp(stream->buffer.bytes, "\r\n", 2) == 0) {
                muse_capture_consume(stream->buffer, 2);
                muse_capture_finish_message(stream);
                continue;
            }
            NSRange end = muse_capture_find(stream->buffer, "\r\n\r\n", 4);
            if (end.location == NSNotFound) {
                if (stream->buffer.length > kCaptureHeaderLimit) {
                    stream->buffer.length = 0;
                    muse_capture_reset_message(stream);
                }
                return;
            }
            muse_capture_consume(stream->buffer, NSMaxRange(end));
            muse_capture_finish_message(stream);
        } else if (stream->needsChunkCRLF) {
            if (stream->buffer.length < 2) return;
            if (memcmp(stream->buffer.bytes, "\r\n", 2) != 0) {
                stream->buffer.length = 0;
                muse_capture_reset_message(stream);
                return;
            }
            muse_capture_consume(stream->buffer, 2);
            stream->needsChunkCRLF = NO;
        } else if (stream->chunkRemaining) {
            NSUInteger count = MIN(stream->chunkRemaining, stream->buffer.length);
            muse_capture_append_body(stream, stream->buffer.bytes, count);
            muse_capture_consume(stream->buffer, count);
            stream->chunkRemaining -= count;
            if (!stream->chunkRemaining) stream->needsChunkCRLF = YES;
        } else {
            NSRange end = muse_capture_find(stream->buffer, "\r\n", 2);
            if (end.location == NSNotFound) {
                if (stream->buffer.length > 4096) {
                    stream->buffer.length = 0;
                    muse_capture_reset_message(stream);
                }
                return;
            }
            NSString *line = [[NSString alloc] initWithData:[stream->buffer subdataWithRange:NSMakeRange(0, end.location)]
                                                  encoding:NSASCIIStringEncoding];
            NSString *size = [[line componentsSeparatedByString:@";"].firstObject
                              stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
            NSUInteger chunkSize = 0;
            if (!muse_capture_unsigned(size, 16, &chunkSize)) {
                stream->buffer.length = 0;
                muse_capture_reset_message(stream);
                return;
            }
            muse_capture_consume(stream->buffer, NSMaxRange(end));
            stream->chunkRemaining = chunkSize;
            if (!chunkSize) stream->trailers = YES;
        }
    }
}

static NSUInteger muse_capture_memory(MuseCaptureConnection *connection) {
    return connection->reading->buffer.length + connection->reading->body.length +
           connection->writing->buffer.length + connection->writing->body.length;
}

static void muse_capture_trim(NSNumber *keepKey) {
    NSUInteger bytes = 0;
    for (MuseCaptureConnection *connection in gCaptureConnections.allValues) bytes += muse_capture_memory(connection);
    while (gCaptureConnections.count > kCaptureConnectionLimit || bytes > kCaptureMemoryLimit) {
        NSNumber *oldestKey = nil;
        NSUInteger oldestUse = NSUIntegerMax;
        for (NSNumber *key in gCaptureConnections) {
            MuseCaptureConnection *connection = gCaptureConnections[key];
            if (![key isEqual:keepKey] && connection->lastUse < oldestUse) {
                oldestKey = key;
                oldestUse = connection->lastUse;
            }
        }
        if (!oldestKey) break;
        bytes -= muse_capture_memory(gCaptureConnections[oldestKey]);
        [gCaptureConnections removeObjectForKey:oldestKey];
    }
}

static void muse_capture_feed(int fd, NSData *data, BOOL reading) {
    if (fd < 0 || !data.length) return;
    @autoreleasepool {
        if (!gCaptureConnections) gCaptureConnections = [NSMutableDictionary dictionary];
        NSNumber *key = @(fd);
        MuseCaptureConnection *connection = gCaptureConnections[key];
        if (!connection) {
            connection = [MuseCaptureConnection new];
            gCaptureConnections[key] = connection;
        }
        connection->lastUse = ++gCaptureUseSequence;
        MuseCaptureStream *stream = reading ? connection->reading : connection->writing;
        const unsigned char *bytes = data.bytes;
        for (NSUInteger offset = 0; offset < data.length;) {
            NSUInteger count = MIN((NSUInteger)16384, data.length - offset);
            NSData *piece = [NSData dataWithBytesNoCopy:(void *)(bytes + offset) length:count freeWhenDone:NO];
            if (stream->mode != MuseCaptureHeaders || stream->buffer.length ||
                muse_capture_http_prefix(piece) || muse_capture_text_prefix(piece)) {
                [stream->buffer appendBytes:bytes + offset length:count];
                muse_capture_process(connection, stream, reading);
            }
            offset += count;
        }
        muse_capture_trim(key);
    }
}

static void muse_capture_close(int fd) {
    @autoreleasepool {
        NSNumber *key = @(fd);
        MuseCaptureConnection *connection = gCaptureConnections[key];
        if (!connection) return;
        for (MuseCaptureStream *stream in @[connection->reading, connection->writing]) {
            if (stream->mode == MuseCaptureCloseBody) muse_capture_finish_message(stream);
            else if (stream->unframed) muse_capture_raw_text(stream, YES);
        }
        [gCaptureConnections removeObjectForKey:key];
    }
}

