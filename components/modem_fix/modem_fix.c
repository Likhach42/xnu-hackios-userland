/*
 * CommCenter (ABM) modem transport starter for iOS 27.2 (24B119) on HakiOS.
 *
 * Injected into CommCenter (inject.conf / DYLD_INSERT_LIBRARIES). Two things ABM's stock state
 * machine needs that the board bridge alone cannot supply in time:
 *
 * 1. capabilities::abs::shouldBoot() -> false selects BootModule::boot_sync's built-in
 *    "Faking bootup" path ("Wait for Ready on Fake Boot"), which skips BootControllerLegacy
 *    prepare()/BBUpdater performBootup and transitions BootModule straight to Booted (3).
 *    TransportModule's kBasebandBootStateBooted handler then calls recover()/engage() on
 *    QMITransportService -> mav_router pci_shim -> TelephonyBasebandPCITransportCreate for
 *    qmux1/qmux2 (PCITransportInterface 4 and 5) -> libIOABP opens AppleBasebandPCIControl.
 *    shouldBoot() is only called from BootModule::boot_sync (checked 24B119 libBasebandManager).
 *
 * 2. For TelephonyRadio 9 (mav20) ABM starts boot_sync on its own only on the 180 s
 *    RadioNotReady.Bootup timer. Sending the public ABM command kCommandResetBaseband
 *    ("CommandResetBaseband") with KeyBasebandResetType = "HardReset" over com.apple.basebandd.xpc
 *    drives BootModule::requestReset. Wire format verified against official client
 *    abm::client::Command::create / State::C2 (puts "command" into the args dict itself) and
 *    ABMServerInternal::handlePublicMessage_sync (reads "command", passes whole dict to
 *    ServiceManager::runCommand; BootModule block reads "KeyBasebandResetType" string
 *    "HardReset"/"SoftReset" via ResetInfo::fetchFromDict).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The 16.5 SDK has no xpc/xpc.h; libxpc exports these symbols. */
typedef void *xpc_object_t;
typedef void *xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, void (^handler)(xpc_object_t object));
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_cancel(xpc_connection_t connection);
extern void xpc_connection_send_message_with_reply(xpc_connection_t connection, xpc_object_t message,
                                                  dispatch_queue_t queue, void (^handler)(xpc_object_t object));
extern xpc_object_t xpc_dictionary_create(const char * const *keys, const xpc_object_t *values, size_t count);
extern void xpc_dictionary_set_value(xpc_object_t dictionary, const char *key, xpc_object_t value);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_string_create(const char *string);
extern xpc_object_t xpc_int64_create(int64_t value);
extern int64_t xpc_int64_get_value(xpc_object_t value);
extern char *xpc_copy_description(xpc_object_t object);
extern xpc_type_t xpc_get_type(xpc_object_t object);
extern const char *xpc_type_get_name(xpc_type_t type);
extern void xpc_release(void *object);

extern bool caps_should_boot_real(void) __asm("__ZN12capabilities3abs10shouldBootEv");

static volatile int g_is_cc = -1;

static int
is_commcenter(void)
{
	if (g_is_cc < 0) {
		const char *p = getprogname();
		__atomic_store_n(&g_is_cc, (p && strcmp(p, "CommCenter") == 0) ? 1 : 0, __ATOMIC_RELAXED);
	}
	return __atomic_load_n(&g_is_cc, __ATOMIC_RELAXED);
}

static void
say(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int fd;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		dprintf(fd, "darwin-modem: %s\n", buf);
		close(fd);
	}
}

static bool
hk_should_boot(void)
{
	if (!is_commcenter()) return caps_should_boot_real();
	static volatile int logged_once = 0;
	static int log_count; if (__atomic_add_fetch(&log_count, 1, __ATOMIC_RELAXED) <= 6 || !(log_count & 63))
		say("shouldBoot hook called -> 0 (fake boot selected)");
	return false;
}


/* DSC-internal callers (libBasebandManager -> libTelephonyCapabilities) are pre-bound in the
 * shared cache and ignore __interpose. Patch the function entry itself via a COW page copy
 * (same technique as inject_island.c's branch()). */
static bool
install_branch_hook(void *func, const void *repl, const char *label)
{
	uint64_t where = ((uint64_t)(uintptr_t)func) & 0x0000ffffffffffffULL;
	uint64_t target = ((uint64_t)(uintptr_t)repl) & 0x0000ffffffffffffULL;
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) }; /* ldr x16, #8; br x16 */

	if (!where || !target) {
		say("inline hook %s: unresolved target (func=%p)", label, func);
		return false;
	}
	Dl_info di;
	if (dladdr((const void *)(uintptr_t)where, &di) && di.dli_sname != NULL &&
	    (di.dli_saddr == NULL || di.dli_saddr == (void *)(uintptr_t)where)) {
		Dl_info di2;
		dladdr((const void *)(uintptr_t)target, &di2);
		if (di2.dli_fbase != NULL && di.dli_fbase == di2.dli_fbase) {
			say("inline hook %s: target is inside OUR OWN image (%p) - refusing to patch self!", label, (void *)(uintptr_t)where);
			return false;
		}
	}
	vm_address_t page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	vm_size_t len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	kern_return_t kr = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("inline hook %s: vm_protect RW failed kr=0x%x", label, kr);
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	kern_return_t kr2 = vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	say("inline hook %s installed at %p -> %p (rx restore kr=0x%x)", label, (void *)(uintptr_t)where, (void *)(uintptr_t)target, kr2);
	return true;
}

