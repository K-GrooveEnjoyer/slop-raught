everything changed is slop btw
<p align="center">
  <img src="assets/pair-raught-banner.png" alt="Pair-Raught" width="520">
</p>

# Pair-Raught

Firmware for an nRF52840 that takes input from a Valve Steam Controller over Valve's own RF protocol and
presents it to a Nintendo Switch 2 as a Pro Controller, a Switch 2 Pro Controller or a pair of Joy-Con. It
also wakes the console from sleep over BLE.

*Raught* is the past tense of *reach*. It reaches a console that is asleep, and it reaches across two
systems that were never meant to touch.

Pair-Raught is an independent project. It is not affiliated with, endorsed by or sponsored by Nintendo or
Valve. Nintendo Switch, Joy-Con, Valve, Steam and Steam Controller are trademarks of their respective owners.

> **This is a modified version** of [Inriconus/pair-raught](https://github.com/Inriconus/pair-raught),
> based on v0.2.2. The changes are listed under [Changes in this fork](#changes-in-this-fork). Report
> problems with them here, not upstream.

## What it does

**Steam Controller in, Nintendo controller out.** The controller pairs to the puck the way it pairs to
Valve's own dongle, over RF. The console sees the controller type you picked, with buttons, both sticks,
motion, and rumble.

**Wakes a sleeping console.** Hold the QAM button (Quick Access Menu), the one with three dots between
the trackpads, for half a second. The puck hands its radio to BLE, wakes the console, presses B to clear
the lock screen, and hands the radio straight back to RF. It wakes from every controller type: any type
but the Switch 2 Pro Controller restarts once as one to do it, then comes back as itself. Waking is the
point of the BLE support; it is not a general BLE controller mode.

**Chimes on the controller.** A short melody plays before a wake, and another before the puck restarts as a
different controller type, so a button held for seconds is not answered with silence. They play through
the controller's own haptics. Each type has its own chime, edited on the config page on a pitch-by-time
graph: notes can overlap across haptics, slide, and add a buzz on the rumble motors, and a MIDI file can
be imported as a starting point. Each chime can be turned off.

**Controller types.** The puck is one of these to a console, kept across power-ups until another is
picked, on the config page or by holding all four back paddles plus a face button for two seconds (the
hold time is a setting):

| Hold back 4 + | Type |
|---|---|
| B | Pro Controller |
| B + R1 | Pro Controller, with the right trackpad as a USB mouse |
| A | Switch 2 Pro Controller |
| X | Joy-Con pair |
| Y | the Steam dongle, for one power-up |

The Switch 2 Pro Controller is copied from a real one: the console draws it as one, and the upper back
paddles (L4 and R4) become its GL and GR buttons. Sticks, motion with calibration, and rumble all work,
and plugging it in registers the puck for waking. The gyro's strength is set per axis on the config page,
and the trackpads can stand in for the sticks. It has no serial console and no mouse, since the real one
has neither.

The Joy-Con pair is two controllers from one puck: a right Joy-Con over USB and a left one over BLE,
sharing the radio with the Steam Controller. The console treats them as one pair. While the right trackpad
is touched, the right Joy-Con becomes a mouse the way a real one does lying on a table, which games such
as Star Fox use. Both halves carry motion. The left Joy-Con registers with the console once, the first
time, from Change Grip/Order. Switching to or from the pair takes the puck off USB for a few seconds, as
an unplug does, so a game in progress asks for the new controller by itself.

The Steam dongle identity is how a controller gets paired to the puck through Steam in the first place.
Without a controller to hold the chord, such as one paired away to another puck, replug the puck three
times in a row, pulling it within a second or two the first two times. The third power-up is the Steam
dongle.

**Off is off.** In every controller type, with the Steam Controller turned off for about five seconds,
the puck leaves USB, so the console frees its player slot, and comes back when the controller does. A puck
plugged in with the controller off waits for it the same way.
Steam + Y, held a quarter of a second, turns the controller off.

**C from the controller.** Steam + View presses C, on a Pro Controller 2 or a Joy-Con pair.

**Configures itself.** In dongle mode the puck appears as a small read-only USB drive holding a config
page. Open it in Chrome, Edge or Firefox and it talks back to the puck over WebSerial. Nothing to install,
and no copy of the page that can disagree with the firmware behind it.

**Motion, rumble, and a trackpad mouse.** The IMU reaches the console and its calibration survives a power
cycle. Rumble arrives from the console and is relayed to the controller over RF. In the "Pro Controller,
with mouse" type the right trackpad drives a USB mouse, which works in games that take one, such as
Factorio. The console's own menus and Nintendo's games do not use a USB mouse; games built for the
Joy-Con mouse, such as Star Fox, need the Joy-Con pair.

## Changes in this fork

Settings are on the config page. On a fresh flash everything here is off or neutral, except the input
spy's output and the two items under "Always active".

**Low latency** (Puck tab). RF poll and USB service on a fixed 4 ms deadline instead of a 10 ms sleep
after each pass. Pro Controller and Pro Controller 2 only. As a Pro Controller 2, each pass decodes the
whole radio reply and then sends one report with the newest input. Input age
when the console read it, one session each on one unit (42 s off, 137 s on):

| | Off | On |
|---|---|---|
| Average | 8.0 ms | 2.5 ms |
| 99th percentile | over 15 ms | under 5 ms |
| New input per second | 89 | 250 |

Age counts from the puck receiving the input. Latency inside the controller, the console and the display
is not included. The two sessions were on different RF channels.

**Stick snap-back filter** (Sticks tab). A released stick springs through center. Measured on one
controller, the overshoot reached 73 to 79% the other way and was back through center within 16 ms. After a
release the filter holds the output at center until one of:

- the stick is at 95% or more
- it has been past *Real move* on one side for 20 ms
- *Thumb hold* has passed with the touch sensor still active
- *Window* has passed

| Setting | Default | Suggested start |
|---|---|---|
| Window | 0 ms (off) | 60 ms |
| Real move | 30% | 20% |
| Thumb hold | 40 ms | 45 ms |

The cost is delay on a reversal through center, in simulation at 4 ms per report: about 12 ms for a full
one, 16 ms at 60%, and up to *Thumb hold* below *Real move*. Other stick movement is not delayed.

*Real move* is not used while *Window* is under 20 ms; the page disables it. **Auto-tune** measures the
sticks in hand: flick each ten times, with the filter off for the run, and it sets *Window* and *Thumb hold*
to the longest the output stayed more than 5% past center on the far side, plus one report. The output is
what the console gets, after the deadzone and response curve, so run it again after changing the curve.
(Through fork.5 it timed the raw stick coming to rest within 4%, which gave about three times the window.) On the unit
tested, Window 15 and Thumb hold 10 with the Relaxed curve let one bounce in a run of flicks through.

**Stick deadzone** (Sticks tab). Radial, per stick, 0 to 40%, rescaled so full travel is still reached.
An outer deadzone, 0 to 30%, reaches full output that far short of the stick's edge.

**Stick axes** (Sticks tab). Invert either axis of either stick, or swap the sticks. Applied last, so the
viewer and the filters stay with the physical stick.

**Stick response curves** (Sticks tab). Per stick, applied after the deadzone, with direction and full
travel unchanged. Does not apply to the trackpads. With `x` the distance from center and `b` the output at
half travel, both 0 to 1:

    y = x / (x + (1/b - 1)(1 - x))

| Curve | Output at half travel |
|---|---|
| Linear (default) | 50% |
| Aggressive | 75% |
| Relaxed | 35% |
| Wide | 30% |
| Extra Wide | 25% |
| Custom | 10 to 90% |

The presets are Steam Input's. Valve does not publish them; these were measured by recording a Steam
Controller's raw stick against Steam's virtual Xbox controller, and match to within 1 to 2% of travel. The
Custom value is not on the same scale as Steam's Custom slider. Curves over 50% amplify drift around center;
use a deadzone with them.

**Stick viewer** (Sticks tab). Raw and filtered stick positions with a release log. Runs over the input
spy's wire in play, or over USB in dongle mode or as the Switch 1 Pro Controller. Dongle mode samples about
every 11 ms and under-reads the peak of a bounce; in play with low latency on it is every 4 ms.

**Profiles** (Controls tab). Four sets of the mappings, trigger points, turbo rate, trackpad options and
stick settings. The live settings are the profile in use, picked from a drop-down on the page. No restart. A
profile never used starts as a copy of the one in use. *Hotkeys*, off by default, also picks one from the
controller: all four back paddles and a d-pad direction held 0.4 s, up, right, down, left for 1 to 4, with
that many beeps. *Save to profile* stores the settings in use as another profile too (`$profile copy n`).
*Export* writes the profile in use to a JSON file and *Import* reads one into it; the profiles themselves
are kept in the puck's flash.

**Color presets** (Colors tab). For the controller type shown: the puck's defaults, the Joy-Con colors
listed on [switchbrew](https://switchbrew.org/wiki/Joy-Con) (body and buttons, as stored in the
controllers), and six Pro Controller editions with their grips, and the Pro Controller 2 and its Zelda 40th Anniversary Edition from ndeadly's design_info.md. The Pro Controller values are from GBAtemp
threads, read off owners' controllers, and are less certain than the Joy-Con list; none were found for the
Monster Hunter editions. A color the original does not carry, such as a Joy-Con's highlight, is a shade of
its body. *Random* picks a scheme.

**Trigger point** (Controls tab). The pull, 2 to 100%, at which ZL or ZR presses. 16% is upstream's fixed
point.

**Turbo** (Controls tab). Map a paddle or QAM to TURBO. Held, pressing a button toggles that button's
turbo, and the press is not sent. A button with turbo on is pressed 4 to 20 times a second while held,
starting pressed. Applies to the physical button, before mapping. Cleared when the puck restarts.

**Trackpads as buttons** (Controls tab). Per pad: an 8-way d-pad on a click or on a touch, or A B X Y on a
click. Not in the trackpad-mouse type.

**L4 and R4 as a Pro Controller 2.** A second pair of targets, GL and GR by default. Upstream fixes them.

**Pro Controller 2 colors.** Sent as design format 0x04, nine colors: the four, then ZL, ZR, the stick caps
and a ring color per stick. Format 0x01 drew both rings and the top band from one highlight. Colors saved
by an earlier build are kept, with the new ones taken from the highlight. Each color also has a hex field, and in Chrome and
Edge a Pick button that takes a color from anywhere on the screen.

**Controller battery** (Puck tab, over the input spy's wire). Level, charge state and cell voltage from the
controller's battery report (0x43). If the controller has not sent one, the line lists the report ids it
has sent instead.

**Battery shown on the console** (Puck tab). As a Pro Controller 2 or Joy-Con pair, the power byte of each
input report carries the Steam Controller's battery: level scaled to 0..9, the charging flag while it
charges, external power while it is on a cable. Upstream sends a fixed 0x23 (level 8, charging, external
power), which is still sent until the controller has reported its battery, or always with *Fixed* chosen.
The battery voltage reply is unchanged.

**Auto power-off** (Puck tab). Turns the controller off after 1 to 60 minutes with the grip sensors clear
and no button, touch sensor, trigger or stick changing. Off by default.

**In step with the console** (Puck tab). Pro Controller 2 with low latency on. The console reads the input
endpoint on its own clock, so a report waits between 0 and one read interval to be collected, and the wait
drifts as the two clocks do. With this on, each RF pass is timed so its report is handed to USB 0.6 ms
before the read: a quarter of the measured error is corrected per pass, at most 0.3 ms. In simulation with
a 4 ms read interval the wait went from 0 to 4 ms (2.0 average) to 0.6 ms average. On one unit over 48 s
it measured 0.7 ms, with an average input age of 0.9 ms; the latency readout's *USB wait* rows show it. Off
by default.

**Channel scan** (Controls tab, or `$scan start` then `$scan`). Listens on channels 2 to 80 for 1 ms after
each pass, 16 times round, with the controller connected, and reports the share of readings over -80 dBm
and the loudest reading per channel. The page ranks each channel with its neighbors and leaves out
Bluetooth's advertising channels.

**Mapping.** GL and GR are available as targets for the back paddles and QAM. Trackpads as sticks is set
per side.

**Input spy.** Mapped input state out of pin 006 as UART frames, with an OBS overlay in `tools/input-spy`.
See "Input overlay for OBS" under [Setting up](#setting-up).

**Settings in play.** With a second wire on the same adapter, the config page works while the puck is on
the console, in every controller type: all settings, the stick viewer, the gyro meter, and the play logs of
the session in progress. Changes apply as a slider moves. They are written to flash by **Save to puck**, by a
restart from the page, or when the controller turns off, so a flash write cannot stall play. See "Settings
over the wire" under [Setting up](#setting-up).

**Play logs** (Debug tab). Latency, radio link, wrong-way stick output and gyro meter. Each has its own
switch, all off by default, including the gyro meter's session, which upstream always saves. Saved when the controller turns off or changes type, never during play.

Always active:

- A controller that goes quiet in play is polled on every pass and beaconed every 50 ms for 10 s, rather
  than probed every 100 ms.
- The puck leaves USB 5 s after the controller goes quiet, up from 2 s, so a short radio dropout does not
  cost a reconnect.

If the controller drops out, try **RF channel** 76. The default, 18, is inside Wi-Fi channel 1. On the unit
measured above, lost polls were 3.9% on the default channel in one session and 0.1% and 0.7% on 76 in two.

**Settings.** Upgrading from upstream keeps them. Going back to upstream v0.2.2 resets the main settings to
defaults, because the record version is newer.

## What you need

**An nRF52840 Pro Micro board.** This is the one used to build and test everything here:
[nRF52840 Pro Micro](https://www.amazon.com/dp/B0CYLNZ6V4). Anything that presents a nice!nano compatible
UF2 bootloader should work, but nothing else has been tried. Check the SoftDevice before you flash, see
the next section.

**A USB cable that carries data.** Plenty of cables sold with small electronics are charge only. If the
board never appears as a drive or a serial port on any port you try, suspect the cable before the board.

**A Steam Controller (2026)**, and **Steam on a PC** to pair it to the puck. Pairing happens over USB with both
plugged into the same machine; there is no over-the-air pairing.

**Chrome, Edge or Firefox 151 or later** for the config page. It uses WebSerial, which Safari lacks.

**A Switch 2**, for the half of this that talks to a console.

## Before you flash: check the SoftDevice

**Do this first.** It is the difference between a board that works and one that looks dead, and there is
no error message anywhere to tell you which you have.

Plug the board in. A new one has no firmware, so it comes up in its bootloader and appears as a drive
called `NICENANO`. Open `INFO_UF2.TXT` on it and read the SoftDevice line:

    SoftDevice: S140 version 6.1.1      good, carry on
    SoftDevice: not found               stop, see "Restoring the SoftDevice" below

The firmware does not use the SoftDevice. It runs Zephyr's own link layer. What matters is that the
bootloader decides where the application starts based on whether a SoftDevice is sitting at `0x1000`.
With one present, applications start at `0x26000`, where this firmware is built to run. With none,
they start at `0x1000`, and an image built for `0x26000` lands a quarter of a megabyte away from where it
expects to be, faults on its first call, and reboots forever.

## Flashing

1. Plug the board in. A board with nothing installed comes up in its bootloader and appears as a drive
   called `NICENANO`. If no drive appears, see "Getting into the bootloader" below.
2. Copy `switch2_ll.uf2` onto that drive.
3. The drive disappears on its own within a couple of seconds and the board reboots as the puck. A drive
   called `PAIR-RAUGHT` takes its place.

That is the whole thing. No tools to install.

<details>
<summary><b>What Windows says about the copy</b></summary>

Go by the drive, not the dialog.

**This error means it worked:**

    Error 0x800701B1: A device which does not exist was specified.

The board takes the last block, flashes it, and reboots immediately, so the drive is gone before Windows
can finish the copy it thinks is still running. Nothing is wrong. Click Cancel.

**This error means you copied onto the wrong drive:**

    There is not enough space on the disk.

A puck already running this firmware presents its own drive, `PAIR-RAUGHT`, which holds the config page
and is far too small for a firmware image. It can take the same drive letter the bootloader had, so check
the volume name before copying: `NICENANO` is the bootloader and takes firmware,
`PAIR-RAUGHT` is the running puck and does not.

**No error, and the drive still sitting there after a few seconds, means it did not work.** Windows can
report a copy to a removable drive as finished while the tail of the file is still in its write cache,
and the bootloader waits for every block before it does anything. Eject the drive to force the cache out,
or copy the file again.

Either way, do not unplug the board to find out. A partly written application runs and faults, which
looks exactly like a dead board.

</details>

<details>
<summary><b>Getting into the bootloader</b></summary>

A board only lands in the bootloader by itself when it has no application to run. If yours arrived with
firmware on it, or you have flashed it before, it boots that instead and no drive appears.

**Reset it twice in quick succession**, roughly as fast as a mouse double-click. The drive appears and
stays put, waiting.

Most of these boards have no reset button. They have two exposed contacts marked **RST** and **GND**, and
you reset the board by briefly bridging them, with tweezers, a paperclip, or a scrap of wire. So the
sequence is: touch the two contacts, break contact, touch them again, all inside about half a second.

Too slow and the board just restarts into whatever it was running, so try again. Nothing is harmed by
getting it wrong.

If your board does have a button, press it twice the same way.

Check the LED to see which state you are in. A **slow pulse** means the bootloader is waiting for a file.
A **fast pulse** means an application is running and faulting, which is covered further down.

</details>

<details>
<summary><b>Reflashing</b></summary>

With the puck in dongle mode, open the config page and press **Update firmware**. The puck restarts into
its bootloader, the `NICENANO` drive appears, and you copy the new `switch2_ll.uf2` onto it. No reset
contacts needed.

As a Switch 2 Pro Controller the puck has no drive and no serial port, so from a Windows PC run
`tools/bootsel.ps1`, which asks it for the bootloader over USB. With `-Pro1` it restarts once as the
Switch 1 Pro Controller instead, which has a serial port. With `-Dongle` it restarts once in Steam
dongle mode, the way back for a puck whose controller was paired away and can no longer send the chord.

    powershell -ExecutionPolicy Bypass -File tools/bootsel.ps1

Otherwise, the same three steps as flashing. Reset the board twice as above, the bootloader drive comes
back, and you copy the new `switch2_ll.uf2` onto it.

</details>

<details>
<summary><b>Reading the LED</b></summary>

    slow pulse    bootloader, waiting for a UF2
    fast pulse    the application is faulting and resetting

A board that flashes successfully and then fast-pulses forever is almost always the SoftDevice problem
above. Enough rapid resets will trip the bootloader's double-reset detection and drop it into the
bootloader on its own, which makes it look like it went there deliberately.

</details>

## Setting up

Do these in order. The puck arrives from a fresh flash in Steam dongle mode, which is where pairing a
controller has to happen.

### 1. Pair the Steam Controller

Pairing is done by Steam over USB. There is no over-the-air pairing, so both the puck and the controller
have to be plugged into the same PC.

**If the controller is already paired to an official Valve puck, use its second slot.** The Steam
Controller holds two RF pairings. A controller that has been paired to a Valve puck is using the first
one, and pairing again without moving to the second will take that pairing away.

Slots are chosen at power-on, not with the controller running:

1. Turn the controller off. Steam + Y does it, held for a couple of seconds if Steam is not running.
   Holding the Steam button on its own also gets there eventually.
2. Hold **L1 + A + Steam** to turn it back on. That selects the second slot. **R1 + A + Steam** selects
   the first.
3. The start-up chime is different, which is how you know it took.

Then pair:

1. Plug the puck into the PC. On a fresh flash it is already in dongle mode.
2. Plug the Steam Controller into the same PC.
3. In Steam, open the controller settings and start the pairing flow for a new controller.
4. Follow it through. Steam writes the bond to the puck and matches the controller to it by serial
   number.

**A "Pairing Failed (16)" message does not mean pairing failed.** Steam writes the bond first and then
waits for the controller to answer over the radio. The error is that wait timing out, and the bond is
already on the puck by then. Unplug the controller, power it on away from the PC, and see whether the
puck picks it up before pairing again.

### 2. Pick a controller type

Dongle mode lasts one power-up. Once a controller is paired, the puck comes up as a **Switch 2 Pro
Controller** on every power-up, the default type. To get back to dongle mode later, hold the four back
paddles plus Y, or replug the puck three times quickly and leave the third one in.

For another type, hold the **four back paddles** plus that type's button for two seconds, from the table
under "Controller types" above. The puck plays that type's chime, restarts as it, and stays one from then
on. The config page can pick the type too.

### 3. Connect to the Switch 2

Plug the puck into a USB port on the console **that supplies power**. The dock's ports do. The port on
the console itself may not, depending on how it is being used.

The console shows the type you picked. Buttons, both sticks, motion and rumble all work from here.

**If the console offers a controller update**, it has newer controller firmware than the version the puck
reports. Accept it. The puck discards the update, raises its reported version to the next major version
and restarts, the way a real controller does after an update, so the offer does not come back. The
version can also be set by hand under **Reported firmware** on the config page.

For the Joy-Con pair, the left Joy-Con has to be registered once: open **Change Grip/Order** on the
console and wait for the pair to appear. After that it reconnects on its own. If the left Joy-Con never
shows up there, hold the **four back paddles + L3 + R3** with Change Grip/Order open, which offers it for
registration again.

### 4. Waking the console

Plugged in as a **Switch 2 Pro Controller**, the puck registers with the console for waking, the way a
real one does. Nothing more is needed: holding QAM wakes the console from sleep, from any controller
type. If the console is told to forget its controllers, plug the puck in as a Pro Controller 2 again.
The config page shows **Console: Registered** once a console is stored; until then QAM does nothing.

If the puck has never been plugged in as a Pro Controller 2, it can register over Bluetooth instead.
The puck has one radio, so it borrows it from RF for as long as this takes and hands it back
afterwards. The controller goes quiet meanwhile.

1. On the console, open **Change Grip/Order**.
2. Hold the **four back paddles + L3 + R3** (both stick clicks) on the Steam Controller.
3. Wait for the puck to appear and be registered. It returns to RF on its own, and gives up after two
   minutes if no console registers it.

**From a PC** instead: press **Pair with a console** on the config page, which reboots the puck into
pairing mode, then open Change Grip/Order. The console has to be in Bluetooth range of the PC.

<details>
<summary><b>Input overlay for OBS (input spy)</b></summary>

The puck can send a copy of the inputs it gives the console to a PC, for an input display on a stream
or a log of presses. Its USB port belongs to the console and its radio to the controller, so the copy
goes out of a spare pin as serial data, into any USB-serial adapter (CP2102, CH340, FT232).

Wiring, two wires:

    puck pin 006 (TX / D1)  ->  adapter RX
    puck GND                ->  adapter GND

Leave the adapter's 3.3 V / 5 V pin unconnected. The line runs at 460800 8N1 (115200 up to
`v0.2.2-fork.2`; the PC side finds either).

**Settings over the wire.** Optional, a third wire:

    puck pin 008 (RX / D0)  <-  adapter TX, through 470 ohm to 1 k

The adapter must use **3.3 V signals**. Many FT232 boards have a 3.3 V / 5 V jumper; 5 V on this pin can
destroy the puck. The resistor limits the current into the puck when the PC is on and the console is not.
Then, with `spy_server.py` running, open `http://127.0.0.1:8777/config` in a browser. The overlay keeps
working at the same time. Commands and replies carry a CRC, and the page is reachable only from the same PC.

On the PC, with Python 3.8 or later. On Windows, double-click `tools/input-spy/start_overlay.bat`,
which installs pyserial if it is missing and finds the adapter itself. Anywhere else:

    pip install pyserial
    python tools/input-spy/spy_server.py

With more than one adapter plugged in, `--list` shows them and `--port COM5` picks one. `--log
inputs.csv` appends every press and release to a CSV with a timestamp. `--demo` runs the overlay on
made-up inputs with nothing connected, to lay out a scene.

Then add a Browser source in OBS. Its background is already transparent, so there is nothing to key:

    http://127.0.0.1:8777/                outlines only, 640 x 300
    http://127.0.0.1:8777/pad             controller-shaped, 560 x 330
    http://127.0.0.1:8777/skin/<folder>   an image skin from tools/input-spy/skins/

Colours and which buttons appear are set in the URL, for example `?abxy=1&hide=gl,gr,capture`;
the options are listed at the top of `overlay.html` and `pad.html`.

Image skins are a folder with a `skin.xml` and PNGs, in the format NintendoSpy, RetroSpy and EmSpy
use, so their skins and editors work. `skins/outline` is the built-in overlay as images, to copy and
repaint, and `skins/ticker` is two sticks beside a strip where each press appears, drifts right, slows,
blends into the ones ahead and fades as it leaves; its speed and width are set in the URL or the
skin. `tools/input-spy/skins/README.txt` has the details.

What is shown is what the console is told: the mapped buttons, with paddle targets, the face-button
setting and the chords applied, not the Steam Controller's raw buttons. Motion and the Joy-Con mouse
are not sent. Console key `s` on the puck's serial console reports whether the spy's UART came up and
how many frames have gone out.

To stop it, tick **Disable** on the Input spy card in `RAUGHT.HTM`: the puck then builds and sends
nothing, with no reflash. Settings over the wire keep working with it disabled. This firmware needs input-spy
1.18 or later for the line speed, and 1.19 for a config page with the settings added in `v0.2.2-fork.5`.

For smooth motion: OBS draws a Browser source at the rate set in its properties, so for 60 fps tick
"Use custom frame rate" and set 60 (or run OBS itself at 60). With an FTDI adapter on Windows, set its
latency timer to 1 ms (Device Manager, the adapter's COM port, Port Settings, Advanced): at the default
16 ms the driver passes the puck's updates on in bursts, which shows as jerky sticks.

`python tools/input-spy/selftest.py` checks the PC side against the firmware's frame format without
hardware. The format is in `switch2_ll/src/puck_spy.h`. Credits are in `tools/input-spy/CREDITS.md`.

</details>

<details>
<summary><b>Configuring</b></summary>

Open `RAUGHT.HTM` from the puck's own drive in Chrome, Edge or Firefox 151 or later. It talks back over
WebSerial, so nothing needs installing, and the page can never be out of step with the firmware serving it.

The drive is only present in dongle mode. In Pro Controller mode the puck does not offer one, because a
console has no use for a drive and adding interfaces to a working Pro Controller is a risk with nothing
to gain.

**Gyro.** Keep Up and down and Tilt near 1.0 and raise the sensitivity in the game instead. Set much
higher, the view can start to misbehave after a while, until the puck is replugged.

**Reporting a problem.** Turn on **Debug logging** in the Debug tab, play until it happens, then load and
copy the log there. Turn it off again afterward, since saving the log can briefly pause the controller.

</details>

<details>
<summary><b>Starting over</b></summary>

The config page has a **Factory reset** button. It erases everything the puck remembers: the paired
controller, the registered console, the settings and the motion calibration. Use it for a bad pairing, or
before passing the puck to someone else.

Reflashing does **not** do this. The application and the stored data live in different parts of flash, and
the bootloader will not write to the part holding the data, so a puck reflashed a dozen times still knows
everything it ever knew.

</details>

<details>
<summary><b>Restoring the SoftDevice</b></summary>

Needed only if `INFO_UF2.TXT` says `SoftDevice: not found`. No debug probe required.

Serial DFU cannot do this. `adafruit-nrfutil` checks bootloader versions, and its SoftDevice packages
target Adafruit's 0.9.1 while a nice!nano runs 0.6.0, so it refuses. UF2 can, because with no SoftDevice
installed the bootloader's writable window starts at `0x1000`, which is exactly where the SoftDevice
goes.

You need an S140 6.1.1 image as a UF2 targeting `0x1000`. If you have the Adafruit nRF52 Arduino core
installed, one can be carved out of any of its combined bootloader hexes: the SoftDevice occupies
`0x1000` up to about `0x25E00`, with the MBR below it and the bootloader far above at `0xF4000`.

Copy that UF2 onto the bootloader drive, then check `INFO_UF2.TXT` again. It should now report the
SoftDevice, and flashing works normally from there.

Only `0x1000..0x26000` is written. The bootloader and the MBR are untouched, so a failed attempt leaves
the board no worse off than it already is.

</details>

<details>
<summary><b>Building</b></summary>

    ./build.sh

Needs:

- the nRF Connect SDK v3.4.0, and `nrfutil` with its `toolchain-manager` command, or, without `nrfutil`,
  an SDK fetched with `west` and the Zephyr SDK toolchain (see the top of `build.sh`)
- bash, which on Windows means Git Bash
- `xxd`, which ships with Git for Windows and with vim, and on some Linux systems is a separate package
- optionally `adafruit-nrfutil`, which lets the build also produce a serial-DFU `.zip`

`build.sh` looks for the SDK at `C:/ncs/v3.4.0` on Windows and `~/ncs/v3.4.0` on Linux and macOS. If
yours is somewhere else, point `NCS_WORKSPACE` at it. The build works in a `pair-raught` folder next to
the SDK, which it clears on every run.

    NCS_WORKSPACE=/path/to/ncs/v3.4.0 ./build.sh

The output is `switch2_ll/switch2_ll.uf2`, which is the file you copy onto the board.

Before the first build, apply both patches to Zephyr's software link layer in the SDK. The build does not
do this for you, and it only needs doing once per SDK install. Without the first the console never
completes a connection ("The BLE protocol" below explains why). Without the second the Joy-Con pair
builds but loses the Steam Controller while its left Joy-Con is connected, because RF cannot poll
between BLE events.

    cd <nRF Connect SDK>/zephyr
    git apply <path to this repo>/patches/ull_peripheral-accept-5ms.patch
    git apply <path to this repo>/patches/lll-radio-idle-hook.patch

The first patch now also covers connection updates, which keep the Joy-Con pair's left Joy-Con connected
at the HOME menu. An SDK patched with the copy from the first release needs both applied again:

    cd <nRF Connect SDK>/zephyr
    git checkout subsys/bluetooth/controller/ll_sw
    git apply <path to this repo>/patches/ull_peripheral-accept-5ms.patch
    git apply <path to this repo>/patches/lll-radio-idle-hook.patch

</details>

<details>
<summary><b>The BLE protocol</b></summary>

The console opens controller links at a 5 ms interval, below what the Bluetooth spec allows, so a
closed-source link layer refuses silently and reports nothing. That is why this is built on Zephyr's
software controller rather than a vendor stack, and it is most of the reason the work took as long as it
did.

</details>

<details>
<summary><b>Research material</b></summary>

Comments in the firmware cite files under `reference/` and `docs/captures/`: the Arduino proof of concept
the BLE work started from, captures of real controllers, and the scripts that turned them into the
`ns2_*.h` headers. Those were working material and are not part of this repository.

Comments also cite "the research notes", the command list in
[ndeadly/switch2_controller_research](https://github.com/ndeadly/switch2_controller_research),
`commands.md`.

</details>

<details>
<summary><b>Relationship to OpenPuck</b></summary>

This is not a fork of [OpenPuck](https://github.com/safijari/openpuck), and it is not a drop-in
replacement for it. It is separate firmware, written for Zephyr, and it would not exist without that
project.

OpenPuck is where the Steam Controller side of this comes from. Its Arduino firmware worked out Valve's
RF protocol, the dongle's HID interfaces, the haptics framing and the Pro Controller mapping, and parts
of this firmware were ported from it rather than worked out again. Files say what they were ported from
where it matters, for example `rf_radio.h`, `rf_link.h`, `puck_input.h` and `puck_hid.c`.

What is new here is the Switch 2 side: the BLE work, the wake, the config surface, and the move to a link
layer whose source can be patched.

If you want a Steam Controller dongle, use OpenPuck. This is for driving a Switch 2 with one.

</details>

<details>
<summary><b>The chimes, and SteamHapticsSinger</b></summary>

The controller plays tones because of
[SteamHapticsSinger](https://github.com/CrazyCritic89/SteamHapticsSinger), which plays MIDI files on a
Steam Controller's haptics and supports the 2026 controller through a puck. Reading it is where the
command came from: output report 0x83, carrying a haptic, a gain and a frequency in hertz. Without it
the search would have ended at Steam's vibration test, which only picks a preset.

No code was taken from it. It is BSD-3-clause; the credit is owed rather than required.

</details>

<details>
<summary><b>How this was written</b></summary>

Claude, Anthropic's model, assisted with this project, including this firmware.

Every behavior claimed here was tested on real hardware. The puck was flashed and run against a real
Switch 2 and a real Steam Controller, and the protocol findings came from radio captures of both. Where
something is believed but not demonstrated, it is written down as unverified rather than claimed.

</details>

<details>
<summary><b>License</b></summary>

AGPL-3.0-only. See `LICENSE`.

Parts of this firmware were ported from OpenPuck, which is AGPL-3.0, so this carries the same license.
That means you are free to use, change and redistribute it, and that anything you distribute built on it
has to be open under the same terms.

</details>
