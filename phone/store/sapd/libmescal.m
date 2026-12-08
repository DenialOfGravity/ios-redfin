/*
 * libmescal.dylib (STR-13 / STR-15): native stock AppStore / accountsd / appstored
 * shim for Pixel 5 (ios-redfin, iOS 16.7.16).
 *
 * Hooks:
 *  1. Mescal (SAP) signing -> local loopback sapd (http://127.0.0.1:8099/sign):
 *     - -[AMSMescalSession signData:bag:error:]
 *     - -[AMSMescalFairPlay signData:error:]
 *     - -[SSVFairPlaySAPSession signatureWithData:error:]
 *     - -[SSVFairPlaySAPSession signData:completionBlock:]
 *  2. Consistent iTunes/12.6.5 macOS User-Agent across MZAuth, pd.itunes,
 *     entitlements.itunes, and buyProduct/volumeStoreDownloadProduct (so SAP
 *     signature class matches MZAuth and X-Token/mz_at_ssl UA binding matches
 *     across all store endpoints). Overrideable via /var/local/scratch/sapd/{auth_ua,buy_ua}.
 *  3. STDRDL buyProduct -> MZFinance.woa/wa/volumeStoreDownloadProduct without
 *     unprovisioned fairplayd.H2 kbsync, forwarding appExtVrsId as
 *     externalVersionId when supplied.
 *  4. STR-15: AMSURLResponseDecoder -resultFromResult:error:
 *     - One-tap STDQ auto-download: when STDQ buyProduct succeeds (status=0,
 *       empty songList), immediately issues volumeStoreDownloadProduct and
 *       returns the populated songList plist to appstored.
 *     - iOS 16.7.16 compatible externalVersionId resolution: inspects
 *       Payload/<App>.app/Info.plist MinimumOSVersion via HTTP Range + zlib;
 *       if > device OS, runs bounded exponential+binary search across
 *       softwareVersionExternalIdentifiers to serve the newest compatible build.
 *  5. Storefront normalization (,32 -> ,29) on ACAccount + NSHTTPURLResponse
 *     headers from *.itunes.apple.com to prevent the macOS/iOS storefront
 *     ping-pong bag-invalidation loop after MZAuth.
 *  6. Keychain accessibility downgrade (akpu/ACL -> cku, requiresTouchID=NO)
 *     in accountsd when no passcode is set (fixes -25293 on GrandSlam tokens).
 *  7. APSR reverse-push disable in appstored (eliminates 30 s IDS/APSErrorDomain
 *     Code=4 timeout on buyProduct so requests run over direct HTTPS).
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define SAPD_DEFAULT_URL "http://127.0.0.1:8099/sign"
#define DEFAULT_STORE_UA @"iTunes/12.6.5 (Macintosh; OS X 10.13.6) AppleWebKit/605.1.15"

static os_unfair_lock g_hook_lock = OS_UNFAIR_LOCK_INIT;
static const char *g_prog = "?";

static bool g_hooked_ams_session_sign = false;
static bool g_hooked_ams_fp_sign = false;
static bool g_hooked_ssv_sig = false;
static bool g_hooked_ssv_async = false;
static bool g_hooked_acd_add = false;
static bool g_hooked_acd_upd = false;
static bool g_hooked_acdm_add = false;
static bool g_hooked_acdm_set = false;
static bool g_hooked_ams_dt_sp = false;
static bool g_hooked_ams_dt_ch = false;
static bool g_hooked_ams_dt = false;
static bool g_hooked_ac_set_sf_mt = false;
static bool g_hooked_ac_set_sf = false;
static bool g_hooked_http_val_hdr = false;
static bool g_hooked_http_all_hdrs = false;
static bool g_hooked_rev_push_pct = false;
static bool g_hooked_set_rev_push = false;
static bool g_hooked_get_rev_push = false;
static bool g_hooked_proto_decode = false;

static char kSweetBuyCtxKey;
static os_unfair_lock g_compat_cache_lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSString *, NSString *> *g_compat_cache = nil;

static id (*orig_ams_session_sign)(id, SEL, id, id, NSError *__autoreleasing *);
static id (*orig_ams_fp_sign)(id, SEL, id, NSError *__autoreleasing *);
static id (*orig_ssv_sig)(id, SEL, id, NSError *__autoreleasing *);
static void (*orig_ssv_async)(id, SEL, id, void (^)(NSData *, NSError *));
static void (*orig_acd_add)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *);
static void (*orig_acd_upd)(id, SEL, id, id, id, id, id, NSError *__autoreleasing *);
static void (*orig_acdm_add)(id, SEL, id, id, id, id, id, BOOL, BOOL, NSError *__autoreleasing *);
static void (*orig_acdm_set)(id, SEL, id, id, id, id, id, BOOL, BOOL, id, NSError *__autoreleasing *);
static id (*orig_ams_dt_sp)(id, SEL, id, unsigned long long, id);
static id (*orig_ams_dt_ch)(id, SEL, id, id);
static id (*orig_ams_dt)(id, SEL, id);
static void (*orig_ac_set_sf_mt)(id, SEL, id, id);
static void (*orig_ac_set_sf)(id, SEL, id);
static id (*orig_http_val_hdr)(id, SEL, id);
static id (*orig_http_all_hdrs)(id, SEL);
static double (*orig_rev_push_pct)(id, SEL, id);
static void (*orig_set_rev_push)(id, SEL, long long);
static long long (*orig_get_rev_push)(id, SEL);
static id (*orig_proto_decode)(id, SEL, id, id, NSError *__autoreleasing *);

static bool flag_on(const char *path) { return access(path, F_OK) == 0; }
static bool kc_downgrade_enabled(void) { return !flag_on("/var/local/scratch/sapd/no_kc_downgrade"); }

static NSURL *
sapd_url(void)
{
    static NSURL *url;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = getenv("SWEET_SAPD_URL");
        NSString *s = (env != NULL && env[0] != '\0')
            ? [NSString stringWithUTF8String:env]
            : @SAPD_DEFAULT_URL;
        url = [NSURL URLWithString:s];
    });
    return url;
}

static NSURLSession *
sapd_session(void)
{
    static NSURLSession *session;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.connectionProxyDictionary = @{};
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPMaximumConnectionsPerHost = 16;
        cfg.timeoutIntervalForRequest = 30.0;
        cfg.timeoutIntervalForResource = 30.0;
        session = [NSURLSession sessionWithConfiguration:cfg];
    });
    return session;
}

static void
sapd_sign_async(NSData *data, NSTimeInterval timeout, void (^completion)(NSData *sig, NSError *err))
{
    if (![data isKindOfClass:[NSData class]]) {
        NSError *err = [NSError errorWithDomain:@"SweetMescalErrorDomain"
                                           code:-2
                                       userInfo:@{NSLocalizedDescriptionKey: @"invalid data"}];
        completion(nil, err);
        return;
    }
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:sapd_url()];
    req.HTTPMethod = @"POST";
    req.timeoutInterval = timeout;
    req.HTTPBody = [data copy];
    [req setValue:@"application/octet-stream" forHTTPHeaderField:@"Content-Type"];

    [[sapd_session() dataTaskWithRequest:req
                       completionHandler:^(NSData *body, NSURLResponse *resp, NSError *error) {
        long status = [resp isKindOfClass:[NSHTTPURLResponse class]]
            ? (long)((NSHTTPURLResponse *)resp).statusCode
            : 0;
        if (status == 200 && body.length > 0) {
            completion([body copy], nil);
        } else {
            NSError *outErr = error ?: [NSError errorWithDomain:@"SweetMescalErrorDomain"
                                                           code:(status > 0 ? status : -1)
                                                       userInfo:@{NSLocalizedDescriptionKey: @"sapd unavailable"}];
            completion(nil, outErr);
        }
    }] resume];
}

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    int refs;
} sapd_wait_t;

static void
sapd_wait_release(sapd_wait_t *w)
{
    bool destroy = false;
    pthread_mutex_lock(&w->mu);
    if (--w->refs == 0) {
        destroy = true;
    }
    pthread_mutex_unlock(&w->mu);
    if (destroy) {
        pthread_cond_destroy(&w->cv);
        pthread_mutex_destroy(&w->mu);
        free(w);
    }
}

static NSData *
sapd_sign_sync(NSData *data, NSError *__autoreleasing *errOut)
{
    __block NSData *result = nil;
    __block NSError *resultErr = nil;

    sapd_wait_t *w = (sapd_wait_t *)calloc(1, sizeof(*w));
    if (w == NULL) {
        return nil;
    }
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->refs = 2;

    sapd_sign_async(data, 20.0, ^(NSData *sig, NSError *err) {
        pthread_mutex_lock(&w->mu);
        result = sig;
        resultErr = err;
        w->done = true;
        pthread_cond_signal(&w->cv);
        pthread_mutex_unlock(&w->mu);
        sapd_wait_release(w);
    });

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 22;

    pthread_mutex_lock(&w->mu);
    while (!w->done) {
        int rc = pthread_cond_timedwait(&w->cv, &w->mu, &ts);
        if (rc != 0) {
            break;
        }
    }
    NSData *sig = result;
    NSError *err = resultErr;
    pthread_mutex_unlock(&w->mu);
    sapd_wait_release(w);

    if (sig == nil && errOut != NULL) {
        *errOut = err ?: [NSError errorWithDomain:@"SweetMescalErrorDomain"
                                             code:-3
                                         userInfo:@{NSLocalizedDescriptionKey: @"sapd timeout"}];
    }
    return sig;
}

static id
hook_ams_session_sign(id self, SEL _cmd, id data, id bag, NSError *__autoreleasing *error)
{
    NSUInteger inLen = [data isKindOfClass:[NSData class]] ? ((NSData *)data).length : 0;
    NSError *sapdErr = nil;
    NSData *sig = sapd_sign_sync((NSData *)data, &sapdErr);
    if (sig.length > 0) {
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: AMSMescalSession signData %lu B -> sapd %lu B",
               g_prog, (unsigned long)inLen, (unsigned long)sig.length);
        if (error != NULL) *error = nil;
        return sig;
    }
    os_log_error(OS_LOG_DEFAULT, "sweet-mescal[%s]: AMSMescalSession signData %lu B -> sapd failed (%{public}@), falling back",
                 g_prog, (unsigned long)inLen, sapdErr);
    return orig_ams_session_sign(self, _cmd, data, bag, error);
}

static id
hook_ams_fp_sign(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
    NSUInteger inLen = [data isKindOfClass:[NSData class]] ? ((NSData *)data).length : 0;
    NSError *sapdErr = nil;
    NSData *sig = sapd_sign_sync((NSData *)data, &sapdErr);
    if (sig.length > 0) {
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: AMSMescalFairPlay signData %lu B -> sapd %lu B",
               g_prog, (unsigned long)inLen, (unsigned long)sig.length);
        if (error != NULL) *error = nil;
        return sig;
    }
    os_log_error(OS_LOG_DEFAULT, "sweet-mescal[%s]: AMSMescalFairPlay signData %lu B -> sapd failed (%{public}@), falling back",
                 g_prog, (unsigned long)inLen, sapdErr);
    return orig_ams_fp_sign(self, _cmd, data, error);
}

static id
hook_ssv_sig(id self, SEL _cmd, id data, NSError *__autoreleasing *error)
{
    NSUInteger inLen = [data isKindOfClass:[NSData class]] ? ((NSData *)data).length : 0;
    NSError *sapdErr = nil;
    NSData *sig = sapd_sign_sync((NSData *)data, &sapdErr);
    if (sig.length > 0) {
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: SSVFairPlaySAPSession signatureWithData %lu B -> sapd %lu B",
               g_prog, (unsigned long)inLen, (unsigned long)sig.length);
        if (error != NULL) *error = nil;
        return sig;
    }
    os_log_error(OS_LOG_DEFAULT, "sweet-mescal[%s]: SSVFairPlaySAPSession signatureWithData %lu B -> sapd failed, falling back",
                 g_prog, (unsigned long)inLen);
    return orig_ssv_sig(self, _cmd, data, error);
}

static void
hook_ssv_async(id self, SEL _cmd, id data, void (^completionBlock)(NSData *, NSError *))
{
    NSUInteger inLen = [data isKindOfClass:[NSData class]] ? ((NSData *)data).length : 0;
    if (![data isKindOfClass:[NSData class]]) {
        orig_ssv_async(self, _cmd, data, completionBlock);
        return;
    }
    sapd_sign_async((NSData *)data, 20.0, ^(NSData *sig, NSError *err) {
        if (sig.length > 0) {
            os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: SSVFairPlaySAPSession signData(async) %lu B -> sapd %lu B",
                   g_prog, (unsigned long)inLen, (unsigned long)sig.length);
            if (completionBlock) completionBlock(sig, nil);
        } else {
            os_log_error(OS_LOG_DEFAULT, "sweet-mescal[%s]: SSVFairPlaySAPSession signData(async) %lu B -> sapd failed (%{public}@), falling back",
                         g_prog, (unsigned long)inLen, err);
            orig_ssv_async(self, _cmd, data, completionBlock);
        }
    });
}

/* --- Keychain akpu/ACL -> cku downgrade for no-passcode devices --- */
static CFDictionaryRef
downgrade_kc_attrs(CFDictionaryRef attrs)
{
    if (!attrs) return NULL;
    bool hasAcl = CFDictionaryGetValue(attrs, kSecAttrAccessControl) != NULL;
    CFTypeRef acc = CFDictionaryGetValue(attrs, kSecAttrAccessible);
    bool isAkpu = (acc != NULL && CFGetTypeID(acc) == CFStringGetTypeID() &&
                   CFEqual(acc, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly));
    if (!hasAcl && !isAkpu) return NULL;
    CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, attrs);
    if (!copy) return NULL;
    if (hasAcl) CFDictionaryRemoveValue(copy, kSecAttrAccessControl);
    CFDictionarySetValue(copy, kSecAttrAccessible, kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly);
    return copy;
}

