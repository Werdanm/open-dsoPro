**English** · [Русский](ru/esp32.md)

# ESP32-C3 firmware

The ESP32-C3 board stays with the scope: it serves the [control page](developer-guide.md#control-from-a-browser), connects to your Wi-Fi
and replaces an ST-Link for `scope.py --esp32`. The wires are the same as in the [table](flashing.md#esp32-instead-of-st-link). Tested on an ESP32-C3 with 4 MB of flash.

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

To change the network later: `http://dsopro.local/wifi`. If the home network disappears, after 20 s the board brings up `open-dsoPro` again and keeps looking for its own.
While someone is connected to `open-dsoPro`, it doesn't look for the first 5 minutes, then looks once a minute: searching breaks their connection.

## Limitations

- **One program controls the scope.** A second tab, a phone or `scope.py` is refused until the first one is closed.
- **There is no password protection.** Anyone connected to the same Wi-Fi network can control the scope. The password of the `open-dsoPro` network is the same on all boards.
- **The board doesn't let other sites in.** To the browser, a page opened as a file from disk is no different from another site, so it doesn't work either.
  It can be allowed with a checkbox on `/wifi`: this is needed only if you open `scope.html` from the computer and not from the board. But then any site open in the browser will be able to control the scope, erase its firmware and replace the one in the ESP32.
- By a name like `dsopro.lan`, which some routers assign, the page opens but cannot control the scope: use `dsopro.local` or the IP.

## If it doesn't work

- **What the board is doing:** connect it over USB, run `pio device monitor -d esp32`, press any key. The board prints the network, the address and the reason of a failure.
- **The `open-dsoPro` network is not visible.** The same output should contain `own network on` and `TX power 8.5 dBm`. The power is reduced on purpose: some cheap boards
  have a poor antenna, and at full power their network isn't visible even nearby. If the reply doesn't mention the power, the firmware is old and needs updating.
- **“ESP32 to scope link failure, code 5”.** The scope answers but counts extra clocks. Check GND and SWCLK: the contact, the length, and that the wires run side by side.
- **Forget the network:** `esptool --chip esp32c3 erase-region 0x9000 0x5000`. The firmware stays.
