# Hardware limits

[Russian version](ru/hardware-limits.md)

What firmware cannot fix. Read this before looking for a fault in the circuit.

Marks: **[stock]** follows from the stock firmware code, **[calculated]** computed from that data,
**[estimate]** depends on the probe and the unit, **[?]** not verified. So far, what has been measured on the real board is speed
(DMA and ADC reads by the CPU); AC/DC switching and the agreement of the coarse gain steps with each other have been checked.
Voltage accuracy has not been verified with a multimeter; the X10 probe division has been compared with X1.

## 1. The X10 probe may draw an overshoot that isn't there

**Checked with one probe: no overshoot.** On 27.12.2026 a 3.3 V square wave from 10 Hz to 100 kHz was flat in X10 within one ADC step.
The rest is about a probe adjusted on an ordinary oscilloscope.

**What it looks like.** Every steep edge has a sharp peak that decays to a flat level in 100...200 µs.
This happened on a cheap 220 V modified sine inverter: the overshoot was searched for in the inverter, but it wasn't there.

**Why.** The X10 probe is designed for a 1 MΩ input, and here it is about 430 kΩ [calculated from the measured division]. The probe divides the signal in two ways:

- resistors divide the slow part: (9 MΩ + 430 kΩ) / 430 kΩ ≈ **22**;
- capacitors divide the fast edge. For a probe adjusted on an ordinary oscilloscope this is **10**.

The device multiplies everything by 22. The flat level is right, but the edge is too high by 22 / 10 = **2.2 times** [calculated].
A 300 V step may start with a peak of about 660 V, unless the edge of the range clips it.
The peak decays with a time constant of about 50 µs [estimate].

**How to check whether the overshoot is real**

1. Feed the X10 probe a clean 1 kHz square wave of a few volts from a generator or another oscilloscope's calibrator.
   If an overshoot of the same shape is there too, the probe draws it.
2. Look at the same low-voltage square wave in X1. There is no divider, so the overshoot should disappear.
3. Sign of a false overshoot: its height is always the same fraction of the step, and its duration doesn't depend
   on load or frequency.

Do not connect mains or a 220 V inverter in X1: in this mode the device measures only up to ±23 V.

**What to do**

- Turn the probe's trimmer capacitor using a square wave. Its range may not be enough [estimate].
- If it isn't, put a capacitor of about 150...200 pF [estimate] in parallel with the device input
  and fine-tune with the probe. In X1 it will additionally load the circuit under test.
- If you change nothing, trust the flat levels and frequency, but not the height and shape of edges. Vpp, Max and Min
  take the very peak, so they are too high as well.

**Old records in ×10.** On another oscilloscope this probe divides by 10, here by about 22.
Assuming 10 here too gives a voltage that is 2.2 times too low.
The stock firmware and earlier open-dsoPro builds used 23.0...24.0, so X10 voltages in their records are 5...9% too high.

## 2. There is no real 50 mV/div sensitivity

The most sensitive hardware step is labeled **200 mV/div** in the stock firmware. The 100 and 50 mV/div ranges
use the same step and just stretch the picture 2 and 4 times. The same goes for 500 mV/div: it is the stretched
1 V/div step [stock].

One ADC step here is **4.25 mV** [calculated]. So:

- at 50 mV/div a division has only 12 steps, the line looks like stairs;
- a 10 mV signal takes 2...3 steps, its shape cannot be judged;
- a signal below 4 mV may not appear at all;
- power supply ripple of a few millivolts cannot be measured with this device, an external amplifier is needed.

HD mode averages samples and reduces noise on slow timebases, but adds no gain.

In X10 everything is 22 times coarser: a step is at least **0.09 V**. Weak signals need X1.

## 3. What each step sees

There are five hardware steps. The ranges are those of open-dsoPro, the numbers are [calculated] from the stock coefficients, X10 is 22 times more.
The span is given with zero in the middle of the screen.