static xpc_type_t
cached_type(int which)
{
	static xpc_type_t t_dict, t_int64;
	if (which == 0) {
		if (!t_dict) {
			xpc_object_t d = xpc_dictionary_create(NULL, NULL, 0);
			t_dict = xpc_get_type(d);
			xpc_release(d);
		}
		return t_dict;
	}
	if (!t_int64) {
		xpc_object_t v = xpc_int64_create(0);
		t_int64 = xpc_get_type(v);
		xpc_release(v);
	}
	return t_int64;
}

static int
ptr_plausible(const void *p)
{
	uintptr_t v = (uintptr_t)p;
	return v >= 0x100000000ULL && v < 0x80000000000ULL;
}

/*
 * Runtime address in loaded libBasebandManager.dylib of a VA from its extracted Mach-O
 * (extracted __TEXT vmaddr = 0x2c63cd000). Computes slide from actual Mach-O header vs __TEXT vmaddr.
 */
static uintptr_t
bm_runtime_va(uintptr_t extracted_va)
{
	static uintptr_t cached_delta = 0;
	static int tried = 0;
	if (!tried) {
		uint32_t n = _dyld_image_count();
		for (uint32_t i = 0; i < n; i++) {
			const char *nm = _dyld_get_image_name(i);
			if (!nm) continue;
			const char *base = strrchr(nm, '/');
			base = base ? base + 1 : nm;
			if (strcmp(base, "libBasebandManager.dylib") != 0) continue;
			const uint8_t *mh = (const uint8_t *)_dyld_get_image_header(i);
			if (!mh) break;
			uint32_t ncmd = *(const uint32_t *)(mh + 16);
			const uint8_t *lc = mh + 32;
			for (uint32_t j = 0; j < ncmd; j++) {
				uint32_t cmd = *(const uint32_t *)lc;
				uint32_t sz = *(const uint32_t *)(lc + 4);
				if (cmd == LC_SEGMENT_64 && sz >= 72) {
					if (memcmp(lc + 8, "__TEXT", 6) == 0) {
						uint64_t vmaddr = *(const uint64_t *)(lc + 24);
						cached_delta = (uintptr_t)mh - (uintptr_t)vmaddr;
						break;
					}
				}
				lc += sz;
			}
			break;
		}
		tried = 1;
	}
	return cached_delta ? extracted_va + cached_delta : 0;
}

static void *g_bootmodule;
static unsigned int g_bm_state = 99;

/* ServiceManager keeps its module vector of shared_ptr<Service> at +0x58..+0x60 (push_back in
 * registerDynamicServices block at 0x2c63f940c-0x2c63f9420). BootModule object vptr = 0x2d5dab778. */
static void *
find_boot_module(void *sm)
{
	if (!ptr_plausible(sm)) return NULL;
	uintptr_t expect_vptr = bm_runtime_va(0x2d5dab778);
	if (!expect_vptr) return NULL;
	const char *base = (const char *)sm;
	uintptr_t begin = (uintptr_t)*(void *const *)(base + 0x58);
	uintptr_t end = (uintptr_t)*(void *const *)(base + 0x60);
	if (!ptr_plausible((void *)begin) || !ptr_plausible((void *)end)) return NULL;
	if (end < begin || end - begin > 256 * 16 || ((end - begin) % 16) != 0) return NULL;
	for (uintptr_t p = begin; p < end; p += 16) {
		void *obj = *(void *const *)p;
		if (!ptr_plausible(obj)) continue;
		if (*(void *const *)obj == (void *)expect_vptr) return obj;
	}
	return NULL;
}

