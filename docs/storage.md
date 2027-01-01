**English** · [Русский](ru/storage.md)

# Files, settings, calibration, battery

What the scope stores and how to use it. Project overview in the [README](../README.md).

## Saving

Hold **1X/10X** for 0.6 s and release (or Menu, Save). The capture stops and the scope asks what to save:

<table>
<tr>
<td width="50%" valign="top"><img src="save.png" alt="The question"></td>
<td width="50%" valign="top"><img src="files.png" alt="File list"></td>
</tr>
</table>

- **PNG:** a screenshot without the question window, usually 5...10 KB.
- **Raw:** the whole recording, lossless, not only the visible part, together with the scale and calibration.
  A `.gz` file, usually 7...13 KB, up to 25 on pure noise. Format: [raw-format.md](raw-format.md).
- **Both:** both files under one number. **Cancel** or MENU: nothing.

After your answer the capture continues. The exception is a rolling signal: after saving the scope leaves it stopped, otherwise it would be erased.
If there is no recording (no events yet, and nothing was captured before the wait), **Raw** and **Both** are marked `no record`: only a PNG can be saved.

⚠ **Catch a rare event with the full recording depth in Single.** In Normal, after an event the scope immediately waits for the next one in the same memory.
If it doesn't repeat, only [the screen window](capture.md#the-previous-event-in-normal) is saved, usually compressed from 50 µs/div. With persistence up to 50 µs/div
there is no window either, and the scope hints `No record: use Single`.

**Menu, Files:** the list, newest first, free space on the right of the title. **Open** shows a screenshot full screen (any button closes it) or loads a recording.
A loaded recording can be scrolled, stretched and measured as after STOP, with `FILE` instead of `STOP`. RUN returns to capturing
with your own settings. With phosphor the picture differs: accumulated brightness is only in the PNG, the recording holds the last capture.

While the signal is rolling, a file cannot be deleted: erasing would break the roll (`Press STOP first`). A recording can be opened, but the rolling signal is lost, and the scope asks first.

