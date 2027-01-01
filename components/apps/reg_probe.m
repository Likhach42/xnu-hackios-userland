/* reg_probe.m -- try registering an app in LaunchServices on this iOS; report what works. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dictionary;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dictionary withObserverNotification:(int)note;
- (BOOL)registerApplication:(id)object;
- (BOOL)installApplication:(id)application withOptions:(id)options error:(NSError **)error;
@end
@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSURL *bundleURL;
@end
@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed
    error:(NSError **)error;
@property (readonly) NSURL *url;
@end

static BOOL
try_dict(const char *what, NSDictionary *app_dict, BOOL observer)
{
	LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
	NSDictionary *d = [app_dict copy];
	BOOL ok = NO;
	@try {
		if (observer) {
			ok = [ws registerApplicationDictionary:d withObserverNotification:0];
		} else {
			ok = [ws registerApplicationDictionary:d];
		}
	} @catch (NSException *e) {
		printf("reg_probe: %s: EXCEPTION %s: %s\n", what, e.name.UTF8String, e.reason.UTF8String);
		return NO;
	}
	LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:d[@"CFBundleIdentifier"]];
	printf("reg_probe: %s -> ok %d, proxy %p, path %s\n", what, ok, p, p.bundleURL.path.UTF8String ?: "(nil)");
	return ok && p.bundleURL != nil;
}

int
main(void)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	/* wait until lsd answers (it comes up a minute or so after launchd) */
	for (int i = 0; i < 120; i++) {
		LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:@"com.apple.Preferences"];
		if (p.bundleURL != nil) {
			printf("reg_probe: LaunchServices ready after %d s\n", i);
			break;
		}
		sleep(1);
	}
	NSString *src = @"/darwin/apps/Map.app";
	NSString *bid = @"com.anzupop.ios.map";
	NSString *bundle_dir = nil;
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	Class mcm = NSClassFromString(@"MCMAppContainer");
	printf("reg_probe: MCMAppContainer %p\n", mcm);
	if (mcm != Nil) {
		NSError *e = nil; BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:bid createIfNecessary:YES existed:&existed error:&e];
		bundle_dir = c.url.path;
		printf("reg_probe: bundle container %s (err %s)\n", bundle_dir.UTF8String, e.localizedDescription.UTF8String);
		if (bundle_dir != nil) {
			NSString *dest = [bundle_dir stringByAppendingPathComponent:@"Map.app"];
			[fm removeItemAtPath:dest error:NULL];
			NSError *mv = nil;
			if ([fm copyItemAtPath:src toPath:dest error:&mv]) {
				src = dest;
				printf("reg_probe: app copied to %s\n", src.UTF8String);
			} else {
				printf("reg_probe: copy: %s\n", mv.localizedDescription.UTF8String);
			}
		}
	}
	Class data_mcm = NSClassFromString(@"MCMAppDataContainer");
	NSString *home = @"/private/var/mobile/Containers/Data/Application/regprobe";
	if (data_mcm != Nil) {
		NSError *e = nil; BOOL existed = NO;
		MCMContainer *c = [data_mcm containerWithIdentifier:bid createIfNecessary:YES existed:&existed error:&e];
		if (c.url.path != nil) home = c.url.path;
		printf("reg_probe: data container %s\n", home.UTF8String);
	}
	NSDictionary *env = @{ @"CFFIXED_USER_HOME": home, @"HOME": home, @"TMPDIR": [home stringByAppendingPathComponent:@"tmp"] };
	NSDictionary *base = @{
		@"CFBundleIdentifier": bid, @"CodeInfoIdentifier": bid, @"CompatibilityState": @0, @"Path": src,
		@"Container": home, @"IsContainerized": @YES, @"EnvironmentVariables": env, @"IsDeletable": @NO,
	};
	NSMutableDictionary *d;
	d = [base mutableCopy]; d[@"ApplicationType"] = @"System"; d[@"LSInstallType"] = @1;
	try_dict("System/LSInstallType 1/container path", d, NO);
	try_dict("System/LSInstallType 1/container path +observer", d, YES);
	d = [base mutableCopy]; d[@"ApplicationType"] = @"User"; d[@"LSInstallType"] = @1;
	try_dict("User/LSInstallType 1", d, NO);
	d = [base mutableCopy]; d[@"ApplicationType"] = @"System";
	try_dict("System/no LSInstallType", d, NO);
	d = [base mutableCopy]; d[@"ApplicationType"] = @"User";
	try_dict("User/no LSInstallType", d, NO);
	d = [base mutableCopy]; d[@"ApplicationType"] = @"System"; d[@"LSInstallType"] = @1; d[@"Path"] = @"/darwin/apps/Map.app";
	try_dict("System/LSInstallType 1/darwin path", d, NO);
	/* the modern install API, with the app's path or URL as its first argument */
	LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
	NSError *err = nil;
	@try {
		BOOL ok = [ws installApplication:src withOptions:@{} error:&err];
		printf("reg_probe: installApplication:path -> ok %d, err %s\n", ok, err.localizedDescription.UTF8String ?: "(nil)");
	} @catch (NSException *e) {
		printf("reg_probe: installApplication:path EXCEPTION %s: %s\n", e.name.UTF8String, e.reason.UTF8String);
	}
	err = nil;
	@try {
		BOOL ok = [ws installApplication:[NSURL fileURLWithPath:src] withOptions:@{} error:&err];
		printf("reg_probe: installApplication:URL -> ok %d, err %s\n", ok, err.localizedDescription.UTF8String ?: "(nil)");
	} @catch (NSException *e) {
		printf("reg_probe: installApplication:URL EXCEPTION %s: %s\n", e.name.UTF8String, e.reason.UTF8String);
	}
	err = nil;
	@try {
		BOOL ok = [ws registerApplication:@{ @"CFBundleIdentifier": bid, @"Path": src }];
		printf("reg_probe: registerApplication:dict -> ok %d\n", ok);
	} @catch (NSException *e) {
		printf("reg_probe: registerApplication:dict EXCEPTION %s: %s\n", e.name.UTF8String, e.reason.UTF8String);
	}
	return 0;
}
