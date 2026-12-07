#!/usr/bin/env python3
"""Reference client for the Nebula Capsule II (D2421) SoC <-> MCU/"MV56" UART.

Reimplements the framing used by the stock SDMCMicrocastService
(com.sdmc.microcast.microcastservice) on /dev/ttyS4, 115200 8N1, no flow
control.  See docs/mcu-protocol.md for the protocol write-up and sources.

Frame (on the wire):
    AA | escape( CK | SER[4] | TYPE | CMD[2] | [STATUS] | PARAMS... ) | AA
      CK      = (sum of SER[0..3], TYPE, CMD_hi, CMD_lo, PARAMS...) & 0xFF
                (STATUS and CK itself are not summed)
      SER     = 32-bit serial, big endian
      TYPE    = 0x85 SoC request, 0x05 MCU response,
                0x86 MCU request/event, 0x06 SoC response
      STATUS  = only present when TYPE is 0x05 or 0x06: 0x00 ok, 0x01 error
      escape  = AA -> A9 01, A9 -> A9 00

Subcommands (read-only unless noted):
  monitor [--ack]          print decoded frames; --ack answers MCU events the
                           way Android does (needed when no Android is running)
  decode HEX...            decode frames given as hex (e.g. pasted from logcat)
  encode CMD [BYTE...]     print the frame a request would produce (no I/O)
  version | battery | battery-info | charger | headset | keystone |
  auto-keystone | autofocus | image-mode | color-temp | location | volume |
  focus-steps | out-of-focus                 single GET queries
  set-keystone N           (write) vertical keystone, -40..40
  set-auto-keystone on|off (write)
  set-autofocus on|off     (write) automatic focus feature enable
  set-out-of-focus on|off  (write) thermal defocus compensation enable
  focus-near N / focus-far N  (write) step the focus motor (direction naming
                           is a guess: LEFT/RIGHT in the vendor API)
  manual-focus-ui          (write) ask the MV56 to show its manual focus OSD
  set-location 1..4        (write) 1 front, 2 rear, 3 inverted front,
                           4 inverted rear (ceiling)
  set-image-mode 0..2      (write) 0 auto, 1 standard, 2 battery/eco
  set-color-temp 1..3      (write) 1 normal, 2 cool, 3 warm
  hdmi                     (write) switch the projector to its HDMI input
  raw CMD [BYTE...]        (write) send an arbitrary request; firmware
                           upgrade / recovery / factory commands are refused

Global options (-p PORT, -v, --ack) go before the subcommand, e.g.
  nebula-mcu.py -p /dev/ttyAML4 -v --ack version

Firmware upgrade commands (0x5013, 0x5014, 0x5015, 0x5017, ...) are
deliberately NOT implemented.  pyserial is used if installed; otherwise the
port is configured with termios.
"""
import argparse
import os
import select
import sys
import time

PORT = "/dev/ttyS4"
BAUD = 115200

SOF = 0xAA            # start and end of frame
ESC = 0xA9            # escape prefix: AA -> A9 01, A9 -> A9 00

T_SOC_REQ = 0x85      # SoC -> MCU request              (seen in logcat)
T_MCU_RSP = 0x05      # MCU -> SoC response, has STATUS (seen in logcat)
T_MCU_REQ = 0x86      # MCU -> SoC request/event        (seen in logcat)
T_SOC_RSP = 0x06      # SoC -> MCU response, has STATUS (seen in logcat)
TYPES_WITH_STATUS = (0x05, 0x06)   # MicrocastService b.b.a.e.c.j()

TIMEOUT_S = 0.5       # service waits 5 x 100 ms per attempt
RETRIES = 3           # and tries 3 times with the same serial

