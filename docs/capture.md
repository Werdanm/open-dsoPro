**English** · [Русский](ru/capture.md)

# Capture and trigger

What the scope catches, at what sample rate, and how to set up the search for an event. Project overview in the [README](../README.md).

## ⚠ WITH 20MSa/s ON, SINGLE AND NORMAL MISS EVENTS

**With 20MSa/s on, on timebases up to 20 µs/div a single event is caught only
with a probability of 26...39%. If the scope didn't trigger, that does NOT mean there was no event.**

The setting is in **Menu, 20MSa/s** and applies to all modes:

- **Off** (default): 15 million samples per second, and 10 million when searching for a pulse by width, but the search runs right during the capture, without gaps.
- **On**: more detail up to 20 µs/div, but the processor is busy reading the ADC. The scope first records a piece
  of the signal, then looks for the event in it, and while it is looking it doesn't see the input. From 50 µs/div the setting changes nothing.

Auto doesn't wait for an event, so nothing is missed there in either case. The difference is in detail and depth: with Off 15 MSa/s and 15k points,
with On 20 MSa/s and 6k. Auto used to always take 20 MSa/s, and the depth jumped when the mode changed. On the scope on 25.12.2026 (1 and 20 µs/div)
the depth in Auto and Normal was the same with both values of the setting. With the pulse width trigger,
Auto with Off gives 10 MSa/s and 12k.

**Up to what frequency the readings can be trusted.** It depends on how many samples fall on one period:

| Samples per period | On, 20 MSa/s | Off, 15 MSa/s | On the screen |
|---|---|---|---|
| more than 3.1 | up to 6.4 MHz | up to 4.8 MHz | frequency, period and duty |
| 2.5 to 3.1 | up to 8.05 MHz | up to 6.04 MHz | frequency and period, `--` instead of duty |
| less than 2.5 | above 8.05 MHz | above 6.04 MHz | frequency and period in red with a question mark: `8.10MHz?` |

At 10 MSa/s and below, if there are fewer than 3.1 samples per period, all three show `--`.
Look at an 8 MHz crystal with On. On the scope on 28.12.2026 with On, a square wave of 6.5...8 MHz from the generator was shown with an error of up to 0.1%,
usually up to 0.01%; at 8.1...8.2 MHz it was occasionally 1...2% too low, and at 8.25...9.8 MHz the readings jump and are sometimes 14% too low.
With Off the error at 4.5...6.5 MHz is up to 0.01%, 7 MHz reads 6% too low, and 8 and 9 MHz were reflected to 7 and 6.
After STOP the frequency near the limit is taken from the whole recording, as while running, and not from what is on the screen.
A weak noisy signal lowers it wherever duty shows `--`, and the color won't tell you. In the simulator, with a swing from 1.1 V
the error is up to 1% even with noise of 3 ADC codes, at 0.56 V and 2 codes up to 3.5%, at 0.28 V and 2 codes up to 16%.

A signal faster than half the sample rate (10 MHz with On, 7.5 with Off) is reflected and looks slower. With On, 12 MHz would be seen as
`8.00MHz`, 16 MHz as 4. With Off, 8 MHz is seen as `7.00MHz?`, 9 MHz as 6. The scope can't tell the difference; comparing On and Off helps:
for the real frequency the readings agree.

The count is right as long as each half of the wave is longer than the interval between samples. Pulses one tenth of a period wide are counted correctly
only up to 1.5 MHz with Off and up to 2 with On; above that some of them pass between samples and the frequency is too low. And a signal faster than half the sample rate
(7.5 and 10 MHz) may look slow, and on these timebases the scope won't warn about it. The AUTO button looks for a signal at 20 MSa/s with either setting.

**Sample rate, recording depth and the chance to catch a single event**

| Timebase | 20MSa/s | Sample rate | Recording depth | Chance to catch | Pulse not shorter than |
|---|---|---|---|---|---|
| 100 ns ... 20 µs | **Off** | 15 MSa/s | 15,360 points, 1 ms | **100%** | 0.07 µs |
| the same, pulse width trigger | **Off** | 10 MSa/s | 15,360 points, 1.5 ms | **100%** | 0.1 µs |
| 100 ns ... 2 µs | On | 20 MSa/s | 6144 points, 0.31 ms | **38...39%** | 0.05 µs |
| 5 µs | On | 20 MSa/s | 6144 points, 0.31 ms | **35%** | 0.05 µs |
| 10 µs | On | 20 MSa/s | 6144 points, 0.31 ms | **32%** | 0.05 µs |
| 20 µs | On | 20 MSa/s | 6144 points, 0.31 ms | **26%** | 0.05 µs |

