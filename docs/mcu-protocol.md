# Nebula Capsule II (D2421): SoC <-> MCU / "MV56" UART protocol

This document describes how the stock Android firmware talks to the projector's
microcontroller, the "MV56" (光机, light engine) controller, over a UART. It was
reverse-engineered from:

- **SDMCMicrocastService** (`com.sdmc.microcast.microcastservice`, runs as the system uid),
  decompiled at `work/decomp/microcast/` (ProGuard-obfuscated; class and method names
  below are the obfuscated ones).
- **com.sdmc.microcast.settings.jar**, the client API other apps use, decompiled at
  `work/decomp/microcast-settings/` (not obfuscated: it supplies the command names).
- **SDMCMicrocastTvSettings.apk** (`com.microcast.tv.settings`, the "optical settings"
  UI) and the system **TvSettings.apk**. Both were decompiled into a scratch directory
  for this analysis. They show which user-facing settings use which commands.
- `backup/logcat-boot.txt`: about 100 lines of real `MicrocastService` traffic with
  hex dumps, which confirm the frame format.
- `work/vendor/vendor/etc/sdmc_microcast_params.xml`, the init `.rc` files, and
  `libsdmc_serial_port.so`.

Confidence markers used below:

- **[code]**: read directly from decompiled code. For the unescape routine, the
  Dalvik bytecode was checked too.
- **[log]**: confirmed by the captured logcat hex dumps.
- **[inferred]**: my interpretation. It is not stated by the code.
- **[unknown]**: not answered by anything available.

The vendor code calls the peer device "V56" or "MV56" everywhere. From the SoC's point of
view, everything on the other end of `/dev/ttyS4` (the MCU, battery/charger, touch panel,
focus motor, G-sensor and DLP/light-engine controller) is one device, the "MV56". Whether
that is one chip or an MCU in front of a separate light-engine controller is
**[unknown]**. The version string format `V0.0.25_20220831` and the upgrade file
`MERGE.bin` suggest a single merged firmware image for the whole projector-side board
**[inferred]**.

---

## 1. Physical layer

| Item | Value | Source |
|---|---|---|
| Device | `/dev/ttyS4` | `sdmc_microcast_params.xml` `<uart_params>`; default in `b.b.a.c.a.i` |
| Settings | 115200 baud, 8 data bits, no parity, 1 stop bit, no flow control | same XML (`baudrate`, `data-bit`, `odd-even=0`, `stop-bit=1`, `dataflowcontrol=0`) |
| tty mode | raw (`cfmakeraw`) | strings in `libsdmc_serial_port.so` (stock android-serialport-api: `open`, `tcgetattr`, `cfmakeraw`, `cfset[io]speed`, `tcsetattr`) |
| Permissions | `/dev/ttyS4` is `crw-rw-rw- system system`, SELinux `serial_device` | `stock-inventory/dev-ls.txt`, `vendor_file_contexts` |
| SoC UART | ttyS4 on the Amlogic 3.14/4.9 vendor kernel = **UART_AO_B** at `0xc81004e0` (DT alias `serial4`) | **[inferred]** from the S905X UART list in `stock-inventory/dt-nodes.txt` (`serial@c81004e0`, pinctrl `ao_b_uart`) and the usual GXL alias order. In mainline this is `uart_AO_B` (`amlogic,meson-gx-uart`, `amlogic,meson-ao-uart`), typically `/dev/ttyAML*`. Verify the pinmux before relying on it. |

The SoC enables nothing else on the port: there is no reset, GPIO handshake or wake
line handling in the Java code. Any wake or power GPIOs between the SoC and MCU are
**[unknown]**.

---

## 2. Frame format

### 2.1 Layout **[code] [log]**

```
 on the wire:   AA | ESCAPED( CK SER3 SER2 SER1 SER0 TYPE CMDH CMDL [STATUS] PARAMS... ) | AA

 offset (unescaped body)
   0      CK      checksum (see 2.3)
   1..4   SER     32-bit serial number, big endian
   5      TYPE    frame type (see 2.2)
   6..7   CMD     16-bit command id, big endian (0x5001 .. 0x5038)
   8      STATUS  ONLY when TYPE is 0x05 or 0x06: 0x00 = success, 0x01 = failure
   8/9..  PARAMS  0..n parameter bytes
```

- Built by `b.b.a.e.c.i()` and parsed by `b.b.a.e.c.h()`. The `c(long serial, int cmd,
  int type, byte[] params, boolean ok)` constructor builds outgoing replies.
- `STATUS` exists only when `TYPE` is 5 or 6 (`b.b.a.e.c.j()`). It is written as
  `ok ? 0 : 1` and read as `ok = (byte == 0)`.
- **There is no length field.** Frames are delimited by `0xAA` at both ends. The
  receiver (`b.b.a.e.a.a(byte[], int, ArrayList)`) takes each `AA ... AA` span as one
  frame. Two adjacent `AA AA` count as "shifted data", and the second `AA` starts a new
  frame.
- The SoC's receive buffer is 200 bytes (`server.b.g`), so frames longer than that are
  rejected. Everything seen in practice is under 30 bytes.

### 2.2 Frame types **[code] [log]**

| TYPE | Direction | Meaning |
|---|---|---|
| `0x85` | SoC -> MCU | request (every SoC request uses type 133 = 0x85: `new b.b.a.d.a(cmd, params, 133, cb)`) |
| `0x05` | MCU -> SoC | response to a 0x85 request: same serial, same command, STATUS, optional params **[log]** |
| `0x86` | MCU -> SoC | request/event (heartbeat, keys, charger, ...). In all captured frames the MCU uses serial `0x00000001` **[log]** |
| `0x06` | SoC -> MCU | response to a 0x86 event: same serial and command, STATUS, no params (`b.b.a.b.*.a(c, boolean)`) |

