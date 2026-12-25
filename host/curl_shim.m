/* The part of libcurl's easy API the restore tools use (libtatsu's signing
   requests, idevicerestore's downloads and the restore OS's URL requests),
   on NSURLSession. iOS has no libcurl, and this way there is no TLS library
   to build either: the system's networking does HTTPS. Synchronous, like
   curl_easy_perform. The Mac's hengevm uses it too, so that it runs what iOS runs. */

#import <Foundation/Foundation.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "curl/curl.h"
#include "libimobiledevice-glue/socket.h"

typedef struct {
    char *url, *useragent;
    const void *postfields;
    long postsize;
    int post, follow, public_only;
    curl_write_callback write_cb, header_cb;
    void *write_data, *header_data;
    curl_xferinfo_callback xferinfo;
    void *xferinfo_data;
    int noprogress;
    struct curl_slist *headers;
    char *errorbuffer;
    long response_code;
} Easy;

CURLcode curl_global_init(long flags) {
    (void)flags;
    return CURLE_OK;
}

void curl_global_cleanup(void) {}

CURL *curl_easy_init(void) {
    Easy *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->noprogress = 1;
    e->postsize = -1; /* a string, until told otherwise */
    return (CURL *)e;
}

void curl_easy_cleanup(CURL *c) {
    Easy *e = (Easy *)c;
    if (!e) return;
    free(e->url);
    free(e->useragent);
    free(e);
}

CURLcode curl_easy_setopt(CURL *c, CURLoption opt, ...) {
    Easy *e = (Easy *)c;
    va_list ap;
    va_start(ap, opt);
    switch (opt) {
    case CURLOPT_URL: free(e->url); e->url = strdup(va_arg(ap, const char *)); break;
    case CURLOPT_USERAGENT: free(e->useragent); e->useragent = strdup(va_arg(ap, const char *)); break;
    case CURLOPT_POSTFIELDS: e->postfields = va_arg(ap, const void *); e->post = 1; break;
    case CURLOPT_POSTFIELDSIZE: e->postsize = va_arg(ap, long); break;
    case CURLOPT_HTTPGET: e->post = 0; (void)va_arg(ap, long); break;
    case CURLOPT_FOLLOWLOCATION: e->follow = (int)va_arg(ap, long); break;
    case CURLOPT_WRITEFUNCTION: e->write_cb = va_arg(ap, curl_write_callback); break;
    case CURLOPT_WRITEDATA: e->write_data = va_arg(ap, void *); break;
    case CURLOPT_HEADERFUNCTION: e->header_cb = va_arg(ap, curl_write_callback); break;
    case CURLOPT_HEADERDATA: e->header_data = va_arg(ap, void *); break;
    case CURLOPT_HTTPHEADER: e->headers = va_arg(ap, struct curl_slist *); break;
    case CURLOPT_ERRORBUFFER: e->errorbuffer = va_arg(ap, char *); break;
    case CURLOPT_XFERINFOFUNCTION: e->xferinfo = va_arg(ap, curl_xferinfo_callback); break;
    case CURLOPT_PROGRESSFUNCTION: e->xferinfo = (curl_xferinfo_callback)va_arg(ap, void *); break;
    case CURLOPT_XFERINFODATA: e->xferinfo_data = va_arg(ap, void *); break;
    case CURLOPT_HENGE_PUBLIC_ONLY: e->public_only = (int)va_arg(ap, long); break;
    case CURLOPT_NOPROGRESS: e->noprogress = (int)va_arg(ap, long); break;
    default: (void)va_arg(ap, void *); break; /* VERBOSE, SSL_VERIFYPEER, ...: nothing to do */
    }
    va_end(ap);
    return CURLE_OK;
}

