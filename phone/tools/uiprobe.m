/* uiprobe.m — On-device UI target & static/moving detector via AXRuntime.
 * Outputs compact touch targets in panel pixels (1080x2340) + static/moving state.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <dlfcn.h>
#import <math.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

static const double PANEL_W = 1080.0;
static const double PANEL_H = 2340.0;
static const double LOGICAL_W = 375.0;
static const double LOGICAL_H = 812.0;

typedef void (*ax_set_enabled_fn)(Boolean);
typedef Boolean (*ax_get_enabled_fn)(void);

@interface UITarget : NSObject
@property (nonatomic, copy) NSString *bundle;
@property (nonatomic, copy) NSString *label;
@property (nonatomic, copy) NSString *value;
@property (nonatomic, copy) NSString *ident;
@property (nonatomic, copy) NSString *role;
@property (nonatomic, assign) uint64_t traits;
@property (nonatomic, assign) CGRect ptFrame;
@property (nonatomic, assign) int px, py, pw, ph, cx, cy;
@property (nonatomic, assign) BOOL moving;
@property (nonatomic, assign) int dx, dy;
@property (nonatomic, strong) id axEl;
@end

@implementation UITarget
@end

static NSString *role_for_traits(uint64_t t) {
    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    if (t & 0x1ULL)      [parts addObject:@"btn"];
    if (t & 0x2ULL)      [parts addObject:@"link"];
    if (t & 0x1000ULL)   [parts addObject:@"slider"];
    if (t & 0x10000ULL)  [parts addObject:@"hdr"];
    if (t & 0x4ULL)      [parts addObject:@"img"];
    if (t & 0x40ULL)     [parts addObject:@"txt"];
    if (t & 0x8ULL)      [parts addObject:@"sel"];
    if (t & 0x100ULL)    [parts addObject:@"off"];
    if ([parts count] == 0) return @"el";
    return [parts componentsJoinedByString:@","];
}

static NSString *clean_str(id obj) {
    if (!obj) return @"";
    NSString *s = [obj isKindOfClass:[NSString class]] ? (NSString *)obj : [obj description];
    if (!s || [s isEqualToString:@"0"]) return @"";
    s = [s stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
    s = [s stringByReplacingOccurrencesOfString:@"\r" withString:@" "];
    s = [s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if ([s length] > 100) s = [[s substringToIndex:97] stringByAppendingString:@"..."];
    return s;
}

static void ensure_ax_enabled(void) {
    void *libax = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW);
    if (!libax) return;
    ax_get_enabled_fn get_en = (ax_get_enabled_fn)dlsym(libax, "_AXSApplicationAccessibilityEnabled");
    ax_set_enabled_fn set_en = (ax_set_enabled_fn)dlsym(libax, "_AXSApplicationAccessibilitySetEnabled");
    if (get_en && set_en && !get_en()) {
        set_en(true);
        usleep(180000);
    }
}

static void collect_app(id app, BOOL include_all, NSMutableArray<UITarget *> *out, NSMutableArray<NSString *> *bundles) {
    if (!app) return;
    NSString *bundle = clean_str(((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("bundleId")));
    if ([bundle length] == 0) bundle = @"unknown";
    if (![bundles containsObject:bundle]) [bundles addObject:bundle];

    id els = ((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("visibleElements"));
    if (!els || [els count] == 0) {
        els = ((id(*)(id, SEL))objc_msgSend)(app, sel_registerName("explorerElements"));
    }
    if (!els) return;

    double sx = PANEL_W / LOGICAL_W;
    double sy = PANEL_H / LOGICAL_H;

    for (id el in els) {
        CGRect f = ((CGRect(*)(id, SEL))objc_msgSend)(el, sel_registerName("frame"));
        if (f.size.width < 1.0 || f.size.height < 1.0) continue;
        if (f.origin.x + f.size.width <= 0 || f.origin.y + f.size.height <= 0) continue;
        if (f.origin.x >= LOGICAL_W + 2 || f.origin.y >= LOGICAL_H + 2) continue;

        NSString *lbl = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("label")));
        NSString *val = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("value")));
        NSString *ident = clean_str(((id(*)(id, SEL))objc_msgSend)(el, sel_registerName("identifier")));
        uint64_t traits = ((uint64_t(*)(id, SEL))objc_msgSend)(el, sel_registerName("traits"));

        if (!include_all && [lbl length] == 0 && [ident length] == 0 && [val length] == 0) {
            continue;
        }

        UITarget *t = [UITarget new];
        t.bundle = bundle;
        t.label = lbl;
        t.value = val;
        t.ident = ident;
        t.traits = traits;
        t.role = role_for_traits(traits);
        t.ptFrame = f;
        t.px = (int)llround(f.origin.x * sx);
        t.py = (int)llround(f.origin.y * sy);
        t.pw = (int)llround(f.size.width * sx);
        t.ph = (int)llround(f.size.height * sy);
        t.cx = t.px + t.pw / 2;
        t.cy = t.py + t.ph / 2;
        if (t.cx < 0) t.cx = 0;
        if (t.cx >= (int)PANEL_W) t.cx = (int)PANEL_W - 1;
        if (t.cy < 0) t.cy = 0;
        if (t.cy >= (int)PANEL_H) t.cy = (int)PANEL_H - 1;
        t.axEl = el;
        [out addObject:t];
    }
}

static NSArray<UITarget *> *snapshot(Class AXEl, BOOL include_all, NSArray<NSString *> **out_bundles) {
    id sys = ((id(*)(id, SEL))objc_msgSend)(AXEl, sel_registerName("systemWideElement"));
    id sysApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("systemApplication"));
    id sbApp = ((id(*)(id, SEL))objc_msgSend)(sys, sel_registerName("springBoardApplication"));

    NSMutableArray<UITarget *> *out = [NSMutableArray array];
    NSMutableArray<NSString *> *bundles = [NSMutableArray array];

    id curApps = sysApp ? ((id(*)(id, SEL))objc_msgSend)(sysApp, sel_registerName("currentApplications")) : nil;
    if (curApps && [curApps count] > 0) {
        for (id app in curApps) {
            collect_app(app, include_all, out, bundles);
        }
    }
    if ([out count] == 0 && sbApp) {
        collect_app(sbApp, include_all, out, bundles);
    }
    if (out_bundles) *out_bundles = bundles;
    return out;
}

static int diff_snapshots(NSArray<UITarget *> *prev, NSArray<UITarget *> *curr) {
    int moving_count = 0;
    NSMutableIndexSet *used = [NSMutableIndexSet indexSet];

    for (UITarget *c in curr) {
        NSInteger bestIdx = -1;
        double bestDist = 1e9;
        for (NSUInteger i = 0; i < [prev count]; i++) {
            if ([used containsIndex:i]) continue;
            UITarget *p = prev[i];
            if (![p.bundle isEqualToString:c.bundle]) continue;
            if (![p.label isEqualToString:c.label]) continue;
            if (![p.ident isEqualToString:c.ident]) continue;
            double d = fabs(p.ptFrame.origin.x - c.ptFrame.origin.x)
                     + fabs(p.ptFrame.origin.y - c.ptFrame.origin.y)
                     + fabs(p.ptFrame.size.width - c.ptFrame.size.width)
                     + fabs(p.ptFrame.size.height - c.ptFrame.size.height);
            if (d < bestDist) {
                bestDist = d;
                bestIdx = (NSInteger)i;
            }
        }
        if (bestIdx >= 0) {
            [used addIndex:(NSUInteger)bestIdx];
            UITarget *p = prev[(NSUInteger)bestIdx];
            double delta = fabs(p.ptFrame.origin.x - c.ptFrame.origin.x)
                         + fabs(p.ptFrame.origin.y - c.ptFrame.origin.y)
                         + fabs(p.ptFrame.size.width - c.ptFrame.size.width)
                         + fabs(p.ptFrame.size.height - c.ptFrame.size.height);
            if (delta > 1.5) {
                c.moving = YES;
                c.dx = c.cx - p.cx;
                c.dy = c.cy - p.cy;
                moving_count++;
            } else {
                c.moving = NO;
            }
        } else {
            // Newly appeared element between samples
            c.moving = YES;
            moving_count++;
        }
    }
    return moving_count;
}

static BOOL target_matches(UITarget *t, NSString *query) {
    if (!query || [query length] == 0) return YES;
    NSStringCompareOptions opts = NSCaseInsensitiveSearch;
    if ([t.label rangeOfString:query options:opts].location != NSNotFound) return YES;
    if ([t.ident rangeOfString:query options:opts].location != NSNotFound) return YES;
    if ([t.value rangeOfString:query options:opts].location != NSNotFound) return YES;
    return NO;
}

static void usage(void) {
    fprintf(stderr,
        "usage: uiprobe [--sample-ms N] [--wait-idle MS] [--find TEXT] [--index N]\n"
        "               [--coords] [--press] [--json] [--all]\n");
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    int sample_ms = 120;
    int wait_idle_ms = 0;
    NSString *find_query = nil;
    int pick_index = -1;
    BOOL coords_only = NO;
    BOOL do_press = NO;
    BOOL json_out = NO;
    BOOL include_all = NO;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--sample-ms") && i + 1 < argc) {
            sample_ms = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--wait-idle")) {
            wait_idle_ms = 2000;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                wait_idle_ms = atoi(argv[++i]);
            }
        } else if (!strcmp(argv[i], "--find") && i + 1 < argc) {
            find_query = [NSString stringWithUTF8String:argv[++i]];
        } else if (!strcmp(argv[i], "--index") && i + 1 < argc) {
            pick_index = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--coords")) {
            coords_only = YES;
        } else if (!strcmp(argv[i], "--press")) {
            do_press = YES;
        } else if (!strcmp(argv[i], "--json")) {
            json_out = YES;
        } else if (!strcmp(argv[i], "--all")) {
            include_all = YES;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "uiprobe: unknown arg: %s\n", argv[i]);
            usage();
            return 2;
        }
    }

    @autoreleasepool {
        ensure_ax_enabled();
        void *h = dlopen("/System/Library/PrivateFrameworks/AXRuntime.framework/AXRuntime", RTLD_NOW);
        if (!h) {
            fprintf(stderr, "uiprobe: dlopen AXRuntime failed: %s\n", dlerror());
            return 1;
        }
        Class AXEl = NSClassFromString(@"AXElement");
        if (!AXEl) {
            fprintf(stderr, "uiprobe: AXElement class missing\n");
            return 1;
        }

        NSArray<NSString *> *bundles = @[];
        NSArray<UITarget *> *prev = snapshot(AXEl, include_all, &bundles);
        NSArray<UITarget *> *curr = prev;
        int moving_count = 0;
        int elapsed_ms = 0;

        if (wait_idle_ms > 0) {
            int step = sample_ms > 0 ? sample_ms : 120;
            while (elapsed_ms < wait_idle_ms) {
                usleep((useconds_t)step * 1000);
                elapsed_ms += step;
                curr = snapshot(AXEl, include_all, &bundles);
                moving_count = diff_snapshots(prev, curr);
                BOOL target_static = YES;
                if (find_query) {
                    BOOL any_match = NO;
                    for (UITarget *t in curr) {
                        if (target_matches(t, find_query)) {
                            any_match = YES;
                            if (t.moving) target_static = NO;
                        }
                    }
                    if (!any_match) target_static = NO;
                } else {
                    target_static = (moving_count == 0 && [curr count] > 0);
                }
                if (target_static) break;
                prev = curr;
            }
        } else if (sample_ms > 0) {
            usleep((useconds_t)sample_ms * 1000);
            elapsed_ms = sample_ms;
            curr = snapshot(AXEl, include_all, &bundles);
            moving_count = diff_snapshots(prev, curr);
        }

        // Filter if --find or --index
        NSMutableArray<UITarget *> *matched = [NSMutableArray array];
        for (NSUInteger i = 0; i < [curr count]; i++) {
            UITarget *t = curr[i];
            if (pick_index >= 0) {
                if ((int)i == pick_index) [matched addObject:t];
            } else if (target_matches(t, find_query)) {
                [matched addObject:t];
            }
        }

        if (do_press) {
            if ([matched count] == 0) {
                fprintf(stderr, "uiprobe: no matching target\n");
                return 3;
            }
            UITarget *t = matched[0];
            BOOL ok = NO;
            if ([t.axEl respondsToSelector:sel_registerName("press")]) {
                ok = ((BOOL(*)(id, SEL))objc_msgSend)(t.axEl, sel_registerName("press"));
            }
            printf("pressed #%d (%d,%d) \"%s\" ok=%d %s\n",
                   pick_index >= 0 ? pick_index : 0, t.cx, t.cy,
                   [t.label UTF8String], ok ? 1 : 0, t.moving ? "moving" : "static");
            return ok ? 0 : 4;
        }

        if (coords_only) {
            if ([matched count] == 0) {
                fprintf(stderr, "uiprobe: no matching target\n");
                return 3;
            }
            UITarget *t = matched[0];
            printf("%d %d %s %s\n", t.cx, t.cy, t.moving ? "moving" : "static", [t.label UTF8String]);
            return 0;
        }

        if (json_out) {
            NSMutableArray *items = [NSMutableArray array];
            for (NSUInteger i = 0; i < [curr count]; i++) {
                UITarget *t = curr[i];
                if (pick_index >= 0 && (int)i != pick_index) continue;
                if (pick_index < 0 && !target_matches(t, find_query)) continue;
                [items addObject:@{
                    @"idx": @(i),
                    @"bundle": t.bundle,
                    @"role": t.role,
                    @"label": t.label,
                    @"value": t.value,
                    @"id": t.ident,
                    @"cx": @(t.cx),
                    @"cy": @(t.cy),
                    @"frame": @[@(t.px), @(t.py), @(t.pw), @(t.ph)],
                    @"static": @(!t.moving),
                    @"dx": @(t.dx),
                    @"dy": @(t.dy),
                }];
            }
            NSDictionary *doc = @{
                @"bundles": bundles,
                @"screen_static": @(moving_count == 0),
                @"moving_count": @(moving_count),
                @"sample_ms": @(elapsed_ms),
                @"count": @([items count]),
                @"targets": items,
            };
            NSData *data = [NSJSONSerialization dataWithJSONObject:doc options:0 error:nil];
            if (data) {
                fwrite([data bytes], 1, [data length], stdout);
                fputc('\n', stdout);
            }
            return 0;
        }

        NSString *bstr = [bundles count] ? [bundles componentsJoinedByString:@","] : @"none";
        if ([curr count] == 0) {
            printf("ui: %s | 0 targets (display off or no AX elements)\n", [bstr UTF8String]);
            return 0;
        }
        if (moving_count == 0) {
            printf("ui: %s | %lu targets | static (%dms)\n",
                   [bstr UTF8String], (unsigned long)[curr count], elapsed_ms);
        } else {
            printf("ui: %s | %lu targets | MOVING (%d moving, %dms)\n",
                   [bstr UTF8String], (unsigned long)[curr count], moving_count, elapsed_ms);
        }
        for (NSUInteger i = 0; i < [curr count]; i++) {
            UITarget *t = curr[i];
            if (pick_index >= 0 && (int)i != pick_index) continue;
            if (pick_index < 0 && !target_matches(t, find_query)) continue;
            printf("#%lu [%s] (%d,%d) %dx%d %s",
                   (unsigned long)i,
                   [t.role UTF8String],
                   t.cx, t.cy, t.pw, t.ph,
                   t.moving ? "MOVING" : "static");
            if (t.moving && (t.dx || t.dy)) printf("(%+d,%+d)", t.dx, t.dy);
            if ([t.label length]) printf(" \"%s\"", [t.label UTF8String]);
            if ([t.value length]) printf(" val=\"%s\"", [t.value UTF8String]);
            if ([t.ident length]) printf(" id=%s", [t.ident UTF8String]);
            printf("\n");
        }
    }
    return 0;
}