So bit 7 marks a request, and the low bits say which side started the transaction
**[inferred]**.

### 2.3 Checksum **[code] [log]**

`b.b.a.e.c.g()`:

```
CK = ( SER[0] + SER[1] + SER[2] + SER[3] + TYPE + CMDH + CMDL + sum(PARAMS) ) & 0xFF
```

The sum covers unescaped bytes. **STATUS is not included.** CK is the first body byte and
is escaped like every other byte. Example from logcat (heartbeat and its ACK):

```
MCU: AA 0A 00 00 00 01 86 50 33 AA         01+86+50+33 = 0x10A -> 0A
SoC: AA 8A 00 00 00 01 06 50 33 00 AA      01+06+50+33 = 0x08A -> 8A (status 00 not summed)
SoC: AA 25 00 00 00 34 85 50 1C AA         GET battery, serial 0x34
MCU: AA 09 00 00 00 34 05 50 1C 00 64 AA   status ok, 0x64 = 100 %
```

### 2.4 Escaping **[code, checked against bytecode]**

Applied to the whole body (CK through the last param) in `b.b.a.e.a.c()` and undone in
`b.b.a.e.a.a(byte[])`:

| Raw | Wire |
|---|---|
| `AA` | `A9 01` |
| `A9` | `A9 00` |

The delimiters themselves are never escaped.

Quirk in the SoC's decoder: it always appends the last input byte after the loop. If a
frame body **ends** in an escape pair, a spurious extra byte is appended: `00` after
`A9 00`, or `01` after `A9 01`. A trailing `0xAA` therefore makes the SoC reject the
frame on checksum. A trailing `0xA9` produces an extra `00` param, which does not change
the checksum. A reimplementation should decode correctly. `tools/nebula-mcu.py` does.

### 2.5 Serial numbers **[code]**

- SoC requests use a global counter (`b.b.a.e.b.a()`) that starts at 0 and wraps at
  2^32-1. The counter is incremented per request, not per retry.
- The MCU uses `0x00000001` for its own events **[log]**.
- The SoC matches a response to the outstanding request by **serial only**
  (`server.b$b.run`: `f434c.e() == cVar.d()`). The type and command are not checked. An
  MCU event that carries the same serial as an outstanding request (for example SoC
  serial 1, right after boot) would be taken as that request's response, and fail it
  because it has no STATUS. A reimplementation should match on serial, type 0x05 and
  command.

### 2.6 Transaction and timing behaviour **[code]**

SoC to MCU (`com.sdmc.microcast.server.b`):

- **One request in flight.** A sender thread (`server.b$a`) polls a `LinkedBlockingQueue`
  every 100 ms. It sends the frame, then checks every 100 ms, up to 5 times (so about
  **500 ms**), for a response.
- **3 attempts in total.** Retries resend the identical frame with the same serial.
- After 3 failures the request is marked timed out. The queue is cleared (every request
  is built with `clearQueueOnFail = true`), and the app's callback is **never** called
  (bug).
- In the log the MCU answered within about 3 ms
  (`49.721 send` -> `49.724 recv`).
- A response with STATUS != 0, or of a type with no STATUS, reports `"error_params"` to
  the caller.
