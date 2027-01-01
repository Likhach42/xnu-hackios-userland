/*
 * libdarwin-brightness.dylib: Darwin's brightness slider and its automatic brightness switch, to the kernel's
 * backlight (hw.backlight.*: drivers/board/backlight.c).
 *
 * On an iPhone the slider of Control Center and of Settings, and the switch of Auto-Brightness, are
 * properties of CoreBrightness: a process sets "DisplayBrightness" (0.0 to 1.0) or "DisplayBrightnessAuto"
 * on a BrightnessSystemClient, which hands it to the BrightnessSystem in backboardd, which sets the panel.
 * Here CoreBrightness has no panel it knows (there is no Apple display driver), so the value goes nowhere.
 *
 * This library is put into the processes that set those properties and into backboardd (root26-darwin.sh's
 * inject.conf), and replaces -setProperty:forKey: and -copyPropertyForKey: of both classes, whichever of
 * them the process has:
 *
 *   set DisplayBrightness          hw.backlight.level = value x 1000, then CoreBrightness's own as before
 *   set DisplayBrightnessAuto      hw.backlight.auto
 *   copy DisplayBrightness         the light on the panel now (it moves when the brightness is automatic)
 *   copy DisplayBrightnessAuto     the kernel's switch
 *
 * so the kernel decides, and every process sees the same values. Nothing else is touched. A method that is
 * not there, or whose types are not the expected ones, is left alone and said so on standard error. A class
 * whose framework is loaded later (a Control Center module's) is looked for again once an image is loaded, on the
 * main queue: the Objective-C runtime tells of a new image with its own lock held, and looking a class up takes it.
 *
 * Boot-arg bl_trace=1: every key set or asked for through these methods, with its value, on standard error
 * (to find the keys of a newer Darwin).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>


typedef signed char (*set_fn)(id, SEL, id, id);
typedef id (*copy_fn)(id, SEL, id);

/* the two classes: client (any process) and server (backboardd) */
enum { CLIENT, SERVER, CLASSES };
static const char *const class_names[CLASSES] = { "BrightnessSystemClient", "BrightnessSystem" };
static set_fn original_set[CLASSES];
static copy_fn original_copy[CLASSES];
static bool trace;
static char process[64] = "?";

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

static bool
read_value(const char *name, int *value)
{
	size_t size = sizeof(*value);

	return sysctlbyname(name, value, &size, NULL, 0) == 0;
}

static bool
write_value(const char *name, int value)
{
	return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0;
}

static int
read_int(const char *name, int fallback)
{
	int value;

	return read_value(name, &value) ? value : fallback;
}

/*
 * Darwin's own Auto-Brightness switch, as iOS 27's Settings keeps it: the preference BKEnableALS of
 * com.apple.backboardd (Preferences' PSBrightnessSettingsDetail, DeviceSupportsAutoBrightness and its
 * brightnessClient, and the Accessibility pane's switch). CoreBrightness in turn asks for the properties
 * BLControlAlsSupported and DisplayBrightnessAuto / CBAutoBrightnessAvailable (below). Keep both in step with
 * the one real switch, hw.backlight.auto, and let MobileGestalt say the phone has an ambient light sensor.
 */
static void
set_bk_enable_als(int enabled)
{
	CFPreferencesSetAppValue(CFSTR("BKEnableALS"), enabled ? kCFBooleanTrue : kCFBooleanFalse,
	    CFSTR("com.apple.backboardd"));
	CFPreferencesAppSynchronize(CFSTR("com.apple.backboardd"));
}

static int
auto_enabled(void)
{
	return read_int("hw.backlight.auto", 0) != 0;
}

static void
set_auto_enabled(int enabled)
{
	write_value("hw.backlight.auto", enabled != 0);
	set_bk_enable_als(enabled != 0);
}

/* iOS 26's DisplayBrightness is a dictionary {"Brightness": 0..1, "Commit": ..., "CommitType": ...}; older
 * systems hand over the number itself. A number or a boolean, as a double; false if it is neither */
static bool
number_of(CFTypeRef value, double *out)
{
	if (value == NULL) {
		return false;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		*out = CFBooleanGetValue((CFBooleanRef)value) ? 1.0 : 0.0;
		return true;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		return CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, out);
	}
	return false;
}

static bool
brightness_of(CFTypeRef value, double *out)
{
	if (number_of(value, out)) {
		return true;
	}
	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		CFTypeRef brightness = CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("Brightness"));

		return brightness != NULL && number_of(brightness, out);
	}
	return false;
}