# --------------------------------------------------------------------------
# Command table: id -> (name, direction, decoder name)
#   direction: "req" SoC->MCU request, "evt" MCU->SoC request/event
#   decoder mirrors b.b.a.e.a.a(int, byte[]) in the service
# --------------------------------------------------------------------------
CMDS = {
    0x5001: ("GET_MV56_VERSION", "req", "str"),
    0x5002: ("SET_MV56_FACTORY_TEST", "req", "default"),
    0x5003: ("SET_MV56_VERTICAL_KEYSTONE", "req", "signed"),
    0x5004: ("GET_MV56_VERTICAL_KEYSTONE", "req", "signed"),
    0x5005: ("ATV_SET_SPEAKER_6W", "req", "default"),
    0x5006: ("ATV_DISABLE_KEYBOARD", "req", "default"),
    0x5009: ("SET_MV56_PROJECT_LOCATION", "req", "default"),
    0x500A: ("GET_MV56_PROJECT_LOCATION", "req", "default"),
    0x500B: ("SET_MV56_COLOR_TEMP", "req", "default"),
    0x500C: ("GET_MV56_COLOR_TEMP", "req", "default"),
    0x500F: ("SET_MV56_HDMI", "req", "default"),
    0x5010: ("SET_MV56_VOLUME", "req", "default"),
    0x5011: ("GET_MV56_VOLUME", "req", "default"),
    0x5012: ("SET_MV56_MUTE", "req", "bool"),
    0x5013: ("SET_MV56_UDISK_UPGRADE", "req", "default"),       # DANGEROUS
    0x5014: ("SET_MV56_OTA", "req", "default"),                 # DANGEROUS
    0x5015: ("SET_MV56_USB_PATH", "req", "default"),            # upgrade
    0x5016: ("SET_MV56_AUTO_KEYSTONE", "req", "bool"),
    0x5017: ("SET_MV56_PROJECTOR_RECOVERY", "req", "default"),  # DANGEROUS
    0x5018: ("SET_MV56_IMAGE_MODE", "req", "default"),
    0x5019: ("GET_MV56_IMAGE_MODE", "req", "default"),
    0x501A: ("SET_MV56_AUTO_FOCUS_ENABLE", "req", "bool"),
    0x501B: ("SET_MV56_MANUAL_FOCUS_UI", "req", "default"),
    0x501C: ("GET_MV56_BATTERY_CAPACITY", "req", "default"),
    0x501D: ("GET_MV56_CHARGER_STATUS", "req", "default"),
    0x501E: ("GET_MV56_HEADSET_STATUS", "req", "default"),
    0x501F: ("SET_MV56_POWER_OFF", "req", "default"),
    0x5020: ("GET_MCU_BAT_INFO", "req", "batinfo"),
    0x5021: ("GET_MV56_AUTO_KEYSTONE", "req", "default"),
    0x5022: ("GET_MV56_AUTO_FOCUS_ENABLE", "req", "default"),
    0x5023: ("unnamed_STANDBY_NOTIFY?", "req", "default"),
    0x5024: ("unnamed_SILENT_WAKE_NOTIFY?", "req", "default"),
    0x5025: ("unnamed_BOOT_NOTIFY?", "req", "default"),
    0x5026: ("unnamed_SCREEN_STATE?", "req", "default"),
    0x5027: ("SET_MCU_FOCUS_LEFT", "req", "default"),
    0x5028: ("SET_MCU_FOCUS_RIGHT", "req", "default"),
    0x5029: ("GET_CURR_STEPS", "req", "default"),
    0x502A: ("SET_OUT_OF_FOCUS_CALL_ON", "req", "default"),
    0x502B: ("GET_OUT_OF_FOCUS_CALL_ON", "req", "default"),
    0x502E: ("unnamed_CHARGE_PROTECTION_CHECK", "req", "default"),
    0x5030: ("EVT_SLEEP_SHUTDOWN_REBOOT", "evt", "default"),
    0x5031: ("EVT_FACTORY_RESET", "evt", "default"),
    0x5032: ("EVT_AUTO_KEYSTONE", "evt", "default"),
    0x5033: ("EVT_HEARTBEAT", "evt", "default"),
    0x5034: ("EVT_CHARGER_STATUS", "evt", "default"),
    0x5035: ("EVT_MV56_UPGRADE_SUCCESS", "evt", "default"),
    0x5036: ("EVT_TOUCH_KEY", "evt", "touch"),
    0x5038: ("EVT_HEADSET", "evt", "default"),
}

