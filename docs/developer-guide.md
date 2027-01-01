**English** · [Русский](ru/developer-guide.md)

# Developer guide

Building, control from a PC, checks and how the firmware works. Project overview in the [README](../README.md).

## Commands

```
pio run -e tests  -t exec        core tests on the PC (sh tools/run_tests.sh: the same, but in parallel)
pio run -e sim    -t exec        simulator in a window
pio run -e dsopro                build the firmware
python tools/check_board.py      run the built board firmware in the emulator (pip install unicorn)
pio run -e dsopro -t upload      flash through an ST-Link; over stock another command is needed, see flashing.md
pio run -e dsopro -t esp32       build and flash over Wi-Fi through an ESP32, see flashing.md
```

The simulator without a window, for screenshots:

```
.pio/build/sim/program.exe --signal runt --keys "auto wait500 trig+ down*3" --shot out.png
```

Signals: sine, sine1m, square, glitch, runt, uart, onewire, pd, slow, dc.
Buttons: acdc up menu run left ok right auto probe down trig half. `ok+` means a long press,
`up*5` five presses, `wait500` a pause in ms. Only in the simulator: `trig:up*5` is the same five presses with TRIG held,
`trig:` holds it down until the screenshot.
`--lose N` loses every Nth DMA sample: you can see how the scope reports it.

## Control over SWD

While an ST-Link is connected, the scope can be controlled from a PC: press buttons, take screenshots, fetch recordings.
The firmware keeps a “mailbox” in memory, and the debugger reads and writes it on the fly.

```
python tools/scope.py info shot=a.png
python tools/scope.py tb=10us trig*2 wait1000 run record=a.csv
python tools/scope.py sweep=out
```

| Action | What it does |
|---|---|
| `up`, `ok+`, `up*5`, `wait500` | buttons and pauses, as in the simulator |
| `tb=10us` | set the timebase |
| `shot=file.png` | screenshot: exactly what the firmware sent to the screen |
| `info` | state, counters of misses and losses, self-test results |
| `record=file.csv` | the whole recording in volts, only after STOP |
| `files` | list of files saved on the scope |
| `get=12`, `get=all` | fetch the files number 12 or all: `dso12.png`, `dso12.gz` |
| `put=dso12.gz` | put a recording back into the scope, only after STOP |
| `csv=dso12.gz` | convert a file to `dso12.csv`, no scope needed |
| `sweep=folder` | all timebases in turn: a screenshot of each and a summary table |
| `flash=file.bin` | copy of the external SPI flash, read twice and verified |
| `dump=file.bin` | copy of the internal flash, works with any firmware if there is no read protection |
| `spi=file.bin` | copy of the SPI flash and the chip number, works with any firmware and under protection, erases nothing |
| `unlock=spi.bin` | remove read protection. **Erases the internal flash**, requires a copy of the SPI flash |
| `program`, `program=file.bin` | flash the built firmware or a file and verify. Foreign firmware is first saved to `before-….bin` |
| `crash` | the scope crashed or hung: where and why. Don't switch the power off before this |
| `cal` | voltage corrections |
| `cal=5:0.404` | the multimeter shows 0.404 V at the input: adjust step 5 and save. 1...5 are the steps from 10 to 0.1 V/div with the probe at X1, 6 is the probe itself at X10 |
| `zero` | adjust zero and save, disconnect the probe |
| `phase` | check the moment of reading the ADC, short the input |

- **The screenshot is sent compressed** (runs of identical pixels, lossless): about 50 exchanges with the scope instead of 940.
  The exchanges were counted in the simulator; on the scope a screenshot over Wi-Fi took 2.9 s. `scope.py` and the firmware must be of the same version:
  with old firmware `shot` asks you to flash a fresh one.
- **A screenshot restarts the capture** on timebases faster than 20 ms/div. It doesn't interrupt a roll. `info` doesn't stop the capture,
  but at 20 MSa/s the debugger's memory accesses may shift the ADC reading: this has not been verified on the board.
