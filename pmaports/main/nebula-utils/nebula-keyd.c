// SPDX-License-Identifier: MIT
/*
 * nebula-keyd: the projector's own key policy, run in the user session
 * (nebula-session) so it can reach the sound server.
 *
 *  - KEY_VOLUMEUP / KEY_VOLUMEDOWN / KEY_MUTE (touch keys, remote):
 *    change the default sink's volume with wpctl, like the stock firmware.
 *  - KEY_POWER from the side button or the IR remote, and KEY_SLEEP from the
 *    MCU: a short press toggles standby (the light engine dark, everything
 *    else running, so the Bluetooth speaker keeps playing); holding the side
 *    button for POWER_HOLD_MS powers off through elogind.  The light engine
 *    turns its LED off only when the SoC's HDMI signal stops (the MCU's
 *    "light" command alone changes nothing visible), so standby also forces
 *    the HDMI connector off, and back to "detect" on waking.
 *  - KEY_POWER from any other device (HDMI-CEC from the light engine) is
 *    only logged: such events have powered the projector off unasked.
 *  - Switching to the HDMI input, the light engine pulls the power-button
 *    line and holds it there (gpio-keys reports a press with no release).
 *    A press during which the SoC's HDMI link to the light engine went down
 *    is the light engine's, not the user's: no power-off, no standby.
 *  - Except on a critical battery (<= 5 %, not charging), where any power
 *    key powers off: the MCU may signal a flat battery that way.
 *  - Once a minute the battery is checked; at <= 3 % and discharging the
 *    projector powers off cleanly before the battery is empty.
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
#include <time.h>
#include <unistd.h>

#define MAX_DEVS	32
#define POWER_HOLD_MS	2000
#define LIGHT_ATTR	"/sys/bus/serial/devices/serial1-0/light"
#define BATTERY		"/sys/class/power_supply/nebula-battery/"
#define CRITICAL_PCT	5
#define SHUTDOWN_PCT	3
#define BATTERY_POLL_MS	60000
#define HDMI_STATUS	"/sys/class/drm/card0-HDMI-A-1/status"

struct dev {
	int fd;
	char name[64];
	char node[32];
	int power_source;	/* side button or IR remote */
};

static struct dev devs[MAX_DEVS];
static int ndevs;
static int standby;
static long long power_down_ms = -1;
static int power_from_engine;	/* the current press is the light engine's */

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void run(const char *cmd)
{
	int r = system(cmd);

	if (r)
		printf("'%s' failed (%d)\n", cmd, r);
}

static void set_light(int on)
{
	FILE *f = fopen(LIGHT_ATTR, "w");

	if (!f) {
		printf("%s: %s\n", LIGHT_ATTR, strerror(errno));
		return;
	}
	fprintf(f, "%d\n", on);
	fclose(f);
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
	if (atoi(cap) <= SHUTDOWN_PCT && !strncmp(status, "Discharging", 11)) {
		printf("battery at %d %%: powering off\n", atoi(cap));
		run("loginctl poweroff");
	}
}

/* The light engine is showing its own HDMI input: the SoC's link is down
 * (and not because standby switched it off). */
static int hdmi_input_active(void)
{
	char s[32];

	return !standby && read_attr(HDMI_STATUS, s, sizeof(s)) &&
	       !strncmp(s, "disconnected", 12);
}

static void set_hdmi(const char *v)
{
	FILE *f = fopen(HDMI_STATUS, "w");

	if (!f) {
		printf("%s: %s\n", HDMI_STATUS, strerror(errno));
		return;
	}
	fprintf(f, "%s\n", v);
	fclose(f);
}

static void toggle_standby(void)
{
	standby = !standby;
	printf("standby %s\n", standby ? "on" : "off");
	set_light(!standby);
	set_hdmi(standby ? "off" : "detect");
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
		if (value)
			toggle_standby();
		break;
	case KEY_POWER:
		printf("power key %d from %s\n", value, d->name);
		if (value && battery_critical()) {
			printf("battery critical: powering off\n");
			run("loginctl poweroff");
			break;
		}
		if (!d->power_source)
			break;
		if (value) {
			power_down_ms = now_ms();
			power_from_engine = 0;
		} else if (power_from_engine || hdmi_input_active()) {
			printf("power key released by the light engine (HDMI input)\n");
			power_down_ms = -1;
			power_from_engine = 0;
		} else if (power_down_ms >= 0) {
			power_down_ms = -1;
			toggle_standby();
		}
		break;
	}
	fflush(stdout);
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

	for (;;) {
		int timeout;

		if (now_ms() >= next_battery) {
			check_battery();
			next_battery = now_ms() + BATTERY_POLL_MS;
		}
		timeout = next_battery - now_ms();

		for (i = 0; i < ndevs; i++)
			pfd[i] = (struct pollfd){ .fd = devs[i].fd, .events = POLLIN };
		pfd[ndevs] = (struct pollfd){ .fd = ino, .events = POLLIN };
		if (power_down_ms >= 0) {
			long long left = power_down_ms + POWER_HOLD_MS - now_ms();

			if (left <= 0) {
				power_down_ms = -1;
				if (hdmi_input_active()) {
					printf("power key held by the light engine (HDMI input): ignored\n");
					power_from_engine = 1;
					continue;
				}
				printf("power key held: powering off\n");
				run("loginctl poweroff");
				continue;
			}
			if (left < timeout)
				timeout = left;
		}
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
