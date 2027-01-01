**English** · [Русский](ru/quick-start.md)

# Flashing the oscilloscope: a simple guide

For those who have an FNIRSI DSO Pro and want to install open-dsoPro on it without digging into the project. No programming and no programs to install,
everything is done in a browser. Details and other ways: [Flashing the scope](flashing.md).

⚠ **Read before you start**

- **You can return to the stock firmware if you have a copy of it.** The page takes a copy before installing and checks the file; on our scope stock
  has already been restored from a copy. **We recommend flashing only if the copy has been taken and checked.**
- **Installing over stock this way has been tested on one scope,** on 30.12.2026 and again, with version 0.4, on 31.12.2026. With another version of the stock firmware things may go differently.
  If the page doesn't manage, there is [a way through `scope.py`](flashing.md#before-the-first-flashing), it is harder.
- **You don't have to open the scope, but it is better to be safe:** open the case, compare the board with [a photo of ours](board.jpg) and read the full
  marking of the processor, it must be `GD32F103RCT6`. If the board or the processor is different, don't flash.
- **A scope under another name,** for example ADS2050H: not tested. We believe it will work if the processor and the board are the same.
- You don't have to open the scope to flash it.

## What you need

- An **ESP32-C3** board with 4 MB of flash, 2–3 dollars. It becomes a bridge between the scope and your Wi-Fi and serves the control page itself.
- A USB cable for the ESP32 **with data lines**: with a charge-only cable the computer won't see the board.
- A piece of **micro-USB** cable, with data lines too: a plug on the scope side and four wires inside. The shorter the better.
- A soldering iron and a **multimeter** with a continuity test: to check the wires before soldering and look for shorts after.
- A computer with **Chrome or Edge**: not every browser can flash boards over USB.
- 2.4 GHz Wi-Fi, the board doesn't see 5 GHz networks. Without Wi-Fi you can work over USB.

## 1. Clean the oscilloscope

Delete the old waveforms while the scope still has the stock firmware: later there will be nothing to erase them with. Photograph the ones you need first.

Open the saved waveforms (`View the wave`), press **50%**, answer the question `Delete all ?` with **MODE/OK** and wait until it finishes. **AC/DC** cancels.
The buttons come from an analysis of the code of one stock version, in another they may differ.

open-dsoPro keeps its files in the same memory, but it doesn't show stock recordings and cannot delete them. Each takes 4 KB
out of 1200, and if all 300 are there, nothing can be saved at all.

Then switch the oscilloscope off.

## 2. Make the cable

The cable connects the ESP32-C3 to the micro-USB connector of the oscilloscope, you don't need to open the scope for this.

1. **Cut the micro-USB plug off** with a piece of the cable and strip the wires.
2. **Trim the plastic of the plug at its front end** so that the metal part sticks out more. The scope's connector sits deep in the case: an ordinary plug
   stops against the plastic and doesn't go all the way in, and here you need a reliable contact. Cut a little at a time and try it on, don't touch the metal or the wires.
3. **Test the wires with a multimeter:** which one goes to which contact of the plug. Cheap cables may use other colors, trust the multimeter.
4. **Solder the wires** to the ESP32-C3 according to the table. Don't connect the 3.3 V line: the oscilloscope runs on its own battery, the ESP32 on USB.
5. **Test again,** now from the plug to the ESP32 contacts. Neighboring contacts must not be shorted, especially `5V` and `G`.
6. **Wrap the board in insulating tape** so that it doesn't short anything. Leave the BOOT button and the USB connector accessible: you need them in the next step.

| micro-USB contact | Usual wire color | What it is on the scope | ESP32-C3 |
|---|---|---|---|
| 3, D+ | green | SWCLK | GPIO6 |
| 2, D− | white | SWDIO | GPIO7 |
| 5, GND | black | GND | GND, marked `G` on the board |
| 1, 5 V | red | charging input | `5V`, if the oscilloscope should charge from the ESP32 supply. Otherwise nowhere, insulate it |

The contacts on the scope's connector. The label says where on the ESP32-C3 the wire goes, and its color is the usual color of the wire (“не нужен” means “not needed”):

![micro-USB contacts from left to right: 5V red, GPIO7 white, GPIO6 green, the fourth is not needed, GND black](usb-pins.jpg)

