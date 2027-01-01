/* ls_probe.m -- what LaunchServices on this iOS offers for registering an application (a diagnostic). */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>

static void
methods(const char *class_name)
{
	Class c = objc_getClass(class_name);
	unsigned n = 0;

	printf("ls_probe: class %s = %p\n", class_name, c);
	if (c == Nil) {
		return;
	}
	Method *list = class_copyMethodList(c, &n);
	for (unsigned i = 0; i < n; i++) {
		const char *name = sel_getName(method_getName(list[i]));
		if (strstr(name, "regist") || strstr(name, "install") || strstr(name, "application") ||
		    strstr(name, "workspace") || strstr(name, "proxy")) {
			printf("ls_probe:   -%s [%s]\n", name, method_getTypeEncoding(list[i]) ?: "?");
		}
	}
	free(list);
	list = class_copyMethodList(object_getClass(c), &n);
	for (unsigned i = 0; i < n; i++) {
		const char *name = sel_getName(method_getName(list[i]));
		if (strstr(name, "regist") || strstr(name, "install") || strstr(name, "application") ||
		    strstr(name, "workspace") || strstr(name, "default")) {
			printf("ls_probe:   +%s [%s]\n", name, method_getTypeEncoding(list[i]) ?: "?");
		}
	}
	free(list);
}

int
main(void)
{
	Class ws_class, proxy_class;

	printf("ls_probe: dlopen MobileCoreServices: %s\n",
	    dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW) ? "ok" : dlerror());
	ws_class = NSClassFromString(@"LSApplicationWorkspace");
	proxy_class = NSClassFromString(@"LSApplicationProxy");
	printf("ls_probe: LSApplicationWorkspace %p, LSApplicationProxy %p\n", ws_class, proxy_class);
	methods("LSApplicationWorkspace");
	methods("LSApplicationProxy");
	methods("MCMAppContainer");
	methods("MCMAppDataContainer");
	if (ws_class != Nil) {
		BOOL has_default = [(id)ws_class respondsToSelector:sel_registerName("defaultWorkspace")];
		id ws = has_default ? ((id (*)(id, SEL))objc_msgSend)((id)ws_class, sel_registerName("defaultWorkspace")) : nil;
		printf("ls_probe: +defaultWorkspace %d -> %p\n", has_default, ws);
		if (ws != nil) {
			[ws respondsToSelector:sel_registerName("registerApplicationDictionary:")] ? printf("ls_probe: responds registerApplicationDictionary:\n") : (void)0;
			[ws respondsToSelector:sel_registerName("installApplication:withOptions:error:usingBlock:")] ? printf("ls_probe: responds installApplication:withOptions:error:usingBlock:\n") : (void)0;
			[ws respondsToSelector:sel_registerName("allInstalledApplications")] ? printf("ls_probe: responds allInstalledApplications\n") : (void)0;
		}
	}
	id prefs = ((id (*)(id, SEL, id))objc_msgSend)((id)proxy_class, sel_registerName("applicationProxyForIdentifier:"), @"com.apple.Preferences");
	printf("ls_probe: Preferences proxy = %p\n", prefs);
	return 0;
}
