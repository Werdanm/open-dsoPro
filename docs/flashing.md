**English** · [Русский](ru/flashing.md)

# Flashing the scope

The first flashing over stock, a debugger on an ESP32, returning to stock and the self-test. Project overview in the [README](../README.md).
If you only want to flash the scope from a browser, there is a [simple guide](quick-start.md).

## Before the first flashing

You need an ST-Link or an [ESP32](#esp32-instead-of-st-link) (then add `--esp32 dap.local` to every command below), OpenOCD (for an ST-Link `pio pkg install -g -t platformio/tool-openocd`) and **four wires: SWDIO, SWCLK, GND and NRST.**
Stock turns SWD off only while it starts, and then turns it on again: this is what the code of our version does, and on the scope on 01.01.2027 stock answered over two wires and kept working.
Another version may differ, so `scope.py` connects under reset, through NRST. `pio run -t upload` doesn't do this.
On 30.12.2026 stock froze while a debugger was connected, the reason is unknown. If the screen froze, switch the scope off and on.

⚠ **The internal flash of the scope may be read protected** (level 1 on the GD32). Then the stock firmware cannot be saved by an ordinary read through the debugger,
and removing the protection erases it completely. The protection doesn't cover the SPI flash at all.

1. **Save the SPI flash without erasing anything:** `python tools/scope.py --under-reset spi=spi.bin`. It holds the stock calibration (0x13B000) and its
   [activation key](#stock-activation-key). The command also shows the chip number, write it down too; under protection it cannot be read, this is normal. After that switch the scope off and on.
   The [page](developer-guide.md#control-from-a-browser), “Stock” section, takes the same copy without Python: it reads the memory twice and then verifies the saved file. The copy itself has been verified on the scope, connecting under reset from the page has not yet.
2. **Save the internal flash:** `python tools/scope.py --under-reset dump=stock.bin`. Works if there is no read protection; under protection the firmware cannot be saved this way.
3. **Remove the protection:** `python tools/scope.py --under-reset unlock=spi.bin`. **The stock firmware is erased for good.** Without a full copy of the SPI flash
   with the key the command won't work. If it asks, switch the scope off and on and repeat.
4. **Flash:** `python tools/scope.py --under-reset program`. What was written is verified. If there was no protection, the old firmware is saved once more first.
5. **First start:** hold **MODE/OK** while switching on, the self-test opens. It is also in Menu, System, Self-test.

This firmware writes only to the calibration and settings (0x136000) sectors and to clean sectors of the waveform area
(0x000000...0x12BFFF). It doesn't touch the key.

Steps 1, 3 and 4 have been verified on a scope with read protection, through an ESP32-C3. Connecting under reset with an ST-Link has not been verified.

**If something went wrong**

- **Red text `FIRMWARE CRASHED`:** photograph the screen, then, without switching the power off, `python tools/scope.py crash`.
- **The screen is frozen or dark:** also `crash`. It shows which step the startup reached and which function the processor is executing.
- **The screen is dark, but `crash` says the scope is running:** check pins PA13 and PA14. Stock holds them high. Most likely this is
  protection against a debugger, but if the backlight is connected to them, it goes out with our firmware: the same pins serve as the SWD lines.

## Installing over stock from the page

The same without Python: the “Stock” section, “Install over stock”. You need an [ESP32](#esp32-instead-of-st-link) and the SWDIO, SWCLK and GND wires.
The page takes the open-dsoPro firmware from the ESP32. If the board has other firmware (wireless-esp8266-dap), first choose `dsopro-firmware.bin` in the “Firmware” section.
If the scope answers over SWD, the page halts it with a software reset. NRST is needed only if the scope is on but the page does not find it.
**Verified on the scope on 30.12.2026:** stock with read protection, an ESP32-C3 with [its own firmware](esp32.md), NRST did not reach the processor. Repeated on 31.12.2026 with version 0.4, the firmware taken from the ESP32. This is one scope
and one version of stock. Connecting through NRST and repeating after an interruption from the page have been verified only in the simulator.

1. **Copy of the internal flash** and a check of the saved file. We recommend going on only if both succeeded. The scope may look
   frozen meanwhile, there is no need to switch it off. This way has not been verified on a scope with stock without NRST.
2. **“Erase stock and install”.** The page asks for confirmation, and without a verified copy of the internal flash it asks twice: you will not be able to return to stock
   then. After that it halts the scope, removes the protection (**stock is erased**) and flashes.
   If there was no protection, the whole flash is erased separately. The size of a protected flash cannot be checked before erasing: if the chip has more than 48 KB of RAM, the page
   asks again, but this sign has not been verified on a scope. The error message says whether the old firmware is intact.
3. **Copy of the SPI flash** and a check of the saved file. Installing doesn't erase the SPI flash, so the copy can be taken after it: with our firmware NRST
   is not needed for that. The stock key and calibration in the copy are the same, but the settings and files in it may already be ours. If the copy was taken
   and checked before installing, the page uses the key to verify before erasing that this is the same scope.

The page remembers the checks of the copies while it is open: after a reload the copies have to be taken again. If writing stopped after the erase, press “Update”,
NRST is not needed for that. If the protection was not removed, switch the scope off and on and press the install button again.

## ESP32 instead of ST-Link

An ESP32-C3 or S3 board with the ready-made [wireless-esp8266-dap](https://github.com/windowsair/wireless-esp8266-dap) firmware replaces an ST-Link
and works over Wi-Fi. For the ESP32-C3 there is also [our own firmware](esp32.md): it makes steps 1 and 2 unnecessary, and [installing over stock](#installing-over-stock-from-the-page) has been verified with it on the scope. The very first flashing of the scope over stock was done with wireless-esp8266-dap, on an ESP32-C3 at 1000 kHz. At 4000 kHz the chip didn't answer.

1. **Flash the ESP32** with the `firmware_esp32c3.zip` or `firmware_esp32s3.zip` image from the [releases page](https://github.com/windowsair/wireless-esp8266-dap/releases).
2. **Turn on a 2.4 GHz access point** named `DAP` with the password `12345678`: they are built into the image. The computer must be in the same network.
3. **Download OpenOCD** `elaphurelink-openocd-win32-x64.zip` [from here](https://github.com/windowsair/openocd-elaphurelink/releases) and unpack it
   into `local/openocd-esp32`. The OpenOCD from PlatformIO doesn't work with this firmware over Wi-Fi.
4. **Connect the wires** with the scope switched off:

| Scope | ESP32-C3 | ESP32-S3 |
|---|---|---|
| SWCLK (PA14) | GPIO6 | GPIO12 |
| SWDIO (PA13) | GPIO7 | GPIO11 |
| NRST, needed for `scope.py --under-reset`, and for the page only if it does not find a scope that is on | GPIO5 | GPIO13 |
| GND | GND | GND |

SWDIO and SWCLK are also on the scope's micro-USB connector, on D− and D+: [connecting without opening the scope](quick-start.md#2-make-the-cable). NRST is not there.
Power the scope from its battery, the ESP32 from USB, **don't connect the 3.3 V lines**.

After that the firmware is updated with one command: `pio run -e dsopro -t esp32`. What was written is verified. The [page in the browser](developer-guide.md#updating-the-firmware-from-the-page)
does the same without Python and OpenOCD. If the name `dap.local` isn't found,
put the IP address of the ESP32 into `custom_esp32` in `platformio.ini`.

All `scope.py` commands work the same way, just add `--esp32 dap.local`, for example `python tools/scope.py --esp32 dap.local info shot=a.png`.
If the connection breaks, add `--speed 400`.

## Stock activation key

Worked out from the machine code of stock and verified by running this code in the emulator. The text `NOT FINAL !!!` has nothing to do with the key, it is about [read protection](#not-final-and-read-protection).

**What it is.** Stock works only on the chip it was activated on. At every power-on it reads:

| What | Where | Size |
|---|---|---|
| the chip number, unique, cannot be changed | 0x1FFFF7E8 inside the processor | 12 bytes |
| the key | SPI flash, 0x190000 | 4096 bytes |
| the second part of the key | SPI flash, 0x192000 | 256 bytes |
| a piece of its own code | internal flash, 0x0801083E | 4096 bytes |

The key is checked against both the chip number and the firmware code.

**If the key doesn't match,** stock doesn't say so. With an empty key in the emulator it didn't even turn the screen on in three seconds.
So a black screen after returning to stock looks like a failure although the scope is fine.

**Where it comes from.** Stock itself writes the key during activation (the text `System activation !`): it erases sectors 0x190000...0x192FFF and fills them.
After that it overwrites its own activation code, 0x08005CD0...0x08005EFF, with zeros. The same copy of the firmware won't create a key a second time.

**What follows from this**

- **To return you need both the firmware and the key:** `stock.bin` and `spi.bin` from the same scope. The internal flash alone is not enough.
- **If the flash is protected,** `dump` won't work. Someone else's copy of exactly the same version
  with the scope's own key may work too, but this is a guess.
- **With someone else's key or without a key, someone else's copy won't start:** the chip number is different, and the activation code is no longer in it. A file
  can be checked at address 0x5CD0: 560 zeros in a row mean that it was taken from an activated scope.
- **Another version of stock may not accept the old key:** its own code takes part in the check.
- **Don't erase the whole SPI flash** and don't write to 0x190000...0x192FFF.
- **After replacing the SPI flash chip,** the whole `spi.bin` has to be written to the new one. After replacing the processor the old key won't fit.

When copying the SPI flash, `scope.py` warns if the place of the key is empty. It doesn't check whether the key is right.

## Returning to stock

**From the page** (the “Stock” section, “Return to stock”). Verified on one scope on 30.12.2026 and 31.12.2026, including restoring the SPI flash: the old stock recordings opened. You need copies from the same scope.

1. **SPI flash.** The page rewrites only the differing sectors where open-dsoPro writes: files, settings (0x136000) and calibration
   (0x13B000). The key isn't touched; the page rejects a copy with a different key. Our files disappear this way only if the copy was taken before installing.
2. **The firmware** from the copy of the internal flash, 256 KB. The beginning is written last: an interrupted write can be repeated without NRST. Read protection
   isn't set back.
3. **Done.** The top left corner will say `NOT FINAL !!!`. This is not an error: stock works fully and nothing has to be done.

### NOT FINAL and read protection

Stock shows `NOT FINAL !!!` while the flash is not read protected. Installing open-dsoPro removes the protection and returning to stock doesn't set it back, hence the text.

**You can remove it, but you don't have to:** switch the scope off, switch it on with the left button held down, and press MODE/OK when asked `WARING : LOCK ?`. Stock turns the protection on, shows `Successful !` and restarts.

⚠ After that the firmware can no longer be copied from the scope, and the protection can be removed only by erasing stock. First make sure that the copy of the internal flash is saved. The protection doesn't prevent installing open-dsoPro.

Worked out from the code of our version of stock. On the scope the text did disappear this way, and on 01.01.2027 the protection byte was 0x00, the value stock writes.

**Through `scope.py`:**

Flash the saved copy: `python tools/scope.py program=stock.bin`. A copy taken from the same scope in another way will do too. The key in the SPI flash must stay the same,
[why](#stock-activation-key).

⚠ **After returning to stock** our files appear in its list as extra waveforms with huge numbers
and garbage instead of a signal, and its new recordings continue this numbering. Delete them in Menu, Files before returning.

## Self-test

Shows the crystal, whether there is a zero calibration, DMA losses at speeds from 20 down to 2.5 MHz (idle and while drawing),
the price of one sample in clocks × 10 (`PACK` is searching with packing, must be below 380; `FIND` is searching alone, for 15 MSa/s
it must be at most 70, for 10 at most 105), the speed of gapless searching `NOGAP` and button codes. The number 99999 means DMA doesn't work at all.
In the 20 MHz row, on the right is the result of reading by the processor: `CPU OK` or the number of clocks per sample × 100. It must be 600;
if it is 600 without `OK`, the reading drifts against the ADC clock.

Measured on the scope on 24.12.2026:

| Row | Result |
|---|---|
| DMA, from 15 to 2.5 MSa/s | no losses either idle or while drawing |
| DMA, 20 MSa/s | loses 4 samples idle and 16,200 while drawing, so it isn't used |
| Reading by the processor, 20 MSa/s | `CPU OK` |
| `ADC READ ERRORS`, 10 and 15 MSa/s | 0 and 0, but also 0 at any other moment of reading: the test didn't see the moment when the data change |
| `PACK`, `FIND`, `NOGAP` | 246, 61, 15 MSa/s (before the search was sped up: 534, 111, 8 MSa/s) |

`ADC READ ERRORS` checks what the loss counter can't see: whether DMA reads the port at the instant when the ADC changes the data. The scope itself moves
the zero through the middle of the scale, where all eight bits switch, and counts samples that fall out of line. It must be 0; short the input for this.
The first number is for 10 MSa/s, the second, after `15M:`, for 15. It may be replaced by `OFF`: the check at power-on failed,
and the scope works at 10 MSa/s. `python tools/scope.py phase` shows the errors for every moment of reading at both speeds and recommends the best one.
The chosen speed is shown by `scope.py info`: `dma_period = 8` is 15 MSa/s, `12` is 10; `live_period` is the same for Normal and Single.

**Stack** (memory for function calls). `scope.py info` shows `stack_free`: how many of its bytes have never been needed since power-on.
If the stack reaches the variables, the scope stops with a report instead of going on with corrupted data.