static bool
read_iokit_u64(const char *svc_name, const char *prop_name, int64_t *val_out)
{
	typedef void *(*io_matching_t)(const char *);
	typedef uint32_t (*io_get_svc_t)(uint32_t, void *);
	typedef void *(*io_cfprop_t)(uint32_t, void *, void *, uint32_t);
	typedef uint32_t (*io_rel_t)(uint32_t);
	typedef void *(*cf_str_new_t)(void *, const char *, uint32_t);
	typedef unsigned long (*cf_typeid_t)(const void *);
	typedef unsigned long (*cf_num_typeid_t)(void);
	typedef int (*cf_num_get_t)(const void *, int, void *);
	typedef void (*cf_rel_t)(const void *);
	static io_matching_t fn_matching;
	static io_get_svc_t fn_get_svc;
	static io_cfprop_t fn_cfprop;
	static io_rel_t fn_rel;
	static cf_str_new_t fn_str_new;
	static cf_typeid_t fn_typeid;
	static cf_num_typeid_t fn_num_typeid;
	static cf_num_get_t fn_num_get;
	static cf_rel_t fn_cf_rel;
	static int tried = 0;
	if (!tried) {
		fn_matching = (io_matching_t)dlsym(RTLD_DEFAULT, "IOServiceMatching");
		fn_get_svc = (io_get_svc_t)dlsym(RTLD_DEFAULT, "IOServiceGetMatchingService");
		fn_cfprop = (io_cfprop_t)dlsym(RTLD_DEFAULT, "IORegistryEntryCreateCFProperty");
		fn_rel = (io_rel_t)dlsym(RTLD_DEFAULT, "IOObjectRelease");
		fn_str_new = (cf_str_new_t)dlsym(RTLD_DEFAULT, "CFStringCreateWithCString");
		fn_typeid = (cf_typeid_t)dlsym(RTLD_DEFAULT, "CFGetTypeID");
		fn_num_typeid = (cf_num_typeid_t)dlsym(RTLD_DEFAULT, "CFNumberGetTypeID");
		fn_num_get = (cf_num_get_t)dlsym(RTLD_DEFAULT, "CFNumberGetValue");
		fn_cf_rel = (cf_rel_t)dlsym(RTLD_DEFAULT, "CFRelease");
		tried = 1;
	}
	if (!fn_matching || !fn_get_svc || !fn_cfprop || !fn_rel || !fn_str_new ||
	    !fn_typeid || !fn_num_typeid || !fn_num_get || !fn_cf_rel) return false;
	void *cfprop = fn_str_new(NULL, prop_name, 0x08000100u); /* kCFStringEncodingUTF8 */
	if (!cfprop) return false;
	void *matching = fn_matching(svc_name);
	if (!matching) { fn_cf_rel(cfprop); return false; }
	uint32_t svc = fn_get_svc(0, matching); /* matching dictionary consumed by IOServiceGetMatchingService */
	if (!svc) { fn_cf_rel(cfprop); return false; }
	void *cf = fn_cfprop(svc, cfprop, NULL, 0);
	fn_rel(svc);
	fn_cf_rel(cfprop);
	if (!cf) return false;
	int64_t v = -1;
	bool ok = false;
	if (fn_typeid(cf) == fn_num_typeid()) {
		ok = fn_num_get(cf, 4 /* kCFNumberSInt64Type */, &v) != 0;
	}
	fn_cf_rel(cf);
	if (ok) *val_out = v;
	return ok;
}

static unsigned int g_stuck_checks;

/* Runs ON BootModule's own serial queue ([bm+0x58]). */
static void
bm_fake_boot_recover_on_queue(void *ctx)
{
	char *bm = (char *)ctx;
	uintptr_t expect_vptr = bm_runtime_va(0x2d5dab778);
	if (!ptr_plausible(bm) || !expect_vptr || *(void **)bm != (void *)expect_vptr) return;
	unsigned int s = *(volatile unsigned char *)(bm + 0x420);
	if (s != 0 && s != 1 && s != 2 && s != 5 && s != 6) {
		say("BootModule recovery on boot.mod queue: state now %u, skipping", s);
		return;
	}
	uintptr_t cs_raw = bm_runtime_va(0x2c6467854);  /* BootModule::changeState_sync(State) */
	uintptr_t boot_raw = bm_runtime_va(0x2c6481a18); /* BootModule::boot_sync() */
	if (!cs_raw || !boot_raw) return;
	*(volatile unsigned char *)(bm + 0xbd) = 0;
	say("BootModule recovery on boot.mod queue: state %u fatalFlag cleared -> changeState_sync(0) + boot_sync()", s);
	((void (*)(void *, int))cs_raw)(bm, 0);
	((void (*)(void *))boot_raw)(bm);
	say("BootModule recovery after call: state = %u, fatalFlag = %u", *(volatile unsigned char *)(bm + 0x420),
	    *(volatile unsigned char *)(bm + 0xbd));
}