- A successful response's params are turned into a string by `b.b.a.e.a.a(int cmd,
  byte[])` (see 3.4) and passed to `ICallback.onSuccess(String)`.

MCU to SoC (`server.b$b.run`):

- Every received frame whose CMD has a registered handler (`b.b.a.b.c`, 0x5030..0x5038)
  gets a type 0x06 reply with the same serial and command and no params. STATUS is 0 if
  the handler's `b(String)` validator accepts the decoded parameters, otherwise 1. The
  handler action runs only when the parameters are valid.
- A frame that fails the checksum or delimiter checks gets a type 0x06 reply with
  STATUS = 1 (`"data is not valid!!!"`).
- A **valid frame whose command has no handler gets no reply at all**.
- Whether the MCU retries un-ACKed events is **[unknown]**. In the log every event was
  ACKed and no duplicates appear.

Settings cache (`b.b.a.g.b`): the service caches some values in SharedPreferences
`microcast_settings_cache`. A reimplementation does not need this, but it explains why
some GETs never reach the wire on stock Android:

- GET commands with a cache key (0x500C, 0x500A, 0x5004, 0x5019, 0x5021, 0x5022, 0x5001,
  0x502B) are answered from the cache once a value has been stored. The first successful
  response populates the cache.
- SET commands (0x500B, 0x5009, 0x5003, 0x5018, 0x5016, 0x501A, 0x502A) are suppressed
  when the requested value equals both the cached value and the last value sent.
- The whole cache is cleared when the MCU reports a successful upgrade (0x5035).

---

## 3. Command reference

Command ids are `COMMAND_BASE = 0x5000 (20480) + n` (`com.sdmc.microcast.command.Command`).
"Name" is the constant from the settings jar. Rows marked *unnamed* are sent by the
service but have no constant in the jar.

### 3.1 SoC -> MCU requests (type 0x85, response type 0x05)

Payload columns show the request params and the response params. A dash means none.
Values are single unsigned bytes unless stated otherwise.

| CMD | dec | Name | Request params | Response params / decoded as | Meaning, callers |
|---|---|---|---|---|---|
| 0x5001 | 20481 | GET_MV56_VERSION | - | ASCII, e.g. `V0.0.25_20220831` | MV56 firmware version. Sent at boot (`sync.d.g()` via `j()`). Used for feature gating (out-of-focus >= `V0.0.18_20190420`, charge protection >= `V0.0.25_20220831`, "Conference" image mode >= `V0.0.25_20230121`) and for OTA checks (`ota.u.a()` sends the 3rd dotted component, e.g. 25, as `rom_version`) |
| 0x5002 | 20482 | SET_MV56_FACTORY_TEST | - | - | Factory test mode. Not used by any app found. **Risky / unknown.** |
| 0x5003 | 20483 | SET_MV56_VERTICAL_KEYSTONE | `[sign, mag]`: sign `1` = value >= 0, `0` = negative; mag = abs(value) | echo, decoded as signed | Manual vertical keystone, range **-40..+40** (`CommandManager.KeystoneCommand`). UI: TvSettings "Vertical keystone Correction" seek bar (`VKeystoneCorrectionFragment`). Unit unknown (probably degrees) **[inferred]** |
| 0x5004 | 20484 | GET_MV56_VERTICAL_KEYSTONE | - | `[sign, mag]` -> "-12" / "12" | Read keystone. Sent at boot. |
| 0x5005 | 20485 | ATV_SET_SPEAKER_6W | - | - | Hidden: on the Color-temp item of the optical settings, press LEFT LEFT RIGHT RIGHT (`ColorTempPreference.dealWithCode`, code "21212222"). Probably switches the audio amplifier to 6 W mode **[inferred]**. Whether it persists is **[unknown]**. |
| 0x5006 | 20486 | ATV_DISABLE_KEYBOARD | - | - | Disables the top touch panel. Sent before light-engine upgrades (`ota.z.a(boolean, cb)`), before Android OTA install (`ota.p`/`ota.s`), when the TMS service reports `sdmc_system_upgrading=1` (`sync.c.onChange`), and before factory reset (TvSettings `ResetActivity`). No re-enable command exists. Presumably the MCU re-enables the panel after a reboot **[inferred]**. |
| 0x5009 | 20489 | SET_MV56_PROJECT_LOCATION | `[loc]` 1..4 | - | Projection orientation: **1 front, 2 rear, 3 inverted front (ceiling), 4 inverted rear (ceiling rear)**. Keys come from `ProjectLocationFragment` {"front","rear","inverted_front","inverted_rear"} with index+1. The MV56 does the image flip, not Android. |
| 0x500A | 20490 | GET_MV56_PROJECT_LOCATION | - | `[loc]` | Sent at boot. |
| 0x500B | 20491 | SET_MV56_COLOR_TEMP | `[ct]` 1..4 | - | **1 normal, 2 cool, 3 warm** (`ColorTempFragment` keys index+1). **4 is a special "max brightness / Conference" setting** used internally (see 0x5018). The service remembers the last user value in `pre_color_temp`. |
| 0x500C | 20492 | GET_MV56_COLOR_TEMP | - | `[ct]` | At boot (`sync.d.e`): if 4 is read back, the service resets color temp to 1 and image mode to 0 (auto). Otherwise it then GETs the image mode. |
| 0x500F | 20495 | SET_MV56_HDMI | - | - | **Switch to the projector's HDMI input.** System TvSettings main menu item "HDMI" (`MainFragment.onPreferenceTreeClick`, key `projector_hdmi`). There is no "switch back to Android" command and no HDMI-detect event in this protocol. **Tested 2026-12-07 [log]:** no reply (the request times out); the SoC's HDMI output to the light engine goes `disconnected` at once (HPD low). It stays on the HDMI input across a SoC reboot, light off/on (0x5026) and 0x5025; no remote or touch-panel key reached Linux while it was there. Only a power cycle (power off, power on) brought the SoC's picture back, or the IR code 0x8B twice (the light engine's Bluetooth speaker mode and back, which reboots the SoC; [oddities](oddities.md)). The light engine also holds the SoC's power-key line pressed while on HDMI input. |
| 0x5010 | 20496 | SET_MV56_VOLUME | `[vol]` 0..40 | - | Volume on the MV56 side. Not used by any app found. Probably for HDMI-input mode **[inferred]**. |
| 0x5011 | 20497 | GET_MV56_VOLUME | - | `[vol]` | |
| 0x5012 | 20498 | SET_MV56_MUTE | `[0/1]` | bool | |
| 0x5013 | 20499 | SET_MV56_UDISK_UPGRADE | - | - | **DANGEROUS: starts the MV56 firmware upgrade from "U-disk"** (see section 5). |
| 0x5014 | 20500 | SET_MV56_OTA | - | - | **DANGEROUS / unknown**: OTA-style upgrade trigger. Not called anywhere in the service. |
| 0x5015 | 20501 | SET_MV56_USB_PATH | `[0/1]` | - | Selects the upgrade source path. Always sent as 0 before 0x5013. Part of the upgrade flow. |
| 0x5016 | 20502 | SET_MV56_AUTO_KEYSTONE | `[0/1]` | bool | Enables automatic (G-sensor) keystone. UI "Auto keystone correction". When on, the vertical keystone item is greyed out. |
| 0x5017 | 20503 | SET_MV56_PROJECTOR_RECOVERY | - | - | **Risky**: factory-resets the MV56 settings. Sent by TvSettings `ResetActivity` before the Android factory reset (after 0x5006). |
| 0x5018 | 20504 | SET_MV56_IMAGE_MODE | `[mode]` 0..2 on the wire | - | **0 auto, 1 standard, 2 battery (eco)**. The API also accepts **3 = "Conference"**, but the service translates it (`server.a.a`, `sync.d.a(cb)`) into **SET_COLOR_TEMP 4 followed by SET_IMAGE_MODE 1**, then after `temp_timeout` (30 min) shows a heat warning (`TempWarningActivity`) offering to restore. For modes 0..2 the service first restores the remembered color temp, then sends the mode. |
| 0x5019 | 20505 | GET_MV56_IMAGE_MODE | - | `[mode]` | The UI shows "Conference" when image mode = 1 and color temp = 4. |
| 0x501A | 20506 | SET_MV56_AUTO_FOCUS_ENABLE | `[0/1]` | bool | "Auto focus correction" on/off. Enables the MV56's autofocus behaviour, presumably refocusing after movement or at power-on **[inferred]**. **There is no "trigger autofocus now" command and no autofocus status/result event.** |
| 0x501B | 20507 | SET_MV56_MAUNAL_FOCUS_UI | - | - | "Manual focus correction": **asks the MV56 to show its own manual-focus OSD** (TvSettings `MainFragment.onPreferenceTreeClick`). How the user then moves the motor (touch panel handled inside the MCU? remote keys?) is **[unknown]**. |
| 0x501C | 20508 | GET_MV56_BATTERY_CAPACITY | - | `[pct]` 0..100 | Polled every `battery_params/time_interval` (60 s, minimum 30 s; `sync.a.f`) **[log]**. Capacity <= 20 makes the service send the sticky broadcast `com.sdmc.microcast.lowpower` (extra `lowpowermode`=true). Launcher widget `content://tvlauncher.widget/widget` gets `battery_capacity` (1000 means "charging"). |
| 0x501D | 20509 | GET_MV56_CHARGER_STATUS | - | `[0/1]` (1 = charging) | Sent at boot and on every SCREEN_ON. |
| 0x501E | 20510 | GET_MV56_HEADSET_STATUS | - | `[0/1]` | Sent at boot. A value of 1 disconnects Bluetooth A2DP (`b.b.a.b.g.c`). |
| 0x501F | 20511 | SET_MV56_POWER_OFF | - | - | Tells the MCU the SoC is shutting down. Sent on SCREEN_OFF when `sys.sdmc.sleep.reason == 5` (`ScreenStateReceiver`). Presumably the MCU then cuts power **[inferred]**. |
| 0x5020 | 20512 | GET_MCU_BAT_INFO | - | 14 bytes, see 3.3 | Detailed battery/charger telemetry. Exposed in the API but no caller found. |
| 0x5021 | 20513 | GET_MV56_AUTO_KEYSTONE | - | bool | At boot. |
| 0x5022 | 20514 | GET_MV56_AUTO_FOCUS_ENABLE | - | bool | At boot. |
| 0x5023 | 20515 | *unnamed* | - | - | Sent on SCREEN_OFF when `sys.sdmc.sleep.reason == 2` (`sync.d.p()`). Probably "entering standby" **[inferred]**. |
| 0x5024 | 20516 | *unnamed* | - | - | Sent on SCREEN_ON when `sys.sdmc.wake.reason` is set and is not `android.policy:POWER` (`sync.d.n()`), together with 0x5026 `[0]`. Probably "woken for a background reason, keep the light engine dark" **[inferred]**. |
| 0x5025 | 20517 | *unnamed* | - | - | Sent once when the service starts (`sync.d.q()`). 5 s later 0x5026 `[1]` follows. Probably "Android boot complete" **[inferred]**. |
| 0x5026 | 20518 | *unnamed* | `[1/0]` | - | 1 is sent 5 s after boot and on SCREEN_ON (power-key wake). 0 is sent on SCREEN_OFF and on non-power-key wake. Probably "screen/projection on/off", i.e. LED and light engine on or off **[inferred]**. **Likely needed on Linux to turn the picture on.** |
| 0x5027 | 20519 | SET_MCU_FOCUS_LEFT | `[steps]` (int truncated to a byte) | - | Moves the focus motor N steps in one direction. Exposed as `setMV56ElectricFocusLeft(step)`. No caller in any app on the image. Which direction is near and which is far is **[unknown]**. |
| 0x5028 | 20520 | SET_MCU_FOCUS_RIGHT | `[steps]` | - | Moves the focus motor the other way. |
| 0x5029 | 20521 | GET_CURR_STEPS | - | default decode (1 byte -> decimal, else ASCII) | Current focus motor position. Format and range are **[unknown]**. |
| 0x502A | 20522 | SET_OUT_OF_FOCUS_CALL_ON | `[0/1]` | default decode | **"Thermal defocus auto compensation"**: the MV56 refocuses as the optics warm up. Only sent if the MV56 version >= `out_of_foucus_params/min_support_version` (`V0.0.18_20190420`, `b.b.a.g.i.a`). |
| 0x502B | 20523 | GET_OUT_OF_FOCUS_CALL_ON | - | default decode | Sent after the version is known (`sync.d.h()`). |
| 0x502E | 20526 | *unnamed* | - | `[0/1]` | **Battery charge-protection check.** Sent at boot if `battery_protection_check_enable` and version >= `V0.0.25_20220831`. Response "1" shows a dialog: *"To reduce battery aging, your Nebula device learns from your daily charging routine so it can wait to finish charging past 80 % ..."* (`sync.a.a(String)`). Probably reports whether adaptive charging is active **[inferred]**. |

