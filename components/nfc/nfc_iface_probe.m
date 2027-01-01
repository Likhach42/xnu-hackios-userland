/* nfc_iface_probe.m -- dump CoreNFC's XPC protocol methods on this iOS. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>

static void
dump_protocol(const char *name)
{
	Protocol *p = objc_getProtocol(name);
	unsigned n = 0;

	printf("iface: protocol %s = %p\n", name, p);
	if (p == nil) {
		return;
	}
	struct objc_method_description *list = protocol_copyMethodDescriptionList(p, YES, YES, &n);
	for (unsigned i = 0; i < n; i++) {
		printf("iface:   %s [%s]\n", sel_getName(list[i].name), list[i].types ? list[i].types : "?");
	}
	free(list);
	list = protocol_copyMethodDescriptionList(p, NO, YES, &n);
	for (unsigned i = 0; i < n; i++) {
		printf("iface:   (opt) %s [%s]\n", sel_getName(list[i].name), list[i].types ? list[i].types : "?");
	}
	free(list);
}

int
main(void)
{
	static const char *names[] = {
		"NFCHardwareManagerInterface", "NFCHardwareManagerCallbacks", "NFReaderSessionInterface",
		"NFReaderSessionCallbacks", "NFSessionInterface", "NFSessionCallbackInterface",
		"NFNDEFReaderSessionInterface", "NFNDEFReaderSessionCallbacks", "NFReaderSessionConfig",
		"NFNdefReaderSessionInterface", "NFNdefReaderSessionCallbacks", "NFRemoteAdminSessionInterface",
		"NFTagInternal", "NFCHardwareManager", "NFCReaderSession",
	};
	printf("iface: dlopen CoreNFC: %s\n",
	    dlopen("/System/Library/Frameworks/CoreNFC.framework/CoreNFC", RTLD_NOW) ? "ok" : dlerror());
	printf("iface: dlopen libnfshared: %s\n",
	    dlopen("/usr/lib/libnfshared.dylib", RTLD_NOW) ? "ok" : dlerror());
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		dump_protocol(names[i]);
	}
	Class config = NSClassFromString(@"NFReaderSessionConfig");
	printf("iface: NFReaderSessionConfig class = %p\n", config);
	if (config != Nil) {
		unsigned n = 0;
		Method *list = class_copyMethodList(config, &n);
		for (unsigned i = 0; i < n; i++) {
			printf("iface:   config -%s [%s]\n", sel_getName(method_getName(list[i])),
			    method_getTypeEncoding(list[i]) ?: "?");
		}
		free(list);
	}
	return 0;
}
