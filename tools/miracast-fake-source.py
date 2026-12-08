#!/usr/bin/env python3
"""A fake Miracast source, to test nebula-miracast without Wi-Fi Direct.

    miracast-fake-source.py PORT [--bind ADDR] [--dest HOST] [--seconds N] [--size WxH]

It waits for the sink on 127.0.0.1:PORT and goes through the WFD RTSP
exchange (M1-M7, a key-frame request, a keep-alive, TEARDOWN), checking each
answer of the sink, and streams a test picture as RTP/MPEG-TS to port 1028
(needs ffmpeg) at HOST (default 127.0.0.1) for N seconds (default 3), then
tears the session down. The sink: NEBULA_MIRACAST_SOURCE=127.0.0.1:PORT
nebula-miracast, then "start" on its socket (on a PC, in `unshare -rm` with a
tmpfs on /run).
"""
import argparse, re, signal, socket, subprocess, sys, time

signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # so atexit stops the stream

ap = argparse.ArgumentParser()
ap.add_argument("port", type=int)
ap.add_argument("--dest", default="127.0.0.1", help="where the stream goes; 'peer': the sink that connected")
ap.add_argument("--seconds", type=float, default=3)
ap.add_argument("--size", default="1280x720")
ap.add_argument("--bind", default="127.0.0.1", help="address to wait for the sink on")
ap.add_argument("--file", help="stream this MPEG-TS (as recorded from a real source) instead of test bars")
ap.add_argument("--clock", action="store_true",
                help="for latency: the picture shows its time since the first packet left, and "
                     "that moment is printed (SOURCE: first packet at EPOCH)")
args = ap.parse_args()
port = args.port
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind((args.bind, port)); srv.listen(1)
c, (peer, _) = srv.accept(); c.settimeout(10)
if args.dest == "peer":
    args.dest = peer
print("SOURCE: sink connected from", peer, flush=True)
buf = b""
def recv():
    d = c.recv(4096)
    if not d:  # the sink hung up
        print("SOURCE: the sink closed the connection", flush=True)
        sys.exit(0)
    return d
def msg():
    global buf
    while b"\r\n\r\n" not in buf:
        buf += recv()
    h, buf = buf.split(b"\r\n\r\n", 1)
    h = h.decode(); m = re.search(r"Content-Length: (\d+)", h, re.I)
    n = int(m.group(1)) if m else 0
    while len(buf) < n:
        buf += recv()
    b, buf = buf[:n].decode(), buf[n:]
    print("<<", h.replace("\r\n", " | "), "||", b.replace("\r\n", " | ")); return h, b
seq = 0
def req(first, body="", extra=""):
    global seq; seq += 1
    m = f"{first} RTSP/1.0\r\nCSeq: {seq}\r\n{extra}"
    if body: m += f"Content-Type: text/parameters\r\nContent-Length: {len(body)}\r\n"
    c.sendall((m + "\r\n" + body).encode())
def resp(h, extra=""):
    s = re.search(r"CSeq: (\d+)", h).group(1)
    c.sendall(f"RTSP/1.0 200 OK\r\nCSeq: {s}\r\n{extra}\r\n".encode())

