/* appcheck.m -- are our applications registered with LaunchServices on this iOS? */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSString *applicationIdentifier;
@property (readonly) NSString *localizedName;
@property (readonly) NSURL *bundleURL;
@end

int
main(void)
{
	static const char *ids[] = { "com.anzupop.ios.map", "com.anzupop.ios.nfcreader", "com.anzupop.ios.systemcheck" };

	dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	for (unsigned i = 0; i < 3; i++) {
		LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:@(ids[i])];
		printf("appcheck: %s -> proxy %p, name %s, path %s\n", ids[i], p, p.localizedName.UTF8String ?: "(nil)",
		    p.bundleURL.path.UTF8String ?: "(nil)");
	}
	return 0;
}
