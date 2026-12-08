/*
 * openapp-env: launch an app via FBSOpenApplicationService with extra env vars
 *   openapp-env BUNDLE_ID KEY=VAL [KEY=VAL ...]
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

@interface FBSOpenApplicationOptions : NSObject
+ (instancetype)optionsWithDictionary:(NSDictionary *)dict;
@end

@interface FBSOpenApplicationService : NSObject
+ (instancetype)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString *)bundleID
            withOptions:(FBSOpenApplicationOptions *)options
             completion:(void (^)(id process, NSError *error))completion;
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: openapp-env BUNDLE_ID [KEY=VAL ...]\n");
            return 2;
        }
        dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
        NSString *bid = [NSString stringWithUTF8String:argv[1]];
        NSMutableDictionary *env = [NSMutableDictionary dictionary];
        for (int i = 2; i < argc; i++) {
            NSString *kv = [NSString stringWithUTF8String:argv[i]];
            NSRange eq = [kv rangeOfString:@"="];
            if (eq.location != NSNotFound) {
                env[[kv substringToIndex:eq.location]] = [kv substringFromIndex:eq.location + 1];
            }
        }
        NSMutableDictionary *opts = [@{
            @"__UnlockDevice": @YES,
            @"__ActivateSuspended": @NO,
        } mutableCopy];
        if (env.count > 0) {
            opts[@"__DebugOptions"] = @{ @"__Environment": env };
        }
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block int rc = 1;
        Class svc = NSClassFromString(@"FBSOpenApplicationService");
        Class optc = NSClassFromString(@"FBSOpenApplicationOptions");
        [[svc serviceWithDefaultShellEndpoint] openApplication:bid
            withOptions:[optc optionsWithDictionary:opts]
            completion:^(id process, NSError *error) {
                if (error) {
                    printf("open %s: ERROR %s\n", argv[1], error.description.UTF8String);
                } else {
                    printf("open %s: OK %s\n", argv[1], [[process description] UTF8String]);
                }
                rc = error != nil;
                dispatch_semaphore_signal(done);
            }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC))) {
            printf("open %s: timeout\n", argv[1]);
            return 1;
        }
        return rc;
    }
}