Command ids not used on the wire: 0x5007, 0x5008, 0x500D, 0x500E and 0x502F are
undefined. 0x502C/0x502D (20524/20525) are handled locally in `server.a` (a "disney"
boot-sound flag) and never reach the UART. 0x5064..0x506A (20580-20586) are binder-only
OTA helper commands (`server.a.a`), not UART commands.

### 3.2 MCU -> SoC requests / events (type 0x86, SoC replies type 0x06)

Handlers are registered in `b.b.a.b.c`. Each handler class has a validator
`b(String)` and an action `a(String)`.

| CMD | dec | Handler | Params | Valid values | Action on Android |
|---|---|---|---|---|---|
| 0x5030 | 20528 | `b.b.a.b.j` (SleepOrShutdown) | `[n]` | 0, 1, 2 | **0: `PowerManager.goToSleep()` (standby), 1: `shutdown()`, 2: `reboot()`.** This is how the MCU-side power button or low battery (**[inferred]**) asks Android to sleep or power off. Nura: KEY_SLEEP → nebula-keyd turns the picture off until a key; 1/2 → `orderly_poweroff`/`orderly_reboot`. |
| 0x5031 | 20529 | `b.b.a.b.b` (ATVFactory) | - | any | Broadcast `com.sdmc.microcast.factoryback` (`V56Factory.BROADCAST_V56_FACTORY_BACK_ACTION`). The MCU asks for an Android factory reset, probably from a button combo **[inferred]**. Receiver unknown. |
| 0x5032 | 20530 | `b.b.a.b.a` (AutoKeystone) | value | decoded string must parse as an int in **-40..40** | Stores `vertical_keystone`, then broadcasts **`com.sdmc.microcast.autokeystone`** with String extra **`auto_keystone_value`**. The MCU computed a new keystone from its G-sensor and applied it itself. Android only displays it (`MainFragment.mAutoKeystoneReceiver`). Encoding: the default decoder turns 1 byte into an unsigned decimal string and longer payloads into ASCII. Negative angles must therefore arrive either as ASCII text (e.g. `"-7"`) or in some other form. Which one is **[unknown]**: the events in `logcat-boot.txt` were not hex-dumped. |
| 0x5033 | 20531 | `b.b.a.b.d` (HeartBeat) | - | any | None. **About every 30 s [log].** |
| 0x5034 | 20532 | `b.b.a.b.f` (ChargerStatus) | `[0/1]` | "0", "1" | 1 = charger connected/charging. Sets the charging flag, re-polls capacity immediately, and broadcasts **`com.sdmc.microcast.chargerchanged`** with String extra **`charge_status`**. |
| 0x5035 | 20533 | `b.b.a.b.i` (MV56UpgradeSuccess) | any | any | MV56 firmware upgrade finished. Clears the settings cache, sets `adb_enabled=0` (`ota.z.a()`), then `PowerManager.reboot()`. |
| 0x5036 | 20534 | `b.b.a.b.h` (Keyboard / touch panel) | `[action, key]` | action 0 or 1; key 1..9 | **Top-panel touch keys**, see 3.5 **[log]**. |
| 0x5038 | 20536 | `b.b.a.b.g` (Headset) | `[0/1]` | "0", "1" | 1: disconnect any connected A2DP sink (`AudioManager.setBluetoothA2dpDeviceConnectionState(dev, 0, A2DP)` on the first bonded device of major class AUDIO_VIDEO). 0: reconnect it (state 2). So "headset" (presumably the 3.5 mm jack) takes priority over Bluetooth audio **[inferred]**. |

