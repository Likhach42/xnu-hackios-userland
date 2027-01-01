/* The iOS 16.5 call screen expects two CoreAudio routes before it will let a
 * user switch outputs. Our cellular PCM goes directly from the DSP to the amps.
 * Connect the existing in-call control to that path for local cellular calls.
 * (From Otávio Henrique's call-audio patches, issue #7: injected into InCallService only in MODEM=1 images, and it
 * replaces nothing unless the kernel's call route answers -- boot-args voice_audio=3 voice_route_ios=1, mdm_cc=1.) */
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include "alioth_call_route.h"

// PHAudioCallControlsViewController uses 2 for its receiver/speaker toggle.
static const NSUInteger speakerControl = 2;

@protocol CallRouteProvider
- (BOOL)isTelephonyProvider;
@end
@protocol CallRouteCall
- (id<CallRouteProvider>)provider;
- (BOOL)isEndpointOnCurrentDevice;
- (BOOL)isOnHold;
- (BOOL)isRTT;
- (BOOL)isTTY;
@end
@protocol CallRouteContainer
- (id<CallRouteCall>)frontmostCall;
@end
@protocol CallRouteController
- (BOOL)areNonRelayAuxiliaryRoutesAvailable;
@end
@protocol CallRouteCenter
- (id<CallRouteController>)routeController;
@end
@protocol CallRouteButtons
- (void)reloadButtonViewStates;
@end

@interface HKCallControls : UIViewController
- (BOOL)isEnabled;
- (id<CallRouteContainer>)callContainer;
- (id<CallRouteCenter>)callCenter;
- (id<CallRouteButtons>)controlsView;
@end

@interface HKCallRouteWatch : NSObject {
@public
	NSTimer *timer;
	struct alioth_call_route displayed;
	struct alioth_call_route pending;
	NSTimeInterval deadline;
	float phone_volume;
	float av_volume;
	float session_volume;
	BOOL phone_valid;
	BOOL av_valid;
	BOOL session_valid;
	uint32_t sent_percent;
}
@end
@implementation HKCallRouteWatch
@end

static BOOL (*original_enabled)(HKCallControls *, SEL, NSUInteger);
static BOOL (*original_selected)(HKCallControls *, SEL, NSUInteger);
static void (*original_tapped)(HKCallControls *, SEL, NSUInteger, UIView *);
static void (*original_appeared)(HKCallControls *, SEL, BOOL);
static void (*original_disappearing)(HKCallControls *, SEL, BOOL);
static char watch_key;

static BOOL
read_route(struct alioth_call_route *route)
{
	size_t size = sizeof(*route);
	return sysctlbyname(ALIOTH_CALL_ROUTE_SYSCTL, route, &size, NULL, 0) == 0 && size == sizeof(*route);
}

static BOOL
responds(id object, SEL selector)
{
	return object != nil && [object respondsToSelector:selector];
}

static BOOL
local_route(HKCallControls *controls, struct alioth_call_route *route)
{
	if (!controls) return NO;
	id container = responds(controls, @selector(callContainer)) ? [controls callContainer] : nil;
	id<CallRouteCall> call = responds(container, @selector(frontmostCall)) ? [container frontmostCall] : nil;
	if (!call) return NO;
	id provider = responds((id)call, @selector(provider)) ? [(id)call provider] : nil;
	if (!provider || !responds(provider, @selector(isTelephonyProvider)) || ![provider isTelephonyProvider]) return NO;
	if (responds((id)call, @selector(isEndpointOnCurrentDevice)) && ![call isEndpointOnCurrentDevice]) return NO;
	if (responds((id)call, @selector(isOnHold)) && [call isOnHold]) return NO;
	if (responds((id)call, @selector(isRTT)) && [call isRTT]) return NO;
	if (responds((id)call, @selector(isTTY)) && [call isTTY]) return NO;
	id center = responds(controls, @selector(callCenter)) ? [controls callCenter] : nil;
	id controller = responds(center, @selector(routeController)) ? [center routeController] : nil;
	if (responds(controller, @selector(areNonRelayAuxiliaryRoutesAvailable)) &&
	    [controller areNonRelayAuxiliaryRoutesAvailable]) return NO;
	return read_route(route) && route->generation != 0 && (route->route == 0 || route->route == 1);
}