This is a view of the board inside the scope, with the opening of the connector facing down. An inserted plug has the same order when seen from the same side,
but if you look into the opening or at the end of the plug, it may turn out mirrored.

![Wires soldered to the back of the ESP32-C3: green to 6, white to 7, black to G, red to 5V](wiring-esp32.jpg)

The photo shows the back of an ESP32-C3 SuperMini board. Here the red wire is soldered to `5V`.

The finished cable:

![The finished cable: ESP32-C3 in insulating tape and a micro-USB plug](cable.jpg)

⚠ **This is not ordinary USB:** plug the micro-USB end of this cable only into the oscilloscope.

<details><summary>The scope board this was tested on</summary>

The traces from D− and D+ of the connector (bottom right) go to the processor from the factory. Another version of the board may differ.

![FNIRSI DSO Pro board](board.jpg)

</details>

<details><summary>If you did open the scope: where to solder on its board</summary>

| Oscilloscope | GD32F103RCT6 processor pin | ESP32-C3 |
|---|---|---|
| SWDIO (PA13) | 46 | GPIO7 |
| SWCLK (PA14) | 49 | GPIO6 |
| NRST | 7 | GPIO5 |
| GND | | GND |

SWDIO, SWCLK and GND are enough. NRST is a spare: it helps only if the page does not find a scope that is on.

</details>

## 3. Flash the ESP32-C3

Don't plug the cable into the oscilloscope yet. There is nothing to download: the site writes the board firmware, the control page and the oscilloscope firmware itself.

### Write the firmware