static bool
key_is(CFTypeRef key, CFStringRef name)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() && CFEqual(key, name);
}

static bool
dict_number(CFTypeRef dict, CFStringRef key, double *out)
{
	CFTypeRef value;

	if (dict == NULL || CFGetTypeID(dict) != CFDictionaryGetTypeID()) {
		return false;
	}
	value = CFDictionaryGetValue((CFDictionaryRef)dict, key);
	return value != NULL && number_of(value, out);
}

/*
 * Night Shift, as iOS 27's CoreBrightness puts it (CBBlueLightClient, driven by Settings and Control Center):
 *
 *   BlueReductionEnabled            {BlueReductionEnabledValue: 0/1, BlueReductionEnabledOption: n}   set
 *   BlueReductionMode               n (0 manual, 1 sunset to sunrise, 2 schedule)                     set
 *   BlueLightReductionSchedule      {NightStartHour, NightStartMinute, DayStartHour, DayStartMinute}  set
 *   BlueLightReductionCCTTargetKey  {BlueLightReductionCCTTargetValue: kelvin, ...}                  set, copy
 *   BlueLightReductionCCTRange      [min, mid, max] per kelvin                                        copy
 *   CBBlueReductionStatus           the status dictionary below                                       copy
 *   BlueReductionAvailable          1                                                                  copy
 *
 * CoreBrightness on this phone never made a display module for its own colour adaptation (no Apple display
 * driver), so those keys went nowhere. Here they go to the kernel's hw.backlight.night / night_cct / night_*
 * sysctls, which tint the frames the display driver shows (MiniIOMobileFramebuffer); the status answers are
 * made from the same sysctls, so every process sees one Night Shift.
 */
static CFTypeRef
number_new(double value)
{
	return CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &value);
}