static id downgrade_dict(id d)
{
    if (!kc_downgrade_enabled() || ![d isKindOfClass:[NSDictionary class]]) return d;
    CFDictionaryRef fixed = downgrade_kc_attrs((__bridge CFDictionaryRef)d);
    return fixed ? CFBridgingRelease(fixed) : d;
}

static id downgrade_acc(id a)
{
    if (!kc_downgrade_enabled() || ![a isKindOfClass:[NSString class]]) return a;
    if (CFEqual((__bridge CFTypeRef)a, kSecAttrAccessibleWhenPasscodeSetThisDeviceOnly)) {
        return (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
    }
    return a;
}

static OSStatus
interpose_sec_item_add(CFDictionaryRef attrs, CFTypeRef *result)
{
    if (kc_downgrade_enabled()) {
        CFDictionaryRef fixed = downgrade_kc_attrs(attrs);
        if (fixed) {
            OSStatus st = SecItemAdd(fixed, result);
            CFRelease(fixed);
            return st;
        }
    }
    return SecItemAdd(attrs, result);
}

static OSStatus
interpose_sec_item_update(CFDictionaryRef query, CFDictionaryRef attrsToUpdate)
{
    if (kc_downgrade_enabled()) {
        CFDictionaryRef fixed = downgrade_kc_attrs(attrsToUpdate);
        if (fixed) {
            OSStatus st = SecItemUpdate(query, fixed);
            CFRelease(fixed);
            return st;
        }
    }
    return SecItemUpdate(query, attrsToUpdate);
}

__attribute__((used)) static const struct {
    const void *replacement;
    const void *original;
} g_sec_interpose[] __attribute__((section("__DATA,__interpose"))) = {
    {(const void *)interpose_sec_item_add, (const void *)SecItemAdd},
    {(const void *)interpose_sec_item_update, (const void *)SecItemUpdate},
};

static void
hook_acd_add(id self, SEL _cmd, id svc, id user, id grp, id pwd, id opts, NSError *__autoreleasing *err)
{
    orig_acd_add(self, _cmd, svc, user, grp, pwd, downgrade_dict(opts), err);
}

static void
hook_acd_upd(id self, SEL _cmd, id svc, id user, id grp, id vals, id opts, NSError *__autoreleasing *err)
{
    orig_acd_upd(self, _cmd, svc, user, grp, downgrade_dict(vals), downgrade_dict(opts), err);
}

static void
hook_acdm_add(id self, SEL _cmd, id item, id svc, id user, id grp, id acc, BOOL sync, BOOL touchID, NSError *__autoreleasing *err)
{
    BOOL tid = kc_downgrade_enabled() ? NO : touchID;
    orig_acdm_add(self, _cmd, item, svc, user, grp, downgrade_acc(acc), sync, tid, err);
}

static void
hook_acdm_set(id self, SEL _cmd, id item, id svc, id user, id grp, id acc, BOOL sync, BOOL touchID, id opts, NSError *__autoreleasing *err)
{
    BOOL tid = kc_downgrade_enabled() ? NO : touchID;
    orig_acdm_set(self, _cmd, item, svc, user, grp, downgrade_acc(acc), sync, tid, downgrade_dict(opts), err);
}

/* --- UA consistency + STDRDL volumeStoreDownloadProduct rewrite + STR-15 --- */
static NSString *
read_ua_file(const char *path)
{
    NSString *p = [NSString stringWithUTF8String:path];
    NSString *s = [NSString stringWithContentsOfFile:p encoding:NSUTF8StringEncoding error:nil];
    if (!s) return nil;
    NSString *trimmed = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return trimmed.length > 0 ? trimmed : nil;
}

static NSString *
clean_ext_vrs_id(id val)
{
    if (!val || val == [NSNull null]) return nil;
    NSString *s = [[val description] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (s.length == 0 || [s isEqualToString:@"0"]) return nil;
    return s;
}

static NSURLSession *
store_http_session(void)
{
    static NSURLSession *session;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.connectionProxyDictionary = @{};
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPMaximumConnectionsPerHost = 8;
        cfg.timeoutIntervalForRequest = 15.0;
        cfg.timeoutIntervalForResource = 25.0;
        session = [NSURLSession sessionWithConfiguration:cfg];
    });
    return session;
}

