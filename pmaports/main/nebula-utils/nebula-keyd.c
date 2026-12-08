// SPDX-License-Identifier: MIT
/*
 * nebula-keyd: the projector's own key policy, run in the user session
 * (nebula-session) so it can reach the sound server.
 *
 *  - KEY_VOLUMEUP / KEY_VOLUMEDOWN / KEY_MUTE (touch keys, remote):
 *    change the default sink's volume with wpctl, like the stock firmware.
 *  - The power key belongs to the light engine.  The side button and the
 *    IR remote's power key go to the MCU, which darkens the picture
 *    (standby) by itself and reports it on the SoC's power-button line as a
 *    level: pressed while dark, released when the picture is back.  It holds
 *    the line the same way while on its own HDMI input and while the SoC's
 *    HDMI signal is missing.  Holding the side button makes the MCU cut the
 *    power outright 2-4 s later, with no message to the SoC (measured
 *    2026-12-07).  So nothing here ever powers off or toggles anything on a
 *    power key: every press is logged and the disks are synced, so that a
 *    hold that ends in a power cut loses nothing.  When the picture goes
 *    dark, a video playing in couchfin is paused (mpv's IPC socket), as
 *    stock Android paused apps on screen-off; it stays paused on waking.
 *  - Standby suspends the SoC, as on stock Android (KEY_POWER, then
 *    goToSleep and the vendor firmware's suspend): after STANDBY_SUSPEND_MS
 *    of a dark light engine, `loginctl suspend` (suspend-to-idle).  The
 *    line coming back up wakes it (nebula-mcu's "standby" interrupt), as do
 *    the remote (meson-ir) and the touch keys; woken but still dark, it
 *    suspends again after RESUSPEND_MS.
 *  - KEY_SLEEP is the MCU's sleep request (0x5030 [0]), on which stock
 *    Android called goToSleep(): picture off, apps paused.  Here: the video
 *    pauses and the HDMI output goes off, which darkens the light engine
 *    (it draws next to nothing then).  Any key from the remote, the touch
 *    keys or CEC brings the picture back.  The power-button line can't: the
 *    light engine presses it by itself ~13 s after the HDMI signal stops.
 *  - Except on a critical battery (<= 5 %, not charging), where any power
 *    key powers off: the MCU may signal a flat battery that way.
 *  - Once a minute the battery is checked; at <= 3 % and discharging the
 *    projector powers off cleanly before the battery is empty.
 *  - On battery, the light engine's "auto" image mode becomes "battery"
 *    (eco), and back to "auto" on the charger.  Measured 2026-12-08 with the
 *    same video: battery mode 0.67 %/min (about 2.5 h from full, Anker's
 *    rating), auto 1.0 %/min, and no visible difference on battery.  A mode
 *    the user chose (standard, battery) is left alone; ECO_MARK remembers that
 *    the switch was ours, across restarts.
 *
 * elogind's own power-key handling is disabled (logind.conf.d/nebula.conf).
 * Every power-key event is logged to stdout with the device it came from.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVS	32
#define BATTERY		"/sys/class/power_supply/nebula-battery/"
#define CRITICAL_PCT	5
#define SHUTDOWN_PCT	3
#define BATTERY_POLL_MS	60000
#define HDMI_STATUS	"/sys/class/drm/card0-HDMI-A-1/status"
#define IMAGE_MODE	"/sys/bus/serial/devices/serial1-0/image_mode"
#define MODE_AUTO	0
#define MODE_BATTERY	2
#define STANDBY_SUSPEND_MS	5000	/* dark this long: suspend */
#define RESUSPEND_MS		15000	/* woken, still dark: suspend again */
#define ECO_MARK	"/.local/state/nebula-keyd-eco"	/* under $HOME */

static int asleep;	/* after the MCU's sleep request, until a key */
static long long suspend_at;	/* CLOCK_MONOTONIC ms; 0: none due */
static long long slept_ms;	/* CLOCK_BOOTTIME - CLOCK_MONOTONIC */

struct dev {
	int fd;
	char name[64];
	char node[32];
	int power_source;	/* side button (via the MCU) or IR remote */
};

static struct dev devs[MAX_DEVS];
static int ndevs;