/* Reads live ABMServer/ServiceManager fields read-only; returns ServiceManager* if sane. */
static void *
probe_abm_state(const char *tag, int *is_down_out)
{
	static const char *const st_names[] = { "kStarting", "kStarted", "kStopping", "kStopped", "kShutting", "kShutdown" };
	*is_down_out = -1;
	/* Global slot in libBasebandManager __DATA_CONST loaded by AppleBasebandManagerInitServer
	 * (ldr x21,[x21,#0x210] at 0x2c66496f0): points to holder struct with shared_ptr<ABMServer> at +0x40. */
	uintptr_t holder_slot = bm_runtime_va(0x2d1e6e210);
	if (!holder_slot || !ptr_plausible((void *)holder_slot)) {
		say("%s: libBasebandManager image not found / slot bad", tag);
		return NULL;
	}
	void *holder = *(void *const *)holder_slot;
	if (!ptr_plausible(holder)) {
		say("%s: ABM holder null", tag);
		return NULL;
	}
	void *srv = *(void *const *)((const char *)holder + 0x40);
	if (!ptr_plausible(srv)) {
		say("%s: ABMServer ptr null", tag);
		return NULL;
	}
	void *impl = *(void *const *)srv; /* ABMServer +0 = shared_ptr<ABMServerInternal> raw ptr */
	if (!ptr_plausible(impl)) {
		say("%s: ABMServerInternal ptr null", tag);
		return NULL;
	}
	unsigned int sstate = *(const volatile unsigned char *)((const char *)impl + 0x80);
	void *sm = *(void *const *)((const char *)impl + 0xe0); /* ServiceManager* passed to SM::runCommand */
	int is_down = -1;
	if (ptr_plausible(sm)) {
		is_down = *(const volatile unsigned char *)((const char *)sm + 0xa0);
		*is_down_out = is_down;
	}
	const char *sname = sstate < 6 ? st_names[sstate] : "?";
	say("%s: ABM server state=%u(%s) sm=%p isServerDown=%d", tag, sstate, sname, sm, is_down);

	void *bm = find_boot_module(sm);
	g_bootmodule = bm;
	if (ptr_plausible(bm)) {
		static const char *const bst_names[] = {
			"Not Booted", "Resetting", "Booting", "Booted", "IsReady", "Boot Error", "Dead", "Shutting Down", "Shutdown"
		};
		unsigned int bst = *(const volatile unsigned char *)((const char *)bm + 0x420);
		g_bm_state = bst;
		unsigned int fatal = *(const volatile unsigned char *)((const char *)bm + 0xbd);
		unsigned int att = *(const volatile unsigned int *)((const char *)bm + 0xb8);
		unsigned int maxatt = *(const volatile unsigned int *)((const char *)bm + 0x9c);
		void *bc = *(void *const *)((const char *)bm + 0x428);
		const char *bn = bst < 9 ? bst_names[bst] : "?";
		{
			static unsigned int last_bst = 99, stuck_checks;
			if (bst == last_bst) stuck_checks++; else { stuck_checks = 0; last_bst = bst; }
			g_stuck_checks = stuck_checks;
		}
		say("%s: BootModule=%p BootModule state = %u(%s) attempts=%u/%u fatalFlag=%u bootCtrl=%p (unchanged %u)",
		    tag, bm, bst, bn, att, maxatt, fatal, bc, g_stuck_checks);
	} else {
		g_bm_state = 99;
		say("%s: BootModule not found in ServiceManager vector", tag);
	}

	int64_t bbstate = -1, bootstage = -1;
	bool have_bb = read_iokit_u64("AppleBaseband", "BasebandState", &bbstate);
	bool have_bs = read_iokit_u64("AppleBasebandPCIControl", "bootstage", &bootstage);
	say("%s: IOKit props BasebandState=%lld (found=%d) bootstage=%lld (found=%d)",
	    tag, (long long)bbstate, have_bb, (long long)bootstage, have_bs);
	return ptr_plausible(sm) ? sm : NULL;
}

static void
xpc_log_reply(xpc_object_t reply)
{
	char *desc = reply ? xpc_copy_description(reply) : NULL;
	say("ABM reply desc: %s", desc ? desc : "(null)");
	if (desc) free(desc);
	if (reply && xpc_get_type(reply) == cached_type(0)) {
		xpc_object_t cr = xpc_dictionary_get_value(reply, "commandResult");
		if (cr && xpc_get_type(cr) == cached_type(1))
			say("commandResult int64 = %lld (0x%llx)", (long long)xpc_int64_get_value(cr),
			    (unsigned long long)xpc_int64_get_value(cr));
	}
}

