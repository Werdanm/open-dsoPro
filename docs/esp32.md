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

Without building: download the files from the [latest release](https://github.com/Werdanm/open-dsoPro/releases/latest), no GitHub sign-in needed. Builds between releases are started by hand,
their files are on the Actions tab, under Artifacts: these need a sign-in and are kept for 30 days.

- `esp32c3-full.bin`: everything for the ESP32-C3 in one file, the page and the scope firmware are already inside. To write it: `esptool --chip esp32c3 write-flash 0 esp32c3-full.bin`.
  **This erases the Wi-Fi settings on the board.** From a browser, without esptool: [simple guide](quick-start.md#3-flash-the-esp32-c3).
- `dsopro-firmware.bin`: the scope firmware separately. It is put into the ESP32 from the page, see below.
- `scope.html`: the page separately, there is no firmware inside. Needed only to open it from the computer.

If the port doesn't appear, reconnect USB with BOOT held down as well. Updating the ESP32 over Wi-Fi is not available yet.

## The scope firmware in the ESP32

The board keeps one scope firmware for the “Firmware” and “Stock” sections of the page, which write it to the scope. At first it is the one built into the ESP32 firmware.
“Replace with a file from the computer” puts another one there, up to 256 KB, without flashing the board; the scope itself isn't touched.

- The page checks the file before sending it and reads it back afterwards. If the transfer is interrupted, the board returns to the built-in firmware.
- The replacement survives switching off. After the ESP32 is flashed with a build that has another scope firmware inside, the built-in one is used again: otherwise an old file would hide the new version.
- Before erasing anything in the scope, the page downloads the whole firmware and checks it. Losing Wi-Fi during the download is harmless.
- Address: `http://dsopro.local/firmware.bin`, GET returns the firmware, POST replaces it. The built-in one is sent compressed, so save it with `curl --compressed`. Other sites are refused by the same rule as for controlling the scope.

Verified on an ESP32-C3 on 31.12.2026: reading, replacing, an interrupted replacement, the refusal of other sites, and updating the board itself with the Wi-Fi settings kept. The firmware from the ESP32 was installed on the scope over stock the same day. Switching the power off during a replacement has not been verified.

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
- “Tune automatically”: the page goes up from 5 dBm until the link gets worse, and of equally good values takes the one closest to the usual. Takes up to a minute.
  If the router doesn't answer such requests, tuning is impossible and the power stays as it was.

## Over USB

The page can control the scope through the USB cable of the ESP32-C3, without Wi-Fi.

⚠ **Over USB the ground of the scope is connected to the computer.** Don't measure 220 V mains or circuits powered from the same computer.
For measurements it is safer to use Wi-Fi and power the ESP32 from a power bank. [More about safety](hardware-limits.md#5-safety).

1. Connect the ESP32-C3 to the computer with a cable that has data lines, and switch the scope on.
2. Open the `scope.html` file from the computer in Chrome or Edge. The browser doesn't give USB ports to the page at `http://dsopro.local`, so there is no “Over USB” button there.
3. Press “Over USB” and choose “USB JTAG/serial debug unit”. The next time the browser doesn't ask.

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
- **The board doesn't let other sites in.** To the browser, a page opened as a file from disk is no different from another site, so it doesn't work either.
  It can be allowed with a checkbox on `/wifi`: this is needed only if you open `scope.html` from the computer and not from the board. But then any site open in the browser will be able to control the scope, erase its firmware and replace the one in the ESP32.
- By a name like `dsopro.lan`, which some routers assign, the page opens but cannot control the scope: use `dsopro.local` or the IP.

## If it doesn't work

- **What the board is doing:** connect it over USB, run `pio device monitor -d esp32`, press any key (while the page isn't connected over USB). The board prints the network, the address and the reason of a failure.
- **The `open-dsoPro` network is not visible.** The same output should contain `own network on` and `TX power 8.5 dBm`. The power is reduced on purpose: some cheap boards
  have a poor antenna, and at full power their network isn't visible even nearby. If the reply doesn't mention the power, the firmware is old and needs updating.
- **“ESP32 to scope link failure, code 5”.** The scope answers but counts extra clocks. Check GND and SWCLK: the contact, the length, and that the wires run side by side.
- **Forget the network:** `esptool --chip esp32c3 erase-region 0x9000 0x5000`. The firmware stays.
