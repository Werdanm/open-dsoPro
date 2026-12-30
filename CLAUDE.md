# open-dsoPro

Open firmware for the FNIRSI DSO Pro oscilloscope: GD32F103RCT6 (Cortex-M3, 120 MHz, 256 KB flash, 48 KB RAM),
TLC5510 ADC, 320×240 screen. C++20, PlatformIO. One core, three builds: board, Windows simulator, tests.

Reply to the user in Russian.

If you are a review session, follow REVIEW.md

## File map

Start here, then open the `.hpp`: its header says what the module does and why. Don't read large files whole,
see [how to search them](docs/development.md#reading-the-code).

`src/core`: the core, knows nothing about the hardware.

| Files | Contents |
|---|---|
| `hal.hpp` | hardware boundary, shared memory `ring`, allowed SPI flash addresses |
| `app` | the whole instrument: buttons, menu, autoset, files, main loop `tick`, screen |
| `acquisition` | capture: pretrigger, trigger search, point packing, Peak and HD |
| `trigger`, `adc_code.hpp` | software trigger; ADC bit order on port C |
| `record.hpp` | finished record, storage kinds Raw, Packed, Peak, Hd |
| `scales` | timebases, voltage ranges, sample rate selection |
| `kept` | screen window of the last event, kept while Normal waits for the next one |
| `view`, `phosphor`, `average`, `reference` | record to 300 columns, phosphor, averaging, reference curve |
| `paint`, `font/`, `lang.hpp`, `menu` | drawing, font (`font_data.hpp` is generated), translation, menu contents |
| `files`, `capture_file`, `screenshot`, `deflate`, `crc.hpp` | files on SPI flash, saving to `.gz`, PNG, compression |
| `calibration`, `settings_store`, `battery.hpp` | calibration, settings, battery charge |
| `remote` | control from the PC through the debugger; the other half is `tools/scope.py` |

| Elsewhere | Contents |
|---|---|
| `src/target` | board: `hal_gd32.cpp` hardware, `main.cpp` startup and self-test, `startup.cpp` vectors and faults, `fast_capture.S` ADC reads at 20 MSa/s |
| `src/sim` | `sim_hal.cpp` board model with virtual time, `main.cpp` window and screenshots, `debugger.cpp` imitates OpenOCD |
| `src/tests/main.cpp` | all tests; list them in `main()` at the end of the file, otherwise they don't run |
| `tools` | device control, board emulator, checks, signal generator: [details](docs/development.md#tools) |
| `web` | page for a browser: device screen and buttons through the ESP32 (DAP), TypeScript; [details](docs/development.md#tools) |
| `esp32` | separate PlatformIO project: ESP32-C3 firmware, SWD debugger over Wi-Fi, serves the `web` page; [details](docs/ru/esp32.md) |
| `docs` | `development.md` working on the code, `hardware-limits.md` hardware limits, `raw-format.md` record format; `ru/` user documentation in Russian: device behavior, flashing, PC tools |
| `local/` | stock firmware analysis, flash dumps, `dap.md`; not in git, so only in the main checkout |

## Build and test

Run from the root. If `pio` is not in PATH, use `~/.platformio/penv/Scripts/pio.exe`. Show full output only on errors.

```
pio run -s -e tests                                  build the tests
.pio/build/tests/program.exe "adcBits,menuRowsFit"   only the named tests
sh tools/run_tests.sh                                all tests, web page, scope.py check, bench.py --sim; about a minute, needs Node 24
pio run -e dsopro                                    firmware, prints RAM and flash usage
python tools/check_board.py                          built firmware in the emulator (pip install unicorn)
```

- While working, run the named tests. Before finishing, run all of them and build `dsopro`.
- After changes in `src/target`, `hal.hpp`, `remote` or `scope.py`, also run `check_board.py`.
- Simulator screenshots, `bench.py` and the real device: [docs/development.md](docs/development.md).

## Never break

- Flash the device (`-t upload`, `-t esp32`, `scope.py program`) and especially run `scope.py unlock` only when the user
  directly asks. `unlock` erases the internal flash. `.claude/settings.json` makes these commands ask for confirmation.
- The firmware writes only to the SPI flash areas allowed in `hal.hpp`. Never touch the stock activation key at 0x190000...0x192FFF.
- `stock-backup/` and `web/src/transfer/` are closed to agents in `.claude/settings.json`: don't read it or work around the ban.
- The core reaches hardware only through `hal::` and has no heap, exceptions or floating point.
  Before editing code, read the [code rules](docs/development.md#code-rules).

## Commits

- Commit only when the user asks. Never commit the stock firmware, flash dumps or anything from `local/`.
- Messages are in Russian. The title says what was done, a list of changes with hyphens goes below.
- State what was checked and where: tests, simulator, emulator or the real device.
- If behavior changes, update `docs/ru/` (and README if its overview is affected) in the same commit. README, `docs/ru/` and code
  comments are in Russian, `docs/*.md` in English. `hardware-limits.md` and `raw-format.md` exist in both languages: change both.
- If the working tree has changes that aren't yours, add only your own files by name, without `git add -A` or `git add -u`.

## Receiving a review

For the main session, when a review report arrives:

1. Read the whole report file, not the truncated notification.
2. Show the user the list of findings as is, with your opinion on each, and pass on the questions word for word.
3. Make fixes only after the user answers.
4. After the fixes, add a status table to the report: finding number, status (внесено / частично / не внесено), why, commit.
   Every finding has a status before you commit. Fill in the commit hash right after committing.
5. Add the line `Ревью <тема>: R1–R5` to the commit message, with the actual finding numbers.
