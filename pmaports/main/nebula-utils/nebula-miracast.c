// SPDX-License-Identifier: MIT
/*
 * nebula-miracast: the projector as a Miracast (Wi-Fi Display) sink.
 *
 * A phone or computer finds the projector by Wi-Fi Direct and pairs with a
 * push of a button (Windows: Win+K; Android: Cast / Smart View / Screen
 * mirroring).  This daemon does the network half, as root:
 *
 *   - Wi-Fi Direct through the wpa_supplicant NetworkManager runs, on its
 *     control socket: the projector is advertised as a display (WFD sink,
 *     RTSP port 7236) while someone is waiting for a connection, and push
 *     button pairing is accepted, the projector preferring to be the client
 *     (the source becomes group owner and gives out the addresses);
 *   - the addresses: from the group owner (IP in EAPOL, or DHCP with busybox
 *     udhcpc), or, when the projector does end up group owner, handed out by
 *     wpa_supplicant and busybox udhcpd;
 *   - NetworkManager is kept off the groups: it would remove each one the
 *     moment it starts (1.52: its GroupStarted handler wraps the new
 *     interface, nothing keeps the wrapper, and disposing it calls
 *     wpa_supplicant's RemoveInterface).  nebula-utils ships a D-Bus policy
 *     denying RemoveInterface, and leaves p2p-* unmanaged.  Pairing through
 *     NetworkManager instead works, but its Connect always asks to be group
 *     owner, starts a second negotiation alongside the source's, and puts
 *     the group on the projector's channel, not the source's;
 *   - the WFD session: RTSP to the source (M1 to M7), stating what the
 *     projector decodes in hardware (H.264 up to 1080p60, AAC), answering
 *     keep-alives and asking for key frames.
 *
 * The picture comes as MPEG-TS in RTP (the WFD stream format) to UDP port
 * 1028.  The daemon takes the RTP headers off and passes the MPEG-TS on to
 * 127.0.0.1:1029, where the session plays it (couchfin, with mpv on
 * udp://127.0.0.1:1029: mpv can't play RTP without an SDP description, and
 * reads RTP packets as damaged MPEG-TS).  The session talks to the daemon on
 * a Unix socket, one line per message:
 *
 *   session → daemon:  start [NAME]    wait for a source, advertised as NAME
 *                      idr             ask the source for a key frame
 *                      stop            end everything (closing the socket too)
 *   daemon → session:  listening NAME  ready, advertised as NAME
 *                      connecting PEER a source is pairing
 *                      play PORT PEER  the stream comes to UDP PORT
 *                      ended REASON    the source left; listening again
 *                      error TEXT      something failed; listening again
 *
 * Wi-Fi Direct is only active between start and stop.  Invoked by udhcpc as
 * its script (deconfig/bound/renew/...), it sets the address it was given.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SOCK		"/run/nebula-miracast.sock"
#define RUNDIR		"/run/nebula-miracast"
#define WPA_DIR		"/run/wpa_supplicant"
#define SOURCE_IP	RUNDIR "/source-ip"
#define RTP_PORT	1028	/* from the source: MPEG-TS in RTP */
#define TS_PORT		1029	/* to the player, on 127.0.0.1: MPEG-TS */
#define RTSP_PORT	7236
#define GO_IP		"192.168.49.1"
/* WFD device information: primary sink, available for a session, RTSP port
 * 7236, 50 Mb/s */
#define WFD_DEV_INFO	"000600111c440032"
#define DEFAULT_NAME	"Nebula Capsule"

/* Formats offered (WFD 1.0 wfd_video_formats): native 1280x720p60 (CEA
 * index 6), H.264 Constrained High profile at level 4.2, CEA modes 0-16
 * (640x480 up to 1920x1080p60), no VESA or handheld modes. */
#define VIDEO_FORMATS	"30 00 02 10 0001ffff 00000000 00000000 00 0000 0000 00 none none"
#define AUDIO_CODECS	"AAC 00000001 00"

static void logmsg(const char *fmt, ...)
{
	time_t t = time(NULL);
	char ts[16];
	va_list ap;

	strftime(ts, sizeof(ts), "%H:%M:%S ", localtime(&t));
	fputs(ts, stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Runs a program, waits for it; returns its exit status (or -1). */
static int run(char *const argv[])
{
	pid_t pid = fork();
	int st;

	if (pid < 0)
		return -1;
	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);

		dup2(null, 0);
		dup2(null, 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Whether the system suspended since the last call: the kernel counts
 * suspends (test suspends too, which leave the clocks running). */
static int resumed(void)
{
	static long last = -1;
	long n = -1;
	FILE *f = fopen("/sys/power/suspend_stats/success", "r");
	int r;

	if (f) {
		if (fscanf(f, "%ld", &n) != 1)
			n = -1;
		fclose(f);
	}
	r = last >= 0 && n > last;
	last = n;
	return r;
}

/* Restarts the P2P device after a suspend.  The Wi-Fi chip can't wake
 * the SoC (no WoWLAN), so cfg80211 stops every interface on suspend,
 * the P2P device too; wlan0 comes back, but nothing restarts the P2P
 * device: wpa_supplicant's listens then fail with "Network is down"
 * and the projector can't be found until wpa_supplicant restarts. */
static void restart_p2p_device(void)
{
	FILE *f = popen("iw dev 2>/dev/null", "r");
	char line[160], wdev[24] = "";

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char w[24];

		if (sscanf(line, " wdev %23s", w) == 1)
			snprintf(wdev, sizeof(wdev), "%s", w);
		else if (strstr(line, "type P2P-device") && wdev[0])
			break;
		else if (strstr(line, "type "))
			wdev[0] = 0;
	}
	pclose(f);
	if (wdev[0]) {
		char *argv[] = { "iw", "wdev", wdev, "p2p", "start", NULL };

		logmsg("resumed: starting the P2P device (wdev %s): %s", wdev,
		       run(argv) == 0 ? "ok" : "already running or failed");
	}
}

static pid_t spawn(char *const argv[])
{
	pid_t pid = fork();

	if (pid == 0) {
		int null = open("/dev/null", O_RDWR);

		dup2(null, 0);
		dup2(null, 1);
		setsid();
		execvp(argv[0], argv);
		_exit(127);
	}
	return pid;
}

static void stop_child(pid_t *pid)
{
	if (*pid > 0) {
		kill(*pid, SIGTERM);
		waitpid(*pid, NULL, 0);
	}
	*pid = 0;
}

/* ---- udhcpc script mode ------------------------------------------------ */

static int dhcp_script(const char *event)
{
	const char *ifc = getenv("interface"), *ip = getenv("ip"), *mask = getenv("mask");
	const char *server = getenv("serverid"), *router = getenv("router");

	if (!ifc)
		return 1;
	if (!strcmp(event, "deconfig")) {
		char *flush[] = { "ip", "-4", "addr", "flush", "dev", (char *)ifc, NULL };

		run(flush);
		return 0;
	}
	if (strcmp(event, "bound") && strcmp(event, "renew"))
		return 0;
	if (!ip)
		return 1;

	char addr[64];
	char *add[] = { "ip", "addr", "replace", addr, "dev", (char *)ifc, NULL };

	snprintf(addr, sizeof(addr), "%s/%s", ip, mask ? mask : "24");
	if (run(add))
		return 1;
	/* no routes: the session's traffic stays on its own subnet, and the
	 * projector's other network keeps the default route */
	FILE *f = fopen(SOURCE_IP, "w");

	if (!f)
		return 1;
	/* the group owner (the source) is the DHCP server */
	fprintf(f, "%s\n", server && *server ? server : router ? router : "");
	fclose(f);
	return 0;
}

/* ---- wpa_supplicant control socket ------------------------------------ */

static char wpa_if[64];
static int cmd_fd = -1, ev_fd = -1;

static int wpa_socket(const char *tag)
{
	struct sockaddr_un local = { .sun_family = AF_UNIX }, dest = { .sun_family = AF_UNIX };
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);

	if (fd < 0)
		return -1;
	snprintf(local.sun_path, sizeof(local.sun_path), RUNDIR "/wpa-%s", tag);
	unlink(local.sun_path);
	snprintf(dest.sun_path, sizeof(dest.sun_path), WPA_DIR "/%s", wpa_if);
	if (bind(fd, (void *)&local, sizeof(local)) || connect(fd, (void *)&dest, sizeof(dest))) {
		close(fd);
		return -1;
	}
	return fd;
}

/* The control interface that has Wi-Fi Direct: the P2P device of the Wi-Fi
 * interface if the driver has one, else the Wi-Fi interface itself. */
static int find_wpa_if(void)
{
	DIR *d = opendir(WPA_DIR);
	struct dirent *e;
	char wl[64] = "";

	wpa_if[0] = 0;
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (!strncmp(e->d_name, "p2p-dev-", 8))
			snprintf(wpa_if, sizeof(wpa_if), "%.63s", e->d_name);
		else if (!strncmp(e->d_name, "wl", 2) && !wl[0])
			snprintf(wl, sizeof(wl), "%.63s", e->d_name);
	}
	closedir(d);
	if (!wpa_if[0])
		snprintf(wpa_if, sizeof(wpa_if), "%s", wl);
	return wpa_if[0] ? 0 : -1;
}