static NSData *
http_sync_request(NSURLRequest *req, NSTimeInterval timeout, NSHTTPURLResponse **respOut, NSError **errOut)
{
    __block NSData *outData = nil;
    __block NSHTTPURLResponse *outResp = nil;
    __block NSError *outErr = nil;

    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    NSURLSessionDataTask *task = [store_http_session() dataTaskWithRequest:req
                                                         completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        outData = data;
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            outResp = (NSHTTPURLResponse *)resp;
        }
        outErr = err;
        dispatch_semaphore_signal(sem);
    }];
    [task resume];

    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout * (double)NSEC_PER_SEC));
    if (dispatch_semaphore_wait(sem, deadline) != 0) {
        [task cancel];
        if (errOut) {
            *errOut = [NSError errorWithDomain:@"SweetMescalErrorDomain"
                                          code:-10
                                      userInfo:@{NSLocalizedDescriptionKey: @"store http timeout"}];
        }
        return nil;
    }
    if (respOut) *respOut = outResp;
    if (errOut) *errOut = outErr;
    return outData;
}

static uint16_t rd16le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64le(const uint8_t *p)
{
    return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32);
}

static bool
parse_content_range(NSHTTPURLResponse *resp, uint64_t *startOut, uint64_t *totalOut)
{
    if (!resp) return false;
    NSString *cr = [resp valueForHTTPHeaderField:@"Content-Range"];
    if (![cr isKindOfClass:[NSString class]] || ![cr hasPrefix:@"bytes "]) return false;
    const char *s = cr.UTF8String + 6;
    unsigned long long a = 0, b = 0, tot = 0;
    if (sscanf(s, "%llu-%llu/%llu", &a, &b, &tot) == 3 && tot > 0) {
        if (startOut) *startOut = (uint64_t)a;
        if (totalOut) *totalOut = (uint64_t)tot;
        return true;
    }
    return false;
}

static NSData *
fetch_http_range(NSURL *url, NSString *rangeHeader, NSHTTPURLResponse **respOut)
{
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"GET";
    req.timeoutInterval = 12.0;
    [req setValue:rangeHeader forHTTPHeaderField:@"Range"];
    [req setValue:@"identity" forHTTPHeaderField:@"Accept-Encoding"];
    NSHTTPURLResponse *resp = nil;
    NSData *data = http_sync_request(req, 14.0, &resp, NULL);
    if (respOut) *respOut = resp;
    if (!resp || (resp.statusCode != 206 && resp.statusCode != 200) || data.length == 0) {
        return nil;
    }
    return data;
}

static bool
is_main_app_info_plist(const char *name, size_t len)
{
    static const char kPrefix[] = "Payload/";
    static const char kSuffix[] = ".app/Info.plist";
    const size_t pLen = sizeof(kPrefix) - 1;
    const size_t sLen = sizeof(kSuffix) - 1;
    if (len <= pLen + sLen) return false;
    if (memcmp(name, kPrefix, pLen) != 0) return false;
    if (memcmp(name + len - sLen, kSuffix, sLen) != 0) return false;
    for (size_t i = pLen; i < len - sLen; i++) {
        if (name[i] == '/') return false;
    }
    return true;
}

static NSData *
inflate_raw_deflate(const uint8_t *inBytes, size_t inLen, size_t expectedOut)
{
    if (!inBytes || inLen == 0) return nil;
    const size_t kMaxOut = 4 * 1024 * 1024;
    size_t cap = expectedOut > 0 ? expectedOut : 65536;
    if (cap < 4096) cap = 4096;
    if (cap > kMaxOut) cap = kMaxOut;

    NSMutableData *out = [NSMutableData dataWithLength:cap];
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.next_in = (Bytef *)inBytes;
    zs.avail_in = (uInt)inLen;

    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        return nil;
    }

    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        if (zs.total_out >= out.length) {
            if (out.length >= kMaxOut) {
                inflateEnd(&zs);
                return nil;
            }
            size_t nextLen = out.length * 2;
            if (nextLen > kMaxOut) nextLen = kMaxOut;
            [out setLength:nextLen];
        }
        zs.next_out = (Bytef *)out.mutableBytes + zs.total_out;
        zs.avail_out = (uInt)(out.length - zs.total_out);
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) break;
        if (rc == Z_BUF_ERROR && zs.avail_in == 0) break;
        if (rc != Z_OK && rc != Z_BUF_ERROR) {
            inflateEnd(&zs);
            return nil;
        }
    }
    size_t finalLen = (size_t)zs.total_out;
    inflateEnd(&zs);
    if (finalLen == 0) return nil;
    [out setLength:finalLen];
    return out;
}

