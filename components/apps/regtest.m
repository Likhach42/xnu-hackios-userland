/* regtest.m -- which registerApplication: URLs does LaunchServices accept on iOS 27? */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplication:(NSURL *)url;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dictionary;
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

static void
try_url(const char *what, NSString *path)
{
	LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
	BOOL ok = [ws registerApplication:[NSURL fileURLWithPath:path]];
	printf("regtest: %s (%s) -> %d\n", what, path.UTF8String, ok);
	fflush(stdout);
}

int
main(void)
{
	NSFileManager *fm = NSFileManager.defaultManager;

	dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	for (int i = 0; i < 120; i++) {
		LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:@"com.apple.Preferences"];
		if (p != nil) {
			printf("regtest: LaunchServices ready after %d s\n", i);
			break;
		}
		sleep(1);
	}
	NSArray *tests = @[ @"/Applications/Preferences.app", @"/private/var/tmp/StockPrefs.app",
		@"/darwin/apps/Map.app", @"/private/var/tmp/MapCopy.app" ];
	for (NSString *t in tests) {
		[fm removeItemAtPath:t error:NULL];
	}
	NSError *e = nil;
	NSString *src = @"/Applications/Preferences.app";
	NSString *tmp = @"/private/var/tmp/StockPrefs.app";
	printf("regtest: copy stock Preferences -> %s\n", tmp.UTF8String);
	if (![fm copyItemAtPath:src toPath:tmp error:&e]) {
		printf("regtest: copy error %s\n", e.localizedDescription.UTF8String);
	}
	/* Map.app had a .app inside /darwin/apps; copy it to /private/var/tmp too */
	NSString *map = @"/darwin/apps/Map.app";
	NSString *mapcopy = @"/private/var/tmp/MapCopy.app";
	if ([fm fileExistsAtPath:map]) {
		if (![fm copyItemAtPath:map toPath:mapcopy error:&e]) {
			printf("regtest: Map copy error %s\n", e.localizedDescription.UTF8String);
		}
	}
	try_url("Preferences in /Applications", @"/Applications/Preferences.app");
	try_url("Preferences copied to /private/var/tmp", tmp);
	try_url("Map in /darwin/apps", map);
	try_url("Map copied to /private/var/tmp", mapcopy);
	/* Map through containermanagerd's bundle container */
	dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW);
	Class mcm = NSClassFromString(@"MCMAppContainer");
	if (mcm != Nil) {
		BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:@"com.anzupop.ios.map" createIfNecessary:YES existed:&existed
		    error:&e];
		printf("regtest: bundle container %s (err %s)\n", c.url.path.UTF8String ?: "(nil)",
		    e.localizedDescription.UTF8String ?: "(none)");
		if (c.url.path != nil) {
			NSString *dest = [c.url.path stringByAppendingPathComponent:@"Map.app"];
			[fm removeItemAtPath:dest error:NULL];
			if ([fm copyItemAtPath:map toPath:dest error:&e]) {
				try_url("Map in bundle container", dest);
			} else {
				printf("regtest: copy to container error %s\n", e.localizedDescription.UTF8String);
			}
		}
	}
	return 0;
}