static CFTypeRef
night_status(void)
{
	int enabled = read_int("hw.backlight.night", 0) != 0;
	int mode = read_int("hw.backlight.night_mode", 0);
	int from = read_int("hw.backlight.night_from", 22 * 60);
	int to = read_int("hw.backlight.night_to", 7 * 60);
	CFTypeRef v_nsh = number_new(from / 60), v_nsm = number_new(from % 60);
	CFTypeRef v_dsh = number_new(to / 60), v_dsm = number_new(to % 60);
	CFTypeRef v_auto = number_new(0), v_available = number_new(1), v_enabled = number_new(enabled);
	CFTypeRef v_mode = number_new(mode), v_sun = number_new(1), v_flags = number_new(0);
	const void *skeys[4] = { CFSTR("NightStartHour"), CFSTR("NightStartMinute"), CFSTR("DayStartHour"),
	                         CFSTR("DayStartMinute") };
	const void *svals[4] = { v_nsh, v_nsm, v_dsh, v_dsm };
	const void *keys[7] = { CFSTR("AutoBlueReductionEnabled"), CFSTR("BlueReductionAvailable"), CFSTR("BlueReductionEnabled"),
	                        CFSTR("BlueReductionMode"), CFSTR("BlueReductionSunScheduleAllowed"),
	                        CFSTR("BlueLightReductionSchedule"), CFSTR("BlueLightReductionDisableFlags") };
	CFTypeRef schedule, status;
	CFTypeRef vals[7];

	if (v_nsh == NULL || v_nsm == NULL || v_dsh == NULL || v_dsm == NULL || v_auto == NULL || v_available == NULL ||
	    v_enabled == NULL || v_mode == NULL || v_sun == NULL || v_flags == NULL) {
		if (v_nsh) CFRelease(v_nsh);
		if (v_nsm) CFRelease(v_nsm);
		if (v_dsh) CFRelease(v_dsh);
		if (v_dsm) CFRelease(v_dsm);
		if (v_auto) CFRelease(v_auto);
		if (v_available) CFRelease(v_available);
		if (v_enabled) CFRelease(v_enabled);
		if (v_mode) CFRelease(v_mode);
		if (v_sun) CFRelease(v_sun);
		if (v_flags) CFRelease(v_flags);
		return NULL;
	}
	schedule = CFDictionaryCreate(kCFAllocatorDefault, skeys, svals, 4, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	if (schedule == NULL) {
		CFRelease(v_nsh); CFRelease(v_nsm); CFRelease(v_dsh); CFRelease(v_dsm);
		CFRelease(v_auto); CFRelease(v_available); CFRelease(v_enabled); CFRelease(v_mode);
		CFRelease(v_sun); CFRelease(v_flags);
		return NULL;
	}
	vals[0] = v_auto;
	vals[1] = v_available;
	vals[2] = v_enabled;
	vals[3] = v_mode;
	vals[4] = v_sun;
	vals[5] = schedule;
	vals[6] = v_flags;
	status = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 7, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFRelease(v_nsh); CFRelease(v_nsm); CFRelease(v_dsh); CFRelease(v_dsm);
	CFRelease(v_auto); CFRelease(v_available); CFRelease(v_enabled); CFRelease(v_mode);
	CFRelease(v_sun); CFRelease(v_flags); CFRelease(schedule);
	return status;
}

/* CBBlueLightClient's -init asks SupportedColorFX for SupportsNightMode (its `supported`); without it the
 * Night Shift controls stay locked, as they did with the slider before CBBrightnessControlAvailable was answered. */
static CFTypeRef
night_supported_color_fx(void)
{
	CFTypeRef value = number_new(1);
	const void *keys[1] = { CFSTR("SupportsNightMode") };
	const void *vals[1] = { value };
	CFTypeRef dict;

	if (value == NULL) {
		return NULL;
	}
	dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFRelease(value);
	return dict;
}

/* CBBlueLightClient's getCCT: {BlueLightReductionCCTTargetValue: kelvin, Period: 0} */
static CFTypeRef
night_cct_target(void)
{
	CFTypeRef value = number_new(read_int("hw.backlight.night_cct", 2700));
	CFTypeRef period = number_new(0);
	const void *keys[2] = { CFSTR("BlueLightReductionCCTTargetValue"), CFSTR("BlueLightReductionCCTTargetPeriod") };
	const void *vals[2] = { value, period };
	CFTypeRef dict;

	if (value == NULL || period == NULL) {
		if (value) CFRelease(value);
		if (period) CFRelease(period);
		return NULL;
	}
	dict = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFRelease(value);
	CFRelease(period);
	return dict;
}

/* the default range of the colour-temperature slider: [min, mid, max] kelvin */
static CFTypeRef
night_cct_range(void)
{
	CFTypeRef values[3] = { number_new(2300), number_new(4000), number_new(6500) };
	CFTypeRef array;

	if (values[0] == NULL || values[1] == NULL || values[2] == NULL) {
		for (unsigned i = 0; i < 3; i++) {
			if (values[i]) CFRelease(values[i]);
		}
		return NULL;
	}
	array = CFArrayCreate(kCFAllocatorDefault, (const void **)values, 3, &kCFTypeArrayCallBacks);
	for (unsigned i = 0; i < 3; i++) {
		CFRelease(values[i]);
	}
	return array;
}

/* a Night Shift key written: to the kernel, true when it was one of ours */
static bool
night_set(CFTypeRef key, CFTypeRef value)
{
	double number;

	if (key_is(key, CFSTR("BlueReductionEnabled"))) {
		if (dict_number(value, CFSTR("BlueReductionEnabledValue"), &number) || number_of(value, &number)) {
			write_value("hw.backlight.night", number != 0.0);
		}
		return true;
	}
	if (key_is(key, CFSTR("BlueReductionMode"))) {
		if (number_of(value, &number)) {
			write_value("hw.backlight.night_mode", number > 0.0 ? (int)(number + 0.5) : 0);
		}
		return true;
	}
	if (key_is(key, CFSTR("BlueLightReductionSchedule"))) {
		double nh, nm, dh, dm;

		if (dict_number(value, CFSTR("NightStartHour"), &nh) && dict_number(value, CFSTR("NightStartMinute"), &nm) &&
		    dict_number(value, CFSTR("DayStartHour"), &dh) && dict_number(value, CFSTR("DayStartMinute"), &dm)) {
			write_value("hw.backlight.night_from", (int)(nh * 60 + nm + 0.5));
			write_value("hw.backlight.night_to", (int)(dh * 60 + dm + 0.5));
		}
		return true;
	}
	if (key_is(key, CFSTR("BlueLightReductionCCTTargetKey"))) {
		if (dict_number(value, CFSTR("BlueLightReductionCCTTargetValue"), &number)) {
			write_value("hw.backlight.night_cct", (int)(number + 0.5));
		}
		return true;
	}
	return false;
}

static void
trace_key(const char *what, int which, CFTypeRef key, CFTypeRef value)
{
	char k[96] = "?", line[1024];
	double number = 0;

	if (!trace) {
		return;
	}
	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)key, k, sizeof(k), kCFStringEncodingUTF8);
	}
	if (number_of(value, &number)) {
		snprintf(line, sizeof(line), "darwin-brightness: %s: %s %s %s = %g\n", process, class_names[which], what, k, number);
		say(line);
		return;
	}
	if (value == NULL) {
		snprintf(line, sizeof(line), "darwin-brightness: %s: %s %s %s (nil)\n", process, class_names[which], what, k);
		say(line);
		return;
	}
	{
		const char *cls = object_getClassName((id)value);
		char desc[96] = "";

		if (CFGetTypeID(value) == CFStringGetTypeID()) {
			CFStringGetCString((CFStringRef)value, desc, sizeof desc, kCFStringEncodingUTF8);
		}
		snprintf(line, sizeof(line), "darwin-brightness: %s: %s %s %s (type %s: %s)\n", process, class_names[which], what, k,
		    cls != NULL ? cls : "?", desc);
		say(line);
		if (CFGetTypeID(value) == CFDictionaryGetTypeID()) {
			const void* dk[24];
			const void* dv[24];
			CFIndex n = CFDictionaryGetCount((CFDictionaryRef)value);
			char out[1200];
			size_t at = 0;

			if (n > 24) n = 24;
			CFDictionaryGetKeysAndValues((CFDictionaryRef)value, dk, dv);
			at += (size_t)snprintf(out + at, sizeof out - at, "darwin-brightness: %s: %s %s dict[%ld]:", process,
			    class_names[which], k, (long)CFDictionaryGetCount((CFDictionaryRef)value));
			for (CFIndex j = 0; j < n && at + 80 < sizeof out; j++) {
				char kb[48] = "?", vb[160] = "?";
				double num = 0;

				if (dk[j] != NULL && CFGetTypeID(dk[j]) == CFStringGetTypeID()) {
					CFStringGetCString((CFStringRef)dk[j], kb, sizeof kb, kCFStringEncodingUTF8);
				}
				if (number_of(dv[j], &num)) {
					snprintf(vb, sizeof vb, "%g", num);
				} else if (dv[j] != NULL && CFGetTypeID(dv[j]) == CFStringGetTypeID()) {
					CFStringGetCString((CFStringRef)dv[j], vb, sizeof vb, kCFStringEncodingUTF8);
				} else if (dv[j] != NULL) {
					snprintf(vb, sizeof vb, "<%s>", object_getClassName((id)dv[j]));
				}
				at += (size_t)snprintf(out + at, sizeof out - at, " %s=%s;", kb, vb);
			}
			at += (size_t)snprintf(out + at, sizeof out - at, "\n");
			write(2, out, at);
		}
	}
}

