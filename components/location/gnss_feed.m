/*
 * gnss_feed: hands the modem's GNSS fixes (kern.darwin.gnss, struct darwin_gnss_fix version 2) to locationd
 * through CoreLocation's CLSimulationManager (as alioth's gnss_feed does; locationd has no GNSS of its own
 * here). Also gives the receiver an SNTP time hint through kern.darwin.gnss_inject once the network is up.
 * Prints counts and accuracy only, never coordinates.
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "../../../bsd/sys/board/loc.h"

#define FIX_TIMEOUT 15

@protocol HKLocationSimulation
- (void)clearSimulatedLocations;
- (void)appendSimulatedLocation:(CLLocation *)location;
- (void)startLocationSimulation;
- (void)stopLocationSimulation;
- (void)flush;
- (void)setLocationDeliveryBehavior:(uint8_t)behavior;
- (void)setLocationRepeatBehavior:(uint8_t)behavior;
@end

static volatile sig_atomic_t stopping;

static void say(const char *format, ...) __printflike(1, 2);

static void
say(const char *format, ...)
{
	char line[256];
	va_list arguments;
	FILE *f;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	fputs(line, stdout);
	fflush(stdout);
	if ((f = fopen("/var/tmp/gnss_feed.log", "a")) != NULL) {
		time_t now = time(NULL);
		struct tm tm;
		char when[16];

		strftime(when, sizeof(when), "%H:%M:%S", localtime_r(&now, &tm));
		fprintf(f, "%s %s", when, line);
		fclose(f);
	}
}

static void
on_signal(int sig)
{
	(void)sig;
	stopping = 1;
}

static bool
read_gnss(struct darwin_gnss_fix *g)
{
	size_t n = sizeof(*g);
	memset(g, 0, sizeof(*g));

	return sysctlbyname("kern.darwin.gnss", g, &n, NULL, 0) == 0 && n == sizeof(*g) && g->version == 2;
}

static float
f32(uint32_t bits)
{
	float f;

	memcpy(&f, &bits, sizeof(f));
	return f;
}

static double
f64(uint64_t bits)
{
	double d;

	memcpy(&d, &bits, sizeof(d));
	return d;
}

static bool
sntp_once(const char *host, struct darwin_gnss_hint *out)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_DGRAM }, *ai = NULL;
	uint8_t packet[48] = { 0x23 };
	struct timeval tv = { 2, 0 }, t1, t4;
	int s;
	bool ok = false;

	if (getaddrinfo(host, "123", &hints, &ai) != 0 || ai == NULL)
		return false;
	s = socket(ai->ai_family, ai->ai_socktype, 0);
	if (s >= 0) {
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		gettimeofday(&t1, NULL);
		if (sendto(s, packet, sizeof(packet), 0, ai->ai_addr, ai->ai_addrlen) == (ssize_t)sizeof(packet) &&
		    recv(s, packet, sizeof(packet), 0) == (ssize_t)sizeof(packet)) {
			uint32_t secs = (uint32_t)packet[40] << 24 | (uint32_t)packet[41] << 16 | (uint32_t)packet[42] << 8 | packet[43];
			uint32_t frac = (uint32_t)packet[44] << 24 | (uint32_t)packet[45] << 16 | (uint32_t)packet[46] << 8 | packet[47];
			uint64_t rtt_ms;

			gettimeofday(&t4, NULL);
			rtt_ms = (uint64_t)((t4.tv_sec - t1.tv_sec) * 1000 + (t4.tv_usec - t1.tv_usec) / 1000);
			if (secs > 2208988800u && rtt_ms < 3000) {
				out->version = 1;
				out->kind = DARWIN_GNSS_HINT_TIME;
				out->utc_ms = (int64_t)((uint64_t)(secs - 2208988800u) * 1000 + ((uint64_t)frac * 1000 >> 32) + rtt_ms / 2);
				out->unc_ms = (uint32_t)(rtt_ms / 2 + 20);
				ok = true;
			}
		}
		close(s);
	}
	freeaddrinfo(ai);
	return ok;
}

static void
time_fetch(void)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		for (int attempt = 0; attempt < 100 && !stopping; attempt++) {
			struct darwin_gnss_hint t;

			memset(&t, 0, sizeof(t));
			if (sntp_once("time.apple.com", &t)) {
				if (sysctlbyname("kern.darwin.gnss_inject", NULL, NULL, &t, sizeof(t)) == 0) {
					say("gnss_feed: time: from time.apple.com, +-%u ms, given to the modem (try %d)\n", t.unc_ms, attempt + 1);
					return;
				}
			}
			sleep(3);
		}
		say("gnss_feed: time: no SNTP time given to the modem\n");
	});
}

static void
let_go(id<HKLocationSimulation> sim)
{
	[sim stopLocationSimulation];
	[sim clearSimulatedLocations];
	if ([(id)sim respondsToSelector:@selector(flush)]) {
		[sim flush];
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		struct darwin_gnss_fix g;
		int delivery = -1, repeat = -1, opt;
		bool active = false;
		unsigned fed = 0, sessions = 0, waited = 0;
		time_t last_fix = 0, said = 0, last_fed = 0;
		int64_t last_utc = 0;
		float last_acc = 0, best_acc = 1e9f;
		Class cls;
		id<HKLocationSimulation> sim;

		setvbuf(stdout, NULL, _IOLBF, 0);
		while ((opt = getopt(argc, argv, "d:r:")) != -1) {
			if (opt == 'd') {
				delivery = atoi(optarg);
			} else if (opt == 'r') {
				repeat = atoi(optarg);
			} else {
				fprintf(stderr, "usage: gnss_feed [-d DELIVERY] [-r REPEAT]\n");
				return 64;
			}
		}
		signal(SIGTERM, on_signal);
		signal(SIGINT, on_signal);
		while (!read_gnss(&g) && waited < 120 && !stopping) {
			sleep(5);
			waited += 5;
		}
		if (!read_gnss(&g)) {
			say("gnss_feed: no kern.darwin.gnss here: nothing to do\n");
			return 0;
		}
		cls = NSClassFromString(@"CLSimulationManager");
		if (cls == Nil) {
			say("gnss_feed: CoreLocation has no CLSimulationManager here\n");
			return 1;
		}
		sim = (id<HKLocationSimulation>)[[cls alloc] init];
		if (delivery >= 0 && [(id)sim respondsToSelector:@selector(setLocationDeliveryBehavior:)]) {
			[sim setLocationDeliveryBehavior:(uint8_t)delivery];
		}
		if (repeat >= 0 && [(id)sim respondsToSelector:@selector(setLocationRepeatBehavior:)]) {
			[sim setLocationRepeatBehavior:(uint8_t)repeat];
		}
		say("gnss_feed: watching kern.darwin.gnss: the modem's fixes go to locationd\n");
		time_fetch();

		while (!stopping) {
			time_t now;

			usleep(500000);
			if (!read_gnss(&g))
				continue;
			now = time(NULL);
			if (g.valid && g.session_status == 0 && (g.has & DARWIN_GNSS_HAS_UTC ? g.utc_ms != last_utc : now != last_fed)) {
				CLLocationCoordinate2D c = { f64(g.lat), f64(g.lon) };
				double acc = f32(g.hacc), altitude = 0, vertical = -1, speed = -1, course = -1;

				if (CLLocationCoordinate2DIsValid(c) && acc > 0 && acc < 100000) {
					CLLocation *location;
					NSDate *when = [NSDate date];

					if (g.has & DARWIN_GNSS_HAS_ALT) {
						altitude = f32(g.alt);
						vertical = (g.has & DARWIN_GNSS_HAS_VACC) ? f32(g.vacc) : -1;
					}
					if (g.has & DARWIN_GNSS_HAS_SPEED)
						speed = f32(g.speed);
					if ((g.has & DARWIN_GNSS_HAS_COURSE) && speed > 0.5)
						course = f32(g.course);
					if ((g.has & DARWIN_GNSS_HAS_UTC) && g.utc_ms > 1500000000000LL)
						when = [NSDate dateWithTimeIntervalSince1970:(double)g.utc_ms / 1000.0];
					location = [[CLLocation alloc] initWithCoordinate:c altitude:altitude horizontalAccuracy:acc
					    verticalAccuracy:vertical course:course speed:speed timestamp:when];
					[sim clearSimulatedLocations];
					[sim appendSimulatedLocation:location];
					if ([(id)sim respondsToSelector:@selector(flush)])
						[sim flush];
					last_utc = g.utc_ms;
					last_fed = now;
					fed++;
					if (!active) {
						[sim startLocationSimulation];
						active = true;
						sessions++;
						say("gnss_feed: A FIX: locationd gets the modem's position from now on (+-%0.0f m, %u satellites)\n",
						    acc, g.satellites);
					}
					last_fix = now;
					last_acc = (float)acc;
					best_acc = (float)acc < best_acc ? (float)acc : best_acc;
				}
			}
			if (active && now - last_fix > FIX_TIMEOUT) {
				let_go(sim);
				active = false;
				say("gnss_feed: no fix for %d s: locationd is back on its own location (%u fixes given so far)\n",
				    FIX_TIMEOUT, fed);
			}
			if (active && now - said >= 60) {
				said = now;
				say("gnss_feed: %u fixes given to locationd, the last +-%0.0f m, the best +-%0.0f m\n", fed, last_acc, best_acc);
			}
		}
		if (active)
			let_go(sim);
		say("gnss_feed: stopped: %u fixes given in %u stretches\n", fed, sessions);
		return 0;
	}
}