req("OPTIONS *", extra="Require: org.wfa.wfd1.0\r\n")
h, _ = msg(); assert "200 OK" in h and "org.wfa.wfd1.0" in h       # M1
h, _ = msg(); assert h.startswith("OPTIONS"); resp(h, "Public: org.wfa.wfd1.0, SETUP, TEARDOWN, PLAY, PAUSE, GET_PARAMETER, SET_PARAMETER\r\n")
req("GET_PARAMETER rtsp://localhost/wfd1.0", "wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nmicrosoft_cursor\r\nwfd_uibc_capability\r\n")
h, b = msg(); assert "wfd_client_rtp_ports: RTP/AVP/UDP;unicast 1028 0 mode=play" in b and "microsoft_cursor: none" in b
req("SET_PARAMETER rtsp://localhost/wfd1.0", "wfd_video_formats: 00 00 02 10 00000020 00000000 00000000 00 0000 0000 00 none none\r\nwfd_audio_codecs: AAC 00000001 00\r\nwfd_presentation_URL: rtsp://127.0.0.1/wfd1.0/streamid=0 none\r\nwfd_client_rtp_ports: RTP/AVP/UDP;unicast 1028 0 mode=play\r\n")
h, _ = msg(); assert "200 OK" in h                                     # M4
req("SET_PARAMETER rtsp://localhost/wfd1.0", "wfd_trigger_method: SETUP\r\n")
h, _ = msg(); assert "200 OK" in h                                     # M5
h, _ = msg(); assert h.startswith("SETUP rtsp://127.0.0.1/wfd1.0/streamid=0") and "client_port=1028" in h
resp(h, "Session: 6B8B4567;timeout=30\r\nTransport: RTP/AVP/UDP;unicast;client_port=1028;server_port=5000\r\n")
h, _ = msg(); assert h.startswith("PLAY") and "Session: 6B8B4567" in h; resp(h, "Session: 6B8B4567\r\n")
import atexit, threading
rtp_dest = f"rtp://{args.dest}:1028"
if args.clock:  # through a relay here, to note when the first packet goes
    relay_in = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); relay_in.bind(("127.0.0.1", 0))
    relay_in.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)  # key frames come in bursts
    relay_out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    def relay():
        first = True
        while True:
            b = relay_in.recv(65536)
            relay_out.sendto(b, (args.dest, 1028))
            if first:
                print("SOURCE: first packet at %.3f" % time.time(), flush=True); first = False
    threading.Thread(target=relay, daemon=True).start()
    rtp_dest = f"rtp://127.0.0.1:{relay_in.getsockname()[1]}"
clock_vf = ["-vf", "drawtext=fontfile=/usr/share/fonts/google-noto/NotoSansMono-Regular.ttf:"
            "text='%{pts\\:hms}':fontsize=140:fontcolor=white:box=1:boxcolor=black:x=40:y=40"] if args.clock else []
if args.file:  # a recording, as it was (key-frame requests can't be answered)
    ff = subprocess.Popen(["ffmpeg", "-loglevel", "quiet", "-re", "-i", args.file, "-map", "0", "-c", "copy",
        "-f", "rtp_mpegts", rtp_dest])
else:
    ff = subprocess.Popen(["ffmpeg", "-loglevel", "quiet", "-re", "-f", "lavfi", "-i", f"testsrc2=size={args.size}:rate=30",
        "-f", "lavfi", "-i", "sine", "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-g", "60",
        # SPS/PPS with every key frame, as real sources send them: a player joining
        # mid-stream needs them
        "-x264-params", "repeat-headers=1",
        *clock_vf, "-c:a", "aac",
        # audio as real sources send it: each frame in its own PES, alongside the video
        # (ffmpeg's defaults bunch it into ~0.3 s behind, and a player waits for it)
        "-pes_payload_size", "0", "-muxdelay", "0", "-muxpreload", "0",
        "-f", "rtp_mpegts", rtp_dest])
atexit.register(ff.kill)  # never leave a stream running
# streaming: answer the sink (key-frame requests), keep-alives every 10 s
idr = 0
end = time.time() + args.seconds
next_ka = time.time() + 10
c.settimeout(0.5)
while time.time() < end:
    try:
        h, b = msg()
    except socket.timeout:
        h = None
    if h and h.startswith("SET_PARAMETER") and "wfd_idr_request" in b:
        idr += 1; resp(h)
    elif h and h.startswith("RTSP/1.0"):
        assert "200 OK" in h, h
    elif h:
        resp(h)
    if time.time() > next_ka:
        req("GET_PARAMETER rtsp://localhost/wfd1.0", extra="Session: 6B8B4567\r\n"); next_ka = time.time() + 10
assert idr >= 1, "the sink never asked for a key frame"
c.settimeout(10)
req("SET_PARAMETER rtsp://localhost/wfd1.0", "wfd_trigger_method: TEARDOWN\r\n")
while True:
    h, _ = msg()
    if h.startswith("TEARDOWN"):
        resp(h); break
ff.kill(); print(f"SOURCE: all steps passed ({idr} key-frame requests)")