CURLcode curl_easy_getinfo(CURL *c, CURLINFO info, ...) {
    Easy *e = (Easy *)c;
    va_list ap;
    va_start(ap, info);
    if (info == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = e->response_code;
    va_end(ap);
    return CURLE_OK;
}

/* Whether a request limited to public hosts may ask for this URL. A name that does not resolve here passes: the request
   then fails, or a proxy resolves it. */
static BOOL public_url(NSURL *url) {
    NSString *scheme = url.scheme.lowercaseString, *host = url.host;
    if (![scheme isEqualToString:@"http"] && ![scheme isEqualToString:@"https"]) return NO;
    if (!host.length) return NO;
    if ([host hasPrefix:@"["] && [host hasSuffix:@"]"]) host = [host substringWithRange:NSMakeRange(1, host.length - 2)];
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *list = NULL;
    if (getaddrinfo(host.UTF8String, NULL, &hints, &list) != 0) return YES;
    BOOL ok = YES;
    for (struct addrinfo *a = list; a; a = a->ai_next)
        if (!socket_addr_is_public(a->ai_addr)) ok = NO;
    freeaddrinfo(list);
    return ok;
}

/* The same for the address a connection was made to, as text. */
static BOOL public_address(NSString *text) {
    text = [text componentsSeparatedByString:@"%"].firstObject; /* without the interface */
    struct sockaddr_in in4 = {.sin_family = AF_INET};
    struct sockaddr_in6 in6 = {.sin6_family = AF_INET6};
    if (inet_pton(AF_INET, text.UTF8String, &in4.sin_addr) == 1) return socket_addr_is_public((struct sockaddr *)&in4) != 0;
    if (inet_pton(AF_INET6, text.UTF8String, &in6.sin6_addr) == 1) return socket_addr_is_public((struct sockaddr *)&in6) != 0;
    return NO;
}

/* Streams the body to the write callback as it arrives (downloads can be
   large), and the headers first. */
@interface HvCurlDelegate : NSObject <NSURLSessionDataDelegate>
@property(nonatomic) Easy *easy;
@property(nonatomic) dispatch_semaphore_t done;
@property(nonatomic) NSError *error;
@property(nonatomic) long long expected, received;
@property(nonatomic) BOOL aborted, stopped, refused, finished;
- (void)poll:(NSURLSessionTask *)t;
@end

@implementation HvCurlDelegate
- (void)URLSession:(NSURLSession *)s dataTask:(NSURLSessionDataTask *)t didReceiveResponse:(NSURLResponse *)r
    completionHandler:(void (^)(NSURLSessionResponseDisposition))handler {
    if (![r isKindOfClass:NSHTTPURLResponse.class]) { /* a file: or data: URL */
        self.refused = YES;
        handler(NSURLSessionResponseCancel);
        return;
    }
    NSHTTPURLResponse *h = (NSHTTPURLResponse *)r;
    Easy *e = self.easy;
    e->response_code = h.statusCode;
    self.expected = r.expectedContentLength;
    if (e->header_cb) {
        NSString *status = [NSString stringWithFormat:@"HTTP/1.1 %ld\r\n", (long)h.statusCode];
        e->header_cb((char *)status.UTF8String, 1, strlen(status.UTF8String), e->header_data);
        [h.allHeaderFields enumerateKeysAndObjectsUsingBlock:^(id k, id v, BOOL *stop) {
            NSString *line = [NSString stringWithFormat:@"%@: %@\r\n", k, v];
            e->header_cb((char *)line.UTF8String, 1, strlen(line.UTF8String), e->header_data);
        }];
        e->header_cb("\r\n", 1, 2, e->header_data);
    }
    handler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)s dataTask:(NSURLSessionDataTask *)t didReceiveData:(NSData *)data {
    Easy *e = self.easy;
    __block BOOL ok = YES;
    [data enumerateByteRangesUsingBlock:^(const void *bytes, NSRange range, BOOL *stop) {
        size_t n = range.length;
        size_t w = e->write_cb ? e->write_cb((char *)bytes, 1, n, e->write_data) : fwrite(bytes, 1, n, (FILE *)e->write_data);
        if (w != n) {
            ok = NO;
            *stop = YES;
        }
    }];
    self.received += data.length;
    if (!ok) {
        self.aborted = YES;
        [t cancel];
    }
    [self poll:t];
}

/* Report progress, which may end the transfer. On the session's queue, like the rest. */
- (void)poll:(NSURLSessionTask *)t {
    if (self.finished) return;
    Easy *e = self.easy;
    if (!e->noprogress && e->xferinfo &&
        e->xferinfo(e->xferinfo_data, self.expected > 0 ? self.expected : 0, self.received, 0, 0) != 0) {
        self.stopped = YES;
        [t cancel];
    }
}

- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)t
    willPerformHTTPRedirection:(NSHTTPURLResponse *)r newRequest:(NSURLRequest *)req
             completionHandler:(void (^)(NSURLRequest *))handler {
    if (self.easy->follow && self.easy->public_only && !public_url(req.URL)) {
        self.refused = YES;
        [t cancel];
        handler(nil);
        return;
    }
    handler(self.easy->follow ? req : nil);
}