No handler is registered for 0x5037, so such a frame gets no reply.

### 3.3 GET_MCU_BAT_INFO (0x5020) payload **[code]**

From `b.b.a.e.a.b(byte[])`. Only accepted if the payload is exactly 14 bytes.
Multi-byte fields are big endian.

| Offset | Size | Field (log label) | Notes |
|---|---|---|---|
| 0 | 1 | batteryCapacity | % |
| 1 | 2 | batteryV | probably mV **[inferred]** |
| 3 | 1 | adapter | `BatteryAdapterType`: 1 = PD, 2 = QC, 3 = 5 V, 255 = none |
| 4 | 2 | adapterV | probably mV **[inferred]** |
| 6 | 2 | adapterI | probably mA **[inferred]** |
| 8 | 2 | chargingI | probably mA **[inferred]** |
| 10 | 2 | disChargingI | probably mA **[inferred]** |
| 12 | 1 | batteryTempPolarity | sign flag; which value means negative is **[unknown]** |
| 13 | 1 | batteryTemp | probably deg C **[inferred]** |

### 3.4 Generic response decoding (`b.b.a.e.a.a(int cmd, byte[] p)`) **[code]**

| Commands | Decoding |
|---|---|
| 0x5003, 0x5004 | `p[0]==0 ? "-"+p[1] : ""+p[1]` |
| 0x5012, 0x5016, 0x501A | `p[0]==1 ? "true" : "false"` |
| 0x5020 | 14-byte battery struct (3.3) |
| 0x5036 | `p[0] + ":" + p[1]` |
| 0x501C | as default, except that the `debug_params/low_battery_capacity` debug switch forces "15" |
| everything else (0x5001, 0x500A, 0x500C, 0x5019, 0x5029, 0x502A/B, 0x5032, ...) | 1 byte -> unsigned decimal. Otherwise the bytes are taken as an ASCII/UTF-8 string. |

### 3.5 Touch panel (0x5036) -> key events **[code] [log]**

- Params are `[action, index]`. **action 1 = press, 0 = release** (log: `params:1:3`
  produces `action:0` (ACTION_DOWN) keyCode 21, and `0:3` produces ACTION_UP).
- The index is 1-based into `b.b.a.b.h.f120a = {25, 20, 21, 23, 19, 24, 22, 4, -1}`:

| Index | Android keycode | Linux equivalent |
|---|---|---|
| 1 | 25 VOLUME_DOWN | KEY_VOLUMEDOWN |
| 2 | 20 DPAD_DOWN | KEY_DOWN |
| 3 | 21 DPAD_LEFT | KEY_LEFT |
| 4 | 23 DPAD_CENTER | KEY_ENTER / KEY_SELECT |
| 5 | 19 DPAD_UP | KEY_UP |
| 6 | 24 VOLUME_UP | KEY_VOLUMEUP |
| 7 | 22 DPAD_RIGHT | KEY_RIGHT |
| 8 | 4 BACK | KEY_BACK |
| 9 | -1 | no key, "unlock" prompt sound only (`raw/unlock.ogg`, if `touchpad_params/prompt_sound_enable`) |