# Requests this tool refuses to send even via "raw" (light-engine firmware
# upgrade, light-engine factory recovery, factory test).  See the doc.
FORBIDDEN = {0x5002, 0x5013, 0x5014, 0x5015, 0x5017}

# Touch panel index (1-based) -> Android keycode name, from b.b.a.b.h.f120a
TOUCH_KEYS = {1: "VOLUME_DOWN", 2: "DPAD_DOWN", 3: "DPAD_LEFT",
              4: "DPAD_CENTER", 5: "DPAD_UP", 6: "VOLUME_UP",
              7: "DPAD_RIGHT", 8: "BACK", 9: "(prompt sound only)"}

ADAPTER_TYPES = {1: "PD", 2: "QC", 3: "5V", 255: "none"}  # BatteryAdapterType


# --------------------------------------------------------------------------
# Framing
# --------------------------------------------------------------------------
def checksum(serial, ftype, cmd, params):
    """b.b.a.e.c.g(): byte sum of serial, type, cmd, params (not status)."""
    s = sum(serial.to_bytes(4, "big")) + ftype + (cmd >> 8) + (cmd & 0xFF)
    s += sum(params)
    return s & 0xFF


def escape(data):
    """b.b.a.e.a.c(): AA -> A9 01, A9 -> A9 00."""
    out = bytearray()
    for b in data:
        if b == 0xAA:
            out += b"\xA9\x01"
        elif b == 0xA9:
            out += b"\xA9\x00"
        else:
            out.append(b)
    return bytes(out)


def unescape(data):
    """Inverse of escape().  (The stock decoder, b.b.a.e.a.a(byte[]), has a
    quirk: if the frame ends in an escape pair it appends the pair's second
    byte again.  We decode correctly instead.)"""
    out = bytearray()
    i = 0
    while i < len(data):
        if data[i] == ESC and i + 1 < len(data) and data[i + 1] in (0, 1):
            out.append(0xAA if data[i + 1] == 1 else 0xA9)
            i += 2
        else:
            out.append(data[i])
            i += 1
    return bytes(out)


def build_frame(serial, ftype, cmd, params=b"", ok=True):
    """b.b.a.e.c.i(): build a complete on-the-wire frame."""
    params = bytes(p & 0xFF for p in params)
    inner = bytearray([checksum(serial, ftype, cmd, params)])
    inner += (serial & 0xFFFFFFFF).to_bytes(4, "big")
    inner.append(ftype)
    inner += cmd.to_bytes(2, "big")
    if ftype in TYPES_WITH_STATUS:
        inner.append(0 if ok else 1)
    inner += params
    return bytes([SOF]) + escape(bytes(inner)) + bytes([SOF])


class Frame:
    def __init__(self, raw):
        self.raw = raw
        self.valid = False
        self.error = None
        self.status = None
        try:
            if len(raw) < 3 or raw[0] != SOF or raw[-1] != SOF:
                raise ValueError("missing AA delimiters")
            body = unescape(raw[1:-1])
            if len(body) < 8:
                raise ValueError("too short (%d bytes unescaped)" % len(body))
            self.ck = body[0]
            self.serial = int.from_bytes(body[1:5], "big")
            self.type = body[5]
            self.cmd = (body[6] << 8) | body[7]
            off = 8
            if self.type in TYPES_WITH_STATUS:
                if len(body) < 9:
                    raise ValueError("missing status byte")
                self.status = body[8]
                off = 9
            self.params = body[off:]
            calc = checksum(self.serial, self.type, self.cmd, self.params)
            if calc != self.ck:
                raise ValueError("checksum %02X != computed %02X" % (self.ck, calc))
            self.valid = True
        except ValueError as e:
            self.error = str(e)

    def describe(self):
        hexs = " ".join("%02X" % b for b in self.raw)
        if not self.valid:
            return "INVALID (%s): %s" % (self.error, hexs)
        tname = {T_SOC_REQ: "SoC-req", T_MCU_RSP: "MCU-rsp",
                 T_MCU_REQ: "MCU-evt", T_SOC_RSP: "SoC-rsp"}.get(
                     self.type, "type%02X" % self.type)
        name = CMDS.get(self.cmd, ("UNKNOWN", "", "default"))[0]
        s = "%-7s ser=%08X cmd=%04X %-32s" % (tname, self.serial, self.cmd, name)
        if self.status is not None:
            s += " status=%s" % ("ok" if self.status == 0 else "ERR(%d)" % self.status)
        if self.params:
            s += " params=[%s] -> %s" % (" ".join("%02X" % b for b in self.params),
                                         decode_value(self.cmd, self.params))
        return s