static int
send_hard_reset_once(int attempt)
{
	int is_down = -1;
	char tag[32];
	snprintf(tag, sizeof(tag), "attempt %d pre", attempt);
	void *sm = probe_abm_state(tag, &is_down);

	/* From attempt 2 on: if ServiceManager::isServerDown byte (+0xa0) is still 1 (stale bootstrap flag),
	 * BootModule's CommandResetBaseband handler rejects before requestReset. Clear it and log. */
	if (attempt >= 2 && is_down == 1 && ptr_plausible(sm)) {
		*(volatile unsigned char *)((char *)sm + 0xa0) = 0;
		say("attempt %d: cleared stale ServiceManager isServerDown byte 1 -> %d", attempt,
		    *(volatile unsigned char *)((char *)sm + 0xa0));
	}

	/* Safety net: if BootModule still fell into Dead (6) or Boot Error (5) (e.g. real boot ran before hook),
	 * drive it back to Not Booted (0) and boot_sync() on its own queue; inline shouldBoot hook selects Fake Boot. */
	void *bm = g_bootmodule;
	unsigned int bst = g_bm_state;
	if (ptr_plausible(bm) && (bst == 6 || (bst == 5 && attempt >= 2) || ((bst == 1 || bst == 2) && g_stuck_checks >= 2))) {
		static int recoveries;
		if (recoveries < 12) {
			recoveries++;
			void *q_bm = *(void *const *)((const char *)bm + 0x58);
			if (ptr_plausible(q_bm)) {
				dispatch_async_f((dispatch_queue_t)q_bm, bm, bm_fake_boot_recover_on_queue);
				say("attempt %d: scheduled BootModule recovery for state %u on boot.mod queue", attempt, bst);
			} else {
				say("attempt %d: BootModule queue ptr %p implausible, cannot recover", attempt, q_bm);
			}
		}
		/* Dead is rejected by requestReset (mask 0x1c7); Boot Error XPC reset would only race our recovery. */
		say("attempt %d: skipping CommandResetBaseband while handling BootModule state %u", attempt, bst);
		return -1;
	}

	/* Once fake boot is running/succeeded (Booting/Booted/IsReady/Resetting), a CommandResetBaseband would
	 * start an unneeded real reset cycle — never send it then. */
	if (ptr_plausible(bm) && (bst == 1 || bst == 2 || bst == 3 || bst == 4)) {
		say("attempt %d: skip CommandResetBaseband, BootModule state %u (%s)", attempt, bst,
		    bst == 1 ? "Resetting" : bst == 2 ? "Booting" : bst == 3 ? "Booted" : "IsReady");
		return 0;
	}

	xpc_connection_t conn = xpc_connection_create_mach_service("com.apple.basebandd.xpc", NULL, 0);
	if (!conn) {
		say("attempt %d: xpc_connection_create_mach_service failed", attempt);
		return -1;
	}
	dispatch_queue_t q = dispatch_queue_create("darwin.modem.xpc", DISPATCH_QUEUE_SERIAL);
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	__block int got_reply = 0;

	xpc_connection_set_event_handler(conn, ^(xpc_object_t ev) {
		xpc_type_t t = xpc_get_type(ev);
		const char *tn = t ? xpc_type_get_name(t) : "null";
		say("conn event type %s", tn);
	});
	xpc_connection_resume(conn);

	xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
	xpc_object_t v1 = xpc_string_create("CommandResetBaseband");
	xpc_dictionary_set_value(msg, "command", v1);
	xpc_release(v1);
	xpc_object_t v2 = xpc_string_create("HardReset");
	xpc_dictionary_set_value(msg, "KeyBasebandResetType", v2);
	xpc_release(v2);

	/* Also mirror reset args under commandData (harmless if ignored; covers nested-args variants). */
	xpc_object_t cdata = xpc_dictionary_create(NULL, NULL, 0);
	xpc_object_t v3 = xpc_string_create("HardReset");
	xpc_dictionary_set_value(cdata, "KeyBasebandResetType", v3);
	xpc_release(v3);
	xpc_dictionary_set_value(msg, "commandData", cdata);
	xpc_release(cdata);

	xpc_connection_send_message_with_reply(conn, msg, q, ^(xpc_object_t reply) {
		xpc_log_reply(reply);
		got_reply = 1;
		dispatch_semaphore_signal(sem);
	});
	xpc_release(msg);

	long timed_out = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 6LL * NSEC_PER_SEC));
	say("attempt %d: sent CommandResetBaseband HardReset (%s)", attempt,
	    timed_out == 0 && got_reply ? "reply received" : "no reply within 6s, command may still be queued");
	xpc_connection_cancel(conn);
	xpc_release(conn);
	/* Keep q and sem alive: a late reply block after the 6s timeout may still signal sem (bounded attempts). */
	(void)q;
	(void)sem;
	return timed_out == 0 ? 0 : -1;
}

static void ensure_bm_reset_hooks(void);

static void *
trigger_main(void *arg)
{
	(void)arg;
	/* BootModule::start completed around t=18.8 s in run2; library loads ~t=15 s. */
	const unsigned int delays[] = { 20, 12, 12, 14, 16, 20 };
	const int n = (int)(sizeof(delays) / sizeof(delays[0]));
	for (int i = 0; i < n; i++) {
		for (unsigned w = 0; w < delays[i]; w++) {
			ensure_bm_reset_hooks();
			sleep(1);
		}
		send_hard_reset_once(i + 1);
	}
	say("boot trigger attempts finished, entering permanent BootModule watchdog");
	for (;;) {
		sleep(12);
		ensure_bm_reset_hooks();
		send_hard_reset_once(99);
	}
	return NULL;
}



static const char *
libc_str_c(const char *s)
{
	if (!ptr_plausible(s)) return "";
	uint8_t last = (uint8_t)s[23];
	if (last & 0x80u) {
		const char *p = *(const char *const *)s;
		return ptr_plausible(p) ? p : "";
	}
	return s;
}

struct block_layout {
	void *isa;
	int flags;
	int reserved;
	void (*invoke)(void *, int, void *);
};

