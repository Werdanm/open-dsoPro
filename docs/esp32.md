**English** · [Русский](ru/esp32.md)

# ESP32-C3 firmware

The ESP32-C3 board stays with the scope: it serves the [control page](developer-guide.md#control-from-a-browser), connects to your Wi-Fi
and replaces an ST-Link for `scope.py --esp32`. The page can also work [over USB](#over-usb), without Wi-Fi. The wires are the same as in the [table](flashing.md#esp32-instead-of-st-link). Tested on an ESP32-C3 with 4 MB of flash.

If you only want to install the ready-made firmware, the [simple guide](quick-start.md) is enough.

## Flashing

⚠ **Connect a new board to USB for the first time with the BOOT button held down**, otherwise you won't be able to flash it. After flashing, reconnect it without BOOT.

```
pio run -e dsopro                     the scope firmware, it goes into the ESP32 firmware
npm install --prefix web
npm run build --prefix web            the page, it goes there too
pio run -d esp32 -e c3 -t upload      the ESP32 is connected over USB with a cable that has data lines
```

Without building, the easiest way is the [flashing page](https://werdanm.github.io/open-dsoPro/): it writes the board over USB from Chrome or Edge and sets up Wi-Fi right away. If the board already has our firmware, it offers to update it and keep the settings.
Verified on an ESP32-C3 on 01.01.2027 from a local address: erasing and writing in 9 s. A new board that needs the BOOT button has not been verified. From this site the scope can be controlled only over USB: the browser doesn't let it reach the board over Wi-Fi.

With files: download them from the [latest release](https://github.com/Werdanm/open-dsoPro/releases/latest), no GitHub sign-in needed. Builds between releases are started by hand,
their files are on the Actions tab, under Artifacts: these need a sign-in and are kept for 30 days.

- `esp32c3-full.bin`: everything for the ESP32-C3 in one file, the page and the scope firmware are already inside. To write it: `esptool --chip esp32c3 write-flash 0 esp32c3-full.bin`.
  **This erases the Wi-Fi settings on the board.** From a browser, without esptool: [simple guide](quick-start.md#3-flash-the-esp32-c3).
- `dsopro-firmware.bin`: the scope firmware separately. It is put into the ESP32 from the page, see below.
- `scope.html`: the page separately, there is no firmware inside. Needed only to open it from the computer.

If the port doesn't appear, reconnect USB with BOOT held down as well. Later the board is [updated from the page](#updating-the-esp32-itself).

## The scope firmware in the ESP32

The board keeps one scope firmware for the “Firmware” and “Stock” sections of the page, which write it to the scope. At first it is the one built into the ESP32 firmware.
“Replace with a file from the computer” puts another one there, up to 256 KB, without flashing the board; the scope itself isn't touched.

- The page checks the file before sending it and reads it back afterwards. If the transfer is interrupted, the board returns to the built-in firmware.
- The replacement survives switching off. After the ESP32 is flashed with a build that has another scope firmware inside, the built-in one is used again: otherwise an old file would hide the new version.
- Before erasing anything in the scope, the page downloads the whole firmware and checks it. Losing Wi-Fi during the download is harmless.
- Address: `http://dsopro.local/firmware.bin`, GET returns the firmware, POST replaces it. The built-in one is sent compressed, so save it with `curl --compressed`. Other sites are refused by the same rule as for controlling the scope.

Verified on an ESP32-C3 on 31.12.2026: reading, replacing, an interrupted replacement, the refusal of other sites, and updating the board itself with the Wi-Fi settings kept. The firmware from the ESP32 was installed on the scope over stock the same day. Switching the power off during a replacement has not been verified.

## Updating the ESP32 itself

Section “Firmware” of the page, “Firmware of the ESP32 itself”: choose `esp32c3-full.bin` from a release (or `firmware.bin` from `esp32/.pio/build/c3`). Over Wi-Fi from the page served by the board,
or over USB from a page opened from a file. The cable can stay in the scope, the Wi-Fi settings are kept. The bootloader and the flash layout don't change.

- The file goes to the second place in the flash, the old firmware stays. An interrupted or damaged write won't start: the board checks the SHA-256 of the whole file.
- After the restart the new firmware is on trial until someone reaches the board: the page does that by itself, `scope.py` counts too. If nobody could within 3 minutes or the board restarted, the old one comes back. While the scope is being controlled, the board doesn't restart by itself.
  So don't unplug the board during that time.
- While another program controls the scope, the board refuses to update over Wi-Fi. A page opened from a file can't do it over Wi-Fi even with the checkbox on `/wifi`.
- Verified on an ESP32-C3 on 01.01.2027: writing takes 5–10 s over Wi-Fi and 11 s over USB, the restart up to 5 s. An interrupted write and a damaged file change nothing, a firmware
  that crashes at startup was rolled back at once, one that nobody reached after 3 minutes. Switching the power off during the write is not verified.
- The update and controlling the scope over USB were also verified with the page in Chrome on 01.01.2027: writing takes 12 s, opening the port doesn't restart the board, and after the cable is reconnected the page finds the board again without a reload.
- A board with version 0.4 or older has to be flashed over USB once, like a new one: it can't update itself yet.

## Setting up Wi-Fi

1. From a phone, connect to the `open-dsoPro` network, password `dsopro123`. The setup page opens by itself, otherwise `http://192.168.4.1/wifi`.
2. Enter the name of a 2.4 GHz network and its password and press the connect button.
3. Go back to your own network and open `http://dsopro.local`. If the name isn't found, take the IP from the same page or from the router.

The RU and EN buttons at the top switch the language of the setup page.

**Without a phone, over USB:** open `scope.html` from the computer in Chrome or Edge, section “Settings”, “Set up over USB”. The page shows the networks it found and tells the address of the board.
The scope isn't needed for that.

To change the network later: the same way over USB or `http://dsopro.local/wifi`. If the home network disappears, after 20 s the board brings up `open-dsoPro` again and keeps looking for its own.
While someone is connected to `open-dsoPro`, it doesn't look for the first 5 minutes, then looks once a minute: searching breaks their connection.

### Link quality and transmit power

In “Settings” of the page, over USB or over Wi-Fi (except a page opened from a file: only USB works there):

- “Check the link to the router”: the board asks the router 20 times and shows how many replies were lost and how long they took.
- “Transmit power”, usually 8.5 dBm. ⚠ **More is not better:** some cheap boards have a poor antenna, and at full power their network isn't visible even nearby.
  On our board on 01.01.2027 the router replied in 1–6 ms at 8.5 and 11 dBm, in 11–18 ms at 13 dBm, and from 15 dBm it didn't hear the board at all.
  So a new power is first a trial: the page compares the link before and after and goes back if it got worse. If the board disappeared, it goes back by itself in 30 seconds.
- “Tune automatically”: the page goes up from 5 dBm until the link gets worse, and of equally good values takes the one closest to the usual. Usually up to a minute, longer if the board dropped off the network at some power.
  If the router doesn't answer such requests, tuning is impossible and the power stays as it was.

## Over USB

The page can control the scope through the USB cable of the ESP32-C3, without Wi-Fi.

⚠ **Over USB the ground of the scope is connected to the computer.** Don't measure 220 V mains or circuits powered from the same computer.
For measurements it is safer to use Wi-Fi and power the ESP32 from a power bank. [More about safety](hardware-limits.md#5-safety).

1. Connect the ESP32-C3 to the computer with a cable that has data lines, and switch the scope on.
2. Open the `scope.html` file from the computer in Chrome or Edge. The browser doesn't give USB ports to the page at `http://dsopro.local`, so you can't connect over USB from there.
3. Press “Connect the board over USB” and choose “USB JTAG/serial debug unit”. The next time the page connects by itself.

- The checkbox on `/wifi` for pages opened from a file isn't needed: it is only about Wi-Fi.
- The firmware kept in the ESP32 is read and replaced over USB the same way as over Wi-Fi. The scope isn't needed for that: it may be switched off or erased.
- `scope.py` doesn't work over USB, only over Wi-Fi.
- Close the port monitor first: a port belongs to one program. Phones aren't supported.
- If the page disappears without disconnecting, Wi-Fi gets the scope after 10 seconds of silence.

Measured on 31.12.2026 with a trial firmware: a short command takes 0.2 ms instead of 8 ms over Wi-Fi, reading 8000 bytes of the scope memory 46 ms instead of 55–61 ms.
Large recordings gain little: the wires to the scope are the limit.

## Limitations

- **One program controls the scope,** over Wi-Fi or USB. A second tab, a phone or `scope.py` is refused until the first one is closed.
- **There is no password protection.** Anyone connected to the same Wi-Fi network can control the scope. The password of the `open-dsoPro` network is the same on all boards.
  ⚠ **They can also write their own firmware to the ESP32 and learn your Wi-Fi password from it.** The mark in the file protects from a mistake, not from malice. Anyone near the board can do the same while it runs `open-dsoPro`:
  during the first setup or when the home network is gone. So connect the board to a network where you trust everyone, or to a guest one. Other sites in the browser can't do this.
- **The board doesn't let other sites in.** To the browser, a page opened as a file from disk is no different from another site, so it doesn't work either.
  It can be allowed with a checkbox on `/wifi`: this is needed only if you open `scope.html` from the computer and not from the board. But then any site open in the browser will be able to control the scope, erase its firmware and replace the one in the ESP32.
- By a name like `dsopro.lan`, which some routers assign, the page opens but cannot control the scope: use `dsopro.local` or the IP.

## If it doesn't work

- **What the board is doing:** connect it over USB, run `pio device monitor -d esp32`, press any key (while the page isn't connected over USB). The board prints the network, the address and the reason of a failure.
- **The `open-dsoPro` network is not visible.** The same output should contain `own network on` and `TX power 8.5 dBm`. The power is reduced on purpose: some cheap boards
  have a poor antenna, and at full power their network isn't visible even nearby. If the reply doesn't mention the power, the firmware is old and needs updating.
- **The SWDIO and SWCLK wires are swapped.** Nothing has to be done: if the scope is silent, the board tries them the other way round. Verified on the scope on 01.01.2027: the firmware started with the reverse order and found the right one.
- **“The link to the scope is unreliable” (code 5).** The scope answers but counts extra clocks. Check GND and SWCLK: the contact, the length, and that the wires run side by side.
- **Forget the network:** `esptool --chip esp32c3 erase-region 0x9000 0x5000`. The firmware stays.