class Deframer:
    """Split a byte stream into AA...AA frames (b.b.a.e.a.a(byte[],int,List))."""

    def __init__(self):
        self.buf = bytearray()

    def feed(self, data):
        self.buf += data
        frames = []
        while True:
            try:
                start = self.buf.index(SOF)
            except ValueError:
                self.buf.clear()          # no start byte: drop garbage
                return frames
            if start:
                del self.buf[:start]
            try:
                end = self.buf.index(SOF, 1)
            except ValueError:
                if len(self.buf) > 256:   # runaway, resync
                    self.buf.clear()
                return frames
            if end == 1:                  # "AA AA": the 2nd AA starts a frame
                del self.buf[:1]
                continue
            frames.append(Frame(bytes(self.buf[:end + 1])))
            del self.buf[:end + 1]


# --------------------------------------------------------------------------
# Payload decoding (mirrors b.b.a.e.a.a(int, byte[]) plus field names)
# --------------------------------------------------------------------------
def decode_value(cmd, p):
    kind = CMDS.get(cmd, ("", "", "default"))[2]
    try:
        if kind == "signed":                    # [sign(1=+,0=-), magnitude]
            return str(p[1] if p[0] else -p[1])
        if kind == "bool":
            return "true" if p[0] == 1 else "false"
        if kind == "touch":
            act = "press" if p[0] == 1 else "release" if p[0] == 0 else "?%d" % p[0]
            return "%s key %d (%s)" % (act, p[1], TOUCH_KEYS.get(p[1], "?"))
        if kind == "batinfo":
            if len(p) != 14:
                return "unexpected length %d" % len(p)
            u16 = lambda i: (p[i] << 8) | p[i + 1]
            return ("capacity=%d%% batV=%d adapter=%s adapterV=%d adapterI=%d "
                    "chgI=%d dischgI=%d tempPolarity=%d temp=%d" % (
                        p[0], u16(1), ADAPTER_TYPES.get(p[3], p[3]), u16(4),
                        u16(6), u16(8), u16(10), p[12], p[13]))
        # "default"/"str": one byte -> decimal, longer -> ASCII
        if len(p) == 1:
            return str(p[0])
        return repr(p.decode("latin-1"))
    except IndexError:
        return "short payload"


