**English** · [Русский](README.ru.md)

# open-dsoPro

**Open firmware for the FNIRSI DSO Pro pocket oscilloscope.** It catches single and rare events, shows by brightness where the signal spends more time,
keeps the whole recording and is controlled from a browser over Wi-Fi. It is installed from a browser too, no programs are needed on the computer.

**The only hardware you need is an ESP32-C3 board for 2–3 dollars and a piece of micro-USB cable.** The debug lines of the processor are wired to the scope's
micro-USB connector, so you don't have to open the scope or solder inside it.

![The pulse width changes smoothly and leaves a fading trail on the screen](docs/live.gif)

*The pulse width changes, and the previous positions of the edge fade gradually: this is Persistence.*

It looks impressive, but works only on fast timebases, up to 50 µs/div, and with a short recording, 3072 points instead of 24,576.

<details><summary>Why</summary>

The processor has only 48 KB of RAM. To let the trail build up and fade, the scope stores the brightness of every point of the plot: 300 × 200 points of 4 bits,
which is 30 KB. That leaves 3072 samples for the recording itself.

The recording has to cover the whole screen. At 50 µs/div that is 500 µs, and 3072 samples are enough for 6 million per second. On a slower timebase the scope would have
to sample even less often, and short pulses would be lost between samples. So there it draws as in **Phosphor**, which shows a single recording by brightness,
needs no memory of its own, works on any timebase and doesn't shorten the recording.