static void
finish_block_ok(void *blk)
{
	if (!ptr_plausible(blk)) return;
	uint64_t empty_str[3] = { 0, 0, 0 };  /* valid empty libc++ std::string (SSO, len 0) */
	void (*inv)(void *, int, void *) = ((const struct block_layout *)blk)->invoke;
	if (ptr_plausible((const void *)(uintptr_t)inv))
		inv(blk, 0, empty_str);
}

typedef void (*bm_reset_fn)(void *, void *, void *);

static void
hk_bm_request_reset(void *self, void *info, void *blk)
{
	const char *rs = libc_str_c((const char *)info + 0x30);
	const char *sub = libc_str_c((const char *)info + 0x18);
	const char *crs = libc_str_c((const char *)info + 0x58);
	say("RESET-REQ requestReset SUPPRESSED reason='%s' sub='%s' crash='%s' bm_state=%u", rs, sub, crs, g_bm_state);
	finish_block_ok(blk);
}

static void
hk_bm_hard_reset_sync(void *self, void *info, void *blk)
{
	const char *rs = libc_str_c((const char *)info + 0x30);
	const char *sub = libc_str_c((const char *)info + 0x18);
	const char *crs = libc_str_c((const char *)info + 0x58);
	say("RESET-REQ hardReset_sync SUPPRESSED reason='%s' sub='%s' crash='%s' bm_state=%u", rs, sub, crs, g_bm_state);
	finish_block_ok(blk);
}

static void
hk_bm_soft_reset_sync(void *self, void *info, void *blk)
{
	const char *rs = libc_str_c((const char *)info + 0x30);
	const char *sub = libc_str_c((const char *)info + 0x18);
	const char *crs = libc_str_c((const char *)info + 0x58);
	say("RESET-REQ softReset_sync SUPPRESSED reason='%s' sub='%s' crash='%s' bm_state=%u", rs, sub, crs, g_bm_state);
	finish_block_ok(blk);
}

static bool
hk_setup_needs_run(void) { return false; }

static bool
hk_setup_completed_run(void) { return true; }

static volatile int g_bm_hooks_done;

static void
install_setup_assistant_hooks(void)
{
	struct { const char *sym; void *repl; const char *name; } list[] = {
		{ "BYSetupAssistantNeedsToRun", (void *)&hk_setup_needs_run, "BYSetupAssistantNeedsToRun" },
		{ "BYSetupAssistantHasCompletedInitialRun", (void *)&hk_setup_completed_run, "BYSetupAssistantHasCompletedInitialRun" },
	};
	for (unsigned i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
		void *fn = dlsym(RTLD_DEFAULT, list[i].sym);
		say("hook %s sym=%p", list[i].name, fn);
		if (fn) install_branch_hook(fn, list[i].repl, list[i].name);
	}
}

static void
ensure_bm_reset_hooks(void)
{
	if (__atomic_load_n(&g_bm_hooks_done, __ATOMIC_ACQUIRE)) return;
	struct { const char *sym; void *repl; const char *name; } list[] = {
		{ "_ZN10BootModule12requestResetE9ResetInfoN8dispatch5blockIU13block_pointerFviNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEEEE",
		  (void *)&hk_bm_request_reset, "BootModule::requestReset" },
		{ "_ZN10BootModule14hardReset_syncE9ResetInfoN8dispatch5blockIU13block_pointerFviNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEEEE",
		  (void *)&hk_bm_hard_reset_sync, "BootModule::hardReset_sync" },
		{ "_ZN10BootModule14softReset_syncE9ResetInfoN8dispatch5blockIU13block_pointerFviNSt3__112basic_stringIcNS3_11char_traitsIcEENS3_9allocatorIcEEEEEEE",
		  (void *)&hk_bm_soft_reset_sync, "BootModule::softReset_sync" },
	};
	void *fn[3];
	for (int i = 0; i < 3; i++) {
		fn[i] = dlsym(RTLD_DEFAULT, list[i].sym);
		if (!fn[i]) return;  /* libBasebandManager not dlopen'd yet */
	}
	if (__atomic_exchange_n(&g_bm_hooks_done, 1, __ATOMIC_ACQ_REL)) return;
	for (int i = 0; i < 3; i++) install_branch_hook(fn[i], list[i].repl, list[i].name);
	say("BM reset suppression hooks installed (all 3 symbols resolved)");
}


static bool
hk_sim_usable_for_call(void *a, void *b)
{
	return true;
}

static bool
hk_carrier_verify(void *path, int sigtype, int keytype)
{
	say("carrier bundle signature check bypassed (type %d key %d)", sigtype, keytype);
	return true;
}

static void
install_carrier_verify_hook(void)
{
	void *fn = dlsym(RTLD_DEFAULT,
		"_Z28VerifyCarrierBundleSignatureRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType16SignatureKeyType");
	if (!fn) {
		say("VerifyCarrierBundleSignature not found in RTLD_DEFAULT");
		return;
	}
	install_branch_hook(fn, (const void *)&hk_carrier_verify, "VerifyCarrierBundleSignature");
}