static void
reconcile_pending(HKCallRouteWatch *watch, struct alioth_call_route route)
{
	if (watch->pending.generation != route.generation || watch->pending.route == route.route ||
	    NSProcessInfo.processInfo.systemUptime >= watch->deadline) watch->pending.generation = 0;
}

static Class
volume_class(const char *name, const char *path)
{
	Class cls = objc_getClass(name);
	if (!cls && path) {
		dlopen(path, RTLD_LAZY);
		cls = objc_getClass(name);
	}
	return cls;
}

static BOOL
read_session_volume(float *out)
{
	Class cls = volume_class("AVAudioSession", "/System/Library/Frameworks/AVFAudio.framework/AVFAudio");
	if (!cls) return NO;
	id session = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("sharedInstance"));
	if (!session || !responds(session, sel_registerName("outputVolume"))) return NO;
	float value = ((float (*)(id, SEL))objc_msgSend)(session, sel_registerName("outputVolume"));
	if (!isfinite(value)) return NO;
	*out = value;
	return YES;
}

static id
shared_system_controller(void)
{
	Class cls = volume_class("AVSystemController", "/System/Library/PrivateFrameworks/Celestial.framework/Celestial");
	if (!cls) cls = volume_class("AVSystemController", "/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience");
	if (!cls) return nil;
	return ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("sharedAVSystemController"));
}

static BOOL
read_system_category(NSString *category, float *out)
{
	id shared = shared_system_controller();
	SEL sel = sel_registerName("getVolume:forCategory:");
	float value = 0;

	if (!shared || !responds(shared, sel) || !category) return NO;
	if (((BOOL (*)(id, SEL, float *, id))objc_msgSend)(shared, sel, &value, (id)category) && isfinite(value)) {
		*out = value;
		return YES;
	}
	return NO;
}

static void
send_call_volume(float value, const char *source)
{
	if (!isfinite(value)) return;
	if (value < 0) value = 0;
	if (value > 1) value = 1;
	uint32_t percent = (uint32_t)lroundf(value * 100.0f);
	if (sysctlbyname("kern.darwin.call_volume", NULL, NULL, &percent, sizeof(percent)) != 0) {
		fprintf(stderr, "call-audio: volume %s %.2f -> %u%% failed: %s\n", source, value, percent, strerror(errno));
		return;
	}
	fprintf(stderr, "call-audio: volume %s %.2f -> %u%%\n", source, value, percent);
}

static BOOL call_session_active;
static NSString *saved_audio_category;
static NSString *saved_audio_mode;

static id
shared_audio_session(void)
{
	Class cls = volume_class("AVAudioSession", "/System/Library/Frameworks/AVFAudio.framework/AVFAudio");
	if (!cls) return nil;
	return ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("sharedInstance"));
}