| X1, per division | X10, per division | X1 step | X1 span | X10 step | X10 span |
|---|---|---|---|---|---|
| 10 and 5 V | 200 and 100 V | 183 mV | ±23 V | 4.0 V | ±515 V |
| 2 V | 50 V | 92 mV | ±11.7 V | 2.0 V | ±259 V |
| 1 V | 20 V | 38 mV | ±4.8 V | 0.84 V | ±107 V |
| 500 and 200 mV | 10 and 5 V | 18.5 mV | ±2.3 V | 0.41 V | ±52 V |
| 100 and 50 mV | 2 and 1 V | 4.25 mV | ±0.54 V | 0.09 V | ±12 V |

- The ADC is 8-bit: only 256 levels. The device cannot measure more precisely than one step.
- At 10 V/div only ±2.3 divisions out of ±4 are visible, at 200 V/div with the X10 probe ±2.6. Beyond that the signal is clipped
  and `CLIP` appears at the top right. The device has no coarser step. The unavailable part of the screen is shaded:

  ![10 V/div](blind-area.png)
- The span in the table says what fits into the ADC, **not** what voltage is safe. The maximum allowed input
  voltage is unknown [?]; the probe has its own printed on the body.

## 4. Speed

- The TLC5510 ADC is rated for at most **20 MSa/s**. On ranges up to 2 µs/div the stock firmware
  uses exactly that, reading the ADC with the CPU [stock]. open-dsoPro does the same up to 20 µs/div if the 20MSa/s setting is on
  (the read rate has been verified on the device); without it and at 50 µs/div it is 15 MSa/s, then 10 MSa/s and below.
- At 20 MSa/s a 1 MHz period gets 20 points, a 10 MHz period gets two. It makes sense to look at the shape
  of a square wave up to about 1 MHz.
- A signal faster than half the sample rate (10 MHz at 20 MSa/s) doesn't disappear but **pretends to be slow** (aliasing).
  If the frequency on the screen is strange, switch the timebase: for a real signal the Freq reading won't change.
- The bandwidth of the input circuits hasn't been measured precisely. On a 500 kHz square wave in X1 the edge rises with a time
  constant of about 70 ns, which is about 2 MHz [estimate]. This includes the probe and the signal source, the device itself may be faster.
- **At 20 MSa/s Single and Normal miss events**: the CPU is fully busy reading the ADC
  and has nothing left to search with. This is a hardware ceiling. So by default all modes run at 15 MSa/s
  without gaps (verified on the device), and the pulse width search at 10 MSa/s. 20 MSa/s is turned on by Menu, 20MSa/s. Details in [capture.md](ru/capture.md) (Russian).

## 5. Safety

- There is no galvanic isolation between the probe, USB and the debugger: assume so until proven otherwise [?].
- **The probe ground is apparently not the same as GND on the SWD connector.** If they are connected externally (the debugger and the
  signal source are plugged into one computer), the signal goes off scale downwards: verified on the device. There is probably a voltage
  between them [?], in which case such a connection short-circuits it. Power the debugger separately from the circuit under test.
  The device's own USB may behave the same way [?].
- In mains and at the output of a 220 V inverter any wire may be live. The ground clip puts the whole device,
  including the USB connector, at the same potential. Measure only on battery power, without USB,
  and don't touch the device during the measurement.
- A differential probe is safer.

## What to measure on the board

| What | How | Expected |
|---|---|---|
| Input resistance | multimeter on the switched-off device, DC mode | about 430 kΩ |
| Probe division | one known voltage, by multimeter, in X1 and X10 | readings match. 27.12.2026 without a multimeter, against X1: 21.6 and 22.5 on two steps, 22 is used |
| False overshoot | 1 kHz square wave in X10 before and after adjusting the probe | before adjustment, a peak of up to 2.2 of the step. 27.12.2026: none with one probe |
| Voltage between probe ground and GND of the SWD connector | multimeter on the switched-on device, on battery, debugger and probe disconnected | unknown, record it here |
| Input noise | input shorted, 50 mV/div range | 24.12.2026, X1 probe on a switched-off board, AC: random noise below 0.25 code at 50 mV/div, not visible at all at 0.2 and 1 V/div. But even and odd samples constantly differ by 1 code: the ADC probably has two blocks working in turn [?] |
| Bandwidth | sine of constant amplitude, raise the frequency until it falls to 0.7 | unknown, record it here |