static NSString *
fetch_ipa_min_os_version(NSString *ipaUrlStr)
{
    if (![ipaUrlStr isKindOfClass:[NSString class]] || ipaUrlStr.length == 0) return nil;
    NSURL *url = [NSURL URLWithString:ipaUrlStr];
    if (!url) return nil;

    NSHTTPURLResponse *tailResp = nil;
    NSData *tail = fetch_http_range(url, @"bytes=-65536", &tailResp);
    if (!tail || tail.length < 22) return nil;

    uint64_t tailStart = 0;
    uint64_t fileSize = (uint64_t)tail.length;
    if (tailResp.statusCode == 206) {
        if (!parse_content_range(tailResp, &tailStart, &fileSize)) {
            return nil;
        }
    }

    const uint8_t *tb = (const uint8_t *)tail.bytes;
    size_t tlen = tail.length;
    ssize_t eocdPos = -1;
    for (ssize_t pos = (ssize_t)tlen - 22; pos >= 0; pos--) {
        if (rd32le(tb + pos) == 0x06054b50U) {
            uint16_t commentLen = rd16le(tb + pos + 20);
            if ((size_t)pos + 22 + commentLen == tlen) {
                eocdPos = pos;
                break;
            }
        }
    }
    if (eocdPos < 0) return nil;

    uint64_t cdSize = rd32le(tb + eocdPos + 12);
    uint64_t cdOff = rd32le(tb + eocdPos + 16);

    /* ZIP64 EOCD handling */
    if ((cdOff == 0xFFFFFFFFULL || cdSize == 0xFFFFFFFFULL) && eocdPos >= 20 &&
        rd32le(tb + eocdPos - 20) == 0x07064b50U) {
        uint64_t z64Off = rd64le(tb + eocdPos - 20 + 8);
        const uint8_t *z64 = NULL;
        NSData *z64Buf = nil;
        if (z64Off >= tailStart && (z64Off - tailStart) + 56 <= tlen) {
            z64 = tb + (size_t)(z64Off - tailStart);
        } else {
            NSString *rng = [NSString stringWithFormat:@"bytes=%llu-%llu", z64Off, z64Off + 55];
            z64Buf = fetch_http_range(url, rng, NULL);
            if (z64Buf.length >= 56) z64 = (const uint8_t *)z64Buf.bytes;
        }
        if (z64 && rd32le(z64) == 0x06064b50U) {
            cdSize = rd64le(z64 + 40);
            cdOff = rd64le(z64 + 48);
        }
    }

    if (cdSize == 0 || cdSize > 16ULL * 1024 * 1024 || cdOff + cdSize > fileSize) {
        return nil;
    }

    NSData *cdData = nil;
    if (cdOff >= tailStart && (cdOff - tailStart) + cdSize <= tlen) {
        cdData = [tail subdataWithRange:NSMakeRange((NSUInteger)(cdOff - tailStart), (NSUInteger)cdSize)];
    } else {
        NSString *rng = [NSString stringWithFormat:@"bytes=%llu-%llu", cdOff, cdOff + cdSize - 1];
        cdData = fetch_http_range(url, rng, NULL);
    }
    if (!cdData || cdData.length < 46) return nil;

    const uint8_t *cb = (const uint8_t *)cdData.bytes;
    size_t clen = cdData.length;
    size_t off = 0;

    bool found = false;
    uint16_t method = 0;
    uint64_t compSize = 0;
    uint64_t uncompSize = 0;
    uint64_t localOff = 0;
    uint16_t foundNameLen = 0;

    while (off + 46 <= clen) {
        if (rd32le(cb + off) != 0x02014b50U) break;
        uint16_t m = rd16le(cb + off + 10);
        uint64_t cs = rd32le(cb + off + 20);
        uint64_t us = rd32le(cb + off + 24);
        uint16_t nlen = rd16le(cb + off + 28);
        uint16_t elen = rd16le(cb + off + 30);
        uint16_t klen = rd16le(cb + off + 32);
        uint64_t loff = rd32le(cb + off + 42);
        size_t nextOff = off + 46 + nlen + elen + klen;
        if (nextOff > clen) break;

        if (is_main_app_info_plist((const char *)(cb + off + 46), nlen)) {
            if (cs == 0xFFFFFFFFULL || us == 0xFFFFFFFFULL || loff == 0xFFFFFFFFULL) {
                const uint8_t *ex = cb + off + 46 + nlen;
                size_t exOff = 0;
                while (exOff + 4 <= elen) {
                    uint16_t eid = rd16le(ex + exOff);
                    uint16_t esz = rd16le(ex + exOff + 2);
                    exOff += 4;
                    if (exOff + esz > elen) break;
                    if (eid == 0x0001) {
                        size_t p = 0;
                        if (us == 0xFFFFFFFFULL && p + 8 <= esz) { us = rd64le(ex + exOff + p); p += 8; }
                        if (cs == 0xFFFFFFFFULL && p + 8 <= esz) { cs = rd64le(ex + exOff + p); p += 8; }
                        if (loff == 0xFFFFFFFFULL && p + 8 <= esz) { loff = rd64le(ex + exOff + p); p += 8; }
                        break;
                    }
                    exOff += esz;
                }
            }
            found = true;
            method = m;
            compSize = cs;
            uncompSize = us;
            localOff = loff;
            foundNameLen = nlen;
            break;
        }
        off = nextOff;
    }

    if (!found || (method != 0 && method != 8) || compSize == 0 ||
        compSize > 4ULL * 1024 * 1024 || uncompSize > 8ULL * 1024 * 1024 ||
        localOff >= fileSize) {
        return nil;
    }

    uint64_t fetchEnd = localOff + 30 + foundNameLen + 1024 + compSize - 1;
    if (fetchEnd >= fileSize) fetchEnd = fileSize - 1;
    NSString *lhRng = [NSString stringWithFormat:@"bytes=%llu-%llu", localOff, fetchEnd];
    NSData *lhData = fetch_http_range(url, lhRng, NULL);
    if (!lhData || lhData.length < 30) return nil;

    const uint8_t *lb = (const uint8_t *)lhData.bytes;
    if (rd32le(lb) != 0x04034b50U) return nil;
    uint16_t lhNameLen = rd16le(lb + 26);
    uint16_t lhExtraLen = rd16le(lb + 28);
    uint64_t payloadRel = 30ULL + lhNameLen + lhExtraLen;

    NSData *compData = nil;
    if (payloadRel + compSize <= lhData.length) {
        compData = [lhData subdataWithRange:NSMakeRange((NSUInteger)payloadRel, (NSUInteger)compSize)];
    } else if (localOff + payloadRel + compSize <= fileSize) {
        NSString *pRng = [NSString stringWithFormat:@"bytes=%llu-%llu",
                          localOff + payloadRel, localOff + payloadRel + compSize - 1];
        compData = fetch_http_range(url, pRng, NULL);
    }
    if (!compData || compData.length < compSize) return nil;

    NSData *plistData = (method == 0)
        ? compData
        : inflate_raw_deflate((const uint8_t *)compData.bytes, (size_t)compSize, (size_t)uncompSize);
    if (!plistData) return nil;

    id plist = [NSPropertyListSerialization propertyListWithData:plistData options:0 format:NULL error:nil];
    if (![plist isKindOfClass:[NSDictionary class]]) return nil;
    id minOS = ((NSDictionary *)plist)[@"MinimumOSVersion"];
    if (!minOS || minOS == [NSNull null]) return nil;
    NSString *minStr = [[minOS description] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    return minStr.length > 0 ? minStr : nil;
}

typedef struct {
    long major;
    long minor;
    long patch;
} os_ver_t;

static bool
parse_os_ver(NSString *s, os_ver_t *out)
{
    if (![s isKindOfClass:[NSString class]] || s.length == 0) return false;
    NSArray<NSString *> *parts = [s componentsSeparatedByString:@"."];
    if (parts.count == 0) return false;
    out->major = parts[0].integerValue;
    out->minor = parts.count > 1 ? parts[1].integerValue : 0;
    out->patch = parts.count > 2 ? parts[2].integerValue : 0;
    return out->major > 0;
}

static os_ver_t
current_device_os_ver(void)
{
    NSString *ovr = read_ua_file("/var/local/scratch/sapd/target_os");
    os_ver_t v = {0, 0, 0};
    if (ovr && parse_os_ver(ovr, &v)) {
        return v;
    }
    NSOperatingSystemVersion ov = [[NSProcessInfo processInfo] operatingSystemVersion];
    v.major = (long)ov.majorVersion;
    v.minor = (long)ov.minorVersion;
    v.patch = (long)ov.patchVersion;
    return v;
}

static int
compare_os_ver(os_ver_t a, os_ver_t b)
{
    if (a.major != b.major) return a.major < b.major ? -1 : 1;
    if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
    if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
    return 0;
}

static bool
os_ver_is_compatible(NSString *minOSStr, os_ver_t deviceVer)
{
    os_ver_t req = {0, 0, 0};
    if (!parse_os_ver(minOSStr, &req)) return true;
    return compare_os_ver(req, deviceVer) <= 0;
}

static NSString *
compat_cache_get(NSString *key)
{
    if (!key) return nil;
    os_unfair_lock_lock(&g_compat_cache_lock);
    NSString *val = g_compat_cache ? g_compat_cache[key] : nil;
    os_unfair_lock_unlock(&g_compat_cache_lock);
    return val;
}

static void
compat_cache_set(NSString *key, NSString *val)
{
    if (!key || !val) return;
    os_unfair_lock_lock(&g_compat_cache_lock);
    if (!g_compat_cache) {
        g_compat_cache = [NSMutableDictionary dictionary];
    }
    if (g_compat_cache.count > 256) {
        [g_compat_cache removeAllObjects];
    }
    g_compat_cache[key] = val;
    os_unfair_lock_unlock(&g_compat_cache_lock);
}

static NSDictionary *
fetch_volume_download(NSDictionary *ctx, NSString *extVrsId, NSData **rawDataOut)
{
    NSString *adamId = ctx[@"adamId"];
    NSString *guid = ctx[@"guid"];
    NSString *host = ctx[@"host"] ?: @"p11-buy.itunes.apple.com";
    NSString *query = ctx[@"query"] ?: @"";
    NSString *ua = ctx[@"ua"] ?: DEFAULT_STORE_UA;
    NSDictionary *hdrs = ctx[@"headers"];

    if (adamId.length == 0 || guid.length == 0) return nil;

    NSString *urlStr = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct%@",
                        host, query];
    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) return nil;

    NSMutableDictionary *bodyDict = [NSMutableDictionary dictionaryWithDictionary:@{
        @"salableAdamId": adamId,
        @"guid": guid,
        @"creditDisplay": @"",
    }];
    NSString *cleanVer = clean_ext_vrs_id(extVrsId);
    if (cleanVer.length > 0) {
        bodyDict[@"externalVersionId"] = cleanVer;
    }

    NSData *body = [NSPropertyListSerialization dataWithPropertyList:bodyDict
                                                              format:NSPropertyListXMLFormat_v1_0
                                                             options:0
                                                               error:nil];
    if (body.length == 0) return nil;

    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = @"POST";
    req.HTTPBody = body;
    req.timeoutInterval = 15.0;

    if ([hdrs isKindOfClass:[NSDictionary class]]) {
        for (NSString *k in hdrs) {
            if (![k isKindOfClass:[NSString class]]) continue;
            if ([k caseInsensitiveCompare:@"Content-Length"] == NSOrderedSame ||
                [k caseInsensitiveCompare:@"X-Apple-ActionSignature"] == NSOrderedSame ||
                [k caseInsensitiveCompare:@"Host"] == NSOrderedSame) {
                continue;
            }
            id v = hdrs[k];
            if ([v isKindOfClass:[NSString class]]) {
                [req setValue:(NSString *)v forHTTPHeaderField:k];
            }
        }
    }
    [req setValue:@"application/x-apple-plist" forHTTPHeaderField:@"Content-Type"];
    [req setValue:[NSString stringWithFormat:@"%lu", (unsigned long)body.length] forHTTPHeaderField:@"Content-Length"];
    [req setValue:ua forHTTPHeaderField:@"User-Agent"];

    NSHTTPURLResponse *resp = nil;
    NSData *data = http_sync_request(req, 16.0, &resp, NULL);
    if (!resp || resp.statusCode != 200 || data.length == 0) return nil;

    id obj = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return nil;
    if (rawDataOut) *rawDataOut = data;
    return (NSDictionary *)obj;
}