static void
set_call_session(BOOL active)
{
	id session;
	SEL set_category, set_active;
	NSError *error = nil;
	BOOL ok = NO;

	if (active == call_session_active) return;
	session = shared_audio_session();
	if (!session) return;
	set_active = sel_registerName("setActive:error:");
	if (!responds(session, set_active)) return;
	if (active) {
		SEL get_category = sel_registerName("category");
		SEL get_mode = sel_registerName("mode");

		set_category = sel_registerName("setCategory:mode:options:error:");
		if (!responds(session, set_category)) return;
		if (responds(session, get_category)) {
			saved_audio_category = ((id (*)(id, SEL))objc_msgSend)(session, get_category);
		}
		if (responds(session, get_mode)) {
			saved_audio_mode = ((id (*)(id, SEL))objc_msgSend)(session, get_mode);
		}
		ok = ((BOOL (*)(id, SEL, id, id, NSUInteger, NSError **))objc_msgSend)(session, set_category,
		    @"AVAudioSessionCategoryPlayAndRecord", @"AVAudioSessionModeVoiceChat", 0, &error);
		if (ok) {
			error = nil;
			ok = ((BOOL (*)(id, SEL, BOOL, NSError **))objc_msgSend)(session, set_active, YES, &error);
		}
		call_session_active = ok;
		fprintf(stderr, "call-audio: AVAudioSession VoiceChat active=%d%s%s\n", (int)ok,
		    ok ? "" : " error=", ok || !error ? "" : [[error localizedDescription] UTF8String]);
	} else {
		SEL set_active_options = sel_registerName("setActive:withOptions:error:");
		if (responds(session, set_active_options)) {
			ok = ((BOOL (*)(id, SEL, BOOL, NSUInteger, NSError **))objc_msgSend)(session, set_active_options,
			    NO, 1, &error);
		} else {
			ok = ((BOOL (*)(id, SEL, BOOL, NSError **))objc_msgSend)(session, set_active, NO, &error);
		}
		/* Restore the category so mediaserverd returns to Audio/Video for media volume. */
		if (saved_audio_category) {
			set_category = sel_registerName("setCategory:mode:options:error:");
			if (responds(session, set_category)) {
				(void)((BOOL (*)(id, SEL, id, id, NSUInteger, NSError **))objc_msgSend)(session, set_category,
				    saved_audio_category,
				    saved_audio_mode ?: @"AVAudioSessionModeDefault", 0, NULL);
			}
		}
		saved_audio_category = nil;
		saved_audio_mode = nil;
		call_session_active = NO;
		fprintf(stderr, "call-audio: AVAudioSession released ok=%d%s%s\n", (int)ok,
		    ok || !error ? "" : " error=", ok || !error ? "" : [[error localizedDescription] UTF8String]);
	}
}

static void
reset_call_volume(HKCallRouteWatch *watch)
{
	if (!watch) return;
	watch->phone_valid = NO;
	watch->av_valid = NO;
	watch->session_valid = NO;
	watch->sent_percent = 0xffffffffu;
}

static void
send_volume_once(HKCallRouteWatch *watch, float value, const char *source)
{
	uint32_t percent;

	if (!isfinite(value)) return;
	if (value < 0) value = 0;
	if (value > 1) value = 1;
	percent = (uint32_t)lroundf(value * 100.0f);
	if (percent == watch->sent_percent) return;
	watch->sent_percent = percent;
	send_call_volume(value, source);
}

static void
poll_call_volumes(HKCallRouteWatch *watch)
{
	float phone = 0, av = 0, session = 0;
	BOOL have_phone, have_av, have_session;
	float chosen = 0;
	const char *source = NULL;

	have_phone = read_system_category(@"PhoneCall", &phone);
	have_av = read_system_category(@"Audio/Video", &av);
	have_session = read_session_volume(&session);

	/* Any source that changed since the last poll is the one the buttons are moving now. */
	if (have_phone) {
		if (watch->phone_valid && fabsf(phone - watch->phone_volume) > 0.01f) {
			chosen = phone; source = "PhoneCall";
			fprintf(stderr, "call-audio: category PhoneCall %.3f -> %.3f\n", watch->phone_volume, phone);
		}
		watch->phone_volume = phone; watch->phone_valid = YES;
	}
	if (have_av) {
		if (watch->av_valid && fabsf(av - watch->av_volume) > 0.01f) {
			chosen = av; source = "Audio/Video";
			fprintf(stderr, "call-audio: category Audio/Video %.3f -> %.3f\n", watch->av_volume, av);
		}
		watch->av_volume = av; watch->av_valid = YES;
	}
	if (have_session) {
		if (watch->session_valid && fabsf(session - watch->session_volume) > 0.01f) {
			chosen = session; source = "AVAudioSession";
			fprintf(stderr, "call-audio: session outputVolume %.3f -> %.3f\n", watch->session_volume, session);
		}
		watch->session_volume = session; watch->session_valid = YES;
	}
	if (source) {
		send_volume_once(watch, chosen, source);
		return;
	}
	if (watch->sent_percent != 0xffffffffu) return;
	/* First poll of this call: take the category that should now own the volume buttons. */
	if (call_session_active && have_phone) {
		send_volume_once(watch, phone, "PhoneCall");
	} else if (have_av) {
		send_volume_once(watch, av, "Audio/Video");
	} else if (have_session) {
		send_volume_once(watch, session, "AVAudioSession");
	} else if (have_phone) {
		send_volume_once(watch, phone, "PhoneCall");
	}
}