/* The name may have led elsewhere by the time of the connection, so look at where it went. Called before the end. */
- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)t didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
    if (!self.easy->public_only) return;
    for (NSURLSessionTaskTransactionMetrics *m in metrics.transactionMetrics)
        if (!m.proxyConnection && m.remoteAddress && !public_address(m.remoteAddress)) self.refused = YES;
}

- (void)URLSession:(NSURLSession *)s task:(NSURLSessionTask *)t didCompleteWithError:(NSError *)err {
    self.error = err;
    self.finished = YES;
    dispatch_semaphore_signal(self.done);
}
@end

CURLcode curl_easy_perform(CURL *c) {
    Easy *e = (Easy *)c;
    @autoreleasepool {
        NSString *text = e->url ? @(e->url) : nil; /* nil as well if it is not UTF-8 */
        NSURL *url = text ? [NSURL URLWithString:text] : nil;
        if (!url) return CURLE_URL_MALFORMAT;
        if (e->public_only && !public_url(url)) return CURLE_COULDNT_CONNECT;
        NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
        req.timeoutInterval = 300;
        if (e->useragent) [req setValue:@(e->useragent) forHTTPHeaderField:@"User-Agent"];
        for (struct curl_slist *h = e->headers; h; h = h->next) {
            NSString *line = @(h->data);
            if (!line) continue;
            NSRange colon = [line rangeOfString:@":"];
            if (colon.location == NSNotFound) continue;
            NSString *k = [line substringToIndex:colon.location];
            NSString *v = [[line substringFromIndex:colon.location + 1]
                stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
            [req setValue:v forHTTPHeaderField:k];
        }
        if (e->post) {
            req.HTTPMethod = @"POST";
            long n = e->postsize >= 0 ? e->postsize : (long)strlen(e->postfields);
            req.HTTPBody = [NSData dataWithBytes:e->postfields length:(NSUInteger)n];
        }
        HvCurlDelegate *d = [HvCurlDelegate new];
        d.easy = e;
        d.done = dispatch_semaphore_create(0);
        NSURLSessionConfiguration *cfg = NSURLSessionConfiguration.ephemeralSessionConfiguration;
        cfg.timeoutIntervalForResource = 24 * 3600;
        NSURLSession *s = [NSURLSession sessionWithConfiguration:cfg delegate:d delegateQueue:nil];
        NSURLSessionTask *t = [s dataTaskWithRequest:req];
        [t resume];
        /* A guest's request can end while nothing arrives, so ask now and then. */
        while (dispatch_semaphore_wait(d.done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2)) != 0)
            if (e->public_only) [s.delegateQueue addOperationWithBlock:^{ [d poll:t]; }];
        [s finishTasksAndInvalidate];
        if (d.aborted) return CURLE_WRITE_ERROR;
        if (d.stopped) return CURLE_ABORTED_BY_CALLBACK;
        if (d.refused) return CURLE_COULDNT_CONNECT;
        if (d.error) {
            if (e->errorbuffer) snprintf(e->errorbuffer, CURL_ERROR_SIZE, "%s", d.error.localizedDescription.UTF8String);
            return CURLE_COULDNT_CONNECT;
        }
    }
    return CURLE_OK;
}

struct curl_slist *curl_slist_append(struct curl_slist *list, const char *s) {
    struct curl_slist *n = calloc(1, sizeof *n);
    n->data = strdup(s);
    if (!list) return n;
    struct curl_slist *p = list;
    while (p->next) p = p->next;
    p->next = n;
    return list;
}

void curl_slist_free_all(struct curl_slist *list) {
    while (list) {
        struct curl_slist *n = list->next;
        free(list->data);
        free(list);
        list = n;
    }
}

const char *curl_easy_strerror(CURLcode c) {
    switch (c) {
    case CURLE_OK: return "No error";
    case CURLE_COULDNT_CONNECT: return "Could not connect";
    case CURLE_WRITE_ERROR: return "Write error";
    case CURLE_ABORTED_BY_CALLBACK: return "Stopped";
    default: return "curl error";
    }
}