Beyond that the setting has no effect:

| Timebase | Sample rate | Recording depth | Chance to catch | Pulse not shorter than |
|---|---|---|---|---|
| 50 µs | 15 MSa/s | 15,360 points, 1 ms | **100%** | 0.07 µs |
| 50 µs, pulse width trigger | 10 MSa/s | 15,360 points, 1.5 ms | **100%** | 0.1 µs |
| 100 µs | 10 MSa/s | 15,360 points, 1.5 ms | **100%** | 0.1 µs |
| 200 µs | 6 MSa/s | 15,360 points, 2.6 ms | **100%** | 0.17 µs |
| 500 µs | 2.5 MSa/s | 24,576 points, 9.8 ms | **100%** | 0.4 µs |
| 1 ms | 2 MSa/s | 24,576 points, 12 ms | **100%** | 0.5 µs |
| 2 ms | 1 MSa/s | 24,576 points, 25 ms | **100%** | 1 µs |
| 5 ms | 400 kSa/s | 24,576 points, 61 ms | **100%** | 2.5 µs |
| 10 ms | 200 kSa/s | 24,576 points, 123 ms | **100%** | 5 µs |
| 20 ms | 100 kSa/s | 24,576 points, 246 ms | **100%** | 10 µs |
| 50 ms | 40 kSa/s | 24,576 points, 0.6 s | **100%** | 25 µs |
| 100 ms | 20 kSa/s | 24,576 points, 1.2 s | **100%** | 50 µs |
| 200 ms | 10 kSa/s | 24,576 points, 2.5 s | **100%** | 0.1 ms |
| 500 ms | 4 kSa/s | 24,576 points, 6.1 s | **100%** | 0.25 ms |
| **100 ms ... 50 s in Auto (roll)**, `Acquire: Auto` | 476, 110 or 28 kSa/s, a point holds the span | 12,288 points, 1.4 s ... 11 min | no trigger | 2 ... 35 µs |
| the same, `Acquire: Normal` | 20k ... 40 points/s | 24,576 points, 1.2 s ... 10 min | no trigger | 0.05 ... 25 ms |
| 1 or 2 ms and slower, **Peak** | 2.5 MSa/s | 12,288 points, at least a screen | **100%** | **0.4 µs** |
| 500 µs and slower, **HD** | 2.5 MSa/s | 6144 points, two screens | **100%** | 0.4 µs, but smoothed |

- **Chance to catch** refers to Single and to waiting in Normal.
- **Pulse not shorter than:** a shorter one may fall between samples even when the chance is 100%.
  So catch rare short pulses on slow timebases in Peak: it searches all ADC samples.
- **The pulse trigger “shorter than N”** distinguishes a width of at least two samples. If N is smaller, it cannot fire,
  and instead of the share you see a red `WIDTH TOO LOW! MIN 20us`: increase the width, make the timebase faster or turn on Peak.
