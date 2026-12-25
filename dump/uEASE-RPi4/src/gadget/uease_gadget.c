/*
 * uease-gadget -- make the Raspberry Pi appear as a LAPIS uEASE debugger
 * (USB 04B5:800B) to a PC running the official LAPIS tools, using the
 * Pi's USB-C port in device mode (dwc2) and FunctionFS.
 *
 *   uease-gadget-setup.sh up              # configfs gadget + /dev/ffs-uease
 *   uease-gadget [options] --bind /dev/ffs-uease
 *
 * Threads: ep0 events (control requests, enable/disable), bulk OUT reads,
 * and the main thread, which runs the commands and talks to the target.
 * The helper threads are started before the target link is opened, so only
 * the main thread gets the real-time priority of the gpio backend.
 */
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/usb/ch9.h>
#include <linux/usb/functionfs.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "../backend.h"
#include "../uease.h"
#include "ffs_desc.h"
#include "gadget.h"

#define DEFAULT_GADGET_DIR "/sys/kernel/config/usb_gadget/uease"

static volatile sig_atomic_t g_stop;
static int g_verbose;

struct daemon {
	struct gadget g;
	uease u;
	struct backend be;
	int ep0, ep_out, ep_in;
	const char *ffs_dir;
	const char *gadget_dir;
	char udc[256];
	bool bind;
};

#define logv(...)                                     \
	do {                                          \
		if (g_verbose)                        \
			fprintf(stderr, __VA_ARGS__); \
	} while (0)

static void on_signal(int sig) { g_stop = 1; }

/* ------------------------------------------------------------------ */
/* UDC binding through configfs */

static int write_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, s, strlen(s));
	int e = errno;
	close(fd);
	errno = e;
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

static int first_udc(char *buf, size_t size)
{
	DIR *d = opendir("/sys/class/udc");
	if (!d)
		return -1;
	struct dirent *e;
	int rc = -1;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(buf, size, "%s", e->d_name);
		rc = 0;
		break;
	}
	closedir(d);
	return rc;
}

static int udc_bind(struct daemon *d, bool on)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/UDC", d->gadget_dir);
	if (write_file(path, on ? d->udc : "\n") && on) {
		fprintf(stderr, "uease-gadget: cannot bind %s to %s: %s\n", d->gadget_dir, d->udc, strerror(errno));
		return -1;
	}
	logv("uease-gadget: %s %s\n", on ? "bound to" : "unbound from", d->udc);
	return 0;
}

/* ------------------------------------------------------------------ */
/* FunctionFS I/O */

static int ep_mps(int fd, int fallback)
{
	struct usb_endpoint_descriptor desc;
	if (ioctl(fd, FUNCTIONFS_ENDPOINT_DESC, &desc) == 0 && desc.wMaxPacketSize)
		return desc.wMaxPacketSize & 0x7FF;
	return fallback;
}

static int ep_in_write(void *ctx, const uint8_t *buf, size_t n)
{
	struct daemon *d = ctx;
	for (;;) {
		ssize_t r = write(d->ep_in, buf, n);
		if (r == (ssize_t)n)
			return 0;
		if (r < 0 && errno == EINTR && !g_stop)
			continue;
		logv("uease-gadget: bulk IN: %s\n", r < 0 ? strerror(errno) : "short write");
		return -1;
	}
}

static void handle_setup(struct daemon *d, const struct usb_ctrlrequest *req)
{
	uint16_t wIndex = le16toh(req->wIndex), wLength = le16toh(req->wLength);
	bool in = req->bRequestType & USB_DIR_IN;
	uint8_t buf[4096];
	size_t n = wLength < sizeof(buf) ? wLength : sizeof(buf);

	if (!gadget_setup_match(req->bRequestType, req->bRequest, wIndex)) {
		logv("uease-gadget: stall control request %02X %02X wIndex %u\n", req->bRequestType, req->bRequest,
		     wIndex);
		/* the wrong-direction transfer stalls the request */
		if (in)
			(void)!read(d->ep0, buf, 0);
		else
			(void)!write(d->ep0, buf, 0);
		return;
	}
	if (in) {
		gadget_setup_in(&d->g, buf, n);
		(void)!write(d->ep0, buf, n);
	} else {
		ssize_t r = read(d->ep0, buf, n);
		/* TinyUSB skips the data stage callback without data */
		if (r > 0)
			gadget_setup_out(&d->g, buf, (size_t)r);
	}
}