static NSString *
extract_song_min_os(NSDictionary *song)
{
    if (![song isKindOfClass:[NSDictionary class]]) return nil;
    NSDictionary *meta = [song[@"metadata"] isKindOfClass:[NSDictionary class]] ? song[@"metadata"] : nil;
    id metaMin = meta[@"minimumOsVersion"] ?: meta[@"MinimumOSVersion"];
    if (metaMin && metaMin != [NSNull null]) {
        NSString *s = [[metaMin description] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        os_ver_t parsed;
        if (parse_os_ver(s, &parsed)) return s;
    }
    NSString *ipaUrl = [song[@"URL"] isKindOfClass:[NSString class]] ? song[@"URL"] : nil;
    return fetch_ipa_min_os_version(ipaUrl);
}

static bool
song_list_valid(NSDictionary *dict)
{
    if (![dict isKindOfClass:[NSDictionary class]]) return false;
    NSArray *sl = [dict[@"songList"] isKindOfClass:[NSArray class]] ? dict[@"songList"] : nil;
    if (sl.count == 0 || ![sl[0] isKindOfClass:[NSDictionary class]]) return false;
    NSString *u = [sl[0][@"URL"] isKindOfClass:[NSString class]] ? sl[0][@"URL"] : nil;
    return u.length > 0;
}

static bool
resolve_compatible_download(NSDictionary *ctx,
                            NSDictionary *initialDict,
                            NSData *initialData,
                            NSDictionary **outDict,
                            NSData **outData)
{
    if (!song_list_valid(initialDict)) return false;
    NSDictionary *song0 = initialDict[@"songList"][0];
    NSDictionary *meta0 = [song0[@"metadata"] isKindOfClass:[NSDictionary class]] ? song0[@"metadata"] : nil;
    NSString *adamId = ctx[@"adamId"] ?: [meta0[@"itemId"] description] ?: [song0[@"songId"] description] ?: @"?";
    NSString *curVer = clean_ext_vrs_id(meta0[@"softwareVersionExternalIdentifier"]) ?: @"?";
    NSString *curShort = [meta0[@"bundleShortVersionString"] description] ?: @"?";

    os_ver_t devVer = current_device_os_ver();
    NSString *curMinOS = extract_song_min_os(song0);
    os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: compat check adamId=%{public}@ ver=%{public}@ (v%{public}@) minOS=%{public}@ device=%ld.%ld.%ld",
           g_prog, adamId, curVer, curShort, curMinOS ?: @"?", devVer.major, devVer.minor, devVer.patch);

    if (!curMinOS || os_ver_is_compatible(curMinOS, devVer)) {
        return false; /* already compatible (or unreadable -> do not interfere) */
    }

    NSArray *rawVers = [meta0[@"softwareVersionExternalIdentifiers"] isKindOfClass:[NSArray class]]
        ? meta0[@"softwareVersionExternalIdentifiers"]
        : nil;
    if (rawVers.count < 2) {
        /* If an explicit externalVersionId omitted the full version list, fetch unfiltered metadata */
        NSDictionary *unfiltered = fetch_volume_download(ctx, nil, NULL);
        if (song_list_valid(unfiltered)) {
            NSDictionary *um = [unfiltered[@"songList"][0][@"metadata"] isKindOfClass:[NSDictionary class]]
                ? unfiltered[@"songList"][0][@"metadata"] : nil;
            if ([um[@"softwareVersionExternalIdentifiers"] isKindOfClass:[NSArray class]]) {
                rawVers = um[@"softwareVersionExternalIdentifiers"];
            }
        }
    }
    if (rawVers.count < 2) {
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: compat adamId=%{public}@ has no older externalVersionIds", g_prog, adamId);
        return false;
    }

    NSMutableArray<NSString *> *vers = [NSMutableArray arrayWithCapacity:rawVers.count];
    NSMutableSet<NSString *> *seen = [NSMutableSet setWithCapacity:rawVers.count];
    for (id v in rawVers) {
        NSString *s = clean_ext_vrs_id(v);
        if (s && ![seen containsObject:s]) {
            [seen addObject:s];
            [vers addObject:s];
        }
    }
    if (vers.count < 2) return false;

    NSString *latestVer = vers.lastObject;
    NSString *cacheKey = [NSString stringWithFormat:@"%@:%@:%ld.%ld.%ld",
                          adamId, latestVer, devVer.major, devVer.minor, devVer.patch];
    NSString *cachedVer = compat_cache_get(cacheKey);
    if (cachedVer.length > 0) {
        NSData *cData = nil;
        NSDictionary *cDict = fetch_volume_download(ctx, cachedVer, &cData);
        if (song_list_valid(cDict)) {
            NSString *cMin = extract_song_min_os(cDict[@"songList"][0]);
            if (cMin && os_ver_is_compatible(cMin, devVer)) {
                os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: compat cache hit adamId=%{public}@ extVrsId=%{public}@ minOS=%{public}@",
                       g_prog, adamId, cachedVer, cMin);
                if (outDict) *outDict = cDict;
                if (outData) *outData = cData;
                return true;
            }
        }
    }

    NSInteger curIdx = (NSInteger)vers.count - 1;
    NSUInteger foundCur = [vers indexOfObject:curVer];
    if (foundCur != NSNotFound) {
        curIdx = (NSInteger)foundCur;
    }
    if (curIdx <= 0) return false;

    const int kMaxProbes = 16;
    int probes = 0;
    NSInteger hi = curIdx;   /* known incompatible */
    NSInteger lo = -1;       /* highest known compatible */
    NSDictionary *bestDict = nil;
    NSData *bestData = nil;
    NSString *bestMinOS = nil;
    NSString *bestVer = nil;
    NSString *bestShort = nil;
    NSMutableIndexSet *dead = [NSMutableIndexSet indexSet];

    /* Phase A: exponential backward search from hi */
    NSInteger step = 1;
    while (hi > 0 && probes < kMaxProbes) {
        NSInteger idx = (hi > step) ? (hi - step) : 0;
        while (idx > 0 && [dead containsIndex:(NSUInteger)idx]) idx--;
        if ([dead containsIndex:(NSUInteger)idx]) break;

        NSString *vId = vers[(NSUInteger)idx];
        probes++;
        NSData *pData = nil;
        NSDictionary *pDict = fetch_volume_download(ctx, vId, &pData);
        NSString *pMin = song_list_valid(pDict) ? extract_song_min_os(pDict[@"songList"][0]) : nil;

        if (!pMin) {
            [dead addIndex:(NSUInteger)idx];
            if (idx == 0) break;
            step = (step < 4) ? (step + 1) : (step * 2);
            continue;
        }
        if (os_ver_is_compatible(pMin, devVer)) {
            lo = idx;
            bestDict = pDict;
            bestData = pData;
            bestMinOS = pMin;
            bestVer = vId;
            NSDictionary *pm = [pDict[@"songList"][0][@"metadata"] isKindOfClass:[NSDictionary class]]
                ? pDict[@"songList"][0][@"metadata"] : nil;
            bestShort = [pm[@"bundleShortVersionString"] description] ?: @"?";
            break;
        } else {
            hi = idx;
            if (idx == 0) break;
            step *= 2;
        }
    }

    /* Phase B: binary search in (lo, hi) for newest compatible build */
    while (lo >= 0 && lo + 1 < hi && probes < kMaxProbes) {
        NSInteger mid = lo + (hi - lo) / 2;
        if ([dead containsIndex:(NSUInteger)mid]) {
            NSInteger alt = -1;
            for (NSInteger d = 1; d < (hi - lo); d++) {
                if (mid + d < hi && ![dead containsIndex:(NSUInteger)(mid + d)]) { alt = mid + d; break; }
                if (mid - d > lo && ![dead containsIndex:(NSUInteger)(mid - d)]) { alt = mid - d; break; }
            }
            if (alt < 0) break;
            mid = alt;
        }

        NSString *vId = vers[(NSUInteger)mid];
        probes++;
        NSData *pData = nil;
        NSDictionary *pDict = fetch_volume_download(ctx, vId, &pData);
        NSString *pMin = song_list_valid(pDict) ? extract_song_min_os(pDict[@"songList"][0]) : nil;

        if (!pMin) {
            [dead addIndex:(NSUInteger)mid];
            continue;
        }
        if (os_ver_is_compatible(pMin, devVer)) {
            lo = mid;
            bestDict = pDict;
            bestData = pData;
            bestMinOS = pMin;
            bestVer = vId;
            NSDictionary *pm = [pDict[@"songList"][0][@"metadata"] isKindOfClass:[NSDictionary class]]
                ? pDict[@"songList"][0][@"metadata"] : nil;
            bestShort = [pm[@"bundleShortVersionString"] description] ?: @"?";
        } else {
            hi = mid;
        }
    }

    if (bestDict && bestData && bestVer) {
        compat_cache_set(cacheKey, bestVer);
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: resolved compatible adamId=%{public}@ extVrsId=%{public}@ (v%{public}@ minOS=%{public}@, probes=%d, replaced=%{public}@)",
               g_prog, adamId, bestVer, bestShort ?: @"?", bestMinOS ?: @"?", probes, curVer);
        if (outDict) *outDict = bestDict;
        if (outData) *outData = bestData;
        return true;
    }

    os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: no iOS %ld.%ld.%ld-compatible build found for adamId=%{public}@ (probes=%d)",
           g_prog, devVer.major, devVer.minor, devVer.patch, adamId, probes);
    (void)initialData;
    return false;
}