/* What the kernel is told, for a property of ours (any other is not looked at). */
static void
to_kernel(CFTypeRef key, CFTypeRef value)
{
	double number;

	if (key_is(key, CFSTR("DisplayBrightness"))) {
		if (!brightness_of(value, &number)) {
			return;
		}
		/*
		 * (kept to 0..1 as a double, before it is made an integer: one out of an int's range does not convert,
		 * and a NaN, which no comparison keeps out, became level 0 -- a dark panel -- on this processor)
		 */
		if (!(number == number)) {
			return;
		}
		number = number < 0.0 ? 0.0 : number > 1.0 ? 1.0 : number;
		write_value("hw.backlight.level", (int)(number * 1000.0 + 0.5));
	} else if (key_is(key, CFSTR("DisplayBrightnessAuto")) || key_is(key, CFSTR("AutoBrightnessEnabled")) ||
	    key_is(key, CFSTR("CBAutoBrightnessEnabled"))) {
		if (!number_of(value, &number)) {
			return;
		}
		set_auto_enabled(number != 0.0);
	}
}

/* The kernel's answer for one of ours, retained (a copy); NULL for any other key. */
static CFTypeRef
from_kernel(CFTypeRef key)
{
	int value;

	if (key_is(key, CFSTR("DisplayBrightness"))) {
		int automatic = 0;
		float level;

		if (!read_value(read_value("hw.backlight.auto", &automatic) && automatic ? "hw.backlight.shown" : "hw.backlight.level",
		    &value)) {
			return NULL;
		}
		level = (float)value / 1000.0f;
		return CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &level);
	}
	if (key_is(key, CFSTR("DisplayBrightnessAuto")) || key_is(key, CFSTR("AutoBrightnessEnabled")) ||
	    key_is(key, CFSTR("CBAutoBrightnessEnabled"))) {
		if (!read_value("hw.backlight.auto", &value)) {
			return NULL;
		}
		return CFRetain(value ? kCFBooleanTrue : kCFBooleanFalse);
	}
	/*
	 * CoreBrightness has no Apple display driver here, so its BrightnessSystem answers these with nothing and
	 * Control Center's brightness module (DisplayModule: cc-brightness-slider) locks the slider, and
	 * BrightnessSystemClient -isAlsSupported (BLControlAlsSupported) and the auto-brightness availability
	 * (CBAutoBrightnessAvailable) stay no, so Settings hides the switch. The kernel's backlight is the panel's
	 * control: the slider, the Auto-Brightness switch, and the light sensor behind it.
	 */
	if (key_is(key, CFSTR("CBBrightnessControlAvailable")) || key_is(key, CFSTR("CBAutoBrightnessAvailable")) ||
	    key_is(key, CFSTR("BLControlAlsSupported")) || key_is(key, CFSTR("AutoBrightnessAvailable"))) {
		return CFRetain(kCFBooleanTrue);
	}
	/* Night Shift (components/brightness/inject_brightness.c above has the keys) */
	if (key_is(key, CFSTR("SupportedColorFX"))) {
		return night_supported_color_fx();
	}
	if (key_is(key, CFSTR("BlueReductionAvailable"))) {
		return CFRetain(kCFBooleanTrue);
	}
	if (key_is(key, CFSTR("CBBlueReductionStatus"))) {
		return night_status();
	}
	if (key_is(key, CFSTR("BlueLightReductionCCTTargetKey"))) {
		return night_cct_target();
	}
	if (key_is(key, CFSTR("BlueLightReductionCCTRange"))) {
		return night_cct_range();
	}
	return NULL;
}

