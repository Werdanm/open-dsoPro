"""Проверяет tools/scope.py без платы: симулятор изображает отладчик с прибором."""
import os, struct, subprocess, sys, tempfile, time, zlib

SIM = os.path.abspath('.pio/build/sim/program.exe')


def pixels(path):
    raw, at, idat = open(path, 'rb').read(), 8, b''
    while at < len(raw):
        n = struct.unpack('>I', raw[at:at + 4])[0]
        if raw[at + 4:at + 8] == b'IDAT':
            idat += raw[at + 8:at + 8 + n]
        at += n + 12
    return zlib.decompress(idat)


def session(port, signal, truth, *actions):
    sim = subprocess.Popen([SIM, '--signal', signal, '--remote', str(port), '--shot', truth])
    time.sleep(0.3)
    try:
        r = subprocess.run([sys.executable, 'tools/scope.py', '--port', str(port), *actions],
                           capture_output=True, text=True, encoding='utf-8', timeout=40)
        sim.wait(10)
        return r
    finally:
        if sim.poll() is None:
            sim.kill()


with tempfile.TemporaryDirectory() as d:
    f = lambda n: os.path.join(d, n)
    port = 20000 + os.getpid() % 20000
    r = session(port, 'sine', f('truth.png'), 'tb=50us', 'trig', 'wait300', 'run', 'info',
                f'record={f("a.csv")}', f'flash={f("spi.bin")}', f'shot={f("a.png")}')
    assert r.returncode == 0, r.stderr
    info = dict(x.split(' = ') for x in r.stdout.splitlines() if ' = ' in x)
    assert info['tb_ns'] == '50000' and info['mode'] == 'normal' and info['state'] == 'STOP', info
    assert pixels(f('a.png')) == pixels(f('truth.png')), 'снимок отличается от экрана'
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
print('ok   scope.py')
