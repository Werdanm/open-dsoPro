"""Проверяет tools/scope.py без платы: симулятор изображает отладчик с прибором."""
import gzip, os, struct, subprocess, sys, tempfile, time, types, zlib

SCOPE = os.path.abspath('tools/scope.py')
SIM = os.path.abspath('.pio/build/sim/program.exe')


def rgb(path):
    """Точки картинки: через Pillow, если он есть, иначе своим разбором."""
    try:
        from PIL import Image
        return Image.open(path).convert('RGB').tobytes()
    except ImportError:
        pass
    raw, at, idat, pal = open(path, 'rb').read(), 8, b'', None
    while at < len(raw):
        n = struct.unpack('>I', raw[at:at + 4])[0]
        body = raw[at + 8:at + 8 + n]
        assert struct.unpack('>I', raw[at + 8 + n:at + 12 + n])[0] == zlib.crc32(raw[at + 4:at + 8 + n]), 'сумма блока PNG'
        if raw[at + 4:at + 8] == b'IDAT':
            idat += body
        if raw[at + 4:at + 8] == b'PLTE':
            pal = [body[i:i + 3] for i in range(0, n, 3)]
        at += n + 12
    d = zlib.decompress(idat)
    w = 321 if pal else 961
    rows = [d[y * w + 1:y * w + w] for y in range(240)]
    return b''.join(b''.join(pal[c] for c in row) if pal else row for row in rows)


def session(port, signal, truth, *actions, cwd=None):
    sim = subprocess.Popen([SIM, '--signal', signal, '--remote', str(port), '--shot', truth])
    time.sleep(0.3)
    try:
        r = subprocess.run([sys.executable, SCOPE, '--port', str(port), *actions],
                           capture_output=True, text=True, encoding='utf-8', timeout=40, cwd=cwd)
        sim.wait(10)
        return r
    finally:
        if sim.poll() is None:
            sim.kill()


def launch(esp32, ocd_dir):
    """Команда, которой scope.py запускает OpenOCD. Сам OpenOCD не нужен."""
    sys.path.insert(0, os.path.dirname(SCOPE))
    import scope
    scope.ESP32_OCD, got = ocd_dir, []
    popen, subprocess.Popen = subprocess.Popen, lambda cmd, **_: got.append(cmd) or types.SimpleNamespace(stderr=[])
    try:
        scope.OpenOcd.start(scope.OpenOcd.__new__(scope.OpenOcd), 6666, 1000, True, esp32)
    except scope.Error as e:
        return str(e)
    finally:
        subprocess.Popen = popen
    return got[0]


with tempfile.TemporaryDirectory() as d:
    assert 'нет OpenOCD для ESP32' in launch('dap.local', d)
    os.makedirs(os.path.join(d, 'package', 'bin'))
    open(os.path.join(d, 'package', 'bin', 'openocd.exe' if os.name == 'nt' else 'openocd'), 'w').close()
    cmd = ' '.join(launch('192.168.1.7', d))
    assert 'interface/elaphurelink.cfg' in cmd and 'addr 192.168.1.7;' in cmd and 'stlink' not in cmd and 'connect_assert_srst' in cmd, cmd
    assert 'не IP-адрес' in launch('a; shutdown', d)

with tempfile.TemporaryDirectory() as d:
    f = lambda n: os.path.join(d, n)
    port = 20000 + os.getpid() % 20000
    r = session(port, 'sine', f('truth.png'), 'tb=50us', 'trig', 'wait300', 'run', 'info',
                f'record={f("a.csv")}', f'flash={f("spi.bin")}', f'shot={f("a.png")}')
    assert r.returncode == 0, r.stderr
    info = dict(x.split(' = ') for x in r.stdout.splitlines() if ' = ' in x)
    assert info['tb_ns'] == '50000' and info['mode'] == 'normal' and info['state'] == 'STOP', info
    assert rgb(f('a.png')) == rgb(f('truth.png')), 'снимок отличается от экрана'
    rows = [list(map(float, x.split(','))) for x in open(f('a.csv')).read().splitlines()[1:]]
    assert len(rows) == int(info['rec_points']) and 1.8 < max(v[2] for v in rows) < 2.3
    spi = open(f('spi.bin'), 'rb').read()
    assert len(spi) == 65536 and all(b == (i * 7 + (i >> 8)) & 255 for i, b in enumerate(spi))
    r = session(port + 1, 'dc', f('truth.png'), 'tb=10us', 'ok*2', 'up*30', 'trig*2', f'shot={f("w.png")}', 'info')
    assert r.returncode == 0 and 'state = WAIT' in r.stdout and 'watch = 100' in r.stdout, r.stdout + r.stderr
    r = session(port + 3, 'sine', f('truth.png'), 'tb=100ms', 'wait500', f'shot={f("s.png")}', 'info')
    assert r.returncode == 0 and 'scan_gaps = 0' in r.stdout, 'снимок испортил медленную запись: ' + r.stdout + r.stderr
    r = session(port + 4, 'slow', f('truth.png'), 'tb=2s', 'wait3000', f'shot={f("r.png")}', 'info')
    assert r.returncode == 0 and 'tb_ns = 2000000000' in r.stdout and 'state = ROLL' in r.stdout, r.stdout + r.stderr
    r = session(port + 2, 'sine', f('truth.png'), 'record=' + f('no.csv'))
    assert r.returncode != 0 and 'STOP' in r.stderr, 'запись на ходу должна быть отклонена'
    # Файлы: сохранить на приборе (долгое 1X/10X, затем Both), забрать, вернуть обратно, открыть.
    r = session(port + 5, 'sine', f('truth.png'), 'tb=200us', 'wait300', 'run', 'wait200', f'record={f("live.csv")}', f'shot={f("live.png")}',
                'probe+', 'down*2', 'ok', 'wait6000', 'files', 'get=1', 'info', 'put=dso1.gz', 'files', 'menu', 'down*4', 'ok*3', 'wait300',
                'info', f'record={f("back.csv")}', f'flash={f("after.bin")}', cwd=d)
    assert r.returncode == 0, r.stdout + r.stderr
    assert '1.png' in r.stdout and '1.gz' in r.stdout and '2.gz' in r.stdout and 'file = 2' in r.stdout, r.stdout
    live = open(f('live.csv')).read()
    assert len(live) > 100_000 and open(f('back.csv')).read() == live, 'запись изменилась по дороге'
    subprocess.run([sys.executable, SCOPE, 'csv=dso1.gz'], check=True, cwd=d, capture_output=True)
    assert open(f('dso1.csv')).read() == live, 'csv из файла отличается от record'
    assert gzip.open(f('dso1.gz')).read(5) == b'DSOR\1' and os.path.getsize(f('dso1.gz')) < 16_000
    # PNG с прибора читает посторонняя программа, и на нём то же, что было на экране.
    assert rgb(f('dso1.png')) == rgb(f('live.png')), 'снимок на приборе отличается от экрана'
    assert open(f('after.bin'), 'rb').read() == spi, 'тронуты чужие данные во флеш'
print('ok   scope.py')
