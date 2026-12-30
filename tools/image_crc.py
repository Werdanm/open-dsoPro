"""Для PlatformIO: дописывает в firmware.bin контрольную сумму, в паспорт прошивки (ImageInfo в src/target/startup.cpp).
По ней страница в браузере узнаёт испорченный файл: web/src/flash.ts. Сумма считается, пока на её месте стоят FF."""
import struct
import zlib
Import('env')  # noqa: F821


def add_crc(source, target, env):
    path = str(target[0])
    with open(path, 'rb') as f:
        d = bytearray(f.read())
    at = d.find(b'dopoimg1', 0, 1024) + 20
    if at < 20 or d[at:at + 4] != b'\xff' * 4:
        raise SystemExit(f'{path}: нет паспорта прошивки')
    d[at:at + 4] = struct.pack('<I', zlib.crc32(d))
    with open(path, 'wb') as f:
        f.write(d)


env.AddPostAction('$BUILD_DIR/${PROGNAME}.bin', add_crc)  # noqa: F821