- Injection: `Instrumentation.sendKeySync(new KeyEvent(action, code))` with source 0x201
  (SOURCE_DPAD), each on a new thread. The event is also forwarded to any registered
  `IKeyboardListener.onKey(action, keyCode)` (binder transaction 2 of
  `IMicrocastManager`).
- With `center_keycode_trigger=1`, CENTER plays the prompt sound instead of sending a key.
  The shipped config has `0`.
- Index 4 (centre) press and release arrive about 6 ms apart in the log, while other keys
  show realistic hold times. The MCU may treat the centre pad as a tap **[log,
  inferred]**.
- Validator quirk: action "0" is accepted for any index, so an out-of-range index throws
  inside the action thread.

### 3.6 Boot / power sequence on stock Android **[code]**

`MicrocastApplication.b()` (only in the main service process, and only if
`service_switcher == 1`):

1. `sync.d.k()`: `DisplayPositionManager.zoomByPercent(94)`. Android-side overscan, not
   UART.
2. `sync.d.q()`: **0x5025**. After 5 s: **0x5026 [1]**, plus an optional "Disney" boot
   sound.
3. Register `ScreenStateReceiver` (see the next list).
4. **0x501D** (charger), **0x501E** (headset).
5. Battery polling: **0x501C** every 60 s.
6. `sync.d.j()`: GET 0x500C (color temp, which then leads to 0x5019 image mode or a
   reset), 0x500A, 0x5004, 0x5021, 0x5022, 0x5001 (which then leads to 0x502B).
7. `sync.d.d()`: **0x502E** charge-protection check.
8. OTA checks (Anker server `display.goroav.com`) and BLE remote upgrade. No UART involved
   except section 5.

`ScreenStateReceiver`:

- SCREEN_ON: send 0x501D. Then, if the wake reason is not the power key: **0x5026 [0]**
  and **0x5024**. Otherwise: **0x5026 [1]**.
- SCREEN_OFF: **0x5026 [0]**. Then, if `sys.sdmc.sleep.reason == 5`: **0x501F**
  (power off). If it is 2: **0x5023** (standby).

The `sys.sdmc.*.reason` properties are set by SDMC's framework patches, not by this
service.

---

## 4. Android-facing API, intents and settings

### 4.1 Binder API

Service component `com.sdmc.microcast.microcastservice/com.sdmc.microcast.server.MicrocastService`,
interface `com.sdmc.microcast.aidl.IMicrocastManager`:

- Transaction 1: `request(ICallback cb, int cmd, int[] params)`.
- Transaction 2: `registerKeyBoardListner(IKeyboardListener)`.

`ICallback` has `onSuccess(String)` and `onFailed(String)`. The client wrapper is
`com.sdmc.microcast.common.MicrocastManager` in the framework jar
`/vendor/framework/com.sdmc.microcast.settings.jar`. Unless a command is one of the
specially handled ones (0x500B, 0x5018, 0x502C/D, 0x5064-0x506A), the int params are
truncated to bytes and sent as-is.

| `MicrocastManager` method | CMD | User-facing location |
|---|---|---|
| `getMV56Version` | 0x5001 | Optical settings, "version" |
| `setMV56VerticalKeystone(-40..40)` / `get...` | 0x5003 / 0x5004 | Optical settings, "Vertical keystone Correction" |
| `setMV56AutoKeystone(bool)` / `get...` | 0x5016 / 0x5021 | "Auto keystone correction" |
| `setMV56AutoFocus(bool)` / `get...` | 0x501A / 0x5022 | "Auto focus correction" |
| `setMV56MaunalFocusUI()` | 0x501B | "Manual focus correction" (opens the MV56 OSD) |
| `setMV56OutOfFocus(bool)` / `get...` | 0x502A / 0x502B | "Thermal defocus auto compensation" |
| `setMV56ElectricFocusLeft/Right(step)`, `getMV56CurrFocusStep` | 0x5027 / 0x5028 / 0x5029 | no caller found |
| `setMV56ProjectLocation(1..4)` / `get...` | 0x5009 / 0x500A | "Projector mode" |
| `setMV56ColorTemp(1..4)` / `get...` | 0x500B / 0x500C | "Color temperature" |
| `setMV56ImageMode(0..3)` / `get...` | 0x5018 / 0x5019 | "Image mode": Auto / Standard / Battery / Conference |
| `setMV56HDMI()` | 0x500F | System Settings main menu, "HDMI" |
| `setATVSpeaker6W()` | 0x5005 | hidden key code (see 3.1) |
| `disableV56Keyboard()`, `setMV56Recovery()` | 0x5006, 0x5017 | System Settings, Factory reset |
| `getMV56BatteryCapacity/ChargerStatus/HeadsetStatus/BatteryInfo` | 0x501C / 0x501D / 0x501E / 0x5020 | (service-internal, launcher widget) |
| `setMV56PowerOff()` | 0x501F | |
| `setMV56Volume/Mute`, `setMV56FactoryTest`, `setMV56OTA` | 0x5010-0x5012, 0x5002, 0x5014 | no caller found |
| `setMV56USBUpgrade()`, `setOTAUpgrade(0)` | 0x5064 -> 0x5065 -> 0x5015 -> 0x5013 | Optical settings, "Update" / USB upgrade (section 5) |

### 4.2 Broadcasts sent by the service

| Action | Extras | Trigger |
|---|---|---|
| `com.sdmc.microcast.autokeystone` | `auto_keystone_value` (String, -40..40) | MCU event 0x5032 |
| `com.sdmc.microcast.chargerchanged` | `charge_status` (String "0"/"1") | MCU event 0x5034 |
| `com.sdmc.microcast.lowpower` (sticky) | `lowpowermode` (boolean, capacity <= 20) | change detected while polling 0x501C. TMS has a `MicrocastPowerReceiver` for it. |
| `com.sdmc.microcast.factoryback` | - | MCU event 0x5031 |