To the computer: `python tools/scope.py get=all`, back: `put=dso12.gz`. Without Python you can download and delete files, view a recording and save it as CSV
[from the page in the browser](developer-guide.md#control-from-a-browser). The scope doesn't give files over USB.

**Where they are.** In the waveform area of stock, 1.2 MB. Only clean sectors are used, stock recordings stay in place,
but they also take up the space: you can delete them [in stock](quick-start.md#1-clean-the-oscilloscope). No space: `NOT SAVED: no space`.
A power loss while writing damages only the new file. If the power was lost during an erase, a 4 KB sector may remain unusable.

### Why stock keeps 300 recordings and we keep 40–70

Stock saves not a screenshot but 310 points of the curve, one byte per screen column, and the settings. When viewing, it draws the line
again. Such a recording cannot be stretched: it has no points between the columns.

Both firmwares have the same space: 300 sectors of 4 KB (a sector is the smallest piece of flash memory that can be erased).

| | Size | Sectors | How many fit |
|---|---|---|---|
| Stock recording | 0.5 KB | 1, 12% used | 300 |
| PNG | 5...10 KB | 2...3 | 100...150 |
| Raw, up to 24,576 points | usually 7...13 KB | 2...4 | 75...150 |
| Both | 12...23 KB | 4...7 | 40...70 |

When space runs out: copy the files to the computer (`get=all`) and delete them in **Menu, Files**.

### Why 1200 KB if the chip has 2048

Files are kept only where stock keeps its waveforms. The rest is left alone on purpose: this way a firmware bug won't erase
the [activation key](flashing.md#stock-activation-key), without which stock cannot be restored.

| Addresses | Size | What stock keeps there |
|---|---|---|
| 0x000000...0x12BFFF | 1200 KB | waveforms, our files are here too |
| 0x136000 | 4 KB | settings |
| 0x13B000 | 4 KB | calibration |
| 0x140000, 0x142000 | 4 KB each | service marks, one byte each |
| 0x143000...0x18FFFF | 308 KB | not used |
| 0x190000...0x192FFF | 12 KB | activation key |
| 0x193000...0x1FFFFF | 436 KB | not used |

**Stock doesn't read, write or erase the two large pieces, 744 KB in total.** Checked on 30.12.2026 from its machine code: all calls
that read, write and erase the SPI flash were examined, and it erases 4 KB at a time. Running it in the emulator confirmed this, but activation itself was not run there,
and another version of stock may behave differently. If space becomes short, files can be continued there, leaving an empty sector on each side of the key.

## Settings after power-off

The scope switches on the way it was left: menu, timebase, V/div, position, level, trigger mode, X1/X10, AC/DC.
Cursors and STOP are not remembered. **System, Defaults** restores the factory settings, removes the cursors and the reference curve, and the arrows change the scale again. It doesn't touch the calibration.

- They are written **2 seconds** after the last change. If you switch off earlier, the change is lost.
  In Normal and Single on fast timebases the settings are written at once, before the wait begins, so as not to interrupt it later.
- They are in the external flash at `0x136000`, after five bytes of stock, which stay as they were.
  If you change the settings in stock itself, it erases the sector, and ours return to the defaults.
- Records of 64 bytes are appended, and the sector is erased about once per 60 saves. So the flash hardly wears out,
  and the command takes tens of microseconds. It doesn't interrupt a rolling signal. When the sector has to be erased,
  the wait in Normal and Single begins later by the time of the erase, usually 45 ms.
- The scope skips a damaged record and takes the previous one.
- **`Not saved: use Defaults`** at power-on: the sector holds unknown data. Usually this is a trace of switching off during an erase,
  but on another version of the scope something needed may be there, so the scope doesn't erase it by itself. To allow it:
  **System, Defaults**, then OK once more at the question `OK again: erase sector`. Stock will set its own factory settings after that.
- `Settings NOT SAVED`: the chip didn't accept the record in three attempts.

## Calibration

First zero, then volts. Both can be done from the page in the browser or on the scope itself.

**From the page.** Section “Calibration” of the [page](developer-guide.md#control-from-a-browser), a multimeter and a DC source are needed.
Zero has its own button: unplug the probe, but leave the ESP32 cord in the scope, the connection goes through it. With this cord zero on the scope was off by only half an ADC step on 01.01.2027. For volts there are six rows, one voltage each: the amplifier before the ADC has five steps, other ranges only draw the same signal at another scale.

| Row | Apply | What is adjusted |
|---|---|---|
| 1 | about 18 V, 20 V at most | 10 and 5 V/div |
| 2 | about 9 V | 2 V/div |
| 3 | about 4 V | 1 V/div |
| 4 | about 1.8 V | 0.5 and 0.2 V/div |
| 5 | about 0.4 V | 0.1 and 0.05 V/div |
| 6 | about 30 V, probe switch at X10 | the X10 probe, all ranges |

Open a row, apply the voltage, type in what the multimeter shows and press “Measure”. The exact value doesn't matter, the rows are independent.
Nothing is written until you press “Save to the scope”. If row 4 changes, the probe has to be measured again: it is measured on that step.
While a row is open, the scope shows `CAL`, its settings come back afterwards. If the source doesn't go down to 0.4 V, use a divider of two resistors
and connect the multimeter where the probe is. Connect over Wi-Fi and power the ESP32 from a power bank: [grounds may be connected](hardware-limits.md#5-safety).
The same from the PC: `scope.py cal`. Volts were calibrated this way on the scope on 01.01.2027, the zero button and `scope.py cal` were checked only in the simulator.

**On the scope.** Both are in the **System** menu.

**Zero adjust.** Disconnect the probe and the charger, press OK, wait about two seconds. The scope measures which DAC code
(the DAC shifts the signal) gives which ADC code, then the zero correction at each of the five gain steps.
If there is a signal at the input, it refuses: `Remove the signal first`.

**V.** Stock doesn't calibrate volts, its factors are the same for all scopes. The procedure:

1. Apply a constant voltage measured with a multimeter, for example from a battery. The larger the deflection
   on the screen, the more precise, but without the `CLIP` label.
2. In the **V** item, use the left and right arrows to make the voltage match the multimeter. The step is 0.1%, the limit ±20%.
3. Repeat on the other ranges. There are five steps: 10 and 5 V/div; 2; 1; 0.5 and 0.2; 0.1 and 0.05 V/div.
4. Turn on X10 and adjust once: this correction belongs to the probe and applies to all ranges.

**Where it is stored.** In the external flash at `0x13B000`, the same place as in stock. The first 6 bytes are in its format,
so after a return to stock it will read the new zero. The corrections follow in the same sector, together with the original
stock numbers and a checksum. It is written after `Zero adjust`, when you leave the `V` item and by the button on the page,
then verified. If that failed: `Set, but NOT SAVED`, the corrections work until power-off.

- The division of the X10 probe was 22 before, now it is 23. A probe correction made earlier is converted, so the volts stay the same.
- Calibration in stock itself erases the whole sector, and our corrections are lost.
- If the power is lost while writing (a fraction of a second), there will be no calibration left: repeat both.
- If the sector holds something unknown (including a fragment of such a record), the firmware won't erase it by itself: you will see `NOT SAVED: Zero adjust`.
  Run **Zero adjust** and at the question `OK again: erase sector` press OK once more.

## Battery

![Charged, running low, charging, unknown](battery.png)

The number in the icon is the charge in percent. At 15% and below the icon is red. The scale is taken from stock, accuracy 5...10%:
the charge is estimated from the voltage, which also depends on the load.

- **Lightning** instead of a number: charging. The voltage is too high meanwhile, and a percentage would be untrue.
  The icon changes two seconds after connecting or disconnecting.
- **An empty gray icon:** the measurement failed, doesn't look like a battery or hasn't been made yet after charging was disconnected.
- **A gray number:** the last measurement is more than five minutes old, the battery may have dropped a lot.
- **Measured once in 10 seconds and only between captures:** a measurement takes 3.5 ms and turns the oscilloscope ADC off. While the scope
  waits for an event in Normal or Single or records a rolling signal, the previous number stays, and after five minutes it turns gray.
  On fast timebases any redrawing interrupts the wait anyway, so instead of showing a gray number the scope makes a new
  measurement at once: every five minutes it misses about ten milliseconds.

For checking on the board, `python tools/scope.py info` shows `battery` (percent, -1 when charging),
`battery_code` (ADC code), `battery_age_s` (how many seconds old the measurement is) and `charging`.
