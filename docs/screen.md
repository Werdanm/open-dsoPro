**English** · [Русский](ru/screen.md)

# Screen

How the signal is drawn and what can be set in Menu, Display. Project overview in the [README](../README.md).

## Frame rate

While a frame is being drawn, on timebases up to 200 µs/div the scope doesn't see the input. So usually only the rows where the beam was and where it is now are redrawn.
The whole frame is drawn when something else changes: the measurement figures (up to four times a second), the level, cursors, the menu, the popup with a value.

Measured on the scope on 27.12.2026, Normal, 20 µs/div unless stated otherwise. “Before” is the firmware that drew the whole screen every time.

| | Before | Now |
|---|---|---|
| 1 kHz sine, frames/s | 27 | **105...107** |
| 1 kHz sine, 200 µs/div, frames/s | 22 | **62** |
| 500 kHz square wave, a solid band, frames/s | 24 | **41** |
| Pulses every 5 ms, caught out of 60 | 7 | **18...24** |
| Pulses every 10 ms, caught out of 60 | 14 | **46...51** |
| Pulses every 20 ms, caught out of 60 | 28 | **51** |
| Pulses every 40 ms, caught out of 60 | 51 | 51...54 |
| Pulses every 90...270 ms, caught out of 80 | 80 | 79 |

**After a second of silence only the curve is drawn first, and the figures below it change a quarter of a second later.** They are measured at once, but showing them
changes the whole field, which is 35 ms without searching. This catches a second event that comes soon after the first: after 35...50 ms 6 times out of 6, after 20...30 ms 2 out of 6,
after 8...16 ms never. In return, a second event may be lost if it comes exactly while the figures are being drawn, 250...290 ms after the first.
Events in a regular series more often than once a second are not delayed like this. The eye is removed by the event at once, but only its own place is redrawn for that.

We also tried searching while drawing. The second event was caught from 20 ms, but frequent signals updated more slowly, and a frame of a rare event took 0.6 s to draw:
searching at 15 MSa/s takes almost the whole processor. That was abandoned.

## Phosphor and Persistence

Two different items in Menu, Display, Trace:

- **Phosphor** shows by brightness how much time the beam spent at a point within **one recording**. It works on any timebase,
  leaves no trail from previous frames and doesn't shorten the recording.
- **Persistence** lays **many captures** over each other: frequent is brighter, rare is paler. This reveals a pulse
  that happens once in hundreds of ordinary ones. It works up to 50 µs/div. On a slower timebase the scope says `Persistence up to 50µs/div`
  and draws as in Phosphor. The recording in Persistence is shorter, 3072 points: the memory is taken by the brightness map.

**To fit the screen into the short recording, Persistence lowers the sample rate:**

- **50 µs/div:** 6 MSa/s instead of 15. A pulse shorter than 0.17 µs may fall between samples: a repeating one will build up over time,
  a single one may be missed. A signal faster than 3 MHz may look slow, and the scope won't warn about it.
  If this matters, choose Phosphor or 20 µs/div. Verified only in the simulator.
- **20 µs/div with 20MSa/s: On:** 15 MSa/s instead of 20. Up to 10 µs/div it stays 20.

The actual rate is always shown at the bottom right.

**Fade** works only in Persistence: how many seconds the trail takes to disappear if it doesn't repeat.
Faster without the menu: right after turning Persistence on, hold **MENU** and press **↑↓**.
There are 500ms, 1s, 2s, 5s, 10s, 30s and `Never`: the trail doesn't fade until you change the scale, level or position. The most frequent trail gathers
more brightness and takes about twice the named time to fade. It fades little by little: at each step a small share
of scattered pixels dims, not the whole picture at once. Captures without a trigger are not accumulated.

- **In Normal without events the picture stays.** It fades together with a new capture, at once for all the time that has passed. So the last rare event
  doesn't disappear from the screen, and redrawing doesn't interrupt the search.
- **In Auto without a trigger for longer than 0.4 s the accumulated picture is erased**, even with `Never`. For events rarer than two or three per second use Normal.

Brightness in Persistence doesn't grow in proportion to frequency but more slowly: an event 100 times rarer is about half as bright, not invisible.
Old settings are understood: Phosphor turned on earlier becomes Persistence, and Short, Long and Hold become 2 s, 10 s and Never.

<table>
<tr>
<th width="50%">One recording: a sine with changing loudness, 500 µs/div, AC</th>
<th width="50%">Persistence, Fade: Never: every 64th pulse is half as high, 20 µs/div</th>
</tr>
<tr>
<td width="50%" valign="top"><img src="phosphor-am.png" alt="AM with phosphor"></td>
<td width="50%" valign="top"><img src="phosphor-hold.png" alt="A rare low pulse"></td>
</tr>
</table>

Pictures from the scope. The frequency in the left one is too low: in the quiet parts the sine doesn't reach the counting threshold; its real 8 kHz can be seen at 50 µs/div.

## Frame averaging

**Menu, Display, Trace: Average 4, 16 or 64.** Adds up captures aligned by the trigger. The repeating signal
stays, and the noise drops 2, 4 or 8 times.