static NSDictionary *
build_ctx_from_request(NSURLRequest *r, NSDictionary *bodyDict, NSString *targetUA)
{
    NSString *adamId = bodyDict ? [bodyDict[@"salableAdamId"] description] : nil;
    NSString *guid = bodyDict ? [bodyDict[@"guid"] description] : nil;
    if (guid.length == 0 && r.URL) {
        NSURLComponents *comps = [NSURLComponents componentsWithURL:r.URL resolvingAgainstBaseURL:NO];
        for (NSURLQueryItem *qi in comps.queryItems) {
            if ([qi.name isEqualToString:@"guid"] && qi.value.length > 0) {
                guid = qi.value;
                break;
            }
        }
    }
    NSString *pp = bodyDict ? [bodyDict[@"pricingParameters"] description] : nil;
    NSString *extVrsId = bodyDict ? (clean_ext_vrs_id(bodyDict[@"appExtVrsId"]) ?: clean_ext_vrs_id(bodyDict[@"externalVersionId"])) : nil;
    NSString *prodType = bodyDict ? [bodyDict[@"productType"] description] : nil;
    bool isIAP = (bodyDict && bodyDict[@"offerName"] != nil) ||
                 (prodType.length > 0 && ![prodType isEqualToString:@"C"]);

    NSMutableDictionary *ctx = [NSMutableDictionary dictionary];
    if (adamId.length > 0) ctx[@"adamId"] = adamId;
    if (guid.length > 0) ctx[@"guid"] = guid;
    if (pp.length > 0) ctx[@"pp"] = pp;
    if (extVrsId.length > 0) ctx[@"appExtVrsId"] = extVrsId;
    if (r.URL.host.length > 0) ctx[@"host"] = r.URL.host;
    ctx[@"query"] = r.URL.query.length ? [NSString stringWithFormat:@"?%@", r.URL.query] : @"";
    ctx[@"ua"] = targetUA ?: [r valueForHTTPHeaderField:@"User-Agent"] ?: DEFAULT_STORE_UA;
    if (r.allHTTPHeaderFields) ctx[@"headers"] = [r.allHTTPHeaderFields copy];
    ctx[@"isIAP"] = @(isIAP);
    return [ctx copy];
}