[More about Phosphor and Persistence](docs/screen.md#phosphor-and-persistence)

</details>

**[Install it on your scope →](docs/quick-start.md)**

## What it can do

### Shows how a signal behaves over time

<table>
<tr>
<th width="50%">AM, Phosphor</th>
<th width="50%">Drifting frequency, Persistence</th>
</tr>
<tr>
<td width="50%" valign="top"><img src="docs/phosphor-am.png" alt="AM"></td>
<td width="50%" valign="top"><img src="docs/persistence-fm.png" alt="FM"></td>
</tr>
<tr>
<td width="50%" valign="top">The longer the beam stayed at a point, the brighter it is: both the envelope and the carrier are visible</td>
<td width="50%" valign="top">Captures are laid over each other: frequent is brighter, rare is paler. You can see how far the edge wanders</td>
</tr>
</table>

The trail fades in anything from 0.5 s to never. Averaging over 4, 16 or 64 frames removes the noise of a repeating signal. [More](docs/screen.md#phosphor-and-persistence)

### Catches the event you need

<table>
<tr>
<th width="50%">Caught</th>
<th width="50%">Waiting</th>
</tr>
<tr>
<td width="50%" valign="top"><img src="docs/trigger-pulse.png" alt="The trigger found a pulse shorter than 10 µs among ordinary ones"></td>
<td width="50%" valign="top"><img src="docs/pulse-wait.png" alt="Waiting for a pulse: the eye, 100 ns, the last width 20 µs"></td>
</tr>
<tr>
<td width="50%" valign="top">The trigger is set to a pulse shorter than 10 µs. It skips the ordinary 20 µs ones and puts the short one in the center</td>
<td width="50%" valign="top">No short ones yet. <b>The eye and <code>100ns</code>:</b> the scope watches the input without gaps and will notice a pulse from 100 ns. <b><code>20µs</code> below it:</b> the width of the last pulse, which shows what is wrong with the condition</td>
</tr>
</table>

| Trigger type | Fires on |
|---|---|
| Rise | a rising edge |
| Fall | a falling edge |
| Both | any edge |
| Pulse high | a high pulse shorter or longer than the set width |
| Pulse low | a low pulse shorter or longer than the set width |

- **Modes** Auto, Normal and Single, pretrigger, Holdoff (a pause after triggering), noise rejection.
- **If the scope may miss an event, it says so:** the eye turns red, and next to it appears the share of time during which the scope sees the input. [More](docs/capture.md)

### Compares with a reference

![Reference curve and live signal](docs/reference.png) ![Cursors](docs/cursors.png)

**Reference** remembers a curve and draws it in pale green under the live one. It stays at its own volts and milliseconds even if you change the scale.
[How to turn it on](docs/screen.md#reference-curve)

**Cursors** measure the time and voltage between lines. To turn them on, hold MODE/OK for 0.6 s and move them with the arrows. [More](docs/screen.md#cursors)

There are nine **measurements**, over the screen or the whole recording. [More](docs/screen.md#measurement-area)

### Saves a screenshot and the whole recording

![The question what to save](docs/save.png) ![File list](docs/files.png)

- **PNG:** a screenshot.
- **Raw:** the whole recording, up to 24,576 points. You can open it on the scope or on a computer, scroll, stretch and measure it, and on the page also save it as CSV for Excel.

The scope holds 40–70 pairs of screenshot and recording. [More](docs/storage.md)

### Is controlled from a browser

<table>
<tr>
<th width="50%">Screen and buttons</th>
<th width="50%">Files and recordings</th>
</tr>
<tr>
<td width="50%" valign="top"><img src="docs/web-screen.png" alt="The page: scope screen"></td>
<td width="50%" valign="top"><img src="docs/web-files.png" alt="The page: viewing a recording"></td>
</tr>
</table>

An ESP32-C3 board connected with three wires serves a page over Wi-Fi: live screen, all buttons, files and firmware update.
The page adapts to a phone screen and is available in English and Russian. [More](docs/developer-guide.md#control-from-a-browser)

### Shows in large type what has changed

![Large popup with the timebase](docs/popup-time.png) ![Large popup with the sensitivity](docs/popup.png)

The large popup can be read from afar and with poor eyesight. By default there is a small plaque instead, which hardly covers the signal:
choose it in Menu, Display, Popup. [More](docs/screen.md#popup-with-the-new-value)

### And also

- Up to 20 million samples per second, timebase from 100 ns to 50 s per division, slow signals roll across the screen.
- **Peak** doesn't lose short pulses on a slow timebase (a 2 µs pulse in the picture), **HD** averages out noise.
- Zero and voltage [calibration](docs/storage.md#calibration) by a multimeter, on the scope or from the page. Arrows with a button held down change settings without the menu.
- Menu in English and Russian, dark and light themes.

![Peak catches a 2 µs pulse](docs/peak.png) ![Trigger menu](docs/menu.png) ![Light theme](docs/light.png)

All pictures were taken from a real scope on 31.12.2026, the signals came from a [generator](docs/developer-guide.md#testing-on-real-signals).

## Will it fit my scope

You need an **FNIRSI DSO Pro** (DSO FNIRSI PRO, 5 MHz, 20 MSa/s) with a **GD32F103RCT6** processor. The firmware has been tested on one such scope.

**The same scope is sold under other names too.** Reviews [call it](https://mysku.club/blog/aliexpress/71353.html) (in Russian) **ADS2050H**, and it is also seen as DANIU ADS2050H.
⚠ **Nobody has tested** the firmware on those. We believe it will work if the processor is the same and the board looks [the same as ours](docs/board.jpg).
DSO338 and ADS2031H will not do, although they are sold side by side: they are different devices, 200 MSa/s.

**You don't have to open the scope, but it is better to be safe:** open the case, compare the board with the photo and read the full marking of the processor.
The page also checks the processor type before erasing, but it cannot see the board.

**You can return to the stock firmware.** The page copies it before installing and checks the saved file. We have already restored stock from a copy on our scope.
We recommend installing open-dsoPro **only if the copy has been taken and checked**: installing erases the stock firmware, and it can be restored only from a copy of the same scope.

## How to install

You need an ESP32-C3 board with a USB cable, a piece of micro-USB cable for the scope and a computer with Chrome or Edge.

1. Flash the ESP32-C3 on the [flashing page](https://werdanm.github.io/open-dsoPro/), right in the browser. ⚠ Connect a new board to USB for the first time **with the BOOT button held down**.
2. Connect it to your Wi-Fi there, or stay on USB.
3. Connect it to the micro-USB connector of the oscilloscope.
4. Open the page and press “Erase stock and install”.

**[Simple step-by-step guide](docs/quick-start.md).** For ST-Link and the command line: [Flashing the scope](docs/flashing.md).

## Buttons

| Button | Short press | Long press |
|---|---|---|
| MODE/OK | what the arrows change: scale, position, level | cursors |
| TRIG | Auto, Normal, Single | trigger settings |
| 50% | level to the middle of the signal | center everything |
| MENU | menu, inside a section goes back | |
| 1X/10X | probe attenuation | save the screen or the recording |
| AUTO | adjust to the signal | the same and center everything |
| AC/DC, RUN/STOP | as labeled | |

Arrows with a button held down change its fine settings: [all combinations](docs/buttons.md).

## What to know before the first measurements

- ⚠ **220 V mains and inverters:** there is most likely no isolation between the probe and USB. [Read about safety](docs/hardware-limits.md#5-safety).
- **The scope has no real sensitivity better than 200 mV/div:** 100 and 50 mV/div are a stretched picture. Stock does the same.
- **An X10 probe may draw an overshoot that isn't there.** [How to check](docs/hardware-limits.md#1-the-x10-probe-may-draw-an-overshoot-that-isnt-there).
- **With the 20MSa/s setting on, Normal and Single miss events:** a single one is caught with a probability of 26–39%. By default it is off,
  and the search runs without gaps at 15 MSa/s. [Why](docs/capture.md#-with-20msas-on-single-and-normal-miss-events).

## How it differs from stock

| | Stock | open-dsoPro |
|---|---|---|
| Recording depth | about 1500 points | **up to 24,576** |
| Normal and Single | up to 10 ms/div | **up to 500 ms/div** |
| Trigger | rising or falling edge | **also both edges and pulse width** |
| Persistence | up to 8 last frames | **from 0.5 s to infinity** |
| Cursors, reference curve, averaging | not found | **yes** |
| Saving | **up to 300**, 310 curve points each | 40–70 pairs: PNG screenshot and **the whole recording** |
| Control from a browser | no | **yes** |
| Testing | **production firmware** | one scope |

Stock is described from an analysis of its code; the two were not compared side by side on the same signal. [Full comparison](docs/vs-stock.md)

## Project status

Version 0.5.1, running on a real scope since 24.12.2026.

- **Long run:** 114 minutes of random signals and settings without crashes or lost samples, 1224 events caught out of 1224.
- **Frequency** on the tested signals from 100 Hz to 8 MHz is right within 0.1%. Above roughly 6–8 MHz, depending on the sample rate, the scope itself marks it with a question mark.
- **Installing over stock from a browser** worked on the scope on 30.12.2026.
- **Returning to stock from the page**, from a copy taken from the same scope, worked there on 30.12.2026 too.
- **The whole path on version 0.4** was completed on the same scope on 31.12.2026: flashing the ESP32-C3 from scratch, returning to stock, the copies and installing open-dsoPro again.
- **Flashing the ESP32-C3 from the page, Wi-Fi setup and control over USB, updating the board itself** were verified on 01.01.2027.
- **Volts** were compared with a multimeter on one scope on 01.01.2027: before calibration they were 0.2–3% too high, on 0.1 and 0.05 V/div 9%. Volts were calibrated from the page on the same scope.

[Test results](docs/developer-guide.md#soakpy-results)

## Documentation

**For the owner of the scope**

| Document | What is in it |
|---|---|
| [Simple guide](docs/quick-start.md) | install the firmware from a browser |
| [Buttons](docs/buttons.md) | all presses and combinations |
| [Capture and trigger](docs/capture.md) | how to catch an event, sample rate and depth, Peak and HD |
| [Screen](docs/screen.md) | Phosphor and Persistence, averaging, reference curve, curve style |
| [Files, settings, calibration, battery](docs/storage.md) | what is stored and where, zero and voltage calibration |
| [Hardware limits](docs/hardware-limits.md) | what firmware cannot fix, safety |
| [Comparison with stock](docs/vs-stock.md) | the full table |

**If you want to go deeper**

| Document | What is in it |
|---|---|
| [Flashing the scope](docs/flashing.md) | ST-Link, activation key, returning to stock, self-test |
| [ESP32-C3 firmware](docs/esp32.md) | building, Wi-Fi, limitations, troubleshooting |
| [Developer guide](docs/developer-guide.md) | building, simulator, control from a PC, checks, how the firmware works |
| [Raw record format](docs/raw-format.md) | what is inside the `.gz` |

You can try it without a scope in the simulator: `pio run -e sim -t exec`.

## License

[MIT](LICENSE). The project is not affiliated with FNIRSI. The firmware is provided as is: you install it at your own risk.