- **The ground of the scope is connected to the computer through the ST-Link.** Don't measure 220 V mains at that time.
- OpenOCD is needed: `pio pkg install -g -t platformio/tool-openocd`.
- **Through an ESP32 with [our firmware](esp32.md)** (`--esp32 dap.local`) `scope.py`, `bench.py` and `shots.py` connect directly, without OpenOCD:
  a reply from the scope takes one or a few exchanges over Wi-Fi instead of dozens. OpenOCD is still used for `dump`, `spi`, `unlock`, `program`, `crash`,
  for `--under-reset` and with any other firmware of the ESP32. Measured on the scope on 01.01.2027: `info` 14 ms instead of 55, a screenshot 0.34 s instead of 1.6.
  Buttons and the whole `bench.py` set have been checked this way only with the simulator and an imitation of the ESP32.
- Without a board: `program.exe --signal sine --remote 6666`, then `scope.py --port 6666 ...`.
  Verified on the scope: `info`, `shot`, `crash`, `spi`, `unlock`, `program`, `tb` and buttons, the rest only with the simulator.

## Control from a browser

The page shows the scope screen and presses its buttons through an ESP32. It needs neither Python nor OpenOCD.
With [our own ESP32 firmware](esp32.md) the board itself serves the page at `http://dsopro.local`, and the steps below are not needed.
The same firmware also works [over USB](esp32.md#over-usb), then the page is opened from a file. With wireless-esp8266-dap:

1. Build: `npm install --prefix web`, then `npm run build --prefix web`. You get one file, `web/dist/scope.html`.
2. Open it in Edge or Chrome, enter the ESP32 address in the settings and press “Connect the board over Wi-Fi”. If the name `dap.local` isn't found, enter the IP.
   Close `scope.py` and OpenOCD meanwhile: the ESP32 works with only one program.

- A button can be held down, as on the scope. From the keyboard: arrows, Enter, M, R, A, C, X, T, H (50%). Two at once: hold T and press the arrows.
- **The page draws the curve itself.** The scope sends not screen pixels but what the screen is made of: 300 columns of the curve, the scale, labels and marks,
  about 3 KB instead of tens. The capture isn't restarted. **The curve arrives in 24 ms, the page refreshes 14–18 times a second:**
  measured on the scope from a laptop, an AM signal at 5 ms/div. The scope itself makes 8 recordings a second there, 7 with the page, no samples are lost.
- **The copy of the SPI flash** in the “Stock” section is needed for returning to stock. If the page does not find a scope that is on, NRST is needed for it too. The scope stops for a minute or two,
  the page reads 2 MB twice, compares and saves a file, then asks you to choose it and checks it against what was read. Nothing is written to the scope.
  Installing over stock is described in [flashing.md](flashing.md#installing-over-stock-from-the-page).
- The menu, the file list and open pictures can't be described this way: while they are on the screen, the page takes ordinary screenshots. The screenshot button takes one too;
  it repeats the screen pixel by pixel, and then that is what gets saved.
- The beam brightness in Phosphor mode is approximate on the page: it is estimated from the column height, while the scope computes it from the recording.
  Persistence is accumulated on the page and contains only the curves that reached it, so it is better to look for a rare event on the scope itself.
- Sections on the left panel: “Screen”, “Files”, “Calibration”, “Firmware”, “Stock”, “Settings”. The button with three bars collapses the panel to icons, on a narrow screen it opens the list of sections. The settings hold the ESP32 address, the theme (light, dark or as in the system; the colors are taken from the scope) and the [Wi-Fi of the board](esp32.md#setting-up-wi-fi): network, link quality, transmit power. The scope buttons and keys
  work only in the “Screen” section, in the others the curve isn't requested. The “Firmware” section updates [the scope](#updating-the-firmware-from-the-page) and [the ESP32 itself](esp32.md#updating-the-esp32-itself).
- **Two rows at the top** are visible in every section: “ESP32 board” and “Oscilloscope”. Each says what is going on and has a button with the next step. The page connects to the board by itself if this board served it or the USB port
  was chosen before, and then looks for the scope. It recognizes stock by the read protection of the flash, or without protection by its text `NOT FINAL`, and offers to install open-dsoPro. The scope is only read. If the scope is not found, the search repeats every three seconds. The states are described in `web/src/state.ts`.
- **The page language** is switched by the RU and EN buttons at the bottom of the side panel, on a narrow screen in the list of sections. The choice is remembered, the connection to the scope isn't broken.
  An error message already shown may stay in the previous language. The language of the scope itself is set on it separately.
- **Files:** a recording and a screenshot with the same number stand in one row. Screenshots are downloaded as `dso12.png`, recordings as `dso12.gz`, the same files as from `scope.py get`.
- **Viewing a recording:** the whole of it at the top, the part marked by the frame below. Zoom with the wheel and buttons, shift with the mouse, a finger or the slider. Under the cursor are the time from the trigger and the voltage.
- **CSV table:** the whole recording or only the visible part. The Excel variant has a comma in numbers and `;` between columns, as Russian Excel expects. The plain one has a point and a comma.
  Columns: time and volts, for Peak the minimum and maximum. Without the page a similar table is made by `python tools/scope.py csv=dso12.gz`.
- **Calibration** of zero and volts by a multimeter: [the procedure](storage.md#calibration). Needs firmware with the `Calibrate` command. The scope only measures and stores, the page computes the corrections.
- **Deleting** asks for confirmation and touches only the named files, stock recordings stay. The scope gives the number of a deleted file to the next one,
  so the checksum is verified together with the number: a new file under an old number won't be deleted. The scope doesn't delete during a roll: erasing would break it.
  On timebases faster than 20 ms/div reading and deleting restart the capture. Deleting needs firmware with the `Delete` command.
- Firmware without the `Curve` command will do too, but gives only screenshots. The page says so.
- **A screenshot over Wi-Fi takes 0.5–0.7 s** on the heaviest picture, an AM signal with persistence: measured on the scope from a laptop.
  Requests are sent ahead without waiting for replies, so the time depends on the SWD speed and not on network delays.
  SWD runs at 1.9 MHz: 320 KB of flash were read without errors. If the scope doesn't answer, the page switches to 1 MHz. 2 MHz and more must not be set:
  wireless-esp8266-dap then doesn't keep the given frequency but runs without pauses, and the scope doesn't answer.
  On timebases faster than 20 ms/div every screenshot restarts the capture.
- Apart from firmware updates, the page writes only to the “mailbox” in the scope's RAM. Presses act like real ones and may change settings.
- Without a board: `pio run -s -e sim`, `pio run -e dsopro`, `npm run build --prefix web`, `npm run sim --prefix web`, then open `http://127.0.0.1:8080`. The fake scope starts with empty flash: first press “Update”
  in the “Firmware” section.
- Verified on the scope: connecting, a screenshot, drawing the curve, reading, viewing and deleting files, a short press of MENU with the mouse and a key,
  updating the firmware, [installing over stock](flashing.md#installing-over-stock-from-the-page). Long and paired presses, an interrupted update and its repetition have been verified only with the simulator.

### Updating the firmware from the page

The “Firmware” section writes the scope firmware without Python and OpenOCD. There is no firmware in the page: it takes the one [stored in the ESP32](esp32.md#the-scope-firmware-in-the-esp32), shows its version
and can replace it with a file. With wireless-esp8266-dap there is nowhere to store it, so the page asks for a `firmware.bin` from the computer. The version is set in `src/core/version.hpp`, the build number is the checksum of the file: it differs between two builds of one version.

- `web/src/flash.ts` does the work: it halts the processor and drives the flash controller itself through the debugger. The scope firmware takes no part,
  so one that crashed or doesn't start can be updated too. The SPI flash with the files, settings and the stock key isn't touched.
- **An interrupted update doesn't break the scope.** The beginning of the flash with the start address is erased first and written last, after the rest has been verified.
  Until then the scope doesn't start, and at the beginning there is a mark by which the page recognizes an interrupted update. It fixes a one-time SWD failure by itself:
  resets the processor and writes these 2 KB again. If Wi-Fi was lost or the scope went silent, press “Update” again.
- **It doesn't flash** if the flash is protected from reading or writing, if the scope doesn't run open-dsoPro or has another processor, if the file is truncated, damaged or foreign.
  The page recognizes foreign firmware from the flash itself, not from RAM. A separate button installs over stock:
  [how it works](flashing.md#installing-over-stock-from-the-page).
- **It does flash completely empty flash,** for example after `scope.py unlock`, and reminds you about the copy of stock and its key.
- Updating 219 KB takes 29 s including verification: measured on the scope on 30.12.2026, ESP32-C3 over Wi-Fi.
- The file is recognized by the passport right after the vector table: `ImageInfo` in `src/target/startup.cpp`. The checksum of the whole firmware is there too, it is written by
  `tools/image_crc.py` into `firmware.bin` (`firmware.elf` doesn't have it, and the page doesn't accept such a file). Firmware before 0.3 has no passport: the page can update it but can't show its version.

## Testing on real signals

An ESP32 DevKit V1 board (a plain ESP32, not a C3 or S3: a DAC is needed) produces signals, while `tools/bench.py` presses the scope's buttons
and checks what it showed. This is a second board, the debugger stays on its own.

1. **Flash the generator** (the previous contents of the board are erased): `pio run -d tools/generator -t upload --upload-port COM7`.
2. **Connect:** the probe in the X1 position to GPIO25 (D25), its ground to GND of the same board. Power the scope from its battery.
   **Power the debugger separately, from a power bank,** and not from the computer the generator is plugged into.
3. **Run:** `python tools/bench.py --gen COM7 --esp32 dap.local`. `pip install pyserial` is needed.

**The generator over Wi-Fi.** It takes the same commands over the network, so it can run from a power bank, away from the computer.

1. Once, over USB: `python tools/generator_wifi.py`. It shows the networks the board sees, asks for the password and waits for the connection.
   The board remembers the network. 2.4 GHz only. The password goes only through the cable and is stored on the board unencrypted.
2. Then use `--gen wifi` instead of `--gen COM7` in all the scripts: the computer finds the board by itself. If it doesn't
   (a guest network, several boards), give the address: `--gen 192.168.0.50`. It is shown by `generator_wifi.py --state`.

- USB keeps working as before. `generator_wifi.py --forget` erases the network and turns the radio off.
- There is one client at a time, a new one replaces the previous one. Anyone on the same network can switch signals: there is no password for that.
- Version ten of the generator firmware is needed. On 01.01.2027 the short `bench.py` set over Wi-Fi passed on the scope,
  all 14 checks in 4 min 51 s, and 2000 pulses out of 2000 were sent. Not measured: how much noise the radio adds to the DAC signals.

⚠ **Don't connect the debugger's GND to the probe ground,** including through the computer. Verified on the scope: when both ESP32s are plugged
into one laptop, the signal goes off scale downwards. So with an ST-Link the generator must be powered from another source not connected to it.
[More](hardware-limits.md#5-safety).

⚠ **The scope settings are reset** (Menu, System, Defaults), the calibration and files stay.

By default only what the simulator can't show runs on the scope: processor speed, stopping DMA, noise, input circuits.

| Check | What it verifies | On the scope by default |
|---|---|---|
| `link` | the probe is in place: frequency, duty and swing of a 1 kHz square wave | yes |
| `trigger` | single pulses by edge and by width: as many recordings as pulses, none in silence | 30 pulses each |
| `edges` | the width trigger on a 300 kHz square wave: the search examines every edge and keeps up | yes |
| `holdoff` | rare pulses among five widths, Holdoff 5 and 20 ms: after every change of timebase or X1/X10 frames keep coming | yes |
| `busy` | 500 kHz and 1 MHz square waves in Normal and Single: the search falls behind, but frames keep coming and there are no late stops | yes |
| `pretrigger` | the trigger stands at the set place in memory, the same in every frame, no late stops | 20 and 50 µs/div, persistence |
| `kept` | one pulse in Normal returns to the screen after STOP; how long the copying took | 10 µs/div and 1 ms/div |
| `deadtime` | a second event soon after the first and pulses every 10, 40 and 270 ms: how many are caught | yes |
| `tape` | a roll at 100 ms/div runs without breaks | yes |
| `peak` | a 1 µs pulse is visible at 10 ms/div | yes |
| `rms` | Rms agrees with Avg on a constant voltage and with Vpp on a sine, in DC and AC; on a weak sine it equals the value computed from the points of the same recording. Needs firmware that reports `rms_uv` | only by name |
| `autoset` | AUTO finds the signal: sine, square waves, narrow pulses | 1 kHz sine and 300 kHz pulses |
| `slope` | on a gentle sine the rising trigger doesn't fire on the falling side | 10 recordings |
| `held` | arrows with MENU, TRIG and 1X/10X held, TRIG together with RUN: what should change does, and the recording shows it | yes |
| `memory` | the stack after the deepest call chains: save and open Raw and PNG, open a PNG during capture, save with Phosphor. At least 256 bytes must stay untouched. Deletes only its own files | yes |
| `phosphor` | every 19th pulse is shorter than the others: visible, paler than the frequent ones, fades when gone | only by name |
| `average` | Average 64 removes noise and doesn't shrink a sine | only by name |
| `reference` | the reference curve matches the remembered one, stays without a signal and stretches correctly at another scale | only by name |

- The short set of 14 checks takes 2 min 56 s on the scope, measured on 01.01.2027 with the scope and the generator both on Wi-Fi. Through OpenOCD, with longer pauses, it took 4 min 50 s.
  All 13 checks by name, still without `kept`: 4 min 39 s, measured over Wi-Fi.
- A named check runs in more detail, with all cases: `bench.py --gen COM7 phosphor average`. More pulses for the trigger: `--events 500`.
- After 340 seconds no new checks are started, the skipped ones are listed in the output. Screenshots are in `.pio/bench`:
  in the short set these are the caught rare pulse, the pauses at 300 kHz and the 1 µs pulses in Peak.
- Without hardware: `bench.py --sim`, the simulator imitates the same signal. All checks with all cases run there.
- **`slope` doesn't always pass in the simulator**, so it isn't run there without a name. The simulator has noise of 0.7 ADC codes, and on a gentle signal
  it sometimes overpowers Noise rej. = Medium, and the picture jumps by half a period. The scope has
  [less](hardware-limits.md#what-to-measure-on-the-board) noise. If the picture does jump, Noise rej. = High helps.
- Voltage accuracy can't be checked this way: the DAC of the ESP32 is coarse.
- Over the whole set `late_stops` grows by 2...4, although it stands still in the measurements themselves. In one run on the scope with a log of actions on 26.12.2026 it was every time
  the first capture in Auto right after a change of timebase or settings: the scope was late to stop and repeated the capture, the recording was not harmed. It doesn't reproduce in the simulator.

### Long run

`python tools/soak.py --gen COM7 --esp32 dap.local --minutes 120` runs the scope on random signals and settings. The wires and power are the same.
Version six of the generator firmware is needed: in version five the edges of a square wave below 500 kHz jittered by 1 µs.

- It goes in rounds of about 28 minutes. A round has all the `bench.py` checks, random square waves, single pulses, the width trigger, dead time,
  frames per second, saving and deleting a file, AUTO, a restart, random presses, a roll and a few minutes of rare events.
- Rounds can be run in parts: `--turns 1 --part 1`, then `--part 2`. Separate stages: `--only meter files`. Without hardware: `--sim`.
- The `log.jsonl` log and screenshots of errors are in `.pio/soak`, a new run appends to them. Summary: `--report .pio/soak`.
- A failed case is repeated once with the same numbers. If the connection to the debugger is lost, the script waits for it and goes on. If the scope hangs, it records the place and restarts it.
- ⚠ The scope settings are reset. During the run its own file is saved and deleted; if there are already files on the scope, this stage is skipped.

### Signals for manual checks

`python tools/shots.py --gen COM7 --esp32 dap.local` uses the same generator to take the pictures for the README and `docs` from the scope, already compressed, into `.pio/shots`.
Copy the good ones to `docs/` under the same names. The settings are reset; the language must be English before the run.
The `persistence-fm` and `phosphor-am` pictures need version seven of the generator firmware (the `wave fm` and `wave am4` signals). Without hardware: `--sim`.

`python tools/signals.py` turns on 31 signals one by one on the same generator and for each of them tells what the signal is,
how to set up the scope and what should be on the screen. The wires and power are the same, no debugger is needed, the script doesn't touch the scope settings.

| Key | What it does |
|---|---|
| space, → | next signal |
| ← | previous one |
| W S or ↑ ↓ | on square waves the frequency: up to 1 MHz the first digit changes (10, 20 … 90, 100, 200 Hz), above that in 0.5 MHz steps, limit 10 MHz. On other signals ↑ ↓ switch signals |
| A D | on square waves the duty, 5% steps. From 2 MHz the step is larger: 6.25% at 5 MHz, 12.5% at 10 MHz |
| Shift with W A S D | the finest step the generator can make: frequency at 10 MHz by 10 kHz, at 1 MHz by 100 Hz (if the duty is 50%), duty at low frequencies by 0.1% |
| Enter | output again, for example one more single pulse for Single |
| number and Enter | go to a signal |
| Q | quit, the generator is turned off |

- The board is found automatically: on USB, and if it isn't there, over Wi-Fi. If there are several boards on USB: `--gen COM7`. Straight over Wi-Fi: `--gen wifi`. The list without a board: `--list`.
- There are frequencies from 5 Hz to 10 MHz, swings from 0.1 to 3.3 V, noise, AM, bursts, ringing, UART, a half-height pulse, a missing pulse
  and rare pulses for the width trigger. For the rare ones the number sent is counted at the bottom: compare it with what the scope caught.
- On square waves the bottom shows the frequency and duty that actually came out: the ESP32 divides 80 MHz and can't make exactly 7 MHz.
- Version six of the generator firmware is needed. If an older one is installed, the script asks to flash it again.
- The settings from the descriptions have been verified in the simulator, not yet on the scope.

### Signals for videos

`python tools/demo.py` shows the features of the scope one at a time: 15 scenes, each with its own signal, the setup before filming and the steps "what to do, what will be seen".
After them come 7 free scenes without a script. The wires and power are the same, the script doesn't touch the scope settings. Its text is in Russian only.

| Key | What it does |
|---|---|
| ↑ ↓ | choose a parameter |
| ← → | change it in large steps |
| A D | change it in small steps |
| R | return the values of the scene |
| Enter | output again; the single pulse comes out only this way |
| space, Backspace | next and previous scene |
| number and Enter | go to a scene |
| Q | quit, the generator is turned off |

| Signal | What can be changed |
|---|---|
| ordinary, 5 Hz … 20 kHz | shape (sine, triangle, saw, square, stairs, ringing, ECG), frequency, swing, middle, duty of the square wave, noise |
| AM and FM | shape and frequency of the carrier, shape and frequency of the modulation, depth or frequency deviation, swing, middle, noise |
| bursts | shape, frequency, periods per burst, bursts per second, swing, middle |
| fast square wave, 10 Hz … 10 MHz | frequency and duty |
| pulses | width, period, which one is special and its width |
| UART | letters and speed |

- **The swing changes only on signals from the DAC.** The fast square wave, pulses and UART come from a digital output: always 0 and 3.3 V.
- **The carrier goes up to 20 kHz** and is at most 204 times faster than the modulation: the generator table has 4096 points, and a period needs at least 20.
  What the generator can't do, the script doesn't turn on and says why.
- The board is found automatically: on USB, and if it isn't there, over Wi-Fi. Straight over Wi-Fi: `--gen wifi`. The list without a board: `--list`.
- Version eight of the generator firmware is needed. The PC computes the shape and sends it as a table, which takes up to half a second. The previous signal goes on meanwhile.
- The scenes have been verified in the simulator: `python tools/check_demo.py`, pictures of the scenes with `--shots`. Not yet on the scope.

### soak.py results

27.12.2026 on the scope: four rounds, 114 minutes, 296 cases. The scope didn't crash or lose samples, 295 passed the first time.

- Single pulses, the width trigger and rare events once in 5...30 s: 1224 caught out of 1224.
- In 54 recordings of a square wave after STOP the edges stand on an even grid, the worst shift is 0.5 of a point: there are no missing samples.
- Once in eight the question about saving didn't open: a long press of X1/X10 worked as a short one. On repetition it passed,
  and in another 126 presses it didn't happen again. The cause hasn't been found.
- At 50 µs/div with 2.5...4 MHz the search didn't keep up with the edges, and the capture was often repeated: at 3 MHz in Normal `late_stops` grew by about 50 per second.
  Fixed the same day: with the edge trigger the search no longer examines edges before the place where triggering isn't allowed yet. After the fix square waves of
  1...7 MHz were verified on the scope at 10, 20, 50 and 100 µs/div in Auto and Normal. There are no repeats except for 5 MHz at 100 µs/div in Auto: 11 per second there, exactly half the sample rate.
  A probable cause was found in the simulator and hasn't been verified on the scope: the samples fall on the same two points of the period. If the lower one doesn't reach the hysteresis threshold,
  every period gives a falling edge but the rising one isn't counted: there are no events, while time is spent on examining edges.
  With the pulse width trigger everything is as before, it needs the edges before this place too: in the simulator at 4 MHz the search skips pieces of the signal about 50 times a second.

### bench.py results

Measured on the scope on 24.12.2026 with the previous, full set, all checks passed. On 25.12.2026 all 13 checks that existed then passed.
On 26.12.2026, after the latest changes, 12 out of 13 passed: `average` once showed a swing of 95% with a threshold of more than 95%, and in four repeats in a row passed with 98...100%.
It takes the previous swing from a single noisy frame, hence the spread.
The same day, with the window of the previous event, the short set passed, 11 out of 11; `kept` and `pretrigger` also with all cases.
On 27.12.2026, with only the changed rows redrawn, 11 out of 12 passed: `pretrigger` counted one late stop. It is caused by the check itself when
it queries the scope through the debugger: with persistence at 20 µs/div there are 0 late stops in 6269 recordings without polling, and 5 in 5881 with polling every 60 ms.
So it will occasionally fail in the future too. After the review fixes all 12 passed the same day.

| Check | Result |
|---|---|
| `phosphor` | the rare pulse is visible and paler than the frequent ones, faded after it was gone |
| `average` | noise is 4.2 times lower (the limit for this signal is about 4.6), the sine swing is 97% of the previous one |
| `reference` | differs from the remembered one by 0.1 of a pixel, by 0.4 at another scale |
| `trigger` | 60 out of 60 by edge at 15 MSa/s, 60 out of 60 by width at 10 MSa/s, none in silence |
| `slope` | 0 triggers on the falling side out of 60 at 1 kHz before pretrigger was added; with it 0 out of 20 at 1...1.7 kHz |
| `holdoff` | 25 and 26.12.2026: after each of 12 presses from 14 to 20 frames, 0 late stops |
| `busy` | 25 and 26.12.2026: frames keep coming at 0.5, 2 and 10 ms/div, 0 late stops; Single caught 12 out of 12. Scanning is skipped meanwhile, up to 632 times per measurement |
| `peak`, `autoset` | a 1 µs pulse is shown whole, 3.3 V; AUTO found all five signals. Pulses of 100...250 ns at 50...500 kHz were checked separately: the frequency is right in 76 runs out of 76 |
| `frequency` | 100.0 Hz, 9999.9 Hz and 499,996 Hz |
| `pretrigger` | the trigger is at 30.0 and 60.0% in every frame at 50 and 500 µs/div, at the calculated place at 20 µs/div; 0 late stops. The same with persistence at 20 and 50 µs/div |
| `kept` | the event returned at 10 and 50 µs/div and 1 ms/div: 3000, 2503 and 2501 points, the pulse width is right; copying 0.4, 1.7 and 2.8 ms |

## How it works

```
src/core     core: trigger, capture, measurements, screen, buttons. Knows nothing about the hardware
src/target   GD32 registers
src/sim      board model and a Windows window
src/tests    tests
esp32        firmware of the ESP32-C3 board next to the scope: a debugger over Wi-Fi and the page
tools        control over SWD, board emulator, checks, signal generator on an ESP32
```

**Three levels of checking without a board.** The core tests and the simulator are built for the PC. `tools/emulate.py` executes the very `firmware.elf` that goes to the board:
startup, interrupts, registers, the screen by its pins. It catches crashes and hangs but doesn't know the real speed of instructions and says nothing
about the analog part.

**Capture.** TIM2 clocks the ADC, DMA writes port C into a ring. TIM4 counts the sample requests. After
a stop their number is compared with the number of transfers, and any difference gives the `DATA LOST` label.

**The price of searching.** Measured on the scope on 27.12.2026: scanning costs 6.1 clocks per sample, and in pieces of 128 everything together 12.5.
From this, by calculation: about 800 clocks go into every piece, whatever its size (`kPieceCost` and reading the DMA counter), and in pieces of 512
it comes to 7.7 clocks. At 15 MSa/s there are only 8, a reserve of about 4%. So small pieces are taken only on frequent edges.
The reserve can't be learned from `pace_`: a search that keeps up catches up with DMA, and it is always about 512.

**15 million samples per second.** The ADC period here is 67 ns, and the data change in the first 30 ns after the clock edge. The loss counter won't notice
if DMA reads the port at the moment of the change. So at power-on DMA reads the ADC clock on PA0 instead of the ADC: it is high for the first 33 ns.
Good moments are those when it is low for all samples, even while drawing. The one farthest from the bad ones is taken. A signal at the input doesn't disturb the check.

**20 million samples per second.** With the 20MSa/s setting up to 20 µs/div (up to 10 with persistence) the processor reads the port itself, as in stock: 8192 pairs
of instructions in a row, exactly 6 clocks each, interrupts disabled. At power-on the scope uses the same code to read
its own ADC clock: it checks the pace and chooses the moment of reading. If the check fails,
15 or 10 MSa/s through DMA remains. The check passes on the scope, the mode hasn't been compared on a live signal yet.

**Memory.** The modes divide the same 38 KB differently:

| Mode | DMA ring | The rest |
|---|---|---|
| up to 20 µs/div, 20 MSa/s | 8192 points, written by the processor | |
| up to 200 µs/div | 16,384 points of 2 bytes | |
| up to 50 µs/div with persistence | 4096 points | brightness map 300×200, 16 levels |
| from 500 µs/div | 4096 points | recording, 24,576 points of 1 byte |
| Peak from 2 ms/div (1 ms with a fast processor), HD from 500 µs/div, a roll in `Acquire: Auto` | 4096 points | 12,288 points of 2 bytes |

In all modes except persistence 5424 bytes remain after the ring and the storage. The end is taken by averaging (2400), the rest or all of it
by [the window of the previous event](capture.md#the-previous-event-in-normal) in Normal. What else takes RAM and what can be freed: [RAM](memory.md).

**Three search modes.** At 20 MSa/s, and in Auto with the width trigger and where the search doesn't keep up with the samples, the ring is filled completely and then
scanned: events between fillings are missed. In the other cases DMA writes into the same ring without
stopping, and the processor follows and only looks for the trigger: the recording is already in the ring. From 500 µs/div it
also packs the points. Between captures there is a pause for drawing.

**Drawing the field.** There is no frame memory, columns are assembled one at a time. For each of them we remember which rows the beam occupies on the screen and output
the union of the old and new ones. Everything except the beam is reduced to a fingerprint (`stillPart`): if it has changed, the whole frame is drawn. A new detail
of the picture outside the beam must get into the fingerprint too, this is watched by the `partialFrameIsWhole` test: it compares the screen with a full frame after random presses.

**Fast search.** The ADC bits are scattered over the port out of order. The search doesn't assemble a code from them but reverses
the word with the `rbit` instruction and compares two samples with the level at once in one addition. There is one “found or not” check per eight samples.

## Font

JetBrains Mono, [OFL 1.1](../src/core/font/OFL.txt) license. To rebuild: `tools/make_font.py`
(needs Python with Pillow). There are three sizes: 9×18 almost everywhere, 8×16 and 7×14 where the large one doesn't fit.

## Assumptions to verify on the board

| What | Where it comes from |
|---|---|
| Button codes | the order in the factory test of stock, the labels from a photo of the case |
| Volts per division | gain_const of stock and 40 px per division (this is how stock computes Vpp), see `scales.hpp`. On the scope (X1) the steps 5 and 10, 2 and 1 V/div gave 2.63, 2.53 and 2.56 V on the same signal: they agree within 4%. With a multimeter on 01.01.2027: [0.2...8.9% too high](hardware-limits.md#voltage-accuracy) before calibration |
| X10 probe | divides by about 23 and not by 10, the same at all steps. On the scope on 01.01.2027 with a multimeter at 30 V: 22.9 ± 1%. Stock has its own number at each step, 23.0...24.0. The earlier 22 came from a comparison with X1, spoiled by the 0.1 V/div step |
| PC9 = OE of the ADC | the battery measurement code and the TLC5510 datasheet |
| PA3 = AC/DC, polarity | in stock it is one when the label says DC, `setAcCoupling`. **Confirmed on the scope:** in DC a constant voltage is visible, in AC it falls to zero within a few seconds |
| The moment of reading the ADC | the datasheet, `kReadPhase` in `hal_gd32.cpp` |
| Battery charge: PB0, the scale | the stock code, `battery.hpp`. How the code relates to volts is unknown |
| Charging: PB1 = 0 | stock draws lightning by it. Whether it stays lit until charging ends or while USB is connected is unknown |
| The backlight is always on | no control was found in stock. Stock holds PA13 and PA14 high, the purpose isn't proven |