static signed char
set_property(int which, id self, SEL selector, id value, id key)
{
	trace_key("set", which, (CFTypeRef)key, (CFTypeRef)value);
	/* (Night Shift's keys go to the kernel alone: CoreBrightness has no colour adaptation of its own here) */
	if (night_set((CFTypeRef)key, (CFTypeRef)value)) {
		return 1;
	}
	to_kernel((CFTypeRef)key, (CFTypeRef)value);
	return original_set[which](self, selector, value, key);
}

static id
copy_property(int which, id self, SEL selector, id key)
{
	CFTypeRef ours = from_kernel((CFTypeRef)key);
	id theirs;

	if (ours != NULL) {
		trace_key("copy (ours)", which, (CFTypeRef)key, ours);
		return (id)ours;
	}
	theirs = original_copy[which](self, selector, key);
	trace_key("copy", which, (CFTypeRef)key, (CFTypeRef)theirs);
	return theirs;
}

static signed char client_set(id s, SEL c, id v, id k) { return set_property(CLIENT, s, c, v, k); }
static signed char server_set(id s, SEL c, id v, id k) { return set_property(SERVER, s, c, v, k); }
static id client_copy(id s, SEL c, id k) { return copy_property(CLIENT, s, c, k); }
static id server_copy(id s, SEL c, id k) { return copy_property(SERVER, s, c, k); }
static const IMP set_imps[CLASSES] = { (IMP)client_set, (IMP)server_set };
static const IMP copy_imps[CLASSES] = { (IMP)client_copy, (IMP)server_copy };

/* a method's type encoding without the offsets ("B32@0:8@16@24" -> "B@:@@") */
static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

static bool looked[CLASSES];           /* (written on the main queue, or in the constructor before anything else runs) */

static void
hook(int which)
{
	Class cls = __atomic_load_n(&looked[which], __ATOMIC_ACQUIRE) ? NULL : objc_getClass(class_names[which]);
	Method set = cls ? class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:")) : NULL;
	Method copy = cls ? class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:")) : NULL;
	char set_types[32] = "?", copy_types[32] = "?", line[256];

	if (cls == NULL) {
		return;                 /* (this process has not got that half, or not yet) */
	}
	__atomic_store_n(&looked[which], true, __ATOMIC_RELEASE);
	if (set != NULL && types_of(set, set_types, sizeof(set_types)) &&
	    (strcmp(set_types, "B@:@@") == 0 || strcmp(set_types, "c@:@@") == 0)) {
		/* (the original kept before ours is in: another thread may call it the moment it is) */
		original_set[which] = (set_fn)method_getImplementation(set);
		method_setImplementation(set, set_imps[which]);
	}
	if (copy != NULL && types_of(copy, copy_types, sizeof(copy_types)) && strcmp(copy_types, "@@:@") == 0) {
		original_copy[which] = (copy_fn)method_getImplementation(copy);
		method_setImplementation(copy, copy_imps[which]);
	}
	snprintf(line, sizeof(line), "darwin-brightness: %s: %s: setProperty:forKey: %s (%s), copyPropertyForKey: %s (%s)\n",
	    process, class_names[which], original_set[which] ? "ours" : "LEFT ALONE", set_types,
	    original_copy[which] ? "ours" : "LEFT ALONE", copy_types);
	say(line);
}