<table>
<tr>
<th width="50%">One capture</th>
<th width="50%">Average 64</th>
</tr>
<tr>
<td width="50%" valign="top"><img src="average-off.png" alt="Without averaging"></td>
<td width="50%" valign="top"><img src="average-on.png" alt="Average of 64"></td>
</tr>
</table>

The top right shows how many frames have been gathered: `Avg 5/64`. Changing the scale, level or position restarts the count.
If the signal itself changes, the scope notices that captures keep differing from the accumulated one much more than usual and also starts
over, usually within 0.05–0.2 s. If the signal alternates by itself, for example bursts of different pulses take turns, the count is occasionally reset.
Vpp, Rms, Avg, Max and Min are computed from the averaged curve, frequency and duty from the last capture.

**A fast signal on a slow timebase** stays a solid band, as without averaging. The scope also averages the bounds of every
column and draws a band where they are noticeably farther apart than noise would have pushed them. Rms and Avg are then computed from
the last capture. With about three samples per period (2 MHz at 200 µs/div) the band may come out narrower than the signal; then Vpp, Max
and Min come from the last capture too and are more accurate than the picture. In HD all of them come from the [short fast check](capture.md#a-fast-signal-on-a-slow-timebase). A weak fast signal barely above the noise may disappear together with the noise.

- **Only for a repeating signal.** Everything not tied to the trigger disappears: a rare pulse, UART data,
  interference of another frequency. Look for those in Persistence or Peak.
- **If the trigger jitters, the curve flattens.** In Auto with a rising or falling edge the scope itself raises the hysteresis up to a quarter of the swing.
  In Normal only Noise rej. = High does this.
- **In Curve: Dots** the dots stay dots: a column holds the average of only those samples that fell into it. Each capture falls
  between the previous ones, so the shape fills in gradually.
- **Doesn't work** together with Phosphor and Persistence, in Single, while rolling and in a Peak recording. There is no `Avg` label then.
- **After STOP** the average stays on the screen. If you shift or stretch the recording, you see the last capture: the average is kept only
  for the screen. The Raw file also gets the last capture, the PNG gets the average.
- Right at the trigger point a small bump may remain: the scope triggers on noise, and there it isn't random.

## Measurement area

**Menu, Measure, Area** chooses what Vpp, Rms, Avg, Max and Min are computed from.

- **Screen** (the usual value): from what is visible on the screen. After STOP you can zoom in on a piece and measure only it.
- **Record**: from the whole recording. At 100 ns/div the screen shows 1 µs while the recording lasts up to 1 ms: Max and Vpp will catch an overshoot that isn't on the screen.
  The figures may then disagree with the curve, so their labels are light blue.

Frequency, period and duty are always computed from the whole recording while running, and their labels don't change color. After STOP they follow Area, and near the counting limit
they are always [taken from the recording](capture.md).

The scope used to go through the whole recording for the frequency anyway, so Record doesn't slow the frames down. The level, the noise filter and AUTO still
look at the screen.

The labels stay gray even with Record when there is no whole recording for the figures:
- **with averaging:** the average is accumulated only for the screen;
- **in Normal, if a second event came soon after the first and then it went quiet:** its figures are computed late, when only the screen window is left of the recording;
- **on a signal too fast for the timebase in HD:** the figures come from a short fast check.

Measure has ten items and nine fit on the screen: the list scrolls, and the title shows the item number.

## Reference curve

**Menu, Display, Reference: On** remembers the curve on the screen and draws it in pale green under the live one. Pressing again removes it. Faster without the menu: hold **1X/10X** and press **↑** to take the curve anew, **↓** to remove it.

![A square wave in DC (reference) and in AC (live)](reference.png)

- The curve remembers its scale: on another timebase, range or with an X10 probe it stays at its own volts and milliseconds.
  It is aligned by the trigger and the zero line.
- If averaging is on, the averaged curve is remembered.
- A stretched reference curve is coarser than the live one: it holds only the 300 columns of the screen.
- **It isn't kept after power-off.** To compare with a reference later, save it as Raw, open it in Files,
  turn Reference on and press RUN.
- It isn't shown over a rolling signal: there is no trigger there and nothing to align with.

## Cursors

**To turn them on, hold MODE/OK for 0.6 s** with the menu closed. The same turns them off.

![Two vertical and two horizontal lines, the difference at the top](cursors.png)

Two vertical lines for time and two horizontal ones for voltage appear. The top left shows the distance between them:

| On the screen | What it is |
|---|---|
| `Δt` | the time between the vertical lines |
| `1/Δt` | the frequency, if there is exactly one period between them |
| `ΔV` | the voltage between the horizontal lines |

- **Move the first pair:** ←→ the vertical line, ↑↓ the horizontal one. Hold an arrow to move faster.
- **Go to the second pair:** a short press of MODE/OK.
- **Give the scale back to the arrows:** MODE/OK once more. The lines stay on the screen, and further presses go through position, level and the cursors again.

The lines stay at their place on the screen, not on the signal: after changing the scale or shifting, move them again. They work both while running and after STOP.
With the menu open `1/Δt` isn't shown. Cursors aren't remembered after power-off.

## Curve style

**Curve style** (Menu, Display, Curve) is what fills the gaps when there are fewer samples than pixels.
That is timebases from 100 ns to 1 µs/div at 15 and 20 MSa/s, up to 2 µs/div at 10 MSa/s, and any recording stretched after STOP.
On the others there are more samples than columns, and all three styles look the same. In a Peak recording Splines and Lines are the same too:
it always draws the span from minimum to maximum so that a short pulse isn't lost.

<table>
<tr>
<th width="33%">Splines (default)</th>
<th width="33%">Lines</th>
<th width="33%">Dots</th>
</tr>
<tr>
<td width="33%" valign="top"><img src="curve-splines.png" alt="Splines"></td>
<td width="33%" valign="top"><img src="curve-lines.png" alt="Lines"></td>
<td width="33%" valign="top"><img src="curve-dots.png" alt="Dots"></td>
</tr>
<tr>
<td width="33%" valign="top">a smooth curve, better for a sine</td>
<td width="33%" valign="top">straight lines between samples</td>
<td width="33%" valign="top">only the samples, nothing added</td>
</tr>
</table>

⚠ All three pictures show the same square wave. **The dip before the edge in Splines was drawn by the spline itself**, it isn't in the samples. Here it is barely visible, with a steeper edge it is larger.
If you see an overshoot on a fast timebase, switch to Dots and see whether there is a sample there.

In Dots with Persistence the dots of different captures fall at different places between samples and together draw the shape
of a repeating signal without any guessing. The accumulated picture doesn't disappear when you change the style: it stays until the next
capture, and after STOP until you shift or stretch the recording. Without accumulation the new style is visible at once, and if the last recording
has already been overwritten while waiting for a new event, from the next one.

Changing the style doesn't erase a rolling signal and doesn't change the capture settings. But on fast timebases in Normal and Single, like any redrawing
of the screen, it interrupts the wait for about ten milliseconds: an event during that time will be missed.

## Popup with the new value

When a button changes the sensitivity, timebase, level, trigger type or mode, probe, input or
[the settings with a button held down](buttons.md), the scope shows the new value for a second. How exactly is chosen in Menu, Display, Popup:

| Popup | New value | Hint about the held button |
|---|---|---|
| `Small`, the usual one | an orange plaque at the top, hardly covers the signal and is drawn faster | plaque |
| `Large` | a large window in the middle of the screen, easier to read from afar or with poor eyesight | plaque |
| `Off` | none | none |

A word on the plaque comes with its name: `Trigger mode: NORMAL`. A number with a unit doesn't need one: `500mV/div`.
Earlier versions had only the large window, `On` or `Off`. After an update `On` becomes `Small`, `Off` stays.

The hint appears 0.2 s after you press TRIG, 50%, AUTO, 1X/10X or MENU and says what the arrows change now, for example `Trace / Curve`:
first left and right, then up and down. When the button has been held long enough, its long action appears on the plaque: `Trigger menu`, `Center all`, `AUTO + center` or `Save`. MENU has no long action.
It is performed if you release the button, and is not if you press an arrow or another button.

The highlight and the plaque briefly interrupt the wait in Normal and Single on fast timebases. A press shorter than 0.2 s doesn't add this.
The search for an event goes on under the window and the plaque. But on fast timebases drawing is possible only while the capture is stopped, so
erasing them a second later interrupts the wait once more: for the large window by about 60 ms on the scope, for the plaque less. The eye with the share of observed time, if it is below 100%, appears together with the erasing.
If even these milliseconds matter, choose `Popup: Off`. Verified on the scope: pulses under the window are caught,
and those that fall into the interruption are lost.

![The plaque with a new value, Popup: Small](popup-small.png) ![The large window, Popup: Large](popup.png)

## Shaded bands

**Shaded bands at the top and bottom** show where the ADC cannot reach. While running they appear only at 10 V/div (X1) and 200 V/div (X10):
[why](hardware-limits.md#3-what-each-step-sees). After STOP the bands refer to the captured recording: if you reduce
the scale, you see where the signal would have been clipped. If you shift the zero a lot, there is only one band but a wide one, up to two fifths of the screen:
the input circuit cannot shift the signal that far, and the ADC window moves away with it.

## Language

**Menu, System, Language:** English or Русский. The item is always labeled `Language` so that you can find it in any language.
The choice is remembered, **Defaults** doesn't change it.

<table>
<tr>
<td width="50%" valign="top"><img src="russian-menu.png" alt="Display menu in Russian"></td>
<td width="50%" valign="top"><img src="russian-wait.png" alt="Waiting for an event, in Russian"></td>
</tr>
</table>

The menu, values, messages and measurement labels are translated into Russian. What is printed on the buttons or
is the same on all instruments (`AUTO`, `STOP`, `Vpp`, `PNG`, units) and the self-test screen are not.
The commands and replies of `scope.py` don't depend on the language. The documentation uses the English names of menu items.

The translation stands in the code next to the English text: `tr("Never", "Нет"_ru)`. A menu row holds 16 characters
including the value, the length is checked by the `menuRowsFit` test.
