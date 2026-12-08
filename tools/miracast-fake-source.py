#!/usr/bin/env python3
"""A fake Miracast source, to test nebula-miracast without Wi-Fi Direct.

    miracast-fake-source.py PORT

It waits for the sink on 127.0.0.1:PORT and goes through the WFD RTSP
exchange (M1-M7, a key-frame request, a keep-alive, TEARDOWN), checking each
answer of the sink, and streams a test picture as RTP/MPEG-TS to port 1028
(needs ffmpeg). The sink: NEBULA_MIRACAST_SOURCE=127.0.0.1:PORT
nebula-miracast, then "start" on its socket (on a PC, in `unshare -rm` with a
tmpfs on /run).
"""
import re, socket, subprocess, sys, time

port = int(sys.argv[1])
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", port)); srv.listen(1)
c, _ = srv.accept(); c.settimeout(10)
buf = b""
def msg():
    global buf
    while b"\r\n\r\n" not in buf:
        buf += c.recv(4096)
    h, buf = buf.split(b"\r\n\r\n", 1)
    h = h.decode(); m = re.search(r"Content-Length: (\d+)", h, re.I)
    n = int(m.group(1)) if m else 0
    while len(buf) < n:
        buf += c.recv(4096)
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
ff = subprocess.Popen(["ffmpeg", "-loglevel", "quiet", "-re", "-f", "lavfi", "-i", "testsrc=size=1280x720:rate=30",
    "-f", "lavfi", "-i", "sine", "-c:v", "libx264", "-preset", "ultrafast", "-g", "60", "-c:a", "aac",
    "-f", "rtp_mpegts", "rtp://127.0.0.1:1028"])
h, b = msg(); assert h.startswith("SET_PARAMETER") and "wfd_idr_request" in b; resp(h)
req("GET_PARAMETER rtsp://localhost/wfd1.0", extra="Session: 6B8B4567\r\n")  # keep-alive
h, _ = msg(); assert "200 OK" in h
time.sleep(3)
req("SET_PARAMETER rtsp://localhost/wfd1.0", "wfd_trigger_method: TEARDOWN\r\n")
h, _ = msg(); assert "200 OK" in h
h, _ = msg(); assert h.startswith("TEARDOWN"); resp(h)
ff.kill(); print("SOURCE: all steps passed")