static id
maybe_rewrite_store_req(id req)
{
    if (![req isKindOfClass:[NSURLRequest class]] || flag_on("/var/local/scratch/sapd/no_ua_fix")) {
        return req;
    }
    if (objc_getAssociatedObject(req, &kSweetBuyCtxKey) != nil) {
        return req;
    }

    NSURLRequest *r = (NSURLRequest *)req;
    NSString *host = r.URL.host;
    NSString *path = r.URL.path;

    bool isBuy = ([host isEqualToString:@"buy.itunes.apple.com"] ||
                  [host hasSuffix:@"-buy.itunes.apple.com"] ||
                  [path containsString:@"buyProduct"] ||
                  [path containsString:@"volumeStoreDownloadProduct"]);
    bool wantAuthUA = ([host isEqualToString:@"auth.itunes.apple.com"] && [path hasPrefix:@"/auth/v1/native"] &&
                       [r valueForHTTPHeaderField:@"X-Apple-ActionSignature"].length > 0);
    if (!wantAuthUA &&
        ([host isEqualToString:@"pd.itunes.apple.com"] ||
         [host isEqualToString:@"entitlements.itunes.apple.com"])) {
        wantAuthUA = true;
    }

    NSString *authUA = read_ua_file("/var/local/scratch/sapd/auth_ua") ?: DEFAULT_STORE_UA;
    NSString *targetUA = nil;
    if (isBuy) {
        targetUA = read_ua_file("/var/local/scratch/sapd/buy_ua") ?: authUA;
        NSDictionary *bodyDict = nil;
        if (r.HTTPBody.length > 0) {
            id bp = [NSPropertyListSerialization propertyListWithData:r.HTTPBody options:0 format:NULL error:nil];
            if ([bp isKindOfClass:[NSDictionary class]]) {
                bodyDict = (NSDictionary *)bp;
            }
        }

        if ([path containsString:@"buyProduct"] && !flag_on("/var/local/scratch/sapd/no_vol_rewrite") && bodyDict) {
            NSString *pp = [bodyDict[@"pricingParameters"] description];
            NSString *adamId = [bodyDict[@"salableAdamId"] description];
            NSString *guid = [bodyDict[@"guid"] description];
            NSString *appExtVrsId = clean_ext_vrs_id(bodyDict[@"appExtVrsId"]);

            if ([pp isEqualToString:@"STDRDL"] && adamId.length > 0 && guid.length > 0) {
                NSString *q = r.URL.query.length ? [NSString stringWithFormat:@"?%@", r.URL.query] : @"";
                NSString *newUrlStr = [NSString stringWithFormat:@"https://%@/WebObjects/MZFinance.woa/wa/volumeStoreDownloadProduct%@",
                                       host ?: @"p11-buy.itunes.apple.com", q];
                NSMutableDictionary *newBodyDict = [NSMutableDictionary dictionaryWithDictionary:@{
                    @"salableAdamId": adamId,
                    @"guid": guid,
                    @"creditDisplay": @"",
                }];
                if (appExtVrsId.length > 0) {
                    newBodyDict[@"externalVersionId"] = appExtVrsId;
                }
                NSData *newBody = [NSPropertyListSerialization dataWithPropertyList:newBodyDict
                                                                             format:NSPropertyListXMLFormat_v1_0
                                                                            options:0
                                                                              error:nil];
                if (newBody.length > 0) {
                    NSMutableURLRequest *m = [req isKindOfClass:[NSMutableURLRequest class]]
                        ? (NSMutableURLRequest *)req
                        : [r mutableCopy];
                    m.URL = [NSURL URLWithString:newUrlStr];
                    m.HTTPBody = newBody;
                    [m setValue:nil forHTTPHeaderField:@"X-Apple-ActionSignature"];
                    [m setValue:[NSString stringWithFormat:@"%lu", (unsigned long)newBody.length]
                        forHTTPHeaderField:@"Content-Length"];
                    [m setValue:targetUA forHTTPHeaderField:@"User-Agent"];
                    NSDictionary *ctx = build_ctx_from_request(m, bodyDict, targetUA);
                    objc_setAssociatedObject(m, &kSweetBuyCtxKey, ctx, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: rewrote STDRDL buyProduct -> volumeStoreDownloadProduct adamId=%{public}@ extVrsId=%{public}@",
                           g_prog, adamId, appExtVrsId ?: @"(auto)");
                    return m;
                }
            }
        }

        NSMutableURLRequest *m = [req isKindOfClass:[NSMutableURLRequest class]]
            ? (NSMutableURLRequest *)req
            : [r mutableCopy];
        [m setValue:targetUA forHTTPHeaderField:@"User-Agent"];
        if (bodyDict && ([path containsString:@"buyProduct"] || [path containsString:@"volumeStoreDownloadProduct"])) {
            NSDictionary *ctx = build_ctx_from_request(m, bodyDict, targetUA);
            objc_setAssociatedObject(m, &kSweetBuyCtxKey, ctx, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return m;
    } else if (wantAuthUA) {
        targetUA = authUA;
    }

    if (targetUA.length > 0) {
        if ([req isKindOfClass:[NSMutableURLRequest class]]) {
            [(NSMutableURLRequest *)req setValue:targetUA forHTTPHeaderField:@"User-Agent"];
            return req;
        }
        NSMutableURLRequest *m = [r mutableCopy];
        [m setValue:targetUA forHTTPHeaderField:@"User-Agent"];
        return m;
    }
    return req;
}

static void
attach_ctx_to_task(id task, id req)
{
    if (!task || !req) return;
    id ctx = objc_getAssociatedObject(req, &kSweetBuyCtxKey);
    if (ctx) {
        objc_setAssociatedObject(task, &kSweetBuyCtxKey, ctx, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
}

static id
hook_ams_dt_sp(id self, SEL _cmd, id req, unsigned long long spid, id ch)
{
    id req2 = maybe_rewrite_store_req(req);
    id task = orig_ams_dt_sp(self, _cmd, req2, spid, ch);
    attach_ctx_to_task(task, req2);
    return task;
}

static id
hook_ams_dt_ch(id self, SEL _cmd, id req, id ch)
{
    id req2 = maybe_rewrite_store_req(req);
    id task = orig_ams_dt_ch(self, _cmd, req2, ch);
    attach_ctx_to_task(task, req2);
    return task;
}

static id
hook_ams_dt(id self, SEL _cmd, id req)
{
    id req2 = maybe_rewrite_store_req(req);
    id task = orig_ams_dt(self, _cmd, req2);
    attach_ctx_to_task(task, req2);
    return task;
}

static bool
plist_status_is_zero(NSDictionary *d)
{
    id st = d[@"status"];
    if (!st || st == [NSNull null]) return false;
    if ([st isKindOfClass:[NSNumber class]]) return [(NSNumber *)st integerValue] == 0;
    if ([st isKindOfClass:[NSString class]]) return [(NSString *)st isEqualToString:@"0"];
    return false;
}

static id
hook_proto_decode(id self, SEL _cmd, id mutableData, id taskObj, NSError *__autoreleasing *error)
{
    id decoded = orig_proto_decode(self, _cmd, mutableData, taskObj, error);
    if (!decoded || (error && *error != nil) || flag_on("/var/local/scratch/sapd/no_str15")) {
        return decoded;
    }

    NSURLSessionTask *task = [taskObj isKindOfClass:[NSURLSessionTask class]] ? (NSURLSessionTask *)taskObj : nil;
    if (!task) return decoded;

    NSURLResponse *resp = task.response;
    if (![resp isKindOfClass:[NSHTTPURLResponse class]]) return decoded;
    NSHTTPURLResponse *httpResp = (NSHTTPURLResponse *)resp;
    if (httpResp.statusCode != 200) return decoded;

    NSString *host = httpResp.URL.host;
    NSString *path = httpResp.URL.path;
    bool isBuyProd = [path containsString:@"buyProduct"];
    bool isVolDl = [path containsString:@"volumeStoreDownloadProduct"];
    if ((!isBuyProd && !isVolDl) || ![host hasSuffix:@".itunes.apple.com"]) {
        return decoded;
    }

    if (![decoded isKindOfClass:[NSDictionary class]]) return decoded;
    NSDictionary *dict = (NSDictionary *)decoded;

    NSURLRequest *cr = task.currentRequest ?: task.originalRequest;
    {
        NSString *reqUA = [cr valueForHTTPHeaderField:@"User-Agent"] ?: @"(nil)";
        NSString *reqCT = [cr valueForHTTPHeaderField:@"Content-Type"] ?: @"(nil)";
        bool hasTok = [cr valueForHTTPHeaderField:@"X-Token"].length > 0;
        bool hasCk = [cr valueForHTTPHeaderField:@"Cookie"].length > 0;
        bool hasDs = [cr valueForHTTPHeaderField:@"X-DSID"].length > 0;
        bool hasSig = [cr valueForHTTPHeaderField:@"X-Apple-ActionSignature"].length > 0;
        NSUInteger blen = cr.HTTPBody.length;
        NSArray *sl = [dict[@"songList"] isKindOfClass:[NSArray class]] ? dict[@"songList"] : nil;
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: decode path=%{public}@ st=%{public}@ ft=%{public}@ songs=%lu ua=%{public}@ ct=%{public}@ tok=%d ck=%d ds=%d sig=%d blen=%lu",
               g_prog, path ?: @"?", dict[@"status"] ?: @"nil", dict[@"failureType"] ?: @"nil",
               (unsigned long)sl.count, reqUA, reqCT, hasTok, hasCk, hasDs, hasSig, (unsigned long)blen);
    }

    NSDictionary *ctx = objc_getAssociatedObject(task, &kSweetBuyCtxKey);
    if (!ctx) {
        NSURLRequest *origReq = task.originalRequest ?: task.currentRequest;
        NSDictionary *bodyDict = nil;
        if (origReq.HTTPBody.length > 0) {
            id bp = [NSPropertyListSerialization propertyListWithData:origReq.HTTPBody options:0 format:NULL error:nil];
            if ([bp isKindOfClass:[NSDictionary class]]) bodyDict = (NSDictionary *)bp;
        }
        if (origReq) {
            NSString *authUA = read_ua_file("/var/local/scratch/sapd/auth_ua") ?: DEFAULT_STORE_UA;
            NSString *buyUA = read_ua_file("/var/local/scratch/sapd/buy_ua") ?: authUA;
            ctx = build_ctx_from_request(origReq, bodyDict, buyUA);
        }
    }
    if (!ctx) return decoded;

    /* Overlay freshest wire headers from task.currentRequest if present */
    if (cr.allHTTPHeaderFields.count > 0) {
        NSMutableDictionary *mctx = [ctx mutableCopy];
        NSMutableDictionary *mhdrs = [ctx[@"headers"] isKindOfClass:[NSDictionary class]]
            ? [ctx[@"headers"] mutableCopy]
            : [NSMutableDictionary dictionary];
        [mhdrs addEntriesFromDictionary:cr.allHTTPHeaderFields];
        mctx[@"headers"] = [mhdrs copy];
        ctx = [mctx copy];
    }

    /* Case A: STDQ free-app purchase succeeded (status=0, no dialog/failure, empty songList) -> auto-download */
    if (isBuyProd &&
        !flag_on("/var/local/scratch/sapd/no_stdq_auto") &&
        ![ctx[@"isIAP"] boolValue] &&
        plist_status_is_zero(dict) &&
        dict[@"dialog"] == nil &&
        dict[@"failureType"] == nil &&
        !song_list_valid(dict)) {
        NSString *pp = ctx[@"pp"];
        NSString *adamId = ctx[@"adamId"];
        NSString *guid = ctx[@"guid"];
        if ((!pp || [pp isEqualToString:@"STDQ"]) && adamId.length > 0 && guid.length > 0) {
            os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: STDQ status=0 empty songList adamId=%{public}@ -> auto volumeStoreDownloadProduct",
                   g_prog, adamId);
            NSDictionary *volDict = nil;
            NSData *volData = nil;
            const useconds_t delays[3] = {0, 500000, 1000000};
            for (int attempt = 0; attempt < 3; attempt++) {
                if (delays[attempt] > 0) usleep(delays[attempt]);
                NSData *d = nil;
                NSDictionary *vd = fetch_volume_download(ctx, ctx[@"appExtVrsId"], &d);
                if (song_list_valid(vd)) {
                    volDict = vd;
                    volData = d;
                    break;
                }
                id ft = [vd isKindOfClass:[NSDictionary class]] ? vd[@"failureType"] : nil;
                os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: STDQ auto-dl attempt %d adamId=%{public}@ no songList (ft=%{public}@)",
                       g_prog, attempt + 1, adamId, ft ?: @"nil");
                if (ft && ![[ft description] isEqualToString:@"9610"]) {
                    break;
                }
            }
            if (volDict && volData) {
                NSDictionary *finalDict = volDict;
                if (!flag_on("/var/local/scratch/sapd/no_compat_resolve")) {
                    NSDictionary *compatDict = nil;
                    NSData *compatData = nil;
                    if (resolve_compatible_download(ctx, volDict, volData, &compatDict, &compatData)) {
                        finalDict = compatDict;
                    }
                }
                NSArray *sl = finalDict[@"songList"];
                os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: STDQ auto-dl injected songList (count=%lu) adamId=%{public}@",
                       g_prog, (unsigned long)sl.count, adamId);
                return finalDict;
            }
        }
        return decoded;
    }

    /* Case B: volumeStoreDownloadProduct returned songList -> ensure iOS-compatible MinimumOSVersion */
    if (isVolDl &&
        !flag_on("/var/local/scratch/sapd/no_compat_resolve") &&
        song_list_valid(dict)) {
        NSData *origData = [mutableData isKindOfClass:[NSData class]] ? (NSData *)mutableData : nil;
        NSDictionary *compatDict = nil;
        NSData *compatData = nil;
        if (resolve_compatible_download(ctx, dict, origData, &compatDict, &compatData)) {
            return compatDict;
        }
    }

    /* Case C: volumeStoreDownloadProduct transient 5002 -> bounded retry with full session headers */
    if (isVolDl &&
        !song_list_valid(dict) &&
        dict[@"failureType"] != nil &&
        [[dict[@"failureType"] description] isEqualToString:@"5002"]) {
        NSString *adamId = ctx[@"adamId"] ?: @"?";
        const useconds_t delays[3] = {500000, 1200000, 2000000};
        for (int attempt = 0; attempt < 3; attempt++) {
            usleep(delays[attempt]);
            NSData *vdData = nil;
            NSDictionary *vd = fetch_volume_download(ctx, ctx[@"appExtVrsId"], &vdData);
            id vft = [vd isKindOfClass:[NSDictionary class]] ? vd[@"failureType"] : nil;
            NSUInteger cnt = [vd[@"songList"] isKindOfClass:[NSArray class]] ? ((NSArray *)vd[@"songList"]).count : 0;
            os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: volDl 5002 retry %d/3 adamId=%{public}@ -> songs=%lu ft=%{public}@",
                   g_prog, attempt + 1, adamId, (unsigned long)cnt, vft ?: @"nil");
            if (song_list_valid(vd)) {
                NSDictionary *finalDict = vd;
                if (!flag_on("/var/local/scratch/sapd/no_compat_resolve")) {
                    NSDictionary *compatDict = nil;
                    NSData *compatData = nil;
                    if (resolve_compatible_download(ctx, vd, vdData, &compatDict, &compatData)) {
                        finalDict = compatDict;
                    }
                }
                return finalDict;
            }
            if (vft && ![[vft description] isEqualToString:@"5002"]) {
                break;
            }
        }
    }

    return decoded;
}