/* Sends a command; the reply (NUL-terminated) in reply. -1 on failure. */
static int wpa(const char *cmd, char *reply, size_t n)
{
	char dummy[64];
	struct pollfd p = { .fd = cmd_fd, .events = POLLIN };
	ssize_t r;

	if (!reply)
		reply = dummy, n = sizeof(dummy);
	reply[0] = 0;
	if (cmd_fd < 0 || send(cmd_fd, cmd, strlen(cmd), 0) < 0)
		return -1;
	if (poll(&p, 1, 5000) <= 0)
		return -1;
	r = recv(cmd_fd, reply, n - 1, 0);
	if (r < 0)
		return -1;
	reply[r] = 0;
	if (!strncmp(reply, "FAIL", 4) || !strncmp(reply, "UNKNOWN", 7)) {
		logmsg("wpa: %s -> %.*s", cmd, (int)strcspn(reply, "\n"), reply);
		return -1;
	}
	return 0;
}

static int wpaf(const char *fmt, ...)
{
	char cmd[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(cmd, sizeof(cmd), fmt, ap);
	va_end(ap);
	return wpa(cmd, NULL, 0);
}

static void wpa_close(void)
{
	if (ev_fd >= 0) {
		send(ev_fd, "DETACH", 6, 0);
		close(ev_fd);
	}
	if (cmd_fd >= 0)
		close(cmd_fd);
	ev_fd = cmd_fd = -1;
	unlink(RUNDIR "/wpa-cmd");
	unlink(RUNDIR "/wpa-ev");
}

static int wpa_open(void)
{
	char r[16];

	wpa_close();
	if (find_wpa_if())
		return -1;
	cmd_fd = wpa_socket("cmd");
	ev_fd = wpa_socket("ev");
	if (cmd_fd < 0 || ev_fd < 0)
		goto fail;
	if (send(ev_fd, "ATTACH", 6, 0) < 0)
		goto fail;
	struct pollfd p = { .fd = ev_fd, .events = POLLIN };
	if (poll(&p, 1, 3000) <= 0 || recv(ev_fd, r, sizeof(r), 0) < 2 || strncmp(r, "OK", 2))
		goto fail;
	return 0;
fail:
	wpa_close();
	return -1;
}

/* Value of key=VALUE or key='VALUE' in an event line. */
static void field(const char *line, const char *key, char *out, size_t n)
{
	char pat[64];
	const char *p;
	size_t len;

	out[0] = 0;
	snprintf(pat, sizeof(pat), " %s=", key);
	p = strstr(line, pat);
	if (!p)
		return;
	p += strlen(pat);
	if (*p == '\'' || *p == '"') {
		char q = *p++;
		len = strchr(p, q) ? (size_t)(strchr(p, q) - p) : strlen(p);
	} else {
		len = strcspn(p, " \n");
	}
	if (len >= n)
		len = n - 1;
	memcpy(out, p, len);
	out[len] = 0;
}

/* nth (0-based) space-separated word */
static void word(const char *line, int nth, char *out, size_t n)
{
	const char *p = line;
	size_t len;

	out[0] = 0;
	for (int i = 0; i < nth && p; i++) {
		p = strchr(p, ' ');
		if (p)
			p++;
	}
	if (!p)
		return;
	len = strcspn(p, " \n");
	if (len >= n)
		len = n - 1;
	memcpy(out, p, len);
	out[len] = 0;
}

/* ---- state ------------------------------------------------------------ */

enum state { IDLE, LISTEN, PAIRING, ADDRESSING, RTSP, PLAYING };

static enum state st = IDLE;
static char self_exe[256] = "/usr/bin/nebula-miracast";	/* udhcpc's script */
static int client = -1;			/* the session */
static char name[64] = DEFAULT_NAME;
static char peer[18], peer_name[64];	/* the source's P2P device address */
static char group_if[32];
static int group_go;
static pid_t dhcp_pid;
static char source_ip[64];
static int source_port = RTSP_PORT;
static double deadline, listen_refresh, idr_at;
/* pairing: when to switch between waiting for the source and calling it */
static double pair_switch, resume_check;
static int pair_calling;

static int rtsp_fd = -1, rtsp_tries;
static int rtp_fd = -1, ts_fd = -1;	/* the stream: in, and out to the player */
static unsigned long rtp_packets, rtp_lost, rtp_late, rtp_reordered;

/* Packets back in RTP order.  brcmfmac hands up a burst of received frames
 * out of order (twenty places apart, measured), losing none; passed on as
 * they came, the decoder took the jumble for damage: smeared pictures until
 * the next key frame (which some sources send only when asked), broken
 * sound.  A packet waits here until the ones before it came, at most
 * rb_hold; a gap still open then is a loss.  How long the driver keeps a
 * packet varies: in a burst (a key frame: hundreds of packets at once) one
 * can come 100-250 ms after its successors (measured).  Waiting long costs
 * nothing unless a packet really is lost, which is rare; a damaged key frame
 * (the first above all) costs seconds of garbled picture.  A packet given
 * up on that still comes lengthens the wait further. */
#define RB 1024
#define RB_HOLD_MIN 0.3
#define RB_HOLD_MAX 0.6
static double rb_hold = RB_HOLD_MIN, rb_skip_at, rb_late_max;
static unsigned char rb_data[RB][1500];
static unsigned short rb_len[RB];
static unsigned char rb_used[RB];
static int rb_next = -1, rb_count;
static double rb_since, idr_lost_at;

/* Until the first H.264 SPS (a key frame starts), nothing goes to the player:
 * then the latest PAT and PMT, the video PES the SPS is in, and from there
 * everything.  The player starts on a decodable picture at once, instead of
 * probing seconds of stream, which it would then play seconds late.  If the
 * player isn't listening yet (the send is refused: it takes a moment to
 * start), that key frame went nowhere: waiting again, and asking the source
 * for another.  Without it, the hardware decoder would be fed pictures that
 * refer to one it never had: a garbled (red) screen until the source's next
 * key frame, which some send only when asked. */
#define TS 188
static int ts_live;
static double ts_since, ts_idr_at;
static unsigned char ts_pat[TS], ts_pmt[TS], ts_pend[256 * TS];
static int ts_have_pat, ts_have_pmt, ts_pmt_pid = -1, ts_video_pid = -1;
static size_t ts_npend;
static unsigned ts_carry;	/* the last bytes of video payload, for start codes across packets */
static char rbuf[16384];
static size_t rlen;
static int cseq = 1, setup_cseq, play_cseq;
static char url[256], session[128];

static void stream_close(void);

static void say(const char *fmt, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(line) - 2)
		n = sizeof(line) - 2;
	logmsg("-> %s", line);
	line[n++] = '\n';
	if (client >= 0 && write(client, line, n) < 0) {
		close(client);
		client = -1;
	}
}