static HKCallRouteWatch *volume_watch;
static NSTimer *call_volume_timer;

static void
poll_call_volume(void)
{
	struct alioth_call_route route;
	BOOL active = read_route(&route) && route.generation != 0;

	set_call_session(active);
	if (!active) {
		reset_call_volume(volume_watch);
		return;
	}
	if (!volume_watch) volume_watch = [HKCallRouteWatch new];
	poll_call_volumes(volume_watch);
}

static void
start_call_volume_timer(void)
{
	if (call_volume_timer) return;
	call_volume_timer = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer) {
		(void)timer;
		poll_call_volume();
	}];
	[[NSRunLoop mainRunLoop] addTimer:call_volume_timer forMode:NSRunLoopCommonModes];
}

static BOOL
call_is_active(void)
{
	struct alioth_call_route route;
	return read_route(&route) && route.generation != 0;
}

static void
register_volume_notifications(void)
{
	static BOOL registered;
	if (registered) return;
	registered = YES;
	[[NSNotificationCenter defaultCenter] addObserverForName:@"AVSystemController_SystemVolumeDidChangeNotification"
	    object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
		NSDictionary *info = note.userInfo;
		NSString *category = info[@"AVSystemController_AudioCategoryNotificationParameter"];
		NSNumber *volume = info[@"AVSystemController_AudioVolumeNotificationParameter"];
		float value = volume ? volume.floatValue : -1;
		fprintf(stderr, "call-audio: volume notification category=%s value=%.3f active=%d\n",
		    category ? category.UTF8String : "(null)", value, (int)call_is_active());
		if (call_is_active() && value >= 0 && category &&
		    ([category isEqualToString:@"Audio/Video"] || [category isEqualToString:@"PhoneCall"])) {
			send_call_volume(value, "notification");
		}
	}];
}

static void
refresh_buttons(HKCallControls *controls, HKCallRouteWatch *watch)
{
	struct alioth_call_route route = {0, -1};
	if (!local_route(controls, &route)) route = (struct alioth_call_route){0, -1};
	reconcile_pending(watch, route);
	if (route.generation == watch->displayed.generation && route.route == watch->displayed.route) return;
	if (route.generation && watch->displayed.generation != route.generation)
		fprintf(stderr, "call-audio: speaker button active (session %u)\n", route.generation);
	watch->displayed = route;
	[[controls controlsView] reloadButtonViewStates];
}

static BOOL
button_enabled(HKCallControls *self, SEL cmd, NSUInteger type)
{
	struct alioth_call_route route;
	return (type == speakerControl && local_route(self, &route)) || original_enabled(self, cmd, type);
}

static BOOL
button_selected(HKCallControls *self, SEL cmd, NSUInteger type)
{
	struct alioth_call_route route;
	if (type == speakerControl && local_route(self, &route)) return route.route == 1;
	return original_selected(self, cmd, type);
}

static void
button_tapped(HKCallControls *self, SEL cmd, NSUInteger type, UIView *view)
{
	struct alioth_call_route route;
	if (type != speakerControl || !local_route(self, &route)) {
		original_tapped(self, cmd, type, view);
		return;
	}
	HKCallRouteWatch *watch = objc_getAssociatedObject(self, &watch_key);
	if (watch) reconcile_pending(watch, route);
	/* A second tap may arrive before the worker has applied the first one. */
	int32_t current = watch && watch->pending.generation ? watch->pending.route : route.route;
	route.route = 1 - current;
	if (sysctlbyname(ALIOTH_CALL_ROUTE_SYSCTL, NULL, NULL, &route, sizeof(route)) != 0) {
		if (errno != EAGAIN) perror("call-audio: speaker button");
		return;
	}
	if (watch) {
		watch->pending = route;
		watch->deadline = NSProcessInfo.processInfo.systemUptime + 2;
	}
	fprintf(stderr, "call-audio: speaker button asked for %s (session %u)\n", route.route ? "speaker" : "receiver", route.generation);
}