/*
 * The method behind -isAlsSupported, and Preferences' PSBrightnessSettingsDetail:
 *   +deviceSupportsAutoBrightness  -> yes (there is a light sensor and the kernel's automatic curve)
 *   +autoBrightnessEnabled        -> hw.backlight.auto
 *   +setAutoBrightnessEnabled:    -> hw.backlight.auto, then the original (BKEnableALS and its notifications)
 * These sit on the CoreBrightness and Preferences classes, not on an Apple display driver that is absent here.
 */
typedef signed char (*bool_method_fn)(id, SEL);
typedef void (*ps_set_fn)(id, SEL, signed char);

static bool_method_fn original_is_als[3];
static bool_method_fn original_ps_supported;
static bool_method_fn original_ps_enabled;
static ps_set_fn original_ps_set;
static bool looked_als[3];
static const char *const als_classes[3] = { "BrightnessSystemClient", "BrightnessSystem", "BrightnessSystemInternal" };
static bool looked_ps;

static signed char
als_yes(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 1;
}

static signed char
ps_supports_auto(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 1;
}

static signed char
ps_auto_enabled(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (signed char)(auto_enabled() != 0);
}

static void
ps_set_auto(id self, SEL _cmd, signed char enabled)
{
	set_auto_enabled(enabled != 0);
	if (original_ps_set != NULL) {
		original_ps_set(self, _cmd, enabled);
	}
}

static bool
types_are(Method m, const char *a, const char *b)
{
	char t[32];

	return m != NULL && types_of(m, t, sizeof(t)) && (strcmp(t, a) == 0 || strcmp(t, b) == 0);
}

static void
hook_more(void)
{
	char line[256];

	for (int i = 0; i < 3; i++) {
		Class cls;
		Method m;

		if (__atomic_load_n(&looked_als[i], __ATOMIC_ACQUIRE)) {
			continue;
		}
		cls = objc_getClass(als_classes[i]);
		if (cls == NULL) {
			continue;
		}
		m = class_getInstanceMethod(cls, sel_registerName("isAlsSupported"));
		__atomic_store_n(&looked_als[i], true, __ATOMIC_RELEASE);
		if (types_are(m, "B@:", "c@:")) {
			original_is_als[i] = (bool_method_fn)method_getImplementation(m);
			method_setImplementation(m, (IMP)als_yes);
		}
		snprintf(line, sizeof(line), "darwin-brightness: %s: %s: isAlsSupported %s\n", process, als_classes[i],
		    original_is_als[i] != NULL ? "ours" : "LEFT ALONE");
		say(line);
	}
	if (!__atomic_load_n(&looked_ps, __ATOMIC_ACQUIRE)) {
		Class cls = objc_getClass("PSBrightnessSettingsDetail"), meta;
		Method m;

		if (cls == NULL) {
			return;
		}
		meta = object_getClass((id)cls);
		__atomic_store_n(&looked_ps, true, __ATOMIC_RELEASE);
		m = class_getInstanceMethod(meta, sel_registerName("deviceSupportsAutoBrightness"));
		if (types_are(m, "B@:", "c@:")) {
			original_ps_supported = (bool_method_fn)method_getImplementation(m);
			method_setImplementation(m, (IMP)ps_supports_auto);
		}
		m = class_getInstanceMethod(meta, sel_registerName("autoBrightnessEnabled"));
		if (types_are(m, "B@:", "c@:")) {
			original_ps_enabled = (bool_method_fn)method_getImplementation(m);
			method_setImplementation(m, (IMP)ps_auto_enabled);
		}
		m = class_getInstanceMethod(meta, sel_registerName("setAutoBrightnessEnabled:"));
		if (types_are(m, "v@:B", "v@:c")) {
			original_ps_set = (ps_set_fn)method_getImplementation(m);
			method_setImplementation(m, (IMP)ps_set_auto);
		}
		snprintf(line, sizeof(line), "darwin-brightness: %s: PSBrightnessSettingsDetail: supports %s, enabled %s, set %s\n",
		    process, original_ps_supported ? "ours" : "LEFT ALONE", original_ps_enabled ? "ours" : "LEFT ALONE",
		    original_ps_set ? "ours" : "LEFT ALONE");
		say(line);
	}
}

