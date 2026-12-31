**English** · [Русский](ru/raw-format.md)

# Raw record format

The `.gz` file is ordinary: any archiver or Python's `gzip` unpacks it. Inside is one file, `dsoN.raw`:
a 64-byte header and the points. All numbers are little-endian.

| Offset | Type | Contents |
|---|---|---|
| 0 | 5 bytes | `DSOR` and the format version, currently 1 |
| 5 | u8 | point kind: 0 and 1 normal, 2 Peak, 3 HD |
| 6 | u8 | bit 0: triggered, bit 1: X10 probe, bit 2: AC |
| 7 | u8 | hardware gain step, 0...4 |
| 8 | u32 | number of points, N |
| 12 | u32 | clock cycles per point |
| 16 | u32 | clock cycles per ADC sample |
| 20 | u32 | clock cycles per second, 120,000,000 |
| 24 | i64 | trigger point number × 65536, fractional |
| 32 | u32 | samples lost by DMA; if not 0, time in the record is wrong |
| 36 | i32 | microvolts per ADC code, including calibration and probe |
| 40 | i16 | code of zero volts |
| 42 | i16 | zero offset on the screen, pixels |
| 44 | i32 | screen column of the trigger |
| 48 | i32 | trigger level, µV |
| 52 | u8, u8 | timebase and voltage range numbers in `src/core/scales.hpp`; timebase 255 is 100 ns/div |
| 54 | u8, u8 | trigger type and width condition |
| 56 | u32 | pulse width, ns |
| 60 | 4 bytes | zeros |

**Points** are stored as differences between neighbors, which compresses twice as well. The first difference is taken from zero.

- **Normal:** N bytes. Point code = previous code + byte, modulo 256.
- **Peak:** N bytes of minimum differences, then N bytes of "maximum minus minimum" for the same point.
- **HD:** the value equals code × 16. N low bytes of the difference, then N high bytes. Addition is modulo 65536.

Time of point `i` from the trigger: `(i - trigger / 65536) × cycles per point / 120,000,000` seconds.
Voltage: `(code - zero code) × microvolts per code`.

Ready-made parser: `python tools/scope.py csv=dso12.gz` or the `Raw` class in `tools/scope.py`.

**Back to the device** only gzip with matches no farther than 512 bytes works: it has no memory for more.
`scope.py put=file.gz` recompresses by itself, so a file repacked by another program is fine too.