static void rtsp_send(const char *fmt, ...)
{
	char msg[2048];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (rtsp_fd >= 0 && n > 0 && n < (int)sizeof(msg))
		(void)!write(rtsp_fd, msg, n);
}

static void request_idr(void)
{
	static const char body[] = "wfd_idr_request\r\n";

	if (st != PLAYING)
		return;
	rtsp_send("SET_PARAMETER rtsp://localhost/wfd1.0 RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n"
		  "Content-Type: text/parameters\r\nContent-Length: %zu\r\n\r\n%s",
		  ++cseq, session, sizeof(body) - 1, body);
}

/* Ends the session with the source, if any; listens again if wanted. */
static void end_session(const char *reason, int relisten)
{
	if (rtsp_fd >= 0) {
		if (st == PLAYING && url[0])
			rtsp_send("TEARDOWN %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n", url, ++cseq, session);
		close(rtsp_fd);
		rtsp_fd = -1;
	}
	stream_close();
	stop_child(&dhcp_pid);
	if (group_if[0]) {
		wpaf("P2P_GROUP_REMOVE %s", group_if);
		group_if[0] = 0;
	}
	if (st != IDLE && st != LISTEN && reason)
		say("%s", reason);
	rlen = 0, url[0] = session[0] = source_ip[0] = peer[0] = peer_name[0] = 0;
	rtsp_tries = 0;
	setup_cseq = play_cseq = 0, idr_at = 0, deadline = 0;
	pair_switch = 0, pair_calling = 0;
	unlink(SOURCE_IP);
	st = relisten ? LISTEN : IDLE;
	if (relisten) {
		wpaf("P2P_LISTEN");
		listen_refresh = now() + 60;
	}
}

/* A group left from an earlier session (the daemon restarted).  Through
 * wpa_supplicant only: deleting brcmfmac's group interface directly (iw dev
 * ... del) once hung the chip's SDIO link until the driver was reloaded. */
static void drop_stale_groups(void)
{
	DIR *d = opendir("/sys/class/net");
	struct dirent *e;

	if (!d)
		return;
	while ((e = readdir(d)))
		if (!strncmp(e->d_name, "p2p-", 4) && strncmp(e->d_name, "p2p-dev-", 8)) {
			logmsg("removing the stale group %s", e->d_name);
			wpaf("P2P_GROUP_REMOVE %s", e->d_name);
		}
	closedir(d);
}

static int start_listening(void)
{
	char cmd[128];

	if (wpa_open()) {
		say("error Wi-Fi Direct isn't available (no wpa_supplicant control socket)");
		return -1;
	}
	drop_stale_groups();
	snprintf(cmd, sizeof(cmd), "SET device_name %s", name);
	if (wpa("P2P_SET disabled 0", NULL, 0) < 0 && wpa("P2P_FLUSH", NULL, 0) < 0) {
		say("error This Wi-Fi doesn't do Wi-Fi Direct");
		wpa_close();
		return -1;
	}
	wpa(cmd, NULL, 0);
	wpaf("SET device_type 7-0050F204-1");	/* Displays: television */
	wpaf("SET config_methods virtual_push_button");
	wpaf("SET persistent_reconnect 0");
	wpaf("SET p2p_go_intent 0");
	/* as group owner, 2.4 GHz: without a CLM blob the firmware's 5 GHz
	 * channels are passive, and a source couldn't join (it can still be on
	 * 5 GHz as the source's client) */
	wpaf("SET p2p_no_go_freq 4900-5900");
	/* if the projector is group owner anyway, it hands out addresses
	 * itself (IP in EAPOL, for sources that do that) */
	wpaf("SET ip_addr_go " GO_IP);
	wpaf("SET ip_addr_mask 255.255.255.0");
	wpaf("SET ip_addr_start 192.168.49.100");
	wpaf("SET ip_addr_end 192.168.49.150");
	if (wpaf("SET wifi_display 1") < 0) {
		say("error wpa_supplicant was built without Wi-Fi Display");
		wpa_close();
		return -1;
	}
	/* device information: primary sink, available for a session, RTSP
	 * port 7236, 50 Mb/s */
	wpaf("WFD_SUBELEM_SET 0 " WFD_DEV_INFO);
	if (wpaf("P2P_LISTEN") < 0) {
		say("error Wi-Fi Direct couldn't start listening");
		wpa_close();
		return -1;
	}
	st = LISTEN;
	listen_refresh = now() + 60;
	say("listening %s", name);
	return 0;
}

static void stop_all(void)
{
	end_session(NULL, 0);
	if (cmd_fd >= 0) {
		wpaf("P2P_STOP_FIND");
		wpaf("SET wifi_display 0");
	}
	wpa_close();
	st = IDLE;
}