1. **Hold down the `BOOT` button on the ESP32-C3 and, without releasing it, plug the USB cable** into the board and the computer. Release it after two seconds. BOOT turns on flashing mode, a new board may need it.
2. In Chrome or Edge open **[werdanm.github.io/open-dsoPro](https://werdanm.github.io/open-dsoPro/)** and press **“Choose the board and flash it”**.
3. In the browser window choose the port of the board, usually `USB JTAG/serial debug unit`, and agree to erase the board.
4. Wait while the page writes and checks the firmware, usually less than a minute. If it asks, unplug USB and plug it in again, **this time without pressing BOOT**. At the end it says “Done: the board works”.

### Connect the board to Wi-Fi

1. On the same page press **“Set up Wi-Fi”**. Keep the cable plugged in, there is no need to choose the port again.
2. Choose your 2.4 GHz network, enter the password and press “Connect the board”. Write down the address the page shows.
3. Open **`http://dsopro.local`** or the address you wrote down. The oscilloscope page appears, now served by the board itself.

You can skip Wi-Fi and [work over USB](esp32.md#over-usb): press “Use over USB” on the flashing page. Then the board has to stay connected to the computer.

<details><summary>Fallback: flash with a file and set up Wi-Fi from a phone</summary>

If the site doesn't open or can't cope with the board.

1. Open the [latest release](https://github.com/Werdanm/open-dsoPro/releases/latest) and download **`esp32c3-full.bin`** from the **Assets** list. You don't need to sign in to GitHub.
2. Connect the board to USB with the `BOOT` button held down, release it after two seconds.
3. Open [esptool.spacehuhn.com](https://esptool.spacehuhn.com/), press **Connect** and choose the port of the board, usually `USB JTAG/serial debug unit`.
   If it isn't in the list or flashing doesn't start, repeat step 2.
4. Leave one line with a file: address **`0`**, file `esp32c3-full.bin`. If there are more lines, remove them with the red cross.

   ![Address 0, file esp32c3-full.bin, the Program button](flash-esp32.png)

5. Press **Program** and confirm. Writing takes a few seconds and should end like this:

   ```
   Flashing esp32c3-full.bin... 100%
   Wrote 1317152 bytes (845710 compressed) at 0x0 in 6.938 seconds.
   Leaving...
   Done!
   To run the new firmware please reset your device.
   ```

   The numbers may differ, `at 0x0` and `Done!` are what matters.
6. **Restart the board:** unplug USB and plug it in again, **this time without pressing BOOT**. It won't start the new firmware by itself, that is what the last line says.

Then connect the board to Wi-Fi:

1. From a phone, connect to the **`open-dsoPro`** network, password **`dsopro123`**.
2. The setup page opens by itself. If it doesn't, open `http://192.168.4.1/wifi`.
3. Enter the name and password of your 2.4 GHz network, press the connect button and wait until the page says it is done. Write down the address shown there.
4. Go back to your own network and open **`http://dsopro.local`** or the address you wrote down. The oscilloscope page appears.

The RU and EN buttons at the top of the setup page switch its language.

</details>

## 4. Flash the oscilloscope

1. Unplug the ESP32 from USB. **Disconnect the oscilloscope probe from any circuits.** The battery must be charged.
2. Plug the cable into the oscilloscope all the way, connect the ESP32 to USB, switch the oscilloscope on.
3. Open the oscilloscope page (`http://dsopro.local`, or without Wi-Fi the one opened by “Use over USB”), the page connects to the board and finds the oscilloscope by itself. The top says “It has the stock firmware”, press **“Install open-dsoPro”** next to it.
   If it says “Not found”, switch the oscilloscope on and wait a few seconds: the page keeps looking by itself.

Then follow the steps on the page:

1. **Copy the internal flash**, that is the stock firmware, press “Check the saved file” and keep the file safe.
   The oscilloscope may look frozen meanwhile, this is normal: don't switch it off, go on to the next step.
   **If the copy failed or didn't pass the check, better stop.** The scope still has the stock firmware, just switch it off and on.
2. **“Erase stock and install”.** While it is writing, don't switch off the oscilloscope or the ESP32 and don't close the page. At the end you will see
   “Done: the scope started”.
3. **Copy the SPI flash** and check the saved file. It holds the calibration and the activation key of your very scope, without it stock cannot be restored.

That's it. Before measuring, read about the [hardware limits](hardware-limits.md): the false overshoot of an X10 probe and safety when working with 220 V.
What the buttons do is described in [a separate table](buttons.md).

## Updating later

The cable stays in place.

1. Download `esp32c3-full.bin` from the [new release](https://github.com/Werdanm/open-dsoPro/releases/latest).
2. On the page, in the **“Firmware”** section, find “Firmware of the ESP32 itself”, press “Update the ESP32 with a file” and choose this file. Wait for “Done” and reload the page.
   Don't unplug the board meanwhile. The Wi-Fi settings are kept, the oscilloscope is not touched yet.
3. Press “Update” in the same section: the oscilloscope firmware was inside the same file. The files, settings and calibration of the oscilloscope are kept.

Without downloading: connect the board to the computer over USB, open the [flashing page](https://werdanm.github.io/open-dsoPro/), press “Choose the board and flash it” and then “Write and keep the settings”. Don't press BOOT. The page offers the newest version; the “Version” list holds the last three. Then do item 3.

If the page has no “Firmware of the ESP32 itself” block, the board has version 0.4 or older. Then, once, unplug the cable from the oscilloscope and repeat step 3
of this guide. This erases the Wi-Fi settings of the board. Then plug the cable back in and press “Update”.

## If it doesn't work

| What you see | What to do |
|---|---|
| The board has no port or flashing doesn't start | unplug the cable, hold BOOT, plug the cable in and only then release it; try another cable; close other programs that hold the port |
| The page says the browser cannot work with USB | open it on a computer in Chrome or Edge: a phone, Firefox and Safari won't do |
| Writing the firmware to the ESP32 was interrupted | this can't damage the board: connect it with the BOOT button held down and flash it again |
| No `open-dsoPro` network after flashing with a file | unplug USB and plug it in again; check that the address was `0`; bring the phone right up to the board; download fresh firmware: with old versions the signal of some boards was not visible. [More](esp32.md#if-it-doesnt-work) |
| `dsopro.local` doesn't open | open the address you wrote down in step 3 or find it in the router; the computer must be in the same network |
| The oscilloscope is “Not found” | switch the oscilloscope on, check that the micro-USB plug is all the way in, then the GND contact and the soldering. If the green and white wires are swapped, the board corrects it by itself, no need to resolder |
| The oscilloscope screen froze after a failed attempt | switch the oscilloscope off and on |
| “The link to the scope is unreliable” | make the wires shorter, check the GND and SWCLK contacts |
| Writing stopped after the erase | the scope won't start, this can be fixed: power it, press “Finish the firmware” at the top, then “Update” |
| After returning to stock it says `NOT FINAL !!!` | this is not an error, [stock works fully](flashing.md#not-final-and-read-protection) |
