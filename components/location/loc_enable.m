/*
 * loc_enable: turns Location Services' master switch on (as the Setup Assistant does on a phone set up for
 * the first time; /private/var starts empty on our boots) and grants location while-in-use to the system
 * applications that ask for it, so their location alerts never block a session. From alioth's loc_enable.
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <unistd.h>

@interface CLLocationManager (DarwinPrivate)
+ (void)setLocationServicesEnabled:(BOOL)enabled;
+ (void)setAuthorizationStatusByType:(int)status forBundleIdentifier:(NSString *)bundleIdentifier;
+ (int)authorizationStatusForBundleIdentifier:(NSString *)bundleIdentifier;
@end

#define ALLOWED_WHEN_IN_USE 4

int
main(int argc, char **argv)
{
	(void)argc;
	(void)argv;
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		sleep(45);
		printf("loc_enable: starting after 45 s delay, Location Services currently %s\n", [CLLocationManager locationServicesEnabled] ? "ON" : "off");
		Class cl = [CLLocationManager class];
		NSArray<NSString *> *ids = @[ @"com.apple.Maps", @"com.apple.weather", @"com.apple.compass", @"com.apple.camera" ];

		for (int pass = 0; pass < 2; pass++) {
			for (int i = 0; i < 30; i++) {
				BOOL on = [CLLocationManager locationServicesEnabled];
				if (!on && [CLLocationManager respondsToSelector:@selector(setLocationServicesEnabled:)]) {
					[CLLocationManager setLocationServicesEnabled:YES];
					on = [CLLocationManager locationServicesEnabled];
				}
				printf("loc_enable: pass %d try %d: Location Services %s\n", pass, i, on ? "ON" : "still off");
				if (on)
					break;
				sleep(2);
			}
			if ([cl respondsToSelector:@selector(setAuthorizationStatusByType:forBundleIdentifier:)]) {
				for (NSString *bid in ids) {
					[CLLocationManager setAuthorizationStatusByType:ALLOWED_WHEN_IN_USE forBundleIdentifier:bid];
					usleep(200000);
					int st = [cl respondsToSelector:@selector(authorizationStatusForBundleIdentifier:)] ?
					    [CLLocationManager authorizationStatusForBundleIdentifier:bid] : -1;
					printf("loc_enable: %s authorization status %d\n", bid.UTF8String, st);
				}
			}
			if (pass == 0)
				sleep(20);
		}
		printf("loc_enable: done, Location Services %s\n", [CLLocationManager locationServicesEnabled] ? "ON" : "OFF");
		return 0;
	}
}