static void
install_sim_usable_hook(void)
{
	uint32_t nimg = _dyld_image_count();
	for (uint32_t i = 0; i < nimg; i++) {
		const char *nm = _dyld_get_image_name(i);
		if (!nm) continue;
		const char *bn = strrchr(nm, '/');
		bn = bn ? bn + 1 : nm;
		if (strcmp(bn, "CommCenter") != 0) continue;
		uintptr_t base = (uintptr_t)_dyld_get_image_header(i);
		void *fn = (void *)(base + 0xe866c0);  /* static SIM-usable-for-call helper, VMA 0x100e866c0 */
		say("SIM-usable helper at %p -> inline hook", fn);
		install_branch_hook(fn, (const void *)&hk_sim_usable_for_call, "isSimUsableForCall");
		return;
	}
}

typedef void (*oslog_impl_fn)(void *, void *, unsigned char, const char *, uint8_t *, uint32_t);

static int
cc_log_interesting(const char *f)
{
	static const char *const words[] = {
		"CallDeny", "ATCS", "VoiceDial", "VoiceCall", "PDP", "AttachAPN", "WDS",
		"DataContext", "Subscription", "Activation", "carrier", "SMS", "WMS",
		"IMS", "VoLTE", "VoWiFi", "SIP", "registration",
		"Data", "data", "Attach", "attach", "provision", "Provision",
		"agent", "Agent", "APN", "apn", "Profile", "profile", "Start", "start",
		"Internet", "internet", "ifstatus", "DataService", "DataSubscription",
		"DataActivation", "DataConnection", "Data mode", "Data Mode",
		"error", "Error", "fail", "Fail", "Service", "service",
		"NWAgent", "pathSatisfied", "fPathEvaluator", "fAgentEvaluator", "nw_path",
		"interfaceMatch", "updateInterface", "connectionReady", "fInterfaceObserver",
		"Observe:", "AgentActive", "fAvailable", "added observer", "removed observed",
		"pdp_ip", "dataMode", "handleDataAttach", "internetStatus", "Internet availability",
		"Baseband Ready", "Cellular data", "DataOffAttachAPN", "packetContextCellChanged"
	};
	for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++)
		if (strstr(f, words[i])) return 1;
	return 0;
}

