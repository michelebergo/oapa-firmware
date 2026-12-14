# OAPA Firmware

Reference firmware for **OAPA-compatible automated polar alignment platforms**. It works with the [N.I.N.A.](https://nighttime-imaging.eu/) Three Point Polar Alignment (TPPA) plugin and with ASIAIR's polar alignment.

An OAPA platform sits between tripod and mount and adjusts the mount's **altitude and azimuth** with two stepper motors. Since 1.3.0 the **board runs the alignment itself**: it is given the polar alignment error (by TPPA over USB or WiFi, or by ASIAIR), decides every move, and stops at the tolerance. It also calibrates itself: steps per arcminute and backlash of each axis.

> **ASIAIR support is experimental.** The chain from ASIAIR's polar alignment to the board's loop has been checked on the sky; a full calibration and alignment with the motors driving the platform has not yet been done with ASIAIR. The TPPA path has been tested on the bench with real motors.

## Supported platforms

The firmware is **platform-agnostic**: it drives two stepper motors in steps and learns how they move the mount. Any design that converts two motor rotations into altitude and azimuth adjustments of the mount can be used, for example:

- **Wedge-style platforms** — a tilting plate for altitude and a rotating base for azimuth, placed between tripod and mount
- **Lead-screw / linear-actuator designs** — a screw pushing the altitude plate, a second one (or a rotary stage) for azimuth
- **Worm-gear or belt-reduction rotary stages** on both axes
- **Motorized alt-az adjuster retrofits** — motors replacing the manual alt/az adjustment knobs of an existing wedge or mount base

None of the mechanical parameters need to be configured: the board's **calibration** measures the steps per arcminute and the backlash of each axis on the polar alignment readings, and the correction steps scale with the measured error. High gear reductions (1:20, 1:100, …) for heavy payloads work out of the box. If the reduction is known, the TPPA plugin can also compute the factor from it.

Practical requirements for the mechanics:

- Both axes must be able to move **in both directions** while under the full load of the mount and rig
- A total adjustment range of **±1-2°** per axis is plenty (get within that range by hand first)
- Backlash is acceptable — it is measured by the calibration and compensated — but the axes must not slip or shift under load
- The azimuth motor goes on the X axis and the altitude motor on the Y axis
- Endstops are optional on both axes (used only for homing) and **disabled by default**: an axis without one simply zeroes in place

## Hardware

The reference implementation targets:

| Component | Reference part |
|---|---|
| Controller board | FYSETC E4 v1.3 (ESP32) |
| Stepper drivers | 2× TMC2209 (UART mode) — or any STEP/DIR driver, see below |
| Motors | 2× NEMA17 stepper (or similar), one per axis |
| Endstop | Optional, per axis — see below; a two-motor build needs none |

Pinout (FYSETC E4 v1.3):

| Signal | GPIO |
|---|---|
| Enable | 25 |
| X step / dir | 27 / 26 |
| Y step / dir | 33 / 32 |
| X endstop (azimuth, optional) | 34 (X-min port) |
| Y endstop (altitude, optional) | 35 (Y-min port) |
| TMC UART | 15 |

### Plain STEP/DIR drivers (A4988, DRV8825, LV8729, ...)

The firmware only uses the TMC2209 UART to set run current, hold current and microsteps. Motion itself is STEP/DIR pulses, the same for every driver family, so a bare ESP32 dev board with StepStick-style drivers works too. Build the `esp32_stepdir` environment (it sets `DRIVER_TMC2209=0`): the `TMCStepper` library is then not used, and the `C`/`H`/`S` commands are still answered with `ok` but have no effect.

What moves to the hardware in that case:

- **Run current**: the Vref trimmer on each driver module. Neither driver lowers the current when idle the way the TMC2209 does, so the motors sit at run current whenever the board is powered — set Vref on the conservative side.
- **Microsteps**: the MS/MD jumpers on the module. 16 is the firmware default and the A4988 maximum; the calibration measures the real steps per arcminute anyway, so any setting works as long as it does not change afterwards.
- **Logic level**: the ESP32 drives 3.3 V signals. Power the A4988's logic supply (`VDD`) from the 3.3 V rail, not 5 V, otherwise the step pulses sit too close to its input threshold. The LV8729 and DRV8825 accept 3.3 V logic directly.
- **Enable**: active LOW on these modules, as on the TMC2209, so `ENABLE_PIN` needs no change.

### Arduino Uno with DC motors (experimental)

`uno/oapa_dc_uno/oapa_dc_uno.ino` is a separate sketch for a platform driven by two DC gear motors with quadrature encoders through an L298, on an Arduino Uno. It is not a build of this firmware: it answers the hand-move commands of the protocol (`?`, `!`, `$H`, `$J=`, `X<n>`, `Y<n>`) over USB, with one encoder count as one step, so a host drives it like a 1.2.3 stepper board. There is no servo loop: a move runs until the count is reached, slows down near the target and covers the last counts in short bumps. The alignment commands of protocol version 1 are answered `ok` like any unknown command, so the board does not align by itself, and there is no WiFi or web page.

Wiring, bench commands and tuning constants are in the comments at the top of the sketch. Upload it with the Arduino IDE (board: Arduino Uno). It reports its own version in `$D?`, a diagnostic query that is not part of the protocol. Moves from a serial terminal and the hand moves of the TPPA plugin have been confirmed on real motors by a first tester; a calibration and an alignment on the sky have not been done yet. How early a move starts to slow down is learnt from the motor, move after move, and so is the length of the bumps that cover the last counts (new in 0.5, checked on the tester's motors: a bench sequence ended on the target count on both axes). A move whose count does not get further from its start is given up and the motor stopped, so a missing encoder or a missing encoder channel cannot leave a motor running; `$D?` reports which of the two it was.

## Web page and WiFi

The board serves a phone page for use with ASIAIR: live error and chart, start/stop of the automatic alignment, an arrow pad for hand moves, calibration, settings, motor direction per axis, event log and firmware update.

- **First start**: the board opens a WiFi network named `OAPA-setup`; join it and enter the network the ASIAIR uses (2.4 GHz only). The board then joins that network; its address shows in the router's device list and in the page's event log.
- **Name on the network**: since 1.3.6 each board takes its own name from its MAC, `oapa-a1b2c3`, reachable as `http://oapa-a1b2c3.local`. The name is written at the bottom of the page, in the event log when the board joins, and in `/api/status`. Up to 1.3.5 every board answered to `oapa.local`, so two boards on one network fought over that name and one of them stayed unreachable.
- **Motor direction**: each axis can be set to turn the other way (System tab), like swapping two wires of its motor. It is saved on the board and applies to every move. Set it so that the arrows mean what they say: **AZ + turns the base clockwise seen from above** (the azimuth of the polar axis increases), **ALT + raises the polar axis**. The board's own alignment does not depend on it (it measures the direction), but the `$R=` moves of the Alpaca driver and the arrows of the page do.
- **Firmware update over WiFi**: from the System tab, protected by a password set on the page. When the browser has internet, the page checks the installer site for a newer release and offers to install it: the page downloads the image and sends it to the board, which keeps its settings. Without internet the file upload is the way to update.

## Serial protocol

The protocol on its own, for anyone implementing it on another device, is in [PROTOCOL.md](PROTOCOL.md). This section lists what this firmware answers.

115200 baud, 8N1, newline-terminated commands, GRBL-flavoured. The same protocol is served over WiFi on **TCP port 2323** (one client at a time, the newest connection wins).

| Command | Meaning |
|---|---|
| `?` | Status query — replies with the status frame below |
| `!` | Stop — decelerates both axes to a halt (since 1.2.1); also ends an alignment the host is feeding |
| `$H` | Home each axis: against its endstop if it has one, otherwise zero in place |
| `$J=G91G21X<n>F<f>` | Relative jog (steps); `F` sets the step rate for that move |
| `$J=G53X<n>F<f>` | Absolute jog (steps); `F` sets the step rate for that move |
| `X<n>` / `Y<n>` | Direct relative move in steps |
| `CX<mA>` / `CY<mA>` | Set run current (milliamps) |
| `HX<pct>` / `HY<pct>` | Set hold current (percent of run current) |
| `SX<n>` / `SY<n>` | Set microsteps |

Note the **type-first** shape of the driver commands: the letter that selects *what* comes before the letter that selects *which axis* (`CX600`, not `XC600`). Anything unknown is acknowledged with `ok` and ignored, which makes a wrong shape invisible on the wire.

Alignment commands (since 1.3.0), used by the TPPA plugin:

| Command | Meaning |
|---|---|
| `$E=<az>,<alt>` | One polar error reading, arcminutes. The first reading of a stream starts an alignment (after a calibration if the board has no factors) |
| `$F=<fx>,<fy>` | Steps per azimuth / altitude arcminute, when the host knows them |
| `$B=<axis>,<mode>,<plus>,<minus>` | Backlash of one axis: mode `O`ff, `S`oft, `F`ull or `U`nidirectional; arcminutes entering the positive / negative direction |
| `$T=<arcmin>` | Alignment tolerance (the host's own, so both stop at the same error) |
| `$M=<arcmin>` | Largest single correction, 1–180 arcminutes; until sent, the move cap saved on the board applies |
| `$M?` | The largest move cap `$M=` accepts (since 1.3.2) and, since 1.3.7, the cap set on the page that bounds a `$R=` move: `<M|max:180|cap:30|>`. Firmware before 1.3.2 answers `ok`; its limit is 120 |
| `$P?` | The protocol version (since 1.3.3): `<P|protocol:1|>`. The TPPA plugin aligns only with a device that answers it |
| `$A=1` / `$A=0` | Start / stop an alignment |
| `$C=1` / `$C=2` / `$C=0` | Calibrate, then align / calibrate only / stop a calibration |
| `$L?` | Alignment status, one line: `<L|phase:...|outcome:...|moves:...|az:...|alt:...|plan:...|reason:...|>` |
| `$K?` | Calibration status and result: `<K|state:...|x:<factor>,<sign>|y:...|xplay:<+>,<->,<mode>|yplay:...|reason:...|>` |
| `$G=<seq>` | The board's event log, one event per command (since 1.3.1): the oldest event after `seq`, `<G|seq:...|last:...|ms:...|code:...|text:...|>`, or `<G|seq:-|last:...|>` when nothing is newer. `last` below the `seq` asked for means the board restarted |

A malformed alignment command replies `error`. The `F` feed value is honored from **1.2.1** onward (clamped to 50–3000 steps/s). Driver settings are **not persisted**: they return to the defaults below on every power-up, so a host should push its values after connecting.

Status frame:

```
<Idle|MPos:123.00,-45.00,0.00|V:1.3.0|>
```

- `Idle` / `Run` / `Home` — machine state
- `MPos` — X, Y, Z positions in steps (Z unused)
- `V` — firmware version (since 1.1.0), shown in the plugin's panel. What the device can do is decided by `$P?`, and the plugin warns about a device that does not answer it.

## Endstops

Both axes can have a homing switch, and both are **disabled by default** — a two-motor build needs no wiring and no changes. Enable one per axis at the top of `src/oapa_protocol.inc` (`X_ENDSTOP_ENABLED`, pin, `INVERT`, homing direction).

⚠️ **ESP32 hardware note**: GPIO34–39 are input-only and have **no internal pull resistors**, so `INPUT_PULLUP` silently does nothing there. Before enabling an endstop on those pins, wire an external pull-up (switch to GND, `INVERT=true`) or pull-down (switch to 3V3, `INVERT=false`) — a floating pin false-triggers.

Homing is bounded by `HOMING_MAX_TRAVEL` (200 000 steps): a switch that is enabled but never seen makes the axis give up and zero in place instead of seeking forever.

## Defaults

| Setting | Default | Notes |
|---|---|---|
| Run current | 600 mA | per axis, set with `CX`/`CY` |
| Hold current | 25% of run | lowered from 50% in 1.2.2 — it flows continuously from power-up, and heating goes with the square of the current |
| Microsteps | 16 | set with `SX`/`SY` |
| Step rate | 2000 steps/s | used when a jog carries no `F` value |

## Installing

The installer at **https://mblabtech.com/oapa-firmware/** writes the latest release over USB from Chrome or Edge on a computer: connect the board, press Install under your board and pick its port. Answer no when it asks to erase the device to keep the board's settings (WiFi, update password, calibration); answer yes coming from 1.2.x. A board on WiFi is updated from its own page afterwards: the System tab offers each new release and installs it over WiFi.

## Building and flashing

This is a [PlatformIO](https://platformio.org/) project:

```
pio run -e fysetc_e4 -t upload        # FYSETC E4, TMC2209 drivers
pio run -e esp32_stepdir -t upload    # any ESP32 with STEP/DIR drivers
```

Once the board is on the network, later versions can be uploaded from the page (System tab) with the `.pio/build/<env>/firmware.bin` file. Host tests: `tests\host\run_tests.bat` (MSVC). `tools/check_verbatim.py` checks that the serial protocol region is unchanged from 1.2.3.

Releasing a version: build both envs, tag it, publish the release with `oapa-firmware-<version>-<env>.bin` for each env, then rebuild the installer site. The site lives on the `gh-pages` branch, checked out as a worktree next to this repository in `../oapa-firmware-pages`:

```bash
git worktree add ../oapa-firmware-pages gh-pages   # first time only
rm -rf ../oapa-firmware-pages/firmware/<previous version>
python tools/make_pages.py <version> --apps <dir with the release images> --out ../oapa-firmware-pages
git -C ../oapa-firmware-pages add -A && git -C ../oapa-firmware-pages commit -m "Installer site for firmware <version>"
git -C ../oapa-firmware-pages push
```

The site keeps only the latest version. The board's own update check reads `versions.json` from the `gh-pages` branch on raw.githubusercontent.com, so it sees a new release as soon as that branch is pushed, before GitHub Pages has rebuilt the site.

The single-file `oapa.ino` for the Arduino IDE ends at 1.2.3; it stays in the history of this repository.

## Versioning

`FW_VERSION` in `src/main.cpp` is bumped on every change in what the board does. The version is reported in the status frame so the host can detect outdated firmware.

| Version | Changes |
|---|---|
| 1.3.6 | Each board takes its network name from its MAC, `oapa-a1b2c3.local`, so several boards can share a network; the name is shown on the page and reported in `/api/status` |
| 1.3.5 | The page reads the newer release from raw.githubusercontent.com: in 1.3.4 the check went to an address that redirects, which the browser does not follow, so it never offered anything |
| 1.3.4 | The page offers a newer release from the installer site and installs it over WiFi; `/api/status` reports the board type |
| 1.3.3 | `$P?` reports the protocol version; [PROTOCOL.md](PROTOCOL.md) describes the protocol on its own, for other devices |
| 1.3.2 | Move cap up to 180' (page and `$M=`); the page asks before saving one above 120'; `$M?` reports the limit so a host reads it instead of assuming it |
| 1.3.7 | `$R=`/`$R?`: a relative move in arcminutes on both axes, with the board's factors and backlash legs, bounded by the page's move cap, for the Alpaca driver and any host that does not run the board's own loop; `$M?` reports that cap; `$I?` identity; `$K?` reports factors pushed with `$F=`. Direction rule: AZ + turns the base clockwise seen from above, ALT + raises the polar axis |
| 1.3.1 | `$G=`: the host copies the board's event log, which now records every leg of an alignment move, backlash included; `$L?` and `$K?` carry the whole reason instead of cutting it at 95 characters |
| 1.3.0 | The board runs the alignment: error from TPPA over USB or WiFi (TCP 2323) or from ASIAIR; calibration of factors and backlash; corrections on both axes at once; largest single correction settable up to 120' (page, or `$M=` from the host); phone web page with arrow pad and motor direction; firmware update over WiFi. PlatformIO project; serial protocol of 1.2.3 unchanged |
| 1.2.3 | `DRIVER_TMC2209` build switch: plain STEP/DIR drivers (A4988, DRV8825, LV8729, ...) without the TMCStepper library; protocol unchanged |
| 1.2.2 | Hold current default lowered to 25% |
| 1.2.1 | `F` feed value sets the step rate of a jog (clamped 50–3000); new `!` stop command |
| 1.2.0 | Axis-first restructure; endstops optional per axis and disabled by default; homing travel limit; opt-in soft-limit guard |
| 1.1.0 | `V:` version field added to the status frame |

## Using it with N.I.N.A.

**Controller aligns** needs a TPPA version with OAPA controller support, coming in a TPPA update. With the TPPA released today the board works as with 1.2.3: the serial protocol is unchanged.

1. Install the Three Point Polar Alignment plugin
2. In the plugin options, select **OAPA** as the alignment system; in the OAPA panel choose USB (the plugin scans the COM ports) or WiFi (the board's address) and connect
3. Press **Calibrate** once, with the camera pointed at the sky (or let the board calibrate by itself on the first alignment)
4. Start TPPA with **Controller aligns** on — the board drives the platform until TPPA's tolerance is reached

## Using it with ASIAIR

Experimental — see the note at the top.

1. Put the board on the ASIAIR's network (see *Web page and WiFi*)
2. Start the polar alignment on ASIAIR and open the board's page on the phone
3. Calibrate once from the page, then press **Start automatic** when ASIAIR reaches the adjustment step

## License

MIT — see [LICENSE](LICENSE).
