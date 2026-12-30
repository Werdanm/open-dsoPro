"""Сжимает web/dist/scope.html, чтобы вложить его в прошивку ESP32."""
import gzip, os
Import("env")
here = env.subst("$PROJECT_DIR")
page = os.path.join(here, "..", "web", "dist", "scope.html")
if not os.path.exists(page):
    raise SystemExit("нет web/dist/scope.html, сначала: npm run build --prefix web")
with open(page, "rb") as f:
    packed = gzip.compress(f.read(), 9, mtime=0)
out = os.path.join(here, ".pio", "scope.html.gz")
old = open(out, "rb").read() if os.path.exists(out) else b""
if packed != old:
    with open(out, "wb") as f:
        f.write(packed)
