**English** · [Русский](ru/memory.md)

# RAM

Where the 48 KB go and what else can be freed. Sizes are from the build of 01.01.2027; stack use was measured on the scope the same day.
How the modes divide the shared capture memory is described in the [developer guide](developer-guide.md#how-it-works).

## Now

| What | Bytes |
|---|---|
| `hal::ring`, shared capture memory | 38,192 |
| `app`, state of the instrument | 5,200 |
| Stack, `_stack_size` in `ld/gd32f103rc.ld` | 4,096 |
| `remoteBox`, mailbox for the PC | 700 |
| Other variables | 324 |
| **Free** | **640** |

PlatformIO doesn't count the stack: when it said 91.7%, exactly 0 bytes were free. If variables reach into these 4 KB, the build stops
with the error `RAM is full`.

The large parts of `app`:

| Field | Bytes |
|---|---|
| `ref_`, reference curve. Taken even when it is off | 920 |
| `view_`, the curve on the screen | 904 |
| `items_` and `pool_`, texts | 760 |
| `painted_`, rows of the beam on the screen | 600 |
| `acq_`, capture | 424 |
| `store_`, saving settings | 160 |

## Already done

- **Curve columns of 3 bytes instead of 4** (`Columns` in `view.hpp`): 600 bytes. Code × 16 is at most 4080 and fits into 12 bits, precision is the same.
  The PC still receives 4 bytes.
- **Settings without a third buffer:** 64 bytes. While the sector is being erased, the stock bytes are kept in `image_`.

Together this gave 656 rather than 664: the rest went to alignment.

## Possible without loss for the user

| What | Gain | Risk |
|---|---|---|
| Store texts one after another instead of 26 bytes for each of the 20 | about 200, estimate | a text is cut when space runs out; needs a test of the fullest screen in both languages |
| Reorder the fields of `App` and nested structures by size | up to 100, estimate | almost none, but fields will no longer be grouped by meaning |

About 300 bytes together. Worth doing when free space runs out again.

## Possible at the cost of quality

**A smaller `ring`, up to 3 KB.** Two modes set its size at once, and both take all of it:

- persistence: ring 8192 + brightness map 30,000;
- fast capture: ring 32,768 + a tail of 5424 that holds averaging (2400) and the previous event in Normal.

So removing or cutting only one of them gives nothing. Both changes are needed together:

1. A brightness map with 8 levels instead of 16: 22,500 bytes instead of 30,000. Fading becomes coarser and the map code more complex: now a byte holds exactly two points.
2. A shorter tail. It can't go below 2400, averaging lives there. At 2400 `ring` shrinks by 3024 bytes, but with averaging there is no room for the previous event,
   and without it the window becomes twice as coarse.

**Reference curve with one byte per edge:** another 300 bytes. Fractions of a code are lost, and a curve taken in HD or with averaging becomes stepped.

## What to leave alone

- **The stack.** `check_board.py` shows more than 3 KB of untouched stack, but that run doesn't open a PNG. The `memory` check of `bench.py` on the scope
  on 01.01.2027: 1488 bytes left after saving, 1380 after opening a PNG (`openFile`, `showPicture`, `inflate`), the same in the emulator.
  This includes the 656 free bytes: up to 3372 were used, and 724 of the 4 KB remain in reserve. By calculation the worst chain is about 3.6 KB without interrupts.
  The stack can be reduced only after moving the tables of `inflate` (1.6 KB) and `Deflate::build` (1.3 KB) out of it. `ring` doesn't always
  have room for them: a PNG can be opened during capture, and with persistence all of `ring` is taken.
- **The mailbox.** Half the size gives 320 bytes but slows the exchange and requires changing `scope.py` and the page at the same time.
- **The `uint64_t` times in `App`.** 32 bits overflow after 35 seconds. A gain of about 50 bytes isn't worth such a bug.

## How to measure

```
pio run -e dsopro                                                     how much is used; free = 49152 - 4096 - used
arm-none-eabi-nm -S --size-sort -r -C .pio/build/dsopro/firmware.elf  the largest variables: types b, B, d, D
python tools/check_board.py                                           untouched stack in the emulator
```

- Field sizes: build `app.cpp` with `-g` and give `arm-none-eabi-gdb` the command `ptype /o dso::App`.
- Stack of functions: the `-fstack-usage` flag, call chains: `-fcallgraph-info=su`. Calls through pointers aren't visible there and must be added by hand.
- On the scope: `python tools/bench.py --gen COM7 --esp32 dap.local memory` saves and opens files itself and watches `stack_free`, which accumulates from power-on.