Content provider write: `content://tvlauncher.widget/widget` gets `battery_capacity`
(the value 1000 means charging).

### 4.3 Configuration (`/vendor/etc/sdmc_microcast_params.xml`)

- `service_switcher=1`: setting 0 disables all UART traffic.
- UART parameters (section 1).
- `battery_params`: `enable=1`, `time_interval=60`.
- `touchpad_params`: `enable=1`, `prompt_sound_enable=0`, `center_keycode_trigger=0`.
- `upgrade_params`: `projector_upgrde_device_partition=/mnt/rsv/`,
  `ota_projector_upgrade_path=/sdcard/Download/`, `upgrade_name=MERGE.bin`, `ota_push=1`,
  `server_mode=1` (Anker).
- `remote_upgrade_params` (BLE remote, unrelated to the UART).
- `out_of_foucus_params/min_support_version=V0.0.18_20190420`.
- Code defaults that the XML can override: `temp_timeout` is 1 800 000 ms (the Conference
  heat warning), and `battery_protection_check_*` defaults to enabled with minimum
  version `V0.0.25_20220831`.

---

## 5. MV56 / light-engine firmware upgrade (MERGE.bin): documented only, DANGEROUS

> **Do not reproduce this without a full backup and a recovery path for the MV56.** A
> failed or interrupted upgrade, or the wrong image, could leave the projector side with
> no working light engine. Nothing visible from the SoC suggests a way to recover the MV56
> other than repeating this procedure. `tools/nebula-mcu.py` refuses to send 0x5013,
> 0x5014, 0x5015 and 0x5017.

The SoC never streams firmware over the UART. Instead **the SoC turns itself into a USB
mass-storage gadget, and the MV56 reads `MERGE.bin` from it** **[code, inferred
mechanism]**. The XML comment for `projector_upgrde_device_partition` reads
"ATV作为Device后所使用的分区", "the partition used once the ATV acts as a (USB) device".

Sequence (`ota.z`, `ota.t`, and `MicrocastManager.setUpgrade` in the jar):

1. **Pre-checks**: not in low-power mode (capacity > 20 %), and at least 20 MiB free in
   `/data`.
2. **Disable the touch panel**: 0x5006 (`sync.d.a()`).
3. **Stage the image**: copy `MERGE.bin` to **`/mnt/rsv/MERGE.bin`**.
   - USB path: the source is `<first mounted USB volume>/MERGE.bin`.
   - OTA path: the source is `/sdcard/Download/MERGE.bin.temp`, downloaded from
     `https://display.goroav.com/v1/display/upgrade/rom/fetch-rom-upgrade` with
     `rom_name=NBUI_v56`. The download is MD5-checked, and the source file is deleted
     after copying.
   - Binder command 0x5064 (`COMMAND_ATV_MOVE_MV56_PKG_TO_RSV`) does this step.
4. **Wait 5 s.**
5. **Expose the storage over USB** (0x5065 `COMMAND_SET_ATV_USB_MODE`, `ota.z.a(cb)`):
   `Settings.Global adb_enabled=1`, then `setprop sys.usb.config mass_storage`. In
   `init.amlogic.usb.rc` this sets the gadget `idProduct=0x4e42`. The LUN backing file
   (presumably the `rsv` partition) is set up elsewhere **[unknown]**.
6. **UART 0x5015 SET_MV56_USB_PATH `[0]`**: selects the source.
7. **UART 0x5013 SET_MV56_UDISK_UPGRADE** (no params): the MV56 starts flashing. A dialog
   says "Do not SHUT DOWN the projector during the update".
8. When finished, the MCU sends **0x5035**. Android clears its settings cache, sets
   `adb_enabled=0` (which drops the gadget), and reboots.

Implications:

- The MV56 has a USB host port wired to the SoC's OTG/device port, or there is an
  internal hub **[inferred]**.
- The format of `MERGE.bin`, the meaning of USB_PATH 1, and how 0x5014 SET_MV56_OTA
  differs are all **[unknown]**.
- 0x5017 PROJECTOR_RECOVERY and 0x5002 FACTORY_TEST are not upgrades, but their effects
  are undocumented. Treat them as risky.

### 5.1 Remote-control firmware upgrade: not via the MCU

`b.b.a.f.*` upgrades the BLE remote ("NEBULA Remote", "RemoteB009[A]") over GATT. It uses
HID service 0x1812, vendor characteristics, packet headers `5C F0`/`5C F1`/`5C 85`/`5C 84`,
16-byte chunks, and the image `/system/etc/BleRemoteUpgrade/remote.bin`. The MCU UART is
not involved.

---

## 6. Things that are risky or unusual

- **Light-engine firmware upgrade** (section 5): 0x5013, 0x5014, 0x5015. The worst
  brick risk.
- **0x5017 PROJECTOR_RECOVERY**: resets MV56-side settings (keystone, orientation, colour,
  possibly calibration?). Its scope is **[unknown]**.
- **0x5002 FACTORY_TEST**: unknown mode. It might change how the MCU handles keys or
  power.
- **0x5006 DISABLE_KEYBOARD** has no matching enable. You would lose the touch panel until
  a reboot (or longer?).
- **Colour temp 4 / Conference mode** runs the light source at maximum. The vendor shows
  a heat warning after 30 minutes. A Linux port should not leave it on unattended.
- **0x501F POWER_OFF** and the 0x5030 power requests: getting the power handshake wrong
  could leave the board half-powered (battery drain) or cut power under a running OS.
