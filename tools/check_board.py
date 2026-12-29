"""Проверяет прошивку платы и tools/scope.py вместе, без платы: прибор изображает tools/emulate.py.

  pio run -e dsopro && python tools/check_board.py          нужен pip install unicorn, идёт одну-две минуты
"""
import os, random, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
SCOPE, EMULATE = os.path.join(HERE, 'scope.py'), os.path.join(HERE, 'emulate.py')


children = []


def start(*args, cwd):
    p = subprocess.Popen([sys.executable, *args], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding='utf-8')
    children.append(p)                                               # запускают и потоки пула: последний в списке может быть чужим
    return p


LIMIT = 400                                                          # секунд на один прогон: на занятом компьютере эмулятор в разы медленнее


def stop(all):
    for p in all:
        if p.poll() is None:
            p.kill()
        p.wait()


def session(d, port, emulate, *actions):
    return d, port, emulate, actions


def told(e):
    """Что сказал сам эмулятор: scope.py видит только, что связь пропала, а причина бывает здесь."""
    try:
        code = f'вышел сам, код {e.wait(2)}'
    except subprocess.TimeoutExpired:
        code = 'ещё работал'
        stop([e])
    return f'\nЭмулятор {code}, его вывод:\n{e.communicate()[0]}'


def finish(s):
    """scope.py ждёт прибор 10 секунд, а эмулятор с --upset сначала включается: пробуем, пока не откроет порт."""
    d, port, emulate, actions = s
    e = start(EMULATE, '--port', str(port), *emulate, cwd=d)
    try:
        time.sleep(1)
        for _ in range(60):
            r = start(SCOPE, '--port', str(port), *actions, cwd=d)
            out = r.communicate(timeout=LIMIT)[0]
            if 'никто не отвечает' not in out or e.poll() is not None:
                return r.returncode, out + (told(e) if r.returncode else '')
        return 1, 'эмулятор не открыл порт' + told(e)
    finally:
        stop([e])


def main():
    port = 21000 + os.getpid() % 20000
    rnd = random.Random(7)
    stock = bytes([0, 0xC0, 0, 0x20, 9, 1, 0, 8]) + rnd.randbytes(200_000)       # «чужая прошивка»
    with tempfile.TemporaryDirectory() as d:
        try:
            check(d, port, stock)
        finally:
            stop(children)


def check(d, port, stock):
    f = lambda n: os.path.join(d, n)
    for name, data in (('stock.bin', stock.ljust(1 << 18, b'\xff')), ('text.bin', b'not a firmware ' * 99),
                       ('small.bin', random.Random(8).randbytes(1 << 16)), ('key.bin', random.Random(9).randbytes(1 << 21)),
                       ('nokey.bin', b'\1' * 0x190000 + b'\xff' * 0x70000)):
        with open(f(name), 'wb') as out:
            out.write(data)
    halves = [start(EMULATE, '--part', part, cwd=d) for part in ('modes', 'save')]
    runs = [session(d, port, ['--upset', 'jump'], 'crash'),
            session(d, port + 1, ['--upset', 'stack'], 'crash'),
            session(d, port + 2, ['--freq', '0', '--volts', '0'], 'phase', 'crash', 'curve', 'info'),
            session(d, port + 8, ['--bad15', 'phase'], 'info'),
            session(d, port + 9, ['--bad15', 'dma'], 'info'),
            session(d, port + 10, ['--bad15', 'draw'], 'info'),
            session(d, port + 11, ['--bad15', 'find'], 'info'),
            session(d, port + 3, ['--flash', 'stock.bin'], 'program', 'info'),
            session(d, port + 4, ['--flash', 'stock.bin'], 'program=text.bin'),
            session(d, port + 5, ['--flash', 'stock.bin', '--locked', '--spi', 'small.bin'], 'spi=copy.bin', 'program'),
            session(d, port + 6, ['--flash', 'stock.bin', '--locked'], 'unlock=nokey.bin'),
            session(d, port + 7, ['--flash', 'stock.bin', '--locked'], 'unlock=key.bin', 'program')]
    with ThreadPoolExecutor(max(2, min(len(runs), (os.cpu_count() or 4) // 2 - 2))) as pool:
        jump, stack, phase, late, lossy, drawing, busy, burn, bad, locked, nokey, freed = pool.map(finish, runs)
    copies = [n for n in os.listdir(d) if n.startswith('before-')]
    assert jump[0] == 0 and 'УПАЛ: сбой процессора' in jump[1] and '0x12345678' in jump[1], jump[1]
    assert 'переход по несуществующему адресу' in jump[1] and 'main+' in jump[1], jump[1]
    assert stack[0] == 0 and 'board::stackOverflow' in stack[1], stack[1]
    assert phase[0] == 0 and '<- сейчас' in phase[1] and 'годится' in phase[1], phase[1]
    assert phase[1].count('ошибок') == 4 and phase[1].count('годится') == 2 and 'не упал и работает' in phase[1], phase[1]
    table = lambda out: dict(x.split(' = ') for x in out.splitlines() if ' = ' in x)
    info = table(phase[1])
    assert info['dma_period'] == '8' and info['phase15_now'] != '0', phase[1]      # 15 млн/с приняты
    for out in (late[1], lossy[1], drawing[1]):                                              # не прошли проверку: остаётся 10
        assert table(out)['dma_period'] == '12' and int(table(out)['live_period']) >= 12, out
    assert table(late[1])['phase15_now'] == '0', late[1]
    assert table(lossy[1])['phase15_now'] != '0' and table(drawing[1])['phase15_now'] != '0', lossy[1] + drawing[1]
    assert table(busy[1])['dma_period'] == '8' and int(table(busy[1])['live_period']) >= 12, busy[1]   # не успел только поиск
    assert 'drawn=1' in phase[1] and '\nend=1\n' in phase[1] and 'columns = 300' in phase[1], phase[1]
    assert info['state'] != 'STOP' and int(info['stack_free']) > 1000, phase[1]
    assert burn[0] == 0 and 'прошито и сверено' in burn[1] and 'board = gd32' in burn[1], burn[1]
    assert len(copies) == 1 and open(f(copies[0]), 'rb').read() == stock.ljust(1 << 18, b'\xff'), 'копия стока не сошлась'
    assert bad[0] != 0 and 'не образ' in bad[1], bad[1]
    assert open(f('copy.bin'), 'rb').read() == open(f('small.bin'), 'rb').read(), locked[1]
    assert locked[0] != 0 and 'защищена от чтения' in locked[1], locked[1]
    assert nokey[0] != 0 and 'не полная копия' in nokey[1] and 'снята' not in nokey[1], nokey[1]
    assert freed[0] == 0 and 'защита снята' in freed[1] and 'прошито и сверено' in freed[1], freed[1]
    for half in halves:
        out = half.communicate(timeout=LIMIT)[0]
        assert half.returncode == 0, out
    print(f'ok   прошивка платы в эмуляторе, стек не занимал никогда {info["stack_free"]} байт')


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    main()