- **Depth** is the maximum. Single completes the recording even if the event came right after the start. With persistence
  (Trace: Persistence, up to 50 µs/div, at 20 MSa/s up to 10) 3072 points remain; the top right then shows `Persist` and the bottom `3k`. How it is split around the trigger: [Pretrigger](#pretrigger).
- **Points on the screen** at 15 MSa/s are few on the fastest timebases: 15 at 100 ns/div, 37 at 250 ns/div, 150 at 1 µs/div.
  If the shape of a fast repeating signal matters, turn on 20MSa/s: there will be a third more points.

**Roll** (`ROLL`): in Auto from 100 ms/div the signal moves continuously from right to left and doesn't wait for a trigger.
At 50 s/div the screen takes more than 8 minutes to fill. In `Acquire: Auto` a point of the roll holds the minimum and maximum of its samples, as in Peak, and the top
right also says `Peak`. Earlier one sample was taken per point, and a 1 kHz sine at 500 ms/div turned into two creeping bands.
In Auto pulses are caught from 2 µs (100 and 200 ms/div), 9 µs (500 ms/div) and 35 µs (slower), in Peak from 0.4 µs.
`Acquire: Normal` takes one sample per point, but there are 24,576 points and after STOP the shape itself is visible. For example, a soft start of a motor
on 50 Hz mains: at 2 s/div the recording is 24 s with 20 points per period, at 5 s/div 61 s and 8 points. In Auto that is 9 and 4, but no peaks are lost.
While the amplitude grows, the frequency on the screen is too low: the small periods at the beginning don't reach the counting threshold. The level and trigger settings don't erase the roll,
while changing V/div, timebase, AC/DC and Acquire starts it over. A vertical shift doesn't erase it either: only the picture moves
and the input stays as it was, so after a large shift a [shaded band](screen.md#shaded-bands) appears at one edge. If the signal is off scale,
the input itself is shifted and the roll starts over. After STOP the recording
can be scrolled and stretched. Normal and Single work up to 500 ms/div; when you switch to them the timebase speeds up by itself.

The shares for 20MSa/s come from the simulator, on the board they may differ. Gapless searching has been verified on the scope: at 10 MSa/s it takes
half of the processor time (6 clocks of 12), and in Normal at 250 ns and 10 µs the scope showed 100%. At 500 µs and 1 ms,
right after changing the timebase, there may be one or two misses, so the share there may stay at 99%.
At power-on the scope measures whether it keeps up, and if not, switches itself to 8, 6 or 5 MSa/s.
If it doesn't keep up at 5 either, gapless capture remains at 2.5 MSa/s from 20 µs/div, and faster timebases will have misses.

**The scope uses 15 MSa/s only if all the checks at power-on have passed:** DMA loses nothing either idle or while drawing, the ADC isn't read
at the moment when the data change, and scanning together with [the cost of each piece](developer-guide.md#how-it-works) takes at most 97% of the time. If only the search doesn't keep up,
Normal and Single stay at 10 MSa/s, otherwise the whole scope does. Searching for a pulse by width through DMA never runs faster than 10: it examines every edge, and on a frequent signal there
would be no reserve. On timebases where the processor reads the port, it has the same 20 MSa/s as the others.
On the scope on 24.12.2026 all checks passed: scanning alone takes 76% of the time (about 95% with the cost of the pieces, by calculation), in Normal at 250 ns, 5 and 50 µs/div the scope showed 100%,
and more than 6000 recordings were taken without losses. A 500 kHz square wave with 30% duty gives the same frequency, duty and shape at 15 and 20 MSa/s,
and there isn't a single wrong sample in a recording of 546 periods. On the same square wave at 50 µs/div with the trigger at the right edge
Normal doesn't get stuck waiting: 0 failed captures. Single 2 µs pulses at 10 µs/div were all caught, [60 out of 60](developer-guide.md#testing-on-real-signals).

With Trace: Persistence it was the same on 27.12.2026: at 2, 5, 10, 20 and 50 µs/div the scope showed 100% and caught 20 pulses out of 20 each.
Before that, at 5...20 µs/div it saw only 58% of the time and at 10 µs/div caught 10 out of 15.

While `WAIT` is lit at the top left, the top right shows **the eye and the shortest pulse the scope won't miss**:

- **Gray eye, `67ns`:** the scope sees the input all the time and will notice a pulse from 67 ns. This is the interval between ADC samples, the “Pulse not shorter than” column in the tables above.
- **Red eye, `34% 50ns`:** the share is **measured, and it is below 100%**. The scope sees the input a third of the time and may miss an event,
  and while it is looking it will notice a pulse from 50 ns.

This is how long the pulse must stay beyond the trigger level. A weak short pulse may not reach the level: the edges are smoothed
by the [input circuits](hardware-limits.md). When an event comes, the eye disappears and returns together with `WAIT`. Only its own place is redrawn:
in the simulator that is about 2 ms without searching at an event and 7 ms when it appears, not measured on the scope.
For the first two seconds the share is too low: it includes redrawing the screen.

![The eye and the observed share on the screen](can-miss.png)

- **100% refers to waiting for an event.** Not scanned are the first half screen after the start (in Normal on a repeating signal [the whole pretrigger](#pretrigger)), the time
  of drawing after a trigger in Normal and the redrawing after a button press (tens of milliseconds; a second later
  once more, when [the popup with the new value](screen.md#popup-with-the-new-value) is erased), the appearance of the eye (a few milliseconds),
  the redrawing of the figures on fast timebases 250 ms after [two events in a row](#the-previous-event-in-normal) or after
  [one, if it was quiet for a second before it](screen.md#frame-rate),
  and once in five minutes also the [battery measurement](storage.md#battery).
- **The pulse trigger is waiting while pulses keep coming:** under the eye in the top right corner appears
  a pulse icon with `300ns`, the width of the last pulse of the needed polarity.
  It shows what is wrong with the condition. The accuracy is one sample, at 10 MSa/s that is 0.1 µs. It is updated at most once in 2 s, on fast timebases once in 10 s:
  redrawing interrupts the search.

  ![Waiting for a pulse shorter than 10 µs while 20 µs ones keep coming](pulse-wait.png)

- **Very frequent level crossings** (a signal of hundreds of kilohertz and more while waiting for a rare
  pulse) slow the search down. If it falls behind, the actual share appears instead of 100%. The recording isn't interrupted: the scope
  skips scanning some of the samples but keeps the samples themselves, so the pretrigger is intact and frames keep coming. The label drops below 100%
  at once and returns no earlier than after 2 s, otherwise redrawing it would itself hinder the search. That frames keep coming has been verified on the scope
  at 500 kHz and 1 MHz, the behavior of the label only in the simulator.
- **A repeating event** will be caught with 20MSa/s too, just not the first time.

At the bottom right is the sample rate, for example `15MSa` (15 million samples per second), and to the left of it, between the trigger and the rate, the number of points in the recording: `15k`, where k = 1024.
While running this is the maximum, after STOP the actual number.

In the trigger plaque, edge triggering shows a symbol and the level, while pulse width triggering shows a symbol and the condition, for example `<10µs`:
there the level is visible only as a line on the plot and in the popup while it is being changed.

**In the top right corner of the waveform** the labels stand in rows: at the top `CLIP` or `DATA LOST`, below them the mode name `Peak`
or `HD` together with the number of accumulated frames and the red `ALIAS`, then the eye, and under it the width of the last pulse. If a row is empty,
the next ones move up; with cursors the top one is left to them.

**Menu, Display, Info: Off** hides everything there except warnings. `CLIP`, `DATA LOST`, `ALIAS` and the red eye with a percentage remain,
while the gray eye, the shortest pulse, the width of the last pulse, `Peak`, `HD`, `Persist` and the number of frames are gone.

`Persist` means that the recording has been shortened by persistence:
its brightness map takes most of the memory. When the menu is open, the number of frames doesn't fit next to `ALIAS`, and if cursors are on
as well, both the mode name and the number of frames are hidden.
The measurements are at the bottom of the field, the cursors and messages at the top.

## Pretrigger

**Menu, Trigger, Pretrigger: 10...90%.** The part of the recording that holds the time before the trigger, the rest is after it. Initially 30%: 30% before
the event and 70% after. The trigger point stands at one place in memory, and the bar at the top doesn't jump.

- **The screen matters more than the percentage.** It fits into the recording completely, so on timebases where it takes almost all the memory
  the share shifts. With the trigger in the middle of the screen at 1 ms/div: from 41 to 59%, whatever the menu says. At 50 µs/div from 24 to 76%.
  To get less, move the trigger point on the screen to the left (position mode).
- **An event before the pretrigger has accumulated.** Single holds it and completes the recording to full depth. Then it takes
  the first event after the set place: if that one is closer to this place, the trigger point moves to it, and the first one stays in the same recording.
  Events between the first one and the set place aren't considered. So on a repeating
  signal the trigger stands in place within one period, and for a single event with ringing that ended before the pretrigger place
  it stays on the first edge. At 500 ms/div completing takes up to 6 s; STOP ends it earlier and keeps what has been recorded.
  Verified on the scope on 25.12.2026: a repeating signal (1, 20 and 200 µs/div) and STOP; a single event with ringing only in the simulator. Normal takes a rare event,
  but if the trigger fired just now (0.1 s and two recording lengths), it considers the signal repeating and waits for the next one.
- **A rare signal in Auto with 20MSa/s: On** (up to 20 µs/div, rarer than a few kilohertz) may sometimes land in the wrong place: the port is read
  in pieces, and the scope waits 20 ms for a lucky piece and then takes any. If the event repeats at equal intervals of up to 30 ms,
  in Auto and Normal the scope remembers the interval and starts the piece on time: the event lands in place. This has been verified only in the simulator.
- **There are fewer frames on medium timebases:** after an event the whole recording is completed. At 500 µs/div that is 7 ms instead of 2.5.
- **Depth** in Auto and Normal on timebases up to 200 µs/div is less than the ring size: by 1024 points when gapless, by a quarter when capturing in pieces.
  This reserve is what makes it possible to put the trigger in place. Single cuts nothing and keeps everything that survived: up to 16,384 points, at 20 MSa/s up to 8192.
- **Holdoff longer than the recording.** Auto waits for its end and for the usual display time after it. If the next event doesn't come in time even then, it takes the early one: the trigger matters more than the place.
- **The pulse width trigger in Auto** up to 200 µs/div records the signal in pieces: on a frequent signal the search would fall behind the recording.
  A rare signal may then land in the wrong place, as at 20 MSa/s.
- A rolling signal has no trigger, and the setting has no effect.

On the scope on 24.12.2026 the trigger place was verified on a repeating signal: 20 and 15 MSa/s, 500 µs/div, persistence at 20 µs/div, no late stops.
Rare early events, a long holdoff and the pulse width trigger with pretrigger have been verified only in the simulator. A frequent signal
from 100 kHz to 1 MHz in Normal with holdoff, timebases from 50 µs to 10 ms/div: frames keep coming, no late stops. That is the simulator; on the scope on 25.12.2026
500 kHz and 1 MHz were verified at 0.5, 2 and 10 ms/div.

## The previous event in Normal

After an event Normal immediately waits for the next one and writes over the previous recording. So before waiting the scope puts the screen window aside
into the free rest of the memory. If no new event came by the time of STOP, the window returns: it can be scrolled, measured and saved like an ordinary recording.

| What is on the screen | What is kept |
|---|---|
| up to 20 µs/div | lossless, up to 3000 points: the screen and a margin around it |
| 50 µs/div and slower | the screen, several points per “minimum, maximum” pair, as in Peak. At 50 µs/div that is 2500 pairs, at 10 MSa/s all 5000 points |
| HD | the screen, neighboring points averaged in twos |

- **There is no full depth here.** The whole recording remains only in Single or when the event repeated and STOP waited for it.
- **With averaging** there is half the space, and the pairs are wider: 1500 of them at 50 µs/div.
- **With persistence** (Trace: Persistence) up to 50 µs/div nothing is kept: the rest is taken by the brightness map. On slow timebases there is no map, and the window is kept.
- **No events yet, and Auto was running before:** the last Auto frame returns.
- **The trigger point was moved while waiting:** the window was taken for the old place, and the edge of the screen will be empty.
- **A roll was running before and was stopped:** its end returns, over the whole screen.
- **Two events in a row:** the figures are updated at most four times a second. If there are no more frames after the second event, 250 ms later the scope
  measures its saved window and redraws the screen once. On fast timebases the wait is interrupted for that time.
  After a second of silence the figures of a single event are delayed in the same way, but they are measured at once. With Persistence up to 50 µs/div there is no window,
  so the scope measures every drawn frame at once. An event closer than 60 ms to the previous one appears on the screen there together with the next frame
  or with the delayed figures. If there was a second of silence before the pair, the figures will be from the last event, otherwise from the last drawn frame.
- **Zero adjust** doesn't erase the event: after it the event's figures return to the screen, and on STOP the window itself. With Persistence up to 50 µs/div there will be dashes instead of figures.
- **After scrolling** the place around the trigger is kept, not the one you scrolled to.
- **The timebase was changed while waiting:** the window returns on the new one. If only a dash or a couple of points would remain of the recording there, the scope turns the old one on.
- **The wait begins a little later:** measured on the scope, 0.4 ms at 10 µs/div, 1.7 ms at 50 µs/div and 2.8 ms at 1 ms/div, while drawing a frame
  takes tens. The actual time is shown by `keep_us` in the reply of `scope.py info`.

Verified on the scope on 26.12.2026: 10 and 50 µs/div and 1 ms/div with Acquire: Auto. Two events 100 ms apart were verified at 10 µs/div, and on 27.12.2026 also at 1 ms/div
and in Persistence at 10 and 50 µs/div,
as well as the return of a roll at 100 ms/div. HD was verified at 200 µs/div and 1 ms/div, averaging at 10 µs/div and 1 ms/div,
changing the range, timebase and probe while waiting at 10 µs/div. Zero adjust, lost samples and the question before opening a file have been verified only in the simulator.

## Acquire: what a record point holds

**Acquire** in the menu (or **←→** with **1X/10X** held) decides what a record point holds:

| Acquire | What it does | When you need it |
|---|---|---|
| Auto, the default | ordinary samples, and where they would mislead, turns on Peak by itself; a roll is always Peak | ordinary work |
| Normal | samples only | the shape of a roll matters after STOP |
| Peak | minimum and maximum | short pulses |
| HD | average | noise |

An old Normal setting becomes Auto after an update.

**Peak** keeps the minimum and maximum of all ADC samples that fell into a point, so a pulse from 0.4 µs is visible on any
slow timebase. Rms, Avg and duty in it are approximate and marked `~`: a pulse shorter than a point looks as wide as the point. **HD** keeps the average: there is less
noise, but short pulses are smoothed. Both are turned on in Menu, Acquire. When the mode is active, its name is shown
at the top right. On faster timebases there is nothing to combine into a point and the mode changes nothing: when you choose it, the scope
says where it starts, for example `HD: from 500us/div`. HD removes only noise faster than its point, at 1 ms/div that is about 4 µs.
[Frame averaging](screen.md#frame-averaging) helps against slower noise.

## A fast signal on a slow timebase

At 10 ms/div the sample rate is only 200 kSa/s, and a 1 MHz square wave would look like a straight line or
a slow signal that doesn't exist (this is called aliasing). And if there are several points per period, they fall at the same places of the wave,
and bands creep across the screen. So from 500 µs/div, if the trigger isn't in Single, before every capture the scope looks at the input for 0.27 ms at 15 MSa/s
(from 20 ms/div for 0.4 ms at 10 MSa/s),
and from 50 ms/div for another 8 ms at 500 kSa/s. On the scope this costs 5 ms per frame (1 kHz square wave, 1 ms/div) and up to 9 ms if the signal is fast (1 MHz). From 50 ms/div, by calculation, 8 ms more.
- Fewer than eight points per period: in `Acquire: Auto` the scope turns Peak on by itself, and the screen shows a solid band over the whole swing. With averaging it doesn't.
- Fewer than four: it also writes `ALIAS` in red. True aliasing begins at two, but already here the samples don't reach the tops:
  for a 1 MHz square wave at 500 µs/div (2.5 points per period) Rms in the simulator is about 10% too low. For a roll in `Acquire: Auto` the threshold is two ADC samples per period.
  `ALIAS` without `Peak` to the left of it means that the picture can't be trusted and Peak isn't on: Normal or HD
  is chosen, the timebase is too fast for Peak, the pulse width trigger is set or averaging is on (with two to four points per period). When Peak works by choice, there is no warning: the swing is right there.
- `Alias check: Off` (the last item of Menu) removes the check and the pause. Then the scope won't warn about anything and won't switch to Peak by itself,
  except for a roll: in `Acquire: Auto` it is always Peak. Turning it off makes sense when catching events almost back to back in Normal.
- Fewer than four points per period: frequency and duty come from the fast capture, not from the recording. In Peak that is always so when the periods can't be
  told apart in the recording. Rms and the average come from there too in Peak and HD, in HD also the swing: the picture there is a line. Rms and Avg are then marked `~`.
  A signal faster than 4.8 MHz (from 20 ms/div faster than 3.2) can't be counted even by the fast capture: the frequency will show `--`, and `ALIAS` may not appear.
  If the frequency is an exact multiple of the sample rate (2.5 or 3.75 MHz to within millionths), `--` may flicker below this limit too.
- Noise and short bursts don't count: the period must be even, and the decision changes after two identical checks.
- A roll is checked once, at its start. If the swing then changes more than twofold, its frequency and `ALIAS` disappear. But the scope won't notice one fast signal being
  replaced by another with the same swing. In Normal and HD it won't notice a fast signal being replaced by a slow one with the same swing either,
  and in HD by a constant voltage. The same in Normal if the signal was an exact multiple of the sample rate and was drawn as a line. In that case start the roll over.
  For a roll from 2 s/div the check lasts 0.1 s.

Verified on the scope: a 1 MHz square wave at 10 ms/div in Auto and HD, 97.6 kHz there in Normal, a roll with a 1 kHz sine at 500 ms/div,
with 20 µs pulses and dips, and with 1 MHz in Normal and HD at 100 ms/div. Noise and bursts only in the simulator.
The warning threshold was verified on the scope on 25.12.2026 with a 1 MHz square wave in `Acquire: Auto`: at 200 µs/div there is no `ALIAS`, at 500 there is, at 1 and 2 ms/div there is `ALIAS` and Peak is on.

## Pulse width

`Type: Pulse high` and `Pulse low` fire at the **end** of a pulse if it is shorter or longer than the set width. The limit can be placed right on the signal, like a cursor:

- **Hold TRIG in level mode and press ←→.** A vertical line appears to the left of the trigger point and moves the way you press: ← wider, → narrower.
  One press is one column, 1/30 of a division, and a held arrow goes faster. ↑ selects “longer”, ↓ “shorter”. If the trigger was changed last, holding MENU does the same from any mode.
- **A pulse that starts to the left of the line is longer than the limit**, one that starts to the right is shorter.
- **The new width works at once**, without releasing the button. As with the level, every press starts the capture and averaging over.
- **After you release the button,** an empty half of the trigger arrow stays at the top: its straight side stands on the limit.
- **The limit is off the screen:** there is no mark, and while the button is held an arrow at the left edge points to it. Then the arrows step by 1-2-5 until the line appears.
- **The step is never finer than one sample,** the scope can't tell widths apart more precisely.

Menu, Trigger, Width goes through round values from 200 ns to 10 ms, and there → is wider. In Auto, while nothing meets the condition, the picture isn't tied to the end of a pulse,
so set the width in Normal or after STOP. The line and the mark aren't drawn on the browser page yet.

## AUTO, Noise rej. and Holdoff

**AUTO** looks for a timebase from 100 ns to 50 ms/div so that there are at least two periods on the screen: these are signals from about 4.5 Hz. If there is a swing
but no period was found in half a second, a 200 ms/div roll is turned on. AUTO may take a signal slower than 1 Hz for a constant voltage.
The mode becomes Auto, the trigger type Rise. The zero offset and the trigger point stay, and V/div is chosen for the room above and below the zero.
So with the zero near an edge, a signal on the other side of it will be small or go off the screen. Then hold AUTO for 0.6 s and release: the zero and the trigger point move to the center.
If you interrupt AUTO with any button, the timebase, V/div, level, trigger mode and type return to what they were.

**Noise rej.** sets how far the signal must move away from the level before the trigger can fire again: Low 2 ADC codes, Medium 4, High a third of the signal swing
but at least 10 codes, and in Normal also at most one division. If there are no events in Normal for longer than 0.2 s and the recording time, the threshold returns
to 10 codes: the signal may have become smaller. For pulses and Both, and also in Single, High is always 10 codes.

**Holdoff** is the time after a trigger during which the scope doesn't look for a new one. It is needed for bursts: a burst has many suitable edges, and without holdoff
the picture catches on different ones. The values go by 1-2-5 from 100 µs to 500 ms. Set it longer than the burst but shorter than their repetition period. For spindle-shaped bursts 100 times a second, where the edges
above the level last 3 ms, 5 ms is good. Exactly a period or a multiple of it (10, 20, 100 ms) is worse: the boundary falls on the edge itself.
While the screen is being drawn nobody sees the input, so the scope only remembers the first event after a pause and counts the holdoff from it. If the silence
before the event was at least as long as the holdoff, it takes the event at once. Normal keeps the first event in reserve and shows it if there is no next one within the recording time. If the signal was repeating just now,
the reserve is dropped, and the eye appears with a share below 100%.
During the holdoff edges aren't examined, so a frequent signal doesn't prevent finding an event right after it, and the width of the last pulse on the screen isn't updated meanwhile.
But if hundreds of kilohertz continue between the bursts too, the search skips the signal in places, and the trigger lands not only on the first pulse of a burst: in the simulator
at 500 kHz it hit the first one in 149 frames out of 525, and in silence in all of them.
There is another way for bursts: `Type: Pulse low, Longer` catches the pause between them itself.