/* --- Storefront suffix normalization (,32 -> ,29) --- */
static id
normalize_storefront(id sf)
{
    if (![sf isKindOfClass:[NSString class]]) return sf;
    NSString *s = (NSString *)sf;
    if ([s containsString:@",32"]) {
        NSString *fixed = [s stringByReplacingOccurrencesOfString:@",32" withString:@",29"];
        os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: normalized storefront %{public}@ -> %{public}@", g_prog, s, fixed);
        return fixed;
    }
    return sf;
}

static void
hook_ac_set_sf_mt(id self, SEL _cmd, id sf, id mt)
{
    orig_ac_set_sf_mt(self, _cmd, normalize_storefront(sf), mt);
}

static void
hook_ac_set_sf(id self, SEL _cmd, id sf)
{
    orig_ac_set_sf(self, _cmd, normalize_storefront(sf));
}

static id
hook_http_val_hdr(id self, SEL _cmd, id field)
{
    id val = orig_http_val_hdr(self, _cmd, field);
    if ([field isKindOfClass:[NSString class]] &&
        [(NSString *)field caseInsensitiveCompare:@"x-set-apple-store-front"] == NSOrderedSame &&
        [self isKindOfClass:[NSHTTPURLResponse class]] &&
        [((NSHTTPURLResponse *)self).URL.host hasSuffix:@".itunes.apple.com"]) {
        return normalize_storefront(val);
    }
    return val;
}

static id
hook_http_all_hdrs(id self, SEL _cmd)
{
    id hdrs = orig_http_all_hdrs(self, _cmd);
    if ([hdrs isKindOfClass:[NSDictionary class]] &&
        [self isKindOfClass:[NSHTTPURLResponse class]] &&
        [((NSHTTPURLResponse *)self).URL.host hasSuffix:@".itunes.apple.com"]) {
        NSDictionary *d = (NSDictionary *)hdrs;
        for (NSString *k in d) {
            if ([k isKindOfClass:[NSString class]] &&
                [k caseInsensitiveCompare:@"x-set-apple-store-front"] == NSOrderedSame &&
                [d[k] isKindOfClass:[NSString class]] &&
                [(NSString *)d[k] containsString:@",32"]) {
                NSMutableDictionary *m = [d mutableCopy];
                m[k] = normalize_storefront(d[k]);
                return m;
            }
        }
    }
    return hdrs;
}

/* --- Disable APSR reverse-push tunnel on buyProduct --- */
static double
hook_rev_push_pct(id self, SEL _cmd, id task)
{
    (void)self; (void)_cmd; (void)task;
    return 0.0;
}

static void
hook_set_rev_push(id self, SEL _cmd, long long type)
{
    (void)type;
    orig_set_rev_push(self, _cmd, 0);
}

static long long
hook_get_rev_push(id self, SEL _cmd)
{
    (void)self; (void)_cmd;
    return 0;
}

static void
try_hook_class_method(const char *clsName, const char *selName, IMP replacement, IMP *origOut, bool *doneFlag)
{
    if (*doneFlag) return;
    Class cls = objc_getClass(clsName);
    if (cls == Nil) return;
    SEL sel = sel_registerName(selName);
    Method m = class_getClassMethod(cls, sel);
    if (m == NULL) return;
    *origOut = method_setImplementation(m, replacement);
    *doneFlag = true;
}

static void
try_hook_method(const char *clsName, const char *selName, IMP replacement, IMP *origOut, bool *doneFlag)
{
    if (*doneFlag) return;
    Class cls = objc_getClass(clsName);
    if (cls == Nil) return;
    SEL sel = sel_registerName(selName);
    Method m = class_getInstanceMethod(cls, sel);
    if (m == NULL) return;
    *origOut = method_setImplementation(m, replacement);
    *doneFlag = true;
}

static void
install_hooks(void)
{
    os_unfair_lock_lock(&g_hook_lock);
    try_hook_method("AMSMescalSession", "signData:bag:error:",
                    (IMP)hook_ams_session_sign, (IMP *)&orig_ams_session_sign, &g_hooked_ams_session_sign);
    try_hook_method("AMSMescalFairPlay", "signData:error:",
                    (IMP)hook_ams_fp_sign, (IMP *)&orig_ams_fp_sign, &g_hooked_ams_fp_sign);
    try_hook_method("SSVFairPlaySAPSession", "signatureWithData:error:",
                    (IMP)hook_ssv_sig, (IMP *)&orig_ssv_sig, &g_hooked_ssv_sig);
    try_hook_method("SSVFairPlaySAPSession", "signData:completionBlock:",
                    (IMP)hook_ssv_async, (IMP *)&orig_ssv_async, &g_hooked_ssv_async);
    try_hook_class_method("ACDKeychain", "addItemWithServiceName:username:accessGroup:passwordData:options:error:",
                          (IMP)hook_acd_add, (IMP *)&orig_acd_add, &g_hooked_acd_add);
    try_hook_class_method("ACDKeychain", "updateItemForServiceName:username:accessGroup:newValues:options:error:",
                          (IMP)hook_acd_upd, (IMP *)&orig_acd_upd, &g_hooked_acd_upd);
    try_hook_class_method("ACDKeychainManager", "_keychainLock_addItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:error:",
                          (IMP)hook_acdm_add, (IMP *)&orig_acdm_add, &g_hooked_acdm_add);
    try_hook_class_method("ACDKeychainManager", "_setItem:forServiceName:username:accessGroup:accessibility:syncable:requiresTouchID:options:error:",
                          (IMP)hook_acdm_set, (IMP *)&orig_acdm_set, &g_hooked_acdm_set);
    try_hook_method("AMSURLSession", "dataTaskWithRequest:signpostID:completionHandler:",
                    (IMP)hook_ams_dt_sp, (IMP *)&orig_ams_dt_sp, &g_hooked_ams_dt_sp);
    try_hook_method("AMSURLSession", "dataTaskWithRequest:completionHandler:",
                    (IMP)hook_ams_dt_ch, (IMP *)&orig_ams_dt_ch, &g_hooked_ams_dt_ch);
    try_hook_method("AMSURLSession", "dataTaskWithRequest:",
                    (IMP)hook_ams_dt, (IMP *)&orig_ams_dt, &g_hooked_ams_dt);
    try_hook_method("ACAccount", "ams_setStorefront:forMediaType:",
                    (IMP)hook_ac_set_sf_mt, (IMP *)&orig_ac_set_sf_mt, &g_hooked_ac_set_sf_mt);
    try_hook_method("ACAccount", "ams_setStorefront:",
                    (IMP)hook_ac_set_sf, (IMP *)&orig_ac_set_sf, &g_hooked_ac_set_sf);
    try_hook_method("NSHTTPURLResponse", "valueForHTTPHeaderField:",
                    (IMP)hook_http_val_hdr, (IMP *)&orig_http_val_hdr, &g_hooked_http_val_hdr);
    try_hook_method("NSHTTPURLResponse", "allHeaderFields",
                    (IMP)hook_http_all_hdrs, (IMP *)&orig_http_all_hdrs, &g_hooked_http_all_hdrs);
    try_hook_class_method("AMSPurchaseProtocolHandler", "reversePushSamplingPercentageForTask:",
                          (IMP)hook_rev_push_pct, (IMP *)&orig_rev_push_pct, &g_hooked_rev_push_pct);
    try_hook_method("AMSURLRequestProperties", "setReversePushType:",
                    (IMP)hook_set_rev_push, (IMP *)&orig_set_rev_push, &g_hooked_set_rev_push);
    try_hook_method("AMSURLRequestProperties", "reversePushType",
                    (IMP)hook_get_rev_push, (IMP *)&orig_get_rev_push, &g_hooked_get_rev_push);
    try_hook_method("AMSURLProtocolHandler", "decodeMutableData:task:error:",
                    (IMP)hook_proto_decode, (IMP *)&orig_proto_decode, &g_hooked_proto_decode);
    os_unfair_lock_unlock(&g_hook_lock);
}

static void
on_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh;
    (void)slide;
    install_hooks();
}

__attribute__((constructor))
static void
sweet_mescal_init(void)
{
    const char *p = getprogname();
    g_prog = (p != NULL && p[0] != '\0') ? p : "?";
    os_log(OS_LOG_DEFAULT, "sweet-mescal[%s]: loaded (pid=%d, uid=%u)", g_prog, (int)getpid(), (unsigned)getuid());
    install_hooks();
    _dyld_register_func_for_add_image(on_image_added);
}