/* MobileGestalt's ambient-light-sensor capability (used by Preferences' deviceSupportsAutoBrightness, and by the
 * Display & Brightness extension to decide whether the Auto-Brightness control exists at all). SpringBoard's own
 * MobileGestalt patch belongs to libdarwin-island, so this is done everywhere except SpringBoard. */
static bool
is_als_key(CFStringRef key)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	    CFStringCompare(key, CFSTR("ambient-light-sensor"), 0) == kCFCompareEqualTo;
}

static CFTypeRef (*mg_copy_error)(CFStringRef, void *, int *);

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (is_als_key(key)) {
		return true;
	}
	if (mg_copy_error == NULL) {
		return false;
	}
	answer = mg_copy_error(key, NULL, NULL);
	yes = answer != NULL && answer == kCFBooleanTrue;
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
our_MGCopyAnswer(CFStringRef key)
{
	if (is_als_key(key)) {
		return kCFBooleanTrue;
	}
	return mg_copy_error != NULL ? mg_copy_error(key, NULL, NULL) : NULL;
}

static bool
branch_mg(const char *name, const void *to)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };
	vm_address_t page;
	vm_size_t len;

	if (at == NULL) {
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}

/*
 * The sliders of Control Center (SpringBoard) and Settings (Preferences / DisplayAndBrightnessSettingsExtension)
 * read BKSDisplayBrightnessGetCurrent() and refresh on UIKit's UIScreen brightness notifications, which in turn
 * come from the Darwin notification com.apple.backboardd.backlight.changed after UIKit reads the same getter.
 * There is no Apple display driver here to send either on an automatic change of the panel, so:
 *   - BKSDisplayBrightnessGetCurrent answers hw.backlight.shown while automatic (the target hw.backlight.level
 *     while by hand), and
 *   - a light thread in the UI processes posts com.apple.backboardd.backlight.changed and
 *     UIScreenBrightnessDidChangeNotification whenever the kernel's shown brightness moves.
 */
static float
bks_get_current(void)
{
	int automatic = 0, value = 0;

	if (read_value("hw.backlight.auto", &automatic) && automatic) {
		if (read_value("hw.backlight.shown", &value)) {
			return (float)value / 1000.0f;
		}
	} else if (read_value("hw.backlight.level", &value)) {
		return (float)value / 1000.0f;
	}
	return 1.0f;
}

static signed char
bks_yes(void)
{
	return 1;
}

static volatile int bks_getter_patched;

static void
post_ui_brightness(void *context __attribute__((unused)))
{
	static void (*notify_post_fn)(const char *);
	Class screen_class, center_class;
	id screen = nil, center = nil;
	CFStringRef name = NULL;
	void *name_sym;

	if (notify_post_fn == NULL) {
		notify_post_fn = (void (*)(const char *))dlsym(RTLD_DEFAULT, "notify_post");
	}
	if (notify_post_fn != NULL) {
		notify_post_fn("com.apple.backboardd.backlight.changed");
	}
	screen_class = objc_getClass("UIScreen");
	if (screen_class != NULL) {
		screen = ((id (*)(id, SEL))objc_msgSend)((id)screen_class, sel_registerName("mainScreen"));
	}
	center_class = objc_getClass("NSNotificationCenter");
	if (center_class != NULL) {
		center = ((id (*)(id, SEL))objc_msgSend)((id)center_class, sel_registerName("defaultCenter"));
	}
	name_sym = dlsym(RTLD_DEFAULT, "UIScreenBrightnessDidChangeNotification");
	if (name_sym != NULL) {
		name = *(CFStringRef *)name_sym;
	}
	if (center != NULL && name != NULL) {
		((void (*)(id, SEL, id, id))objc_msgSend)(center, sel_registerName("postNotificationName:object:"), (id)name,
		    screen);
	}
}