/* ---- RTSP (WFD session management) ------------------------------------ */

/* The stream's sockets, before SETUP so no early packet is lost. */
static void stream_open(void)
{
	struct sockaddr_in in = { .sin_family = AF_INET, .sin_port = htons(RTP_PORT) };
	struct sockaddr_in out = { .sin_family = AF_INET, .sin_port = htons(TS_PORT),
				   .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int one = 1, rcvbuf = 2 << 20;

	if (rtp_fd >= 0)
		return;
	rtp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	ts_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	setsockopt(rtp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(rtp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	if (rtp_fd < 0 || ts_fd < 0 || bind(rtp_fd, (void *)&in, sizeof(in)) ||
	    connect(ts_fd, (void *)&out, sizeof(out)))
		logmsg("stream: sockets: %s", strerror(errno));
	rtp_packets = rtp_lost = rtp_late = rtp_reordered = 0;
	memset(rb_used, 0, sizeof(rb_used)), rb_next = -1, rb_count = 0, rb_since = 0;
	rb_hold = RB_HOLD_MIN, rb_skip_at = 0, rb_late_max = 0;
	ts_live = ts_have_pat = ts_have_pmt = 0, ts_npend = 0, ts_carry = 0;
	ts_pmt_pid = ts_video_pid = -1;
	ts_since = now(), ts_idr_at = 0;
}

static void stream_close(void)
{
	if (rtp_fd >= 0)
		close(rtp_fd);
	if (ts_fd >= 0)
		close(ts_fd);
	rtp_fd = ts_fd = -1;
	if (rtp_packets)
		logmsg("stream: %lu RTP packets: %lu out of order, %lu lost, %lu too late "
		       "(by up to %.0f ms); waiting at most %.0f ms", rtp_packets, rtp_reordered,
		       rtp_lost, rtp_late, rb_late_max * 1000, rb_hold * 1000);
	rtp_packets = 0;
}

/* Back to waiting for a key frame: the player wasn't there for this one. */
static void ts_regate(void)
{
	if (ts_live)
		logmsg("stream: the player isn't listening yet; waiting for a key frame");
	ts_live = ts_have_pat = ts_have_pmt = 0, ts_npend = 0, ts_carry = 0;
	ts_since = now();
}

/* -1 if the player isn't listening (an earlier datagram was refused). */
static int ts_put(const unsigned char *b, size_t n)
{
	if (send(ts_fd, b, n, 0) < 0 && errno == ECONNREFUSED)
		return -1;
	return 0;
}

static int ts_send(const unsigned char *b, size_t n)
{
	while (n) {	/* seven packets to a datagram, as they came */
		size_t k = n > 7 * TS ? 7 * TS : n;

		if (ts_put(b, k))
			return -1;
		b += k, n -= k;
	}
	return 0;
}

/* A section's start in a TS packet with payload_unit_start: after the
 * pointer field.  NULL if there's none. */
static const unsigned char *ts_section(const unsigned char *p, size_t off)
{
	if (off >= TS || off + 1 + p[off] + 12 > TS)
		return NULL;
	return p + off + 1 + p[off];
}

/* One TS packet while waiting for the first key frame; 1 once it's live. */
static int ts_gate(const unsigned char *p)
{
	int pid = (p[1] & 0x1f) << 8 | p[2], pusi = p[1] & 0x40, afc = p[3] >> 4 & 3;
	size_t off = 4, i;
	const unsigned char *sec;

	if (p[0] != 0x47 || !(afc & 1))
		return 0;
	if (afc & 2)
		off += 1 + p[4];
	if (pid == 0 && pusi && (sec = ts_section(p, off)) && sec[0] == 0) {
		/* PAT: the first program's PMT */
		memcpy(ts_pat, p, TS), ts_have_pat = 1;
		ts_pmt_pid = (sec[10] & 0x1f) << 8 | sec[11];
	} else if (pid == ts_pmt_pid && pusi && (sec = ts_section(p, off)) && sec[0] == 2) {
		/* PMT: the H.264 stream (type 0x1b) */
		size_t len = (sec[1] & 0x0f) << 8 | sec[2], pil = (sec[10] & 0x0f) << 8 | sec[11];
		const unsigned char *e = sec + 3 + len - 4, *q = sec + 12 + pil;

		memcpy(ts_pmt, p, TS), ts_have_pmt = 1;
		for (; q + 5 <= e && q + 5 <= p + TS; q += 5 + ((q[3] & 0x0f) << 8 | q[4]))
			if (q[0] == 0x1b)
				ts_video_pid = (q[1] & 0x1f) << 8 | q[2];
	} else if (pid == ts_video_pid && ts_have_pat && ts_have_pmt) {
		if (pusi)
			ts_npend = 0, ts_carry = 0;	/* a new PES */
		if (ts_npend < sizeof(ts_pend) / TS)
			memcpy(ts_pend + ts_npend++ * TS, p, TS);
		for (i = off; i < TS; i++) {	/* 00 00 01, then NAL type 7 */
			if ((ts_carry & 0xffffff) == 0x000001 && (p[i] & 0x1f) == 7) {
				if (ts_send(ts_pat, TS) || ts_send(ts_pmt, TS) ||
				    ts_send(ts_pend, ts_npend * TS))
					return 0;
				logmsg("stream: key frame after %.1f s; playing", now() - ts_since);
				return 1;
			}
			ts_carry = ts_carry << 8 | p[i];
		}
	}
	return 0;
}

/* One RTP payload (MPEG-TS), in order, to the player. */
static void ts_out(const unsigned char *b, size_t n)
{
	size_t k;

	if (ts_live) {
		if (ts_put(b, n))
			ts_regate();
		return;
	}
	for (k = 0; k + TS <= n && !ts_live; k += TS)
		if (ts_gate(b + k)) {
			ts_live = 1;
			k += TS;
			if (k < n && ts_put(b + k, n - k))	/* the rest of this datagram */
				ts_regate();
		}
	if (!ts_live && now() - ts_since > 3 && ts_put(b, n) == 0) {
		logmsg("stream: no key frame in 3 s; passing everything");
		ts_live = 1;
	}
}

/* Sends what's next in order. */
static void rb_flush(void)
{
	int moved = 0;

	while (rb_used[rb_next % RB]) {
		int i = rb_next % RB;

		ts_out(rb_data[i], rb_len[i]);
		rb_used[i] = 0, rb_count--, moved = 1;
		rb_next = (rb_next + 1) & 0xffff;
	}
	if (!rb_count)
		rb_since = 0;
	else if (moved || !rb_since)
		rb_since = now();	/* a gap: from now, the wait for it */
}

/* Gives up on the gap in front: lost.  A key frame repairs the picture
 * sooner than the source's next one would (at most one in two seconds:
 * each is a burst of its own). */
static void rb_skip(void)
{
	while (rb_count && !rb_used[rb_next % RB])
		rtp_lost++, rb_next = (rb_next + 1) & 0xffff;
	rb_since = 0, rb_skip_at = now();
	rb_flush();
	if (ts_live && now() - idr_lost_at > 2) {
		idr_lost_at = now();
		request_idr();
	}
}

static void rtp_in(int seq, const unsigned char *b, size_t n)
{
	int d;

	if (rb_next < 0)
		rb_next = seq;
	d = (seq - rb_next) & 0xffff;
	if (d >= 0x8000) {	/* behind: already given up on, or a duplicate */
		if (d >= 0x10000 - RB && rb_skip_at) {
			/* given up on: it came this long after its gap was */
			double late = now() - rb_skip_at + rb_hold;

			rtp_late++;
			if (late > rb_late_max)
				rb_late_max = late;
			if (rb_hold < RB_HOLD_MAX) {
				rb_hold = late * 1.5 > RB_HOLD_MAX ? RB_HOLD_MAX :
					  late * 1.5 > rb_hold ? late * 1.5 : rb_hold;
				logmsg("stream: a packet %.0f ms late; waiting up to %.0f ms",
				       late * 1000, rb_hold * 1000);
			}
		}
		return;
	}
	if (d)
		rtp_reordered++;
	while (d >= RB) {	/* far ahead: the source skipped, or a long loss */
		if (!rb_count)
			rb_next = (seq - RB + 1) & 0xffff;
		else
			rb_skip();
		d = (seq - rb_next) & 0xffff;
	}
	if (rb_used[seq % RB] || n > sizeof(rb_data[0]))
		return;
	memcpy(rb_data[seq % RB], b, n);
	rb_len[seq % RB] = n, rb_used[seq % RB] = 1, rb_count++;
	rb_flush();
}

/* Called often while packets wait: gaps open too long are losses. */
static void stream_tick(void)
{
	if (rb_count && rb_since && now() - rb_since > rb_hold)
		rb_skip();
	/* waiting for a key frame the player gets: one is asked for every
	 * second (the player's own requests may come before it listens) */
	if (!ts_live && rtp_packets && now() - ts_idr_at > 1) {
		ts_idr_at = now();
		request_idr();
	}
}

/* One RTP packet in, its MPEG-TS payload out (RFC 3550 header, with CSRCs,
 * extension and padding; payload type 33 is MP2T). */
static void stream_read(void)
{
	unsigned char b[2048];

	for (;;) {
		ssize_t n = recv(rtp_fd, b, sizeof(b), 0);
		size_t hdr;

		if (n < 0)
			return;
		if (n < 12 || b[0] >> 6 != 2)
			continue;
		hdr = 12 + 4 * (b[0] & 0x0f);
		if (b[0] & 0x10) {	/* extension */
			if ((size_t)n < hdr + 4)
				continue;
			hdr += 4 + 4 * (b[hdr + 2] << 8 | b[hdr + 3]);
		}
		if (b[0] & 0x20)	/* padding */
			n -= b[n - 1];
		if ((ssize_t)hdr >= n)
			continue;
		rtp_packets++;
		rtp_in(b[2] << 8 | b[3], b + hdr, n - hdr);
	}
}

static void rtsp_connect(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(source_port) };
	int one = 1;

	if (inet_pton(AF_INET, source_ip, &a.sin_addr) != 1) {
		end_session("error No address for the source", 1);
		return;
	}
	if (rtsp_fd >= 0)
		close(rtsp_fd);
	rtsp_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	setsockopt(rtsp_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	struct timeval tv = { 2, 0 };
	setsockopt(rtsp_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	/* at most a second per try, so the loop keeps going */
	int fl = fcntl(rtsp_fd, F_GETFL), err = 0;
	socklen_t el = sizeof(err);
	struct pollfd pw = { .fd = rtsp_fd, .events = POLLOUT };

	fcntl(rtsp_fd, F_SETFL, fl | O_NONBLOCK);
	if (connect(rtsp_fd, (void *)&a, sizeof(a)) && errno != EINPROGRESS)
		err = errno;
	else if (poll(&pw, 1, 1000) != 1)
		err = ETIMEDOUT;
	else
		getsockopt(rtsp_fd, SOL_SOCKET, SO_ERROR, &err, &el);
	fcntl(rtsp_fd, F_SETFL, fl);
	if (!err) {
		logmsg("rtsp: connected to %s:%d", source_ip, source_port);
		stream_open();
		st = RTSP;
		rlen = 0;
		deadline = now() + 20;	/* M1 to M7 */
		return;
	}
	close(rtsp_fd);
	rtsp_fd = -1;
	if (rtsp_tries++ % 10 == 0)
		logmsg("rtsp: %s:%d: %s (try %d)", source_ip, source_port, strerror(err), rtsp_tries);
	/* the source's server may not be up yet: try again shortly */
	if (now() > deadline)
		end_session("error The source didn't answer", 1);
}

static const char *header(const char *msg, const char *name_, char *out, size_t n)
{
	size_t len = strlen(name_);

	out[0] = 0;
	for (const char *p = msg; (p = strstr(p, "\r\n")); p += 2) {
		if (!strncasecmp(p + 2, name_, len) && p[2 + len] == ':') {
			const char *v = p + 3 + len;

			while (*v == ' ')
				v++;
			size_t l = strcspn(v, "\r\n");
			if (l >= n)
				l = n - 1;
			memcpy(out, v, l);
			out[l] = 0;
			return out;
		}
		if (p[2] == '\r')
			break;
	}
	return NULL;
}

static void reply_ok(int seq, const char *extra, const char *body)
{
	if (body)
		rtsp_send("RTSP/1.0 200 OK\r\nCSeq: %d\r\n%sContent-Type: text/parameters\r\n"
			  "Content-Length: %zu\r\n\r\n%s", seq, extra ? extra : "", strlen(body), body);
	else
		rtsp_send("RTSP/1.0 200 OK\r\nCSeq: %d\r\n%s\r\n", seq, extra ? extra : "");
}

/* The answer to one parameter of M3 (GET_PARAMETER). */
static void param(const char *p, char *out, size_t n)
{
	const char *v = "none";
	char ports[64];

	if (!strcmp(p, "wfd_video_formats"))
		v = VIDEO_FORMATS;
	else if (!strcmp(p, "wfd_audio_codecs"))
		v = AUDIO_CODECS;
	else if (!strcmp(p, "wfd_client_rtp_ports")) {
		snprintf(ports, sizeof(ports), "RTP/AVP/UDP;unicast %d 0 mode=play", RTP_PORT);
		v = ports;
	} else if (!strcmp(p, "wfd_idr_request_capability"))
		v = "1";
	else if (!strcmp(p, "wfd_connector_type"))
		v = "05";	/* HDMI */
	size_t l = strlen(out);
	snprintf(out + l, n - l, "%s: %s\r\n", p, v);
}

static void handle_request(const char *msg, const char *body)
{
	char method[32], v[256];
	int seq;

	sscanf(msg, "%31s", method);
	seq = header(msg, "CSeq", v, sizeof(v)) ? atoi(v) : 0;
	logmsg("rtsp <- %s (%d)", method, seq);

	if (!strcmp(method, "OPTIONS")) {	/* M1, then our M2 */
		reply_ok(seq, "Public: org.wfa.wfd1.0, SET_PARAMETER, GET_PARAMETER\r\n", NULL);
		rtsp_send("OPTIONS * RTSP/1.0\r\nCSeq: %d\r\nRequire: org.wfa.wfd1.0\r\n\r\n", ++cseq);
	} else if (!strcmp(method, "GET_PARAMETER")) {	/* M3, or a keep-alive */
		char out[2048] = "", p[128];
		const char *b = body;

		while (b && *b) {
			size_t l = strcspn(b, "\r\n");

			if (l && l < sizeof(p)) {
				memcpy(p, b, l);
				p[l] = 0;
				param(p, out, sizeof(out));
			}
			b += l;
			b += strspn(b, "\r\n");
		}
		reply_ok(seq, NULL, out[0] ? out : NULL);
	} else if (!strcmp(method, "SET_PARAMETER")) {	/* M4, M5 */
		const char *u = body ? strstr(body, "wfd_presentation_URL:") : NULL;
		const char *trig = body ? strstr(body, "wfd_trigger_method:") : NULL;

		if (u) {
			sscanf(u + 21, " %255s", url);
			logmsg("rtsp: presentation URL %s", url);
		}
		if (body && strstr(body, "wfd_video_formats:")) {
			const char *f = strstr(body, "wfd_video_formats:");
			logmsg("rtsp: chosen %.*s", (int)strcspn(f, "\r\n"), f);
		}
		reply_ok(seq, NULL, NULL);
		if (trig) {
			trig += 19;
			trig += strspn(trig, " ");
			if (!strncmp(trig, "SETUP", 5)) {
				setup_cseq = ++cseq;
				rtsp_send("SETUP %s RTSP/1.0\r\nCSeq: %d\r\n"
					  "Transport: RTP/AVP/UDP;unicast;client_port=%d\r\n\r\n",
					  url[0] ? url : "rtsp://localhost/wfd1.0/streamid=0", setup_cseq, RTP_PORT);
			} else if (!strncmp(trig, "TEARDOWN", 8)) {
				rtsp_send("TEARDOWN %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n", url, ++cseq, session);
				end_session("ended The source stopped mirroring", 1);
			} else if (!strncmp(trig, "PLAY", 4) && session[0]) {
				play_cseq = ++cseq;
				rtsp_send("PLAY %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n", url, play_cseq, session);
			}
		}
	} else {
		rtsp_send("RTSP/1.0 501 Not Implemented\r\nCSeq: %d\r\n\r\n", seq);
	}
}

static void handle_response(const char *msg)
{
	char v[256];
	int seq = header(msg, "CSeq", v, sizeof(v)) ? atoi(v) : 0;
	int code = atoi(msg + 9);

	logmsg("rtsp <- %d (%d)", code, seq);
	if (seq == setup_cseq && seq) {
		if (code != 200 || !header(msg, "Session", v, sizeof(v))) {
			end_session("error The source refused the stream", 1);
			return;
		}
		v[strcspn(v, ";")] = 0;
		snprintf(session, sizeof(session), "%.127s", v);
		play_cseq = ++cseq;
		rtsp_send("PLAY %s RTSP/1.0\r\nCSeq: %d\r\nSession: %s\r\n\r\n", url, play_cseq, session);
	} else if (seq == play_cseq && seq) {
		if (code != 200) {
			end_session("error The source didn't start the stream", 1);
			return;
		}
		if (st != PLAYING) {
			st = PLAYING;
			deadline = 0;
			say("play %d %s", TS_PORT, peer_name[0] ? peer_name : "Screen");
			/* the player joins mid-stream: a key frame once it's up */
			idr_at = now() + 1.5;
		}
	}
}

static void rtsp_read(void)
{
	ssize_t r = read(rtsp_fd, rbuf + rlen, sizeof(rbuf) - 1 - rlen);

	if (r <= 0) {
		end_session(st == PLAYING ? "ended The source disconnected" : "error The source hung up", 1);
		return;
	}
	rlen += r;
	rbuf[rlen] = 0;
	for (;;) {
		char *end = strstr(rbuf, "\r\n\r\n"), v[32];
		size_t hlen, blen = 0;

		if (!end)
			break;
		hlen = end + 4 - rbuf;
		end[2] = 0;	/* headers end with one \r\n, for header() */
		if (header(rbuf, "Content-Length", v, sizeof(v)))
			blen = atoi(v);
		if (hlen + blen > rlen) {
			end[2] = '\r';
			break;
		}
		char body[4096] = "";
		if (blen && blen < sizeof(body)) {
			memcpy(body, rbuf + hlen, blen);
			body[blen] = 0;
		}
		if (!strncmp(rbuf, "RTSP/", 5))
			handle_response(rbuf);
		else
			handle_request(rbuf, blen ? body : NULL);
		if (rtsp_fd < 0)
			return;
		memmove(rbuf, rbuf + hlen + blen, rlen - hlen - blen);
		rlen -= hlen + blen;
		rbuf[rlen] = 0;
	}
	if (rlen >= sizeof(rbuf) - 1)
		end_session("error The source sent too much", 1);
}

/* ---- Wi-Fi Direct events ---------------------------------------------- */

/* The source's RTSP port and name, from wpa_supplicant's peer table. */
static void peer_info(const char *addr)
{
	char r[4096], v[128];
	const char *p;

	if (!addr[0])
		return;
	snprintf(v, sizeof(v), "P2P_PEER %s", addr);
	if (wpa(v, r, sizeof(r)) < 0)
		return;
	if ((p = strstr(r, "\ndevice_name=")) && !peer_name[0])
		sscanf(p + 13, "%63[^\n]", peer_name);
	/* subelement 0 (device information): 00 0006 info port throughput */
	if ((p = strstr(r, "wfd_subelems=")) && !strncmp(p + 13, "000006", 6)) {
		unsigned port;

		if (sscanf(p + 13 + 10, "%4x", &port) == 1 && port)
			source_port = port;
	}
}

static void group_started(const char *line)
{
	char role[8], ip[64], mask[64], go_ip[64], go_dev[18];

	word(line, 1, group_if, sizeof(group_if));
	word(line, 2, role, sizeof(role));
	field(line, "go_dev_addr", go_dev, sizeof(go_dev));
	field(line, "ip_addr", ip, sizeof(ip));
	field(line, "ip_mask", mask, sizeof(mask));
	field(line, "go_ip_addr", go_ip, sizeof(go_ip));
	group_go = !strcmp(role, "GO");
	logmsg("group %s as %s (go %s)", group_if, role, go_dev);
	if (!group_go && go_dev[0])
		snprintf(peer, sizeof(peer), "%s", go_dev);
	peer_info(peer);
	st = ADDRESSING;
	deadline = now() + 25;

	/* brcmfmac's group interface can be left down: DHCP then fails with
	 * "Network is down" */
	char *up[] = { "ip", "link", "set", group_if, "up", NULL };
	run(up);
	/* and with power saving on (brcmfmac's default), packets wait for the
	 * radio's next wake: a laggier, jerkier picture */
	char *ps[] = { "iw", "dev", group_if, "set", "power_save", "off", NULL };
	run(ps);

	if (!group_go && ip[0] && go_ip[0]) {	/* IP in EAPOL */
		struct in_addr m;
		char addr[80];
		int bits = 24;

		if (inet_pton(AF_INET, mask, &m) == 1)
			bits = __builtin_popcount(m.s_addr);
		snprintf(addr, sizeof(addr), "%s/%d", ip, bits);
		char *add[] = { "ip", "addr", "replace", addr, "dev", group_if, NULL };
		run(add);
		snprintf(source_ip, sizeof(source_ip), "%s", go_ip);
	} else if (!group_go) {
		char *argv[] = { "udhcpc", "-i", group_if, "-f", "-q", "-n", "-t", "10", "-T", "2",
				 "-s", self_exe, NULL };

		unlink(SOURCE_IP);
		dhcp_pid = spawn(argv);
	} else {
		char *add[] = { "ip", "addr", "replace", GO_IP "/24", "dev", group_if, NULL };
		FILE *f = fopen(RUNDIR "/udhcpd.conf", "w");

		run(add);
		if (f) {
			fprintf(f, "interface %s\nstart 192.168.49.10\nend 192.168.49.50\n"
				"max_leases 8\nlease_file " RUNDIR "/leases\nauto_time 1\n"
				"option subnet 255.255.255.0\noption lease 3600\n", group_if);
			fclose(f);
			char *argv[] = { "udhcpd", "-f", RUNDIR "/udhcpd.conf", NULL };
			dhcp_pid = spawn(argv);
		}
	}
	if (source_ip[0])
		rtsp_connect();
}

/* As group owner: the source's address, from the ARP table (it talks to
 * us as soon as it has one) or udhcpd's leases. */
static void find_client_ip(void)
{
	FILE *f = fopen("/proc/net/arp", "r");
	char l[256], ip[64], flags[16], dev[32];

	if (f) {
		while (fgets(l, sizeof(l), f))
			if (sscanf(l, "%63s %*s %15s %*s %*s %31s", ip, flags, dev) == 3 &&
			    !strcmp(dev, group_if) && strcmp(flags, "0x0")) {
				snprintf(source_ip, sizeof(source_ip), "%s", ip);
				break;
			}
		fclose(f);
	}
	if (!source_ip[0] && (f = fopen(RUNDIR "/leases", "rb"))) {
		unsigned char rec[36];

		if (fseek(f, 8, SEEK_SET) == 0 && fread(rec, sizeof(rec), 1, f) == 1)
			inet_ntop(AF_INET, rec + 4, source_ip, sizeof(source_ip));
		fclose(f);
		if (!strcmp(source_ip, "0.0.0.0"))
			source_ip[0] = 0;
	}
	if (source_ip[0])
		logmsg("source at %s", source_ip);
}

static void wpa_event(void)
{
	char buf[4096], *line, addr[18], v[64];
	ssize_t r = recv(ev_fd, buf, sizeof(buf) - 1, 0);

	if (r <= 0)
		return;
	buf[r] = 0;
	line = buf[0] == '<' ? strchr(buf, '>') + 1 : buf;
	if (!strncmp(line, "CTRL-EVENT-SCAN", 15) || !strncmp(line, "CTRL-EVENT-BSS", 14))
		return;
	logmsg("wpa <- %s", line);

	if (!strncmp(line, "P2P-PROV-DISC-PBC-REQ ", 22) && (st == LISTEN || st == PAIRING)) {
		word(line, 1, addr, sizeof(addr));
		field(line, "name", peer_name, sizeof(peer_name));
		snprintf(peer, sizeof(peer), "%s", addr);
		/* the source starts the group negotiation: let it */
		wpaf("P2P_CONNECT %s pbc auth go_intent=0", addr);
		st = PAIRING;
		deadline = now() + 45;
		say("connecting %s", peer_name[0] ? peer_name : addr);
	} else if (!strncmp(line, "P2P-GO-NEG-REQUEST ", 19) && (st == LISTEN || st == PAIRING)) {
		word(line, 1, addr, sizeof(addr));
		field(line, "dev_passwd_id", v, sizeof(v));
		if (strcmp(peer, addr)) {	/* not authorized above */
			snprintf(peer, sizeof(peer), "%s", addr);
			peer_info(addr);
			say("connecting %s", peer_name[0] ? peer_name : addr);
		}
		if (atoi(v) != 4 && v[0]) {
			say("error %s wants a PIN; only push-button pairing is supported",
			    peer_name[0] ? peer_name : "The source");
			peer[0] = peer_name[0] = 0;
			st = LISTEN;
			return;
		}
		/* Authorize the source and stay as we are (listening): it asks
		 * again within a second or two and then gets a yes.  Nothing
		 * more: a P2P_LISTEN here restarts the listen, and brcmfmac then
		 * missed the source's final confirmation about 4 times in 10 (the
		 * source had its group, we never heard; it gave up after 15 s).
		 * A source that doesn't ask again gets a call after 8 s
		 * (P2P_CONNECT without auth).  Calling at once, as before, took
		 * ~31 s against a PC on its home network channel (2026-12-08). */
		wpaf("P2P_CONNECT %s pbc auth go_intent=0", addr);
		st = PAIRING;
		pair_calling = 0;
		pair_switch = now() + 8;
		deadline = now() + 45;
	} else if (!strncmp(line, "P2P-GROUP-STARTED ", 18)) {
		group_started(line);
	} else if (!strncmp(line, "P2P-GROUP-REMOVED ", 18)) {
		word(line, 1, v, sizeof(v));
		if (!strcmp(v, group_if)) {
			group_if[0] = 0;	/* already gone */
			end_session(st == PLAYING ? "ended The source disconnected" : "error The connection dropped", client >= 0);
		}
	} else if (!strncmp(line, "P2P-GO-NEG-FAILURE", 18) ||
		   !strncmp(line, "P2P-GROUP-FORMATION-FAILURE", 27)) {
		if (st == PAIRING)
			end_session("error Pairing failed", 1);
	} else if (!strncmp(line, "AP-STA-CONNECTED ", 17) && group_go) {
		field(line, "ip_addr", v, sizeof(v));
		if (v[0] && !source_ip[0]) {
			snprintf(source_ip, sizeof(source_ip), "%s", v);
			rtsp_connect();
		}
	} else if (!strncmp(line, "CTRL-EVENT-TERMINATING", 22)) {
		end_session(NULL, 0);
		wpa_close();
		st = IDLE;
		say("error Wi-Fi stopped");
	} else if (!strncmp(line, "P2P-LISTEN-ENDED", 16) || !strncmp(line, "P2P-FIND-STOPPED", 16)) {
		if (st == LISTEN)
			listen_refresh = now() + 1;
	}
}

/* ---- the session's socket --------------------------------------------- */

static char cbuf[512];
static size_t clen;

static void client_line(char *l)
{
	logmsg("<- %s", l);
	if (!strncmp(l, "start", 5)) {
		const char *n = l + 5;

		n += strspn(n, " ");
		if (*n)
			snprintf(name, sizeof(name), "%.32s", n);
		/* for tests, and for a source on the projector's own network:
		 * NEBULA_MIRACAST_SOURCE=ADDRESS[:PORT] skips Wi-Fi Direct */
		const char *src = getenv("NEBULA_MIRACAST_SOURCE");

		if (st == IDLE && src) {
			sscanf(src, "%63[^:]:%d", source_ip, &source_port);
			st = ADDRESSING;
			deadline = now() + 20;
			say("listening %s", name);
			rtsp_connect();
		} else if (st == IDLE)
			start_listening();
		else
			say("listening %s", name);
	} else if (!strcmp(l, "idr")) {
		request_idr();
	} else if (!strcmp(l, "stop")) {
		stop_all();
	}
}

static void client_read(void)
{
	ssize_t r = read(client, cbuf + clen, sizeof(cbuf) - 1 - clen);
	char *nl;

	if (r <= 0) {
		close(client);
		client = -1;
		clen = 0;
		stop_all();
		return;
	}
	clen += r;
	cbuf[clen] = 0;
	while ((nl = strchr(cbuf, '\n'))) {
		*nl = 0;
		client_line(cbuf);
		memmove(cbuf, nl + 1, clen - (nl + 1 - cbuf));
		clen -= nl + 1 - cbuf;
		cbuf[clen] = 0;
	}
	if (clen >= sizeof(cbuf) - 1)
		clen = 0;
}

static volatile sig_atomic_t quit;

static void on_signal(int s)
{
	(void)s;
	quit = 1;
}

int main(int argc, char **argv)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	struct group *g;
	int lfd;

	if (argc == 2 && getenv("interface"))	/* run by udhcpc */
		return dhcp_script(argv[1]);
	if (argc > 1) {
		fprintf(stderr, "usage: nebula-miracast (a daemon; see the source)\n");
		return 2;
	}

	{
		ssize_t l = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);

		if (l > 0)
			self_exe[l] = 0;
	}
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	mkdir(RUNDIR, 0755);
	unlink(SOCK);
	lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	snprintf(a.sun_path, sizeof(a.sun_path), SOCK);
	if (lfd < 0 || bind(lfd, (void *)&a, sizeof(a)) || listen(lfd, 2)) {
		perror("nebula-miracast: " SOCK);
		return 1;
	}
	/* the session's user is in group netdev, like for NetworkManager */
	g = getgrnam("netdev");
	if (g && chown(SOCK, 0, g->gr_gid) == 0)
		chmod(SOCK, 0660);

	while (!quit) {
		struct pollfd p[5];
		int n = 0, ip_l = -1, ip_c = -1, ip_e = -1, ip_r = -1, ip_s = -1;
		double t = now();

		p[n] = (struct pollfd){ .fd = lfd, .events = POLLIN }, ip_l = n++;
		if (client >= 0)
			p[n] = (struct pollfd){ .fd = client, .events = POLLIN }, ip_c = n++;
		if (ev_fd >= 0)
			p[n] = (struct pollfd){ .fd = ev_fd, .events = POLLIN }, ip_e = n++;
		if (rtsp_fd >= 0)
			p[n] = (struct pollfd){ .fd = rtsp_fd, .events = POLLIN }, ip_r = n++;
		if (rtp_fd >= 0)
			p[n] = (struct pollfd){ .fd = rtp_fd, .events = POLLIN }, ip_s = n++;
		if (poll(p, n, rb_count ? 10 : 250) < 0 && errno != EINTR)
			break;
		t = now();

		if (ip_l >= 0 && p[ip_l].revents) {
			int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);

			if (c >= 0) {
				if (client >= 0) {	/* a new session replaces the old */
					close(client);
					stop_all();
				}
				client = c;
				clen = 0;
			}
		}
		if (ip_c >= 0 && client >= 0 && p[ip_c].revents)
			client_read();
		if (ip_e >= 0 && ev_fd >= 0 && p[ip_e].revents)
			wpa_event();
		if (ip_r >= 0 && rtsp_fd >= 0 && p[ip_r].revents)
			rtsp_read();
		if (ip_s >= 0 && rtp_fd >= 0 && p[ip_s].revents)
			stream_read();

		/* timers */
		if (dhcp_pid > 0 && !group_go) {
			int ws;

			if (waitpid(dhcp_pid, &ws, WNOHANG) == dhcp_pid) {
				FILE *f = fopen(SOURCE_IP, "r");

				dhcp_pid = 0;
				if (f) {
					if (!fgets(source_ip, sizeof(source_ip), f))
						source_ip[0] = 0;
					source_ip[strcspn(source_ip, "\n")] = 0;
					fclose(f);
				}
				if (source_ip[0])
					rtsp_connect();
				else
					end_session("error No address from the source", 1);
			}
		}
		if (st == ADDRESSING && group_go && !source_ip[0]) {
			find_client_ip();
			if (source_ip[0])
				rtsp_connect();
		} else if (st == ADDRESSING && source_ip[0] && rtsp_fd < 0) {
			rtsp_connect();	/* retry */
		}
		if (deadline && t > deadline && st != PLAYING && st != LISTEN && st != IDLE)
			end_session(st == PAIRING ? "error Pairing timed out" : "error The source didn't start", 1);
		if (st == PAIRING && pair_switch && t > pair_switch && peer[0]) {
			wpaf("P2P_CONNECT %s pbc go_intent=0", peer);
			pair_calling = 1;
			pair_switch = 0;
			logmsg("pairing: the source didn't ask again; calling it");
		}
		if (t > resume_check) {
			resume_check = t + 1;
			if (resumed()) {
				restart_p2p_device();
				if (st == LISTEN)
					listen_refresh = t;	/* listen again now */
			}
		}
		if (st == LISTEN && listen_refresh && t > listen_refresh) {
			wpaf("P2P_LISTEN");
			listen_refresh = t + 60;
		}
		if (idr_at && t > idr_at) {
			idr_at = 0;
			request_idr();
		}
		if (rtp_fd >= 0)
			stream_tick();
	}
	stop_all();
	unlink(SOCK);
	return 0;
}