static void *ep0_thread(void *arg)
{
	struct daemon *d = arg;
	struct usb_functionfs_event ev[4];
	static const char *const names[] = { "bind", "unbind", "enable", "disable", "setup", "suspend", "resume" };
	while (!g_stop) {
		ssize_t r = read(d->ep0, ev, sizeof(ev));
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			fprintf(stderr, "uease-gadget: ep0: %s\n", strerror(errno));
			g_stop = 1;
			break;
		}
		for (size_t i = 0; i < (size_t)r / sizeof(ev[0]); i++) {
			if (ev[i].type != FUNCTIONFS_SETUP && ev[i].type < 7)
				logv("uease-gadget: %s\n", names[ev[i].type]);
			switch (ev[i].type) {
			case FUNCTIONFS_ENABLE:
			case FUNCTIONFS_DISABLE:
				/* a configuration change follows a bus reset */
				gadget_bus_reset(&d->g);
				break;
			case FUNCTIONFS_SETUP:
				handle_setup(d, &ev[i].u.setup);
				break;
			default:
				break;
			}
		}
	}
	return NULL;
}

static void *out_thread(void *arg)
{
	struct daemon *d = arg;
	uint8_t buf[UEASE_HS_MPS];
	while (!g_stop) {
		/* read one USB packet at a time, like TinyUSB's receive callback */
		int mps = ep_mps(d->ep_out, UEASE_FS_MPS);
		ssize_t r = read(d->ep_out, buf, (size_t)mps <= sizeof(buf) ? (size_t)mps : sizeof(buf));
		if (r > 0) {
			gadget_rx(&d->g, buf, (size_t)r);
		} else if (r < 0 && errno != EINTR) {
			/* endpoint disabled (bus reset, unbind): wait and retry */
			struct timespec ts = { 0, 10 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
	}
	return NULL;
}

/* ------------------------------------------------------------------ */

static int open_ffs(struct daemon *d)
{
	char path[512];
	uint8_t blob[256];
	snprintf(path, sizeof(path), "%s/ep0", d->ffs_dir);
	d->ep0 = open(path, O_RDWR);
	if (d->ep0 < 0) {
		fprintf(stderr, "uease-gadget: cannot open %s: %s\n(run uease-gadget-setup.sh up first)\n", path,
			strerror(errno));
		return -1;
	}
	size_t n = ffs_build_descriptors(blob, sizeof(blob));
	if (write(d->ep0, blob, n) != (ssize_t)n) {
		fprintf(stderr, "uease-gadget: writing descriptors: %s\n", strerror(errno));
		return -1;
	}
	n = ffs_build_strings(blob, sizeof(blob));
	if (write(d->ep0, blob, n) != (ssize_t)n) {
		fprintf(stderr, "uease-gadget: writing strings: %s\n", strerror(errno));
		return -1;
	}
	/* with FUNCTIONFS_VIRTUAL_ADDR the files are named after the addresses */
	snprintf(path, sizeof(path), "%s/ep%02x", d->ffs_dir, UEASE_EP_OUT);
	d->ep_out = open(path, O_RDWR);
	snprintf(path, sizeof(path), "%s/ep%02x", d->ffs_dir, UEASE_EP_IN);
	d->ep_in = open(path, O_RDWR);
	if (d->ep_out < 0 || d->ep_in < 0) {
		fprintf(stderr, "uease-gadget: cannot open the endpoint files in %s: %s\n", d->ffs_dir,
			strerror(errno));
		return -1;
	}
	return 0;
}

static void usage(FILE *f)
{
	fprintf(f,
		"usage: uease-gadget [options] FFS_DIR\n"
		"\n"
		"Emulate a LAPIS uEASE debugger on the USB device port. FFS_DIR is the\n"
		"mounted FunctionFS instance (see uease-gadget-setup.sh).\n"
		"\n"
		"      --bind            bind the gadget to the UDC once ready (and unbind on exit)\n"
		"      --udc NAME        UDC to bind to (default: the first in /sys/class/udc)\n"
		"      --gadget DIR      configfs gadget (default " DEFAULT_GADGET_DIR ")\n"
		"  -v, --verbose         log events; twice: log every command\n"
		"  -h, --help\n"
		"\n"
		"Target connection:\n%s",
		backend_usage);
}

enum { O_BIND = 0x100, O_UDC, O_GADGET };

int main(int argc, char **argv)
{
	static struct daemon d;
	static const struct option opts[] = {
		BACKEND_LONG_OPTIONS,
		{ "bind", no_argument, 0, O_BIND },
		{ "udc", required_argument, 0, O_UDC },
		{ "gadget", required_argument, 0, O_GADGET },
		{ "verbose", no_argument, 0, 'v' },
		{ "help", no_argument, 0, 'h' },
		{ 0, 0, 0, 0 },
	};
	backend_defaults(&d.be);
	d.gadget_dir = DEFAULT_GADGET_DIR;
	d.ep0 = d.ep_out = d.ep_in = -1;
	int c, r;
	while ((c = getopt_long(argc, argv, BACKEND_SHORT_OPTIONS "vh", opts, NULL)) != -1) {
		switch (c) {
		case O_BIND: d.bind = true; break;
		case O_UDC: snprintf(d.udc, sizeof(d.udc), "%s", optarg); break;
		case O_GADGET: d.gadget_dir = optarg; break;
		case 'v': g_verbose++; break;
		case 'h': usage(stdout); return 0;
		default:
			r = backend_option(&d.be, c, optarg);
			if (r <= 0) {
				if (!r)
					usage(stderr);
				return 2;
			}
		}
	}
	if (optind + 1 != argc) {
		usage(stderr);
		return 2;
	}
	d.ffs_dir = argv[optind];
	if (d.bind && !d.udc[0] && first_udc(d.udc, sizeof(d.udc))) {
		fprintf(stderr, "uease-gadget: no USB device controller found (dtoverlay=dwc2 missing?)\n");
		return 1;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal; /* no SA_RESTART: interrupt blocking writes */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	if (open_ffs(&d))
		return 1;

	struct gadget_io io = { .ctx = &d, .ep_in_write = ep_in_write };
	gadget_init(&d.g, &d.u, &io, UEASE_FS_MPS);
	d.g.verbose = g_verbose;

	/* Helper threads: no signals (they go to the main thread, which may
	 * be blocked in a bulk IN write), default scheduling. */
	sigset_t set, old;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &set, &old);
	pthread_t t0, t1;
	if (pthread_create(&t0, NULL, ep0_thread, &d) || pthread_create(&t1, NULL, out_thread, &d)) {
		fprintf(stderr, "uease-gadget: cannot start threads\n");
		return 1;
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);

	if (!backend_open(&d.be))
		return 1;
	struct uease_options uo;
	uease_default_options(&uo);
	uease_init(&d.u, d.be.link, &uo);
	d.u.verbose = g_verbose > 2;

	if (d.bind && udc_bind(&d, true)) {
		backend_close(&d.be);
		return 1;
	}
	fprintf(stderr, "uease-gadget: ready (%s backend)\n", d.be.name);

	while (!g_stop && gadget_step(&d.g, 1000)) {
		/* The response must reach the host before the endpoint's max packet
		 * size can change, so pick it up between commands. */
		int mps = ep_mps(d.ep_in, 0);
		if (mps > 0)
			d.g.mps = (unsigned)mps;
		if (d.g.rebooted) {
			/* The original reboots, so the host sees it re-enumerate. */
			d.g.rebooted = false;
			if (d.bind) {
				logv("uease-gadget: reboot requested, re-enumerating\n");
				udc_bind(&d, false);
				struct timespec ts = { 0, 300 * 1000 * 1000 };
				nanosleep(&ts, NULL);
				udc_bind(&d, true);
			}
		}
	}

	fprintf(stderr, "uease-gadget: %lu commands, exiting\n", d.g.n_packets);
	if (d.bind)
		udc_bind(&d, false);
	backend_close(&d.be);
	/* the helper threads may be blocked in reads; exiting ends them */
	return 0;
}