- **SoC-side robustness bugs that a reimplementation does not need to copy**:
  - Responses are matched by serial only.
  - Timeouts never call the callback and flush the whole queue.
  - A receive buffer that fills with garbage that has no `AA` byte is never flushed, so
    the receiver can stall permanently once 200 bytes accumulate.
  - The trailing-escape decode bug (2.4).
  - The touch-key validator.
- The service enables **adb** (`adb_enabled=1`) during every MV56 upgrade and only disables
  it again on 0x5035.

---

## 7. What is still unknown (needs live UART sniffing)

1. ~~How the auto-keystone event (0x5032) encodes negative values.~~ **Answered
   2026-12-07** (driver `trace`, projector tilted by hand): two bytes,
   `[sign, magnitude]` with sign 1 for >= 0, like GET_KEYSTONE: `01 1f` = 31,
   `00 07` = -7, `01 00` = 0. Sent once per settled tilt, every 5-10 s while the
   projector is being moved; nothing while it is still.
2. **Focus motor**: the direction of 0x5027 vs. 0x5028, the step range, the 0x5029
   response format, whether the MCU sends anything during manual-focus UI or autofocus,
   and how the manual-focus OSD receives user input.
3. Semantics of the **unnamed commands** 0x5023, 0x5024, 0x5025, 0x5026, 0x502E, and
   whether 0x5026 `[1]` is required before the light engine shows a picture.
4. **Power handshake**: what the MCU does after 0x501F or 0x5023, how long it waits before
   cutting power, what sends 0x5030 (power button? battery?), and whether the MCU needs
   heartbeat ACKs (0x5033) to keep the SoC powered.
5. **HDMI input**: ~~how to return to the SoC's video~~ only by restarting the SoC
   (power cycle, or IR 0x8B twice; [oddities.md](oddities.md)). The light engine
   handles the remote's volume keys itself there.
6. The response formats of 0x5005, 0x5029, 0x502A/B and 0x5020 on real hardware, and the
   battery telemetry units.
7. Whether the MCU ever sends 0x5037 or other unhandled ids (the SoC would ignore them
   silently).
8. Whether the MCU retries un-ACKed events, and whether it ever originates a serial other
   than 1.
9. Any GPIO, reset or wake lines between SoC and MCU (none appear in the Java code), and
   whether the MCU wakes the SoC from suspend via UART activity.
10. The mainline DT node and pinmux for ttyS4 (AO UART B pins) on this board.
11. `MERGE.bin` format and the meaning of USB_PATH = 1 (for documentation only).

Suggested approach: tap the SoC TX and RX lines of ttyS4 with two USB-UART adapters
(RX only) while using the stock firmware. Use `tools/nebula-mcu.py decode`, or a small
two-port variant of `monitor`, to label the traffic. Exercise the optical-settings menu,
manual focus, auto keystone (tilt the unit), the touch panel, power key short and long
presses, charger plug and unplug, HDMI, and suspend/resume. Alternatively, enable the
service's own logging (it is already on: `log_switcher=1`, tag `MicrocastService`) and
capture `logcat -s MicrocastService` while doing the same. That shows the same hex
dumps without opening the case.

---

## 8. Reference client

`tools/nebula-mcu.py` implements the framing, checksum, escaping and the
request/retry logic, and adds:

- `monitor [--ack]`: decodes incoming frames. With `--ack` it answers MCU events the way
  Android does.
- `decode` / `encode`: offline helpers.
- Read-only GETs.
- Focus, keystone, orientation, image mode, colour temperature and HDMI setters.

It was checked against the frames in `backup/logcat-boot.txt` and against a simulated
MCU on a pty. It has not been run against real hardware.

---

## 8. Verified on hardware under mainline Linux (2026-12-07)

Checked with `tools/nebula-mcu.py` over a TCP bridge to `/dev/ttyAML2`, then
with the kernel driver (`kernel/drivers/nebula-mcu.c`).

- **The MCU repeats an un-ACKed event back to back** (~1 ms apart, without
  end) until the SoC answers with type 0x06. This settles open question 8.
  Anything that holds the port must ACK.
- MCU firmware on this unit: `V0.0.28_20240203`.
- 0x5020 battery info, real frames: `64 20 40 01 38 80 07 D0 00 00 00 00 00 29`
  (100 %, 8256 mV, adapter 1 = PD, 14464 mV, 2000 mA, not charging, 41 °C) and,
  on battery, `61 1F 40 FF 00 00 00 00 00 00 06 00 00 2A` (97 %, 8000 mV,
  adapter 0xFF = none, 1536 mA discharge, 42 °C). So it is a 2-cell pack; the
  units are mV, mA and °C as inferred; adapter 0xFF means unplugged.
- 0x501D reads 1 while a charger is attached even when full (charge current 0).
- 0x5004 keystone at 0 reads `01 00` (sign byte 1 = non-negative).
- Focus: 0x5027 `[n]` **raises** the 0x5029 position by n, 0x5028 lowers it
  (42 → 47 → 42 → 39 → 42). The motor and the counter agree.
- Touch keys (0x5036): indices as in 3.5 (VOL+ 6, UP 5, LEFT 3, DOWN 2,
  RIGHT 7, BACK 8). **The first touch after a while arrives as index 9**
  ("unlock") instead of the key touched; the panel wakes on it.
- The centre key (index 4) is a tap: press and release arrive ~14 ms apart.
  Volume down is index 1.
- **0x5032 (auto keystone result) is `[sign, magnitude]`** like 0x5004: `01 00`
  was sent when the charger was plugged in, right after the 0x5034 `[01]`
  charger event. This answers the encoding question in 3.2.
- 0x5025 and 0x5026 `[1]` are answered with status OK; the picture was
  already on, so their effect is still unknown.