static void *
brightness_ui_thread(void *context __attribute__((unused)))
{
	int last_auto = -1, last_shown = -1;

	for (;;) {
		int automatic, shown;

		if (!bks_getter_patched && dlsym(RTLD_DEFAULT, "BKSDisplayBrightnessGetCurrent") != NULL) {
			if (branch_mg("BKSDisplayBrightnessGetCurrent", (const void *)bks_get_current)) {
				bks_getter_patched = 1;
			}
		}
		automatic = read_int("hw.backlight.auto", 0);
		shown = read_int("hw.backlight.shown", -1);
		if (automatic != last_auto || (automatic != 0 && shown != last_shown)) {
			last_auto = automatic;
			last_shown = shown;
			dispatch_async_f(dispatch_get_main_queue(), NULL, post_ui_brightness);
		}
		usleep(150000);
	}
	return NULL;
}

static void
start_ui_brightness_sync(void)
{
	pthread_t thread;
	bool getter;
	char line[160];

	getter = branch_mg("BKSDisplayBrightnessGetCurrent", (const void *)bks_get_current);
	if (getter) {
		bks_getter_patched = 1;
	}
	branch_mg("BKSDisplayBrightnessIsAutoBrightnessAvailable", (const void *)bks_yes);
	branch_mg("BKSDisplayBrightnessIsBrightnessLevelControlAvailable", (const void *)bks_yes);
	snprintf(line, sizeof(line), "darwin-brightness: %s: BKSDisplayBrightnessGetCurrent %s\n", process,
	    getter ? "ours" : "later");
	say(line);
	if (strcmp(process, "SpringBoard") == 0 || strcmp(process, "Preferences") == 0 ||
	    strcmp(process, "DisplayAndBrightnessSettingsExtension") == 0) {
		/* (a detached thread: the process has no need to join it, and it lives as long as the process) */
		if (pthread_create(&thread, NULL, brightness_ui_thread, NULL) == 0) {
			pthread_detach(thread);
		}
	}
}

static bool hook_queued;                /* a look on the main queue is asked for and has not begun */

static void
hook_late(void *context __attribute__((unused)))
{
	__atomic_store_n(&hook_queued, false, __ATOMIC_SEQ_CST);
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
	hook_more();
}

/*
 * (the Objective-C runtime has read an image's classes: those of a framework loaded only now). It calls this with
 * its lock held, and objc_getClass and the method functions take that lock again, which aborts the process: so
 * here only whether a class is still to be found is asked, and the looking is done on the main queue, outside it.
 */
static void
image_loaded(const struct mach_header *header __attribute__((unused)))
{
	bool wanted = false;

	for (int which = 0; which < CLASSES; which++) {
		wanted = wanted || !__atomic_load_n(&looked[which], __ATOMIC_ACQUIRE);
	}
	for (int i = 0; i < 3; i++) {
		wanted = wanted || !__atomic_load_n(&looked_als[i], __ATOMIC_ACQUIRE);
	}
	wanted = wanted || !__atomic_load_n(&looked_ps, __ATOMIC_ACQUIRE);
	if (wanted && !__atomic_exchange_n(&hook_queued, true, __ATOMIC_SEQ_CST)) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, hook_late);
	}
}

__attribute__((constructor)) static void
brightness_init(void)
{
	char arguments[1024];
	size_t size = sizeof(arguments);
	int backend_ok;
	char backend[16] = "?";
	size_t backend_size = sizeof(backend);

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
	}
	{
		const char *name = getprogname();

		if (name != NULL) {
			strlcpy(process, name, sizeof(process));
		}
	}
	backend_ok = sysctlbyname("hw.backlight.backend", backend, &backend_size, NULL, 0) == 0;
	if (!backend_ok || strcmp(backend, "none") == 0) {
		char line[160];

		snprintf(line, sizeof(line), "darwin-brightness: %s: the kernel has no backlight (%s): CoreBrightness left alone\n",
		    process, backend_ok ? backend : "no hw.backlight");
		say(line);
		return;
	}
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
	hook_more();
	mg_copy_error = dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError");
	if (strcmp(process, "SpringBoard") != 0 && mg_copy_error != NULL) {
		if (branch_mg("MGCopyAnswer", (const void *)our_MGCopyAnswer) &&
		    branch_mg("MGGetBoolAnswer", (const void *)our_MGGetBoolAnswer)) {
			char line[128];

			snprintf(line, sizeof(line), "darwin-brightness: %s: MobileGestalt says ambient-light-sensor\n", process);
			say(line);
		}
	}
	if (strcmp(process, "backboardd") == 0 || strcmp(process, "Preferences") == 0) {
		set_bk_enable_als(auto_enabled());
	}
	start_ui_brightness_sync();
	objc_addLoadImageFunc(image_loaded);
}
