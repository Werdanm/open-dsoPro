**English** · [Русский](ru/vs-stock.md)

# Comparison with stock

How open-dsoPro differs from the FNIRSI factory firmware. Project overview in the [README](../README.md).

Bold marks the better side. Stock is described from an analysis of its machine code, open-dsoPro from tests and the simulator:
the two were not compared side by side on the same signal.

| | Stock | open-dsoPro |
|---|---|---|
| **Verified on a device** | **yes, production firmware** | [yes, on one scope](developer-guide.md#testing-on-real-signals): trigger, frequency, signal shape. Volts were compared [with a multimeter](hardware-limits.md#voltage-accuracy) |
| **Capture** | | |
| Reading the ADC | by the processor, in a loop | **DMA** (a block that writes samples to memory by itself), 20 MSa/s by the processor |
| Highest sample rate | 20 MSa/s | 20 MSa/s as a setting, 15 without it |
| Recording depth | about 1500 points | **up to 24,576 points** |
| Timebase | 250 ns ... 50 s/div | 100 ns ... 50 s/div |
| Rolling slow signals | from 100 ms/div | from 100 ms/div |
| Short pulses on a slow timebase | no separate mode | **Peak**, and for noise **HD** (averaging) |
| Sensitivity | 200 mV/div, 100 and 50 are stretched in software | the same, this is a hardware limit |
| **Trigger** | | |
| Auto, Normal, Single | yes, Normal and Single only up to 10 ms/div | **yes, Normal and Single up to 500 ms/div** |
| Condition | rising or falling edge | **rising, falling, both, a pulse shorter or longer than the set width** |
| Noise protection and a pause after triggering | no | **Noise rej., Holdoff** |
| Warning about a possible miss | no | **measured share of time on the screen** |
| Level at 50% | **by a button or always (`Auto 50%`)** | by a button |
| **Screen and measurements** | | |
| Measurements | **Vpp, frequency and a table of 9 rows** | 9 kinds, up to 6 on the screen, **over the screen or the whole recording** |
| Cursors | not found | **time and voltage** |
| After STOP | shifting the picture | **shifting and stretching the whole recording** |
| Language | no choice found | **English or Russian** |
| Curve style | no choice found | **spline, straight lines or only samples** |
| Overlaying frames | up to 8 last ones (`Multi buffer`) | **phosphor:** brightness by time, and separately persistence from 0.5 s to infinity |
| Averaging repeating frames | not found | **4, 16 or 64** |
| Reference curve for comparison | not found | **yes**, stays at its own volts and milliseconds at any scale |
| Night mode, grid | yes | yes, plus a grid of axes only |
| Autoset | yes | yes |
| **Memory and maintenance** | | |
| Saving waveforms | **up to 300**, viewing and deleting, but [only 310 curve points](storage.md#why-stock-keeps-300-recordings-and-we-keep-4070) | **the whole recording and a PNG screenshot**, viewing and deleting, but room for 40...70 pairs |
| Settings after power-off | only the menu items are saved | **all are saved:** menu, timebase, V/div, trigger, probe, AC/DC |
| Zero line calibration | offset and travel, one for all ranges | the same, **plus a correction at every step** |
| Voltage calibration | no, the factors are fixed in the code | **by a known voltage**, separately for the X10 probe, on the scope or from the page |
| Battery charge | a bar in 5% steps, lightning when charging | **percent**, lightning when charging; not verified on the board |
| Self-test | factory one | by a button, with ADC speed and DMA losses |
| Control from a computer and a phone | no | **[a page in the browser](developer-guide.md#control-from-a-browser) over Wi-Fi through an ESP32-C3:** live screen, buttons, files, CSV, updating; the same from the command line |
| Simulator, tests, source code | no | **yes** |

**In short:** stock is installed at the factory and proven on many scopes, while open-dsoPro catches and shows a signal better
but has been tested on one. [Save the stock calibration and its whole SPI flash](flashing.md#before-the-first-flashing)
before the first flashing.

The names of stock's nine measurements and the share of events it misses could not be established from the code.
