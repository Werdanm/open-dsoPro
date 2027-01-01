**English** · [Русский](ru/buttons.md)

# Buttons

What each button does on a short press, on a long press and together with the arrows. Project overview in the [README](../README.md).

| Button | Short press | Long press |
|---|---|---|
| MODE/OK | what the arrow pad changes: scale, position, level (and cursors, if they are on) | cursors |
| TRIG | Auto, Normal, Single | trigger settings (hold 0.8 s and release) |
| 50% | level to the middle of the signal | center everything (hold 0.6 s and release) |
| MENU | menu; inside a section: back | |
| 1X/10X | probe attenuation | save the screen or the recording (hold 0.6 s and release) |
| AUTO | adjust to the signal, the zero offset and the trigger point stay | the same, but they move to the center (hold 0.6 s and release) |
| AC/DC, RUN/STOP | as labeled | |

**While AUTO, 50%, TRIG or 1X/10X is held down**, the arrows work differently. If the arrow pad is busy with something else, it switches to the mode of the button for that time,
and if it is already in that mode, it changes its fine settings:

| Held | Arrow pad in another mode | Already in this mode |
|---|---|---|
| AUTO | scale: ↑↓ V/div, ←→ timebase | ←→ Trace, ↑↓ Curve |
| 50% | position: ↑↓ zero, ←→ trigger point, after STOP the recording | the same by whole divisions, the recording by whole screens |
| TRIG | level: ↑↓ level, ←→ trigger type | pulse: ←→ [width limit](capture.md#pulse-width), ↑ longer, ↓ shorter; other types: ←→ Holdoff, ↑↓ Noise rej. |
| 1X/10X | ←→ what a record point stores (Acquire: Auto, Normal, Peak, HD), ↑ take a new reference curve (Reference), ↓ remove it | the same |

A plaque at the top tells what the arrows change now: first what ←→ change, then ↑↓. When you release the button after an arrow, the arrow pad
returns to its previous job, the new values stay, and the button itself does nothing more.

**While MENU is held down**, the arrows refine what was changed last:

| Changed last | ←→ | ↑↓ |
|---|---|---|
| Trace, Curve or Fade | Trace | Persistence: Fade longer, shorter; Average: 4, 16, 64; otherwise Curve |
| the type or other trigger settings | pulse: [width limit](capture.md#pulse-width); other types: Holdoff | pulse: longer, shorter; other types: Noise rej. |
| Normal or Single mode, Pretrigger | Pretrigger | Holdoff, nothing in Single |
| Acquire, 20MSa/s or Alias check | Acquire | 20MSa/s: on, off |

Scale, zero, level and cursors don't count: after them MENU refines the same thing as before. In Auto mode the arrows change
the trigger settings instead of Pretrigger. After switching the scope on it is Trace. If you release MENU without an arrow, the menu opens, however long you held it.

If your finger slipped for a moment, the button still counts as held: if it was held longer than 0.2 s or an arrow has been pressed, a release is accepted after 0.1 s.

**Changed your mind:** without releasing the button, press OK, it only cancels. Any other button also cancels the held one, but does its own job too.
**TRIG and RUN/STOP together** (press TRIG 0.2 s earlier) turn on Single from any mode, and the scope immediately waits for an event.

What the arrow pad controls is highlighted in orange. In level mode the left and right arrows change
the trigger type. In cursor mode OK switches between the first and the second pair, the arrow itself chooses the axis. [How to use cursors](screen.md#cursors).

**After STOP** you can scroll the recording (position) and stretch it (scale). The bar at the top shows
which part of it is on the screen. If the last frame has already been overwritten by a new capture, the scope waits for the next one,
and if it doesn't come, Normal brings back [the window of the previous event](capture.md#the-previous-event-in-normal), while Auto leaves the picture without scrolling.
To save a rare event with the full recording depth you need Single mode, but it works without misses only [without the 20MSa/s setting](capture.md#-with-20msas-on-single-and-normal-miss-events).