static long long clock_ms(clockid_t c)
{
	struct timespec ts;

	clock_gettime(c, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static long long now_ms(void)
{
	return clock_ms(CLOCK_MONOTONIC);
}

static void run(const char *cmd)
{
	int r = system(cmd);

	if (r)
		printf("'%s' failed (%d)\n", cmd, r);
}

static int read_attr(const char *path, char *buf, int len)
{
	FILE *f = fopen(path, "r");
	int ok;

	if (!f)
		return 0;
	ok = fgets(buf, len, f) != NULL;
	fclose(f);
	return ok;
}

static int write_attr(const char *path, int v)
{
	FILE *f = fopen(path, "w");
	int ok;

	if (!f)
		return 0;
	ok = fprintf(f, "%d\n", v) > 0;
	return fclose(f) == 0 && ok;
}

static const char *eco_mark(void)
{
	static char path[256];
	const char *home = getenv("HOME");

	if (!home)
		return NULL;
	snprintf(path, sizeof(path), "%s/.local", home);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s/.local/state", home);
	mkdir(path, 0700);
	snprintf(path, sizeof(path), "%s%s", home, ECO_MARK);
	return path;
}

/* Battery image mode while unplugged, if the user's mode is auto. */
static void battery_image_mode(int on_battery)
{
	const char *mark = eco_mark();
	char buf[16];
	int mode, ours;

	if (!mark || !read_attr(IMAGE_MODE, buf, sizeof(buf)))
		return;
	mode = atoi(buf);
	ours = access(mark, F_OK) == 0;
	if (on_battery && mode == MODE_AUTO) {
		if (write_attr(IMAGE_MODE, MODE_BATTERY)) {
			close(open(mark, O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
			printf("on battery: image mode auto -> battery\n");
		}
	} else if (!on_battery && ours) {
		if (mode == MODE_BATTERY && write_attr(IMAGE_MODE, MODE_AUTO))
			printf("on the charger: image mode battery -> auto\n");
		unlink(mark);	/* or the user changed it meanwhile: theirs now */
	} else if (on_battery && ours && mode != MODE_BATTERY) {
		unlink(mark);	/* the user picked another mode on battery */
	}
}

static void set_hdmi(const char *v)
{
	FILE *f = fopen(HDMI_STATUS, "w");

	if (!f || fputs(v, f) < 0 || fclose(f))
		printf("HDMI %s: %s\n", v, strerror(errno));
}

static int battery_critical(void)
{
	char cap[16], status[32];

	if (!read_attr(BATTERY "capacity", cap, sizeof(cap)) ||
	    !read_attr(BATTERY "status", status, sizeof(status)))
		return 0;
	return atoi(cap) <= CRITICAL_PCT && strncmp(status, "Charging", 8);
}

static void check_battery(void)
{
	char cap[16], status[32];

	if (!read_attr(BATTERY "capacity", cap, sizeof(cap)) ||
	    !read_attr(BATTERY "status", status, sizeof(status)))
		return;
	battery_image_mode(!strncmp(status, "Discharging", 11));
	if (atoi(cap) <= SHUTDOWN_PCT && !strncmp(status, "Discharging", 11)) {
		printf("battery at %d %%: powering off\n", atoi(cap));
		run("loginctl poweroff");
	}
}

/* Pauses couchfin's video, if one is playing: mpv's JSON IPC socket. */
static void pause_video(void)
{
	const char *rt = getenv("XDG_RUNTIME_DIR");
	static const char cmd[] = "{\"command\":[\"set_property\",\"pause\",true]}\n";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	int fd;

	if (!rt)
		return;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s/couchfin/mpv.sock", rt);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;
	if (!connect(fd, (struct sockaddr *)&a, sizeof(a)) &&
	    write(fd, cmd, sizeof(cmd) - 1) == (ssize_t)sizeof(cmd) - 1)
		printf("video paused\n");
	close(fd);
}

static void open_dev(const char *node)
{
	char path[64], name[64] = "";
	unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1] = { 0 };
	struct dev *d;
	int fd, i;

	if (ndevs == MAX_DEVS)
		return;
	for (i = 0; i < ndevs; i++)
		if (!strcmp(devs[i].node, node))
			return;
	snprintf(path, sizeof(path), "/dev/input/%s", node);
	fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return;
	ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
	ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
#define HAS(k) (keys[(k) / (8 * sizeof(long))] & (1UL << ((k) % (8 * sizeof(long)))))
	/* The IR receiver gets its keymap from ir-keytable, maybe after us. */
	if (strcmp(name, "meson-ir") &&
	    !HAS(KEY_POWER) && !HAS(KEY_SLEEP) && !HAS(KEY_VOLUMEUP) && !HAS(KEY_MUTE)) {
		close(fd);
		return;
	}
	d = &devs[ndevs++];
	d->fd = fd;
	snprintf(d->name, sizeof(d->name), "%s", name);
	snprintf(d->node, sizeof(d->node), "%s", node);
	d->power_source = !strncmp(name, "gpio-keys", 9) || !strcmp(name, "meson-ir");
	printf("watching %s (%s)%s\n", node, name, d->power_source ? ", power source" : "");
}

static void scan(void)
{
	DIR *dir = opendir("/dev/input");
	struct dirent *e;

	if (!dir)
		return;
	while ((e = readdir(dir)))
		if (!strncmp(e->d_name, "event", 5))
			open_dev(e->d_name);
	closedir(dir);
}

static void drop(int i)
{
	printf("lost %s (%s)\n", devs[i].node, devs[i].name);
	close(devs[i].fd);
	devs[i] = devs[--ndevs];
}

static void key(struct dev *d, int code, int value)
{
	if (value == 2)		/* autorepeat */
		value = 1;
	if (asleep && value && code != KEY_SLEEP && strcmp(d->name, "gpio-keys-polled")) {
		printf("key %d from %s: waking from sleep\n", code, d->name);
		set_hdmi("detect");
		asleep = 0;
	}
	switch (code) {
	case KEY_VOLUMEUP:
		if (value)
			run("wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 5%+");
		break;
	case KEY_VOLUMEDOWN:
		if (value)
			run("wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-");
		break;
	case KEY_MUTE:
		if (value)
			run("wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
		break;
	case KEY_SLEEP:
		printf("sleep key %d from %s\n", value, d->name);
		if (value && !asleep) {
			pause_video();
			set_hdmi("off");
			asleep = 1;
		}
		break;
	case KEY_POWER:
		printf("power key %d from %s%s\n", value, d->name,
		       d->power_source ? " (the light engine's standby, HDMI input or a power-off hold)" : "");
		if (value)
			sync();
		if (value && d->power_source)
			pause_video();
		/* Not while asleep: that press is the light engine's own. */
		if (!strcmp(d->name, "gpio-keys-polled") && !asleep)
			suspend_at = value ? now_ms() + STANDBY_SUSPEND_MS : 0;
		if (value && battery_critical()) {
			printf("battery critical: powering off\n");
			run("loginctl poweroff");
		}
		break;
	}
	fflush(stdout);
}

/* Is the light engine dark now (the standby line, gpio-keys-polled)? */
static int standby(void)
{
	unsigned long keys[KEY_MAX / (8 * sizeof(long)) + 1];
	int i;

	for (i = 0; i < ndevs; i++) {
		if (strcmp(devs[i].name, "gpio-keys-polled"))
			continue;
		memset(keys, 0, sizeof(keys));
		if (ioctl(devs[i].fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
			return 0;
		return !!(keys[KEY_POWER / (8 * sizeof(long))] &
			  (1UL << (KEY_POWER % (8 * sizeof(long)))));
	}
	return 0;
}

static void check_suspend(void)
{
	long long s = clock_ms(CLOCK_BOOTTIME) - now_ms();

	/* Suspended time shows as CLOCK_BOOTTIME pulling ahead. */
	if (s - slept_ms > 1000) {
		printf("resumed after %lld s suspended\n", (s - slept_ms) / 1000);
		if (!suspend_at)
			suspend_at = now_ms() + RESUSPEND_MS;
	}
	slept_ms = s;
	if (!suspend_at || now_ms() < suspend_at)
		return;
	suspend_at = 0;
	if (asleep || !standby())
		return;
	printf("light engine dark: suspending\n");
	fflush(stdout);
	sync();
	run("loginctl suspend");
}

int main(void)
{
	struct pollfd pfd[MAX_DEVS + 1];
	long long next_battery = 0;
	int ino, i, n;

	setvbuf(stdout, NULL, _IOLBF, 0);
	ino = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	inotify_add_watch(ino, "/dev/input", IN_CREATE | IN_ATTRIB);
	scan();
	slept_ms = clock_ms(CLOCK_BOOTTIME) - now_ms();

	for (;;) {
		int timeout;

		if (now_ms() >= next_battery) {
			check_battery();
			next_battery = now_ms() + BATTERY_POLL_MS;
		}
		check_suspend();
		timeout = next_battery - now_ms();
		if (suspend_at && suspend_at - now_ms() < timeout)
			timeout = suspend_at > now_ms() ? suspend_at - now_ms() : 0;
		/* Wake now and then to notice a resume with no key behind it. */
		if (timeout > 5000)
			timeout = 5000;

		for (i = 0; i < ndevs; i++)
			pfd[i] = (struct pollfd){ .fd = devs[i].fd, .events = POLLIN };
		pfd[ndevs] = (struct pollfd){ .fd = ino, .events = POLLIN };
		n = ndevs;
		if (poll(pfd, n + 1, timeout) < 0 && errno != EINTR)
			return 1;
		if (pfd[n].revents) {
			char buf[4096];

			while (read(ino, buf, sizeof(buf)) > 0)
				;
			usleep(200000);	/* let udev fix permissions */
			scan();
		}
		for (i = n - 1; i >= 0; i--) {
			struct input_event ev[16];
			ssize_t r, k;

			if (!pfd[i].revents)
				continue;
			r = read(devs[i].fd, ev, sizeof(ev));
			if (r < 0 && errno != EAGAIN) {
				drop(i);
				continue;
			}
			for (k = 0; k < r / (ssize_t)sizeof(ev[0]); k++)
				if (ev[k].type == EV_KEY)
					key(&devs[i], ev[k].code, ev[k].value);
		}
	}
}