static void
cc_args_format(const uint8_t *buf, uint32_t bsize, char *out, size_t room)
{
	size_t at = 2, o = 0;
	unsigned n = bsize >= 2 ? buf[1] : 0;
	if (room == 0) return;
	out[0] = 0;
	for (unsigned i = 0; i < n && at + 2 <= bsize && o + 2 < room; i++) {
		uint8_t kind = buf[at], size = buf[at + 1];
		at += 2;
		if (size > bsize - at) break;
		const uint8_t *v = buf + at;
		at += size;
		if (size == 8) {
			uint64_t u = 0;
			for (unsigned k = 0; k < 8; k++) u |= (uint64_t)v[k] << (8 * k);
			if (kind == 0x20 && u >= 0x100000000ULL && u < 0x8000000000ULL) {
				const char *str = (const char *)(uintptr_t)u;
				size_t l = 0;
				while (l < 72 && str[l]) l++;
				o += (size_t)snprintf(out + o, room - o, " [%u]\"%.*s\"", i, (int)l, str);
				if (o >= room) break;
				continue;
			}
			o += (size_t)snprintf(out + o, room - o, " [%u]=0x%llx", i, (unsigned long long)u);
		} else if (size == 4) {
			uint32_t u = (uint32_t)v[0] | (uint32_t)v[1] << 8 | (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24;
			o += (size_t)snprintf(out + o, room - o, " [%u]=%u", i, u);
		} else {
			o += (size_t)snprintf(out + o, room - o, " [%u](k%02x,%u)=", i, kind, size);
			for (unsigned k = 0; k < size && k < 8 && o + 3 < room; k++)
				o += (size_t)snprintf(out + o, room - o, "%02x", v[k]);
		}
		if (o >= room) { o = room - 1; break; }
	}
	out[o < room ? o : room - 1] = 0;
}

static void
cc_log_show(const char *fmt, unsigned char type, const uint8_t *buf, uint32_t bsize)
{
	static struct { const char *f; unsigned n; } seen[256];
	static unsigned total;
	if (total >= 16000) return;
	for (unsigned i = 0; i < 256; i++) {
		if (!seen[i].f || seen[i].f == fmt) {
			if (!seen[i].f) seen[i].f = fmt;
			if (seen[i].n++ < 24) {
				total++;
				char hx[150], args[420];
				unsigned h = 0;
				for (uint32_t k = 0; buf && k < bsize && k < 48u; k++) {
					static const char d[] = "0123456789abcdef";
					hx[h++] = d[buf[k] >> 4]; hx[h++] = d[buf[k] & 15]; hx[h++] = ' ';
				}
				hx[h] = 0;
				cc_args_format(buf, bsize, args, sizeof args);
				say("CCLOG(t%u): %.200s | b:%s | a:%s", type, fmt, hx, args);
			}
			return;
		}
	}
}

#define DEF_LOG_HOOK(n) \
static oslog_impl_fn orig_log_##n; \
static void hk_log_##n(void *dso, void *log, unsigned char type, const char *fmt, uint8_t *buf, uint32_t size) { \
	if (fmt && cc_log_interesting(fmt)) cc_log_show(fmt, type, buf, size); \
	if (orig_log_##n) orig_log_##n(dso, log, type, fmt, buf, size); \
}
DEF_LOG_HOOK(0)
DEF_LOG_HOOK(1)
DEF_LOG_HOOK(2)
DEF_LOG_HOOK(3)

static void
install_cc_oslog_hooks(void)
{
	const char *names[4] = { "_os_log_impl", "_os_log_debug_impl", "_os_log_error_impl", "_os_log_fault_impl" };
	void *orig[4] = { (void *)dlsym(RTLD_DEFAULT, names[0]), (void *)dlsym(RTLD_DEFAULT, names[1]),
	                  (void *)dlsym(RTLD_DEFAULT, names[2]), (void *)dlsym(RTLD_DEFAULT, names[3]) };
	void *repl[4] = { (void *)&hk_log_0, (void *)&hk_log_1, (void *)&hk_log_2, (void *)&hk_log_3 };
	orig_log_0 = (oslog_impl_fn)orig[0];
	orig_log_1 = (oslog_impl_fn)orig[1];
	orig_log_2 = (oslog_impl_fn)orig[2];
	orig_log_3 = (oslog_impl_fn)orig[3];

	unsigned imgs_done = 0, total_patched = 0;
	uint32_t nimg = _dyld_image_count();
	for (uint32_t i = 0; i < nimg; i++) {
		const char *nm = _dyld_get_image_name(i);
		if (!nm) continue;
		const char *bn = strrchr(nm, '/');
		bn = bn ? bn + 1 : nm;
		if (strcmp(bn, "CommCenter") != 0 && strncmp(bn, "libCommCenter", 13) != 0 &&
		    strncmp(bn, "libBasebandManager", 18) != 0) continue;
		const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
		intptr_t slide = _dyld_get_image_vmaddr_slide(i);
		const struct load_command *lc = (const struct load_command *)(mh + 1);
		unsigned patched = 0;
		for (uint32_t c = 0; c < mh->ncmds; c++) {
			if (lc->cmd == LC_SEGMENT_64) {
				const struct segment_command_64 *sg = (const struct segment_command_64 *)lc;
				bool is_const = strcmp(sg->segname, "__DATA_CONST") == 0;
				if (is_const || strcmp(sg->segname, "__DATA") == 0) {
					vm_address_t b = (vm_address_t)(sg->vmaddr + slide) & ~(vm_address_t)(vm_page_size - 1);
					vm_size_t sz = (vm_size_t)(((sg->vmaddr + slide + sg->vmsize + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - b);
					if (vm_protect(mach_task_self(), b, sz, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
						uint64_t *p = (uint64_t *)(uintptr_t)(sg->vmaddr + slide);
						uint64_t *end = (uint64_t *)(uintptr_t)(sg->vmaddr + slide + sg->vmsize);
						for (; p < end; p++) {
							for (int k = 0; k < 4; k++) {
								if (orig[k] && (void *)(uintptr_t)*p == orig[k]) {
									*p = (uint64_t)(uintptr_t)repl[k];
									patched++;
									break;
								}
							}
						}
						vm_protect(mach_task_self(), b, sz, 0, is_const ? VM_PROT_READ : (VM_PROT_READ | VM_PROT_WRITE));
					}
				}
			}
			lc = (const struct load_command *)((const uint8_t *)lc + lc->cmdsize);
		}
		imgs_done++;
		total_patched += patched;
		say("os_log GOT hook: %s -> %u slots", bn, patched);
	}
	say("os_log GOT hook done: %u images, %u slots total", imgs_done, total_patched);
}

__attribute__((constructor))
static void
modem_fix_init(void)
{
	if (!is_commcenter()) return;
	void *sb = dlsym(RTLD_DEFAULT, "_ZN12capabilities3abs10shouldBootEv");
	install_branch_hook(sb, (const void *)&hk_should_boot, "capabilities::abs::shouldBoot");
	install_cc_oslog_hooks();
	install_setup_assistant_hooks();
	install_sim_usable_hook();
	install_carrier_verify_hook();
	pthread_t th;
	if (pthread_create(&th, NULL, trigger_main, NULL) == 0) {
		pthread_detach(th);
		say("loaded into CommCenter: fake boot enabled (inline shouldBoot hook), CommandResetBaseband fallback armed (v3)");
	} else {
		say("pthread_create failed");
	}
}
