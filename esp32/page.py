"""Сжимает страницу и прошивку осциллографа, чтобы вложить их в прошивку ESP32."""
import gzip, os
Import("env")
here = env.subst("$PROJECT_DIR")


def pack(source, name, how):
    source = os.path.join(here, "..", *source.split("/"))
    if not os.path.exists(source):
        raise SystemExit("нет %s, сначала: %s" % (os.path.relpath(source, here), how))
    with open(source, "rb") as f:
        packed = gzip.compress(f.read(), 9, mtime=0)
    out = os.path.join(here, ".pio", name)
    old = open(out, "rb").read() if os.path.exists(out) else b""
    if packed != old:
        with open(out, "wb") as f:
            f.write(packed)


pack("web/dist/scope.html", "scope.html.gz", "npm run build --prefix web")
pack(".pio/build/dsopro/firmware.bin", "firmware.bin.gz", "pio run -e dsopro")