# --------------------------------------------------------------------------
# Serial port
# --------------------------------------------------------------------------
class Port:
    def __init__(self, path, baud=BAUD):
        self.ser = None
        self.fd = None
        try:
            import serial  # pyserial
            self.ser = serial.Serial(path, baud, bytesize=8, parity="N",
                                     stopbits=1, timeout=0, rtscts=False,
                                     xonxoff=False)
        except ImportError:
            import termios
            self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            attrs = termios.tcgetattr(self.fd)
            # cfmakeraw() equivalent, like libsdmc_serial_port.so does
            attrs[0] = 0                                   # iflag
            attrs[1] = 0                                   # oflag
            attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            attrs[3] = 0                                   # lflag
            speed = getattr(termios, "B%d" % baud)
            attrs[4] = attrs[5] = speed
            attrs[6][termios.VMIN] = 0
            attrs[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
            termios.tcflush(self.fd, termios.TCIOFLUSH)

    def fileno(self):
        return self.ser.fileno() if self.ser else self.fd

    def read(self, timeout):
        r, _, _ = select.select([self.fileno()], [], [], timeout)
        if not r:
            return b""
        if self.ser:
            return self.ser.read(4096)
        try:
            return os.read(self.fd, 4096)
        except BlockingIOError:
            return b""

    def write(self, data):
        if self.ser:
            self.ser.write(data)
            self.ser.flush()
        else:
            os.write(self.fd, data)


class Client:
    def __init__(self, port, ack=False, verbose=False):
        self.port = port
        self.ack = ack
        self.verbose = verbose
        self.deframer = Deframer()
        # The MCU uses serial 0x00000001 for its own events; start elsewhere
        # so a response can never be confused with an event.
        self.serial = 0x1000 + (int(time.time()) & 0xFFFF)

    def handle_incoming(self, f):
        """Print (verbose) and optionally ACK an MCU-originated frame."""
        if self.verbose:
            print("<", f.describe())
        if f.valid and f.type == T_MCU_REQ and self.ack:
            # Android replies type 0x06, same serial/cmd, status ok, no params
            # (b.b.a.b.* a(cVar, z)).  Invalid frames get status=1.
            self.port.write(build_frame(f.serial, T_SOC_RSP, f.cmd, b"", True))

    def request(self, cmd, params=b""):
        if cmd in FORBIDDEN:
            raise SystemExit("refusing to send 0x%04X (upgrade/recovery/factory)" % cmd)
        self.serial = (self.serial + 1) & 0xFFFFFFFF
        frame = build_frame(self.serial, T_SOC_REQ, cmd, params)
        for attempt in range(RETRIES):
            if self.verbose:
                print(">", Frame(frame).describe())
            self.port.write(frame)
            deadline = time.monotonic() + TIMEOUT_S
            while time.monotonic() < deadline:
                for f in self.deframer.feed(self.port.read(0.05)):
                    if (f.valid and f.serial == self.serial and
                            f.type in TYPES_WITH_STATUS and f.type != T_SOC_RSP):
                        if self.verbose:
                            print("<", f.describe())
                        return f
                    self.handle_incoming(f)
        raise SystemExit("timeout: no response to 0x%04X after %d tries" % (cmd, RETRIES))


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
GETS = {
    "version": 0x5001, "battery": 0x501C, "battery-info": 0x5020,
    "charger": 0x501D, "headset": 0x501E, "keystone": 0x5004,
    "auto-keystone": 0x5021, "autofocus": 0x5022, "image-mode": 0x5019,
    "color-temp": 0x500C, "location": 0x500A, "volume": 0x5011,
    "focus-steps": 0x5029, "out-of-focus": 0x502B,
}


def onoff(s):
    if s not in ("on", "off", "1", "0"):
        raise argparse.ArgumentTypeError("on|off")
    return 1 if s in ("on", "1") else 0


def intrange(lo, hi):
    def f(s):
        v = int(s, 0)
        if not lo <= v <= hi:
            raise argparse.ArgumentTypeError("must be %d..%d" % (lo, hi))
        return v
    return f


def parse_hex_args(args):
    data = bytearray()
    for a in args:
        for tok in a.replace(",", " ").split():
            data.append(int(tok, 16))
    return bytes(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-p", "--port", default=PORT)
    ap.add_argument("-v", "--verbose", action="store_true", help="show frames")
    ap.add_argument("--ack", action="store_true",
                    help="answer MCU events (heartbeat, keys...) like Android does")
    sub = ap.add_subparsers(dest="cmd", required=True)

    m = sub.add_parser("monitor", help="decode incoming frames")
    m.add_argument("--raw", action="store_true", help="also print raw chunks")
    d = sub.add_parser("decode", help="decode hex frames offline")
    d.add_argument("hex", nargs="+")
    e = sub.add_parser("encode", help="print a request frame, no I/O")
    e.add_argument("command", type=lambda s: int(s, 16))
    e.add_argument("params", nargs="*", type=lambda s: int(s, 0))
    e.add_argument("--serial", type=lambda s: int(s, 0), default=1)
    e.add_argument("--type", type=lambda s: int(s, 0), default=T_SOC_REQ)

    for name in GETS:
        sub.add_parser(name, help="GET 0x%04X" % GETS[name])
    sub.add_parser("set-keystone").add_argument("value", type=intrange(-40, 40))
    sub.add_parser("set-auto-keystone").add_argument("state", type=onoff)
    sub.add_parser("set-autofocus").add_argument("state", type=onoff)
    sub.add_parser("set-out-of-focus").add_argument("state", type=onoff)
    sub.add_parser("focus-near").add_argument("steps", type=intrange(0, 255))
    sub.add_parser("focus-far").add_argument("steps", type=intrange(0, 255))
    sub.add_parser("manual-focus-ui")
    sub.add_parser("set-location").add_argument("value", type=intrange(1, 4))
    sub.add_parser("set-image-mode").add_argument("value", type=intrange(0, 2))
    sub.add_parser("set-color-temp").add_argument("value", type=intrange(1, 3))
    sub.add_parser("hdmi")
    r = sub.add_parser("raw")
    r.add_argument("command", type=lambda s: int(s, 16))
    r.add_argument("params", nargs="*", type=lambda s: int(s, 0))
    a = ap.parse_args()

    # ---- offline helpers ----
    if a.cmd == "decode":
        df = Deframer()
        for f in df.feed(parse_hex_args(a.hex)):
            print(f.describe())
        return
    if a.cmd == "encode":
        fr = build_frame(a.serial, a.type, a.command, bytes(p & 0xFF for p in a.params))
        print(" ".join("%02X" % b for b in fr))
        return

    port = Port(a.port)
    if a.cmd == "monitor":
        df = Deframer()
        cl = Client(port, ack=a.ack)
        print("monitoring %s (Ctrl-C to stop)%s" % (a.port, ", ACKing events" if a.ack else ""))
        try:
            while True:
                data = port.read(1.0)
                if data and a.raw:
                    print("  raw:", data.hex(" "))
                for f in df.feed(data):
                    print(time.strftime("%H:%M:%S"), f.describe())
                    cl.handle_incoming(f)
        except KeyboardInterrupt:
            return

    cl = Client(port, ack=a.ack, verbose=a.verbose)
    if a.cmd in GETS:
        f = cl.request(GETS[a.cmd])
    elif a.cmd == "set-keystone":
        f = cl.request(0x5003, [1 if a.value >= 0 else 0, abs(a.value)])
    elif a.cmd == "set-auto-keystone":
        f = cl.request(0x5016, [a.state])
    elif a.cmd == "set-autofocus":
        f = cl.request(0x501A, [a.state])
    elif a.cmd == "set-out-of-focus":
        f = cl.request(0x502A, [a.state])
    elif a.cmd == "focus-near":
        f = cl.request(0x5027, [a.steps])
    elif a.cmd == "focus-far":
        f = cl.request(0x5028, [a.steps])
    elif a.cmd == "manual-focus-ui":
        f = cl.request(0x501B)
    elif a.cmd == "set-location":
        f = cl.request(0x5009, [a.value])
    elif a.cmd == "set-image-mode":
        f = cl.request(0x5018, [a.value])
    elif a.cmd == "set-color-temp":
        f = cl.request(0x500B, [a.value])
    elif a.cmd == "hdmi":
        f = cl.request(0x500F)
    elif a.cmd == "raw":
        f = cl.request(a.command, bytes(p & 0xFF for p in a.params))
    else:
        ap.error("unknown command")
        return
    ok = f.status == 0
    print(("OK" if ok else "ERROR"), decode_value(f.cmd, f.params) if f.params else "")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