static void
controls_appeared(HKCallControls *self, SEL cmd, BOOL animated)
{
	original_appeared(self, cmd, animated);
	struct alioth_call_route route;
	if (!read_route(&route) || objc_getAssociatedObject(self, &watch_key)) return;
	HKCallRouteWatch *watch = [HKCallRouteWatch new];
	watch->displayed.route = -1;
	objc_setAssociatedObject(self, &watch_key, watch, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	__weak HKCallControls *controls = self;
	__weak HKCallRouteWatch *weakWatch = watch;
	watch->timer = [NSTimer timerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer) {
		HKCallControls *visible = controls;
		HKCallRouteWatch *watch = weakWatch;
		if (visible && watch) refresh_buttons(visible, watch);
		else [timer invalidate];
	}];
	[NSRunLoop.mainRunLoop addTimer:watch->timer forMode:NSRunLoopCommonModes];
	refresh_buttons(self, watch);
}

static void
controls_disappearing(HKCallControls *self, SEL cmd, BOOL animated)
{
	HKCallRouteWatch *watch = objc_getAssociatedObject(self, &watch_key);
	if (watch) [watch->timer invalidate];
	objc_setAssociatedObject(self, &watch_key, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	/* The call screen going away must return the buttons to media even if the process is suspended at once. */
	set_call_session(NO);
	reset_call_volume(watch);
	original_disappearing(self, cmd, animated);
}

static void
install_controls(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (original_enabled) return;
	Class cls = objc_getClass("PHAudioCallControlsViewController");
	if (!cls) return;
	Method enabled = class_getInstanceMethod(cls, @selector(controlTypeIsEnabled:));
	Method selected = class_getInstanceMethod(cls, @selector(controlTypeIsSelected:));
	Method tapped = class_getInstanceMethod(cls, @selector(controlTypeTapped:forView:));
	Method appeared = class_getInstanceMethod(cls, @selector(viewDidAppear:));
	Method disappearing = class_getInstanceMethod(cls, @selector(viewWillDisappear:));
	if (!enabled || !selected || !tapped || !appeared || !disappearing) return;
	original_enabled = (typeof(original_enabled))method_setImplementation(enabled, (IMP)button_enabled);
	original_selected = (typeof(original_selected))method_setImplementation(selected, (IMP)button_selected);
	original_tapped = (typeof(original_tapped))method_setImplementation(tapped, (IMP)button_tapped);
	original_appeared = (typeof(original_appeared))method_setImplementation(appeared, (IMP)controls_appeared);
	original_disappearing = (typeof(original_disappearing))method_setImplementation(disappearing, (IMP)controls_disappearing);
	fprintf(stderr, "call-audio: installed speaker button handler\n");
}

__attribute__((constructor)) static void
call_route_init(void)
{
	struct alioth_call_route route;

	/*
	 * (issue #7, merged off by default) Nothing is replaced unless the kernel answers: ENOTSUP without the boot-args
	 * voice_audio=3 voice_route_ios=1, ENXIO without the cellular bridge (mdm_cc=1), ENOENT on a kernel without it.
	 */
	if (!read_route(&route)) {
		return;
	}
	register_volume_notifications();
	start_call_volume_timer();
	[[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationWillTerminateNotification object:nil
	    queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
		(void)note;
		set_call_session(NO);
	}];
	[[NSNotificationCenter defaultCenter] addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil
	    queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *note) {
		(void)note;
		set_call_session(NO);
	}];
	_dyld_register_func_for_add_image(install_controls);
}
