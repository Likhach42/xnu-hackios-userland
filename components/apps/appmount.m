/* appmount.m -- synthetic /Applications entries over /darwin/apps with bindfs, then LaunchServices registration. */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplication:(NSURL *)url;
@end
@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSURL *bundleURL;
@end

static void
synthetic(const char *path)
{
	if (sysctlbyname("kern.apfs_synthetic", NULL, NULL, (void *)path, strlen(path)) == 0) {
		printf("appmount: synthetic %s: ok\n", path);
	} else {
		printf("appmount: synthetic %s: %s\n", path, strerror(errno));
	}
}

#include <fcntl.h>
static void
ctell(const char *line)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		dprintf(fd, "appmount: %s\n", line);
		close(fd);
	}
}

static void
bindm(const char *from, const char *to)
{
	char line[400];
	int rc = mount("bindfs", to, MNT_RDONLY, (void *)from);

	snprintf(line, sizeof(line), "bindfs %s on %s: %s", from, to, rc == 0 ? "ok" : strerror(errno));
	ctell(line);
	struct stat st;
	char probe[400];
	snprintf(probe, sizeof(probe), "%s/Assets.car", to);
	snprintf(line, sizeof(line), "probe %s: %s", probe, stat(probe, &st) == 0 ? "there" : strerror(errno));
	ctell(line);
}

static void
bindmu(const char *from, const char *to)
{
	char line[400];
	int rc = mount("bindfs", to, MNT_RDONLY | MNT_UNION, (void *)from);

	snprintf(line, sizeof(line), "bindfs union %s on %s: %s", from, to, rc == 0 ? "ok" : strerror(errno));
	ctell(line);
}

static void
try_reg(const char *what, const char *path)
{
	LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
	BOOL ok = [ws registerApplication:[NSURL fileURLWithPath:@(path)]];
	LSApplicationProxy *p = [LSApplicationProxy applicationProxyForIdentifier:
	    strcmp(what, "map") == 0 ? @"com.anzupop.ios.map" : strcmp(what, "nfc") == 0 ? @"com.anzupop.ios.nfcreader" :
	    @"com.anzupop.ios.systemcheck"];
	printf("appmount: register %s (%s) -> %d, proxy path %s\n", what, path, ok, p.bundleURL.path.UTF8String ?: "(nil)");
}

int
main(void)
{
	dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
	for (int i = 0; i < 120; i++) {
		if ([LSApplicationProxy applicationProxyForIdentifier:@"com.apple.Preferences"].bundleURL != nil) {
			printf("appmount: LaunchServices ready after %ds\n", i);
			break;
		}
		sleep(1);
	}
	/* (Map, NFCReader and SystemCheck live in the system image's /Applications now; no bindfs of /darwin/apps) */
	synthetic("/Applications/StockPrefs.app");
	bindm("/Applications/Preferences.app", "/Applications/StockPrefs.app");
	/* (the Metal and Photos framework resources now live in the system image itself: no bindfs overlays) */
	struct stat st;
	printf("appmount: /Applications/Map.app/Info.plist: %s\n",
	    stat("/Applications/Map.app/Info.plist", &st) == 0 ? "there" : strerror(errno));
	try_reg("map", "/Applications/Map.app");
	try_reg("map", "/Applications/DarwinApps/Map.app");
	try_reg("nfc", "/Applications/NFCReader.app");
	try_reg("systemcheck", "/Applications/SystemCheck.app");
	{
		LSApplicationWorkspace *ws = [LSApplicationWorkspace defaultWorkspace];
		BOOL ok = [ws registerApplication:[NSURL fileURLWithPath:@"/Applications/StockPrefs.app"]];
		printf("appmount: register stock-bindfs (/Applications/StockPrefs.app) -> %d\n", ok);
	}
	return 0;
}
