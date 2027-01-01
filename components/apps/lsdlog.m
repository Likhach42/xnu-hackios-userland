/* lsdlog.m -- lsd's own os_log lines for a few seconds, to see why LaunchServices refuses a registration. */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdlib.h>

@protocol OSLogEventLiveStore
+ (id)liveLocalStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
@end
@protocol OSLogEventProxy
@property (readonly) NSString *composedMessage;
@property (readonly) NSString *process;
@property (readonly) NSString *subsystem;
@property (readonly) NSString *category;
@property (readonly) int processIdentifier;
@end
@protocol OSLogEventLiveStream
- (instancetype)initWithLiveSource:(id)source;
- (void)setEventHandler:(void (^)(id<OSLogEventProxy> event))handler;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setFlags:(unsigned long long)flags;
- (void)activate;
@end

static __strong id<OSLogEventLiveStream> live_stream;

int
main(int argc, char **argv)
{
	@autoreleasepool {
		int seconds = argc > 1 ? atoi(argv[1]) : 8;

		if (dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW) == NULL) {
			fprintf(stderr, "lsdlog: %s\n", dlerror());
			return 1;
		}
		NSPredicate *pred = [NSPredicate predicateWithFormat:@"process == 'lsd'"];
		[[(Class<OSLogEventLiveStore>)NSClassFromString(@"OSLogEventLiveStore") liveLocalStore]
		    prepareWithCompletionHandler:^(id source, NSError *error) {
			id<OSLogEventLiveStream> stream = [[NSClassFromString(@"OSLogEventLiveStream") alloc] initWithLiveSource:source];
			live_stream = stream;
			[stream setEventHandler:^(id<OSLogEventProxy> e) {
				fprintf(stdout, "lsdlog: %s [%s:%s] %s\n", e.composedMessage.UTF8String ?: "",
				    e.subsystem.UTF8String ?: "", e.category.UTF8String ?: "", "");
				fflush(stdout);
			}];
			[stream setFilterPredicate:pred];
			[stream setFlags:0x3];
			[stream activate];
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				exit(0);
			});
			[[NSRunLoop currentRunLoop] run];
		}];
		[[NSRunLoop currentRunLoop] run];
	}
	return 0;
}
