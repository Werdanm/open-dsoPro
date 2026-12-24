#!/usr/bin/env python3
"""Копия внутренней flash FNIRSI DSO Pro, когда она защищена от чтения (RDP уровня 1).

ИСПОЛЬЗОВАТЬ КАК ЕСТЬ. Вынесено отдельно от основного проекта намеренно: приём срабатывает на
сканерах безопасности и фильтрах новых моделей. Не поддерживается, в общих тестах не участвует.
Как это работает и что можно публиковать — в README.md рядом. Проверено на живом приборе.

ВАЖНО: прибор должен быть ВКЛЮЧЁН и работать (стоковый экран), а подключаться надо БЕЗ сброса.
На этом чипе защита закрывает flash, пока ядро не исполняло код; обычный отладчик (OpenOCD в режиме
Cortex-M) при подключении останавливает ядро, и под защитой оно уходит в сбой, а flash остаётся тёмной.
Поэтому здесь ядро не останавливается: OpenOCD работает в режиме mem_ap (только доступ к памяти), а само
ядро паркуется в вечный цикл в SRAM через NMI — как и исходный код. Нужен CMSIS-DAP (ESP32 с
wireless-esp8266-dap), ST-Link в режиме hla так не умеет.

  python stock-backup/dump.py --esp32 192.168.137.167 stock.bin
  python stock-backup/dump.py --esp32 dap.local stock.bin        если имя разрешается

Flash только читается: ни стирания, ни записи, ни снятия защиты. Копия читается дважды и сверяется.
"""
import argparse, glob, os, re, socket, struct, subprocess, sys, threading, time, zlib

RAM, RAM_SIZE = 0x20000000, 48 * 1024
FLASH, FLASH_SIZE = 0x08000000, 256 * 1024
# DMA1 (в GD32 — DMA0), адреса как у STM32F1. Читаем flash блоком DMA внутри чипа и складываем в SRAM.
DMA1, RCU_AHBENR = 0x40020000, 0x40021014
DMA_CH1 = DMA1 + 0x08                                      # канал 1: CTL=+0, CNT=+4, PADDR=+8 (откуда), MADDR=+12 (куда)
DMA_M2M32 = 0x00007AC1                                     # память→память, по 32 бита, инкремент обоих адресов, высший приоритет, пуск
# Парковка ядра: вечный цикл в SRAM + поддельная таблица векторов, запуск через NMI (ядро не останавливаем отладчиком)
TRAP_CODE, TRAP_VTOR = 0x20000100, 0x20000000
VTOR, ICSR = 0xE000ED08, 0xE000ED04
BUF = 0x20004000                                          # буфер DMA: подальше от парковочного кода и стека
DPIDR = 0x1BA01477                                        # SW-DP Cortex-M3, как у этого прибора
HERE = os.path.dirname(os.path.abspath(__file__))
ESP32_OCD = os.path.join(os.path.dirname(HERE), 'local', 'openocd-esp32')


class Error(Exception):
    pass


class OpenOcd:
    """Текстовый порт OpenOCD в режиме mem_ap (без остановки ядра). Команда и ответ заканчиваются байтом 0x1A."""

    def __init__(self, port, launch, speed, esp32):
        self.proc = None
        if launch:
            self.start(port, speed, esp32)
        for _ in range(100):
            try:
                self.s = socket.create_connection(('127.0.0.1', port), 1)
                break
            except OSError:
                if self.proc and self.proc.poll() is not None:
                    raise Error('OpenOCD не подключился. Прибор должен быть включён и работать (стоковый экран), '
                                'ESP32 — в той же сети' + (f' (ищу по адресу {esp32})' if esp32 else ''))
                time.sleep(0.1)
        else:
            self.close()
            raise Error(f'никто не отвечает на порту {port}')
        self.s.settimeout(30)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def start(self, port, speed, esp32):
        name = 'openocd.exe' if os.name == 'nt' else 'openocd'
        if not esp32:
            raise Error('нужен CMSIS-DAP: укажи --esp32 АДРЕС (ESP32 с wireless-esp8266-dap). ST-Link этот метод не умеет')
        if not re.fullmatch(r'[\w.-]+', esp32):
            raise Error(f'{esp32}: это не имя и не IP-адрес ESP32')
        found = glob.glob(os.path.join(glob.escape(ESP32_OCD), '**', 'bin', name), recursive=True)
        if not found:
            raise Error('нет OpenOCD для ESP32: скачать elaphurelink-openocd со страницы\n'
                        f'https://github.com/windowsair/openocd-elaphurelink/releases и распаковать в {ESP32_OCD}')
        exe = found[0]
        root = os.path.join(os.path.dirname(os.path.dirname(exe)), 'share', 'openocd')
        # Режим mem_ap: цель-память, а не Cortex-M, поэтому OpenOCD не трогает и не останавливает ядро.
        cmd = [exe, '-d1', '-s', os.path.join(root, 'openocd', 'scripts'), '-s', os.path.join(root, 'scripts'),
               '-c', f'gdb_port disabled; telnet_port disabled; tcl_port {port}',
               '-f', 'interface/elaphurelink.cfg', '-c', f'cmsis-dap elaphurelink addr {esp32}; transport select swd',
               '-c', f'swd newdap chip cpu -expected-id {DPIDR:#x}',
               '-c', 'dap create chip.dap -chain-position chip.cpu',
               '-c', 'target create chip.mem mem_ap -dap chip.dap -ap-num 0',
               '-c', f'adapter speed {speed}', '-c', 'init']          # НЕ reset, НЕ halt
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        threading.Thread(target=self.messages, args=(self.proc.stderr,), daemon=True).start()

    @staticmethod
    def messages(pipe):
        """OpenOCD для ESP32 печатает ответ на каждую команду, начиная его с 0 или 1. Их не показываем, остальное да."""
        for line in pipe:
            if not re.match(rb'[01](\s|$)', line):
                sys.stderr.write(line.decode(errors='replace'))
                sys.stderr.flush()

    def run(self, command, limit=30):
        self.s.settimeout(limit)
        self.s.sendall(('set c [catch {' + command + '} r]; format "%d %s" $c $r').encode() + b'\x1a')
        out = b''
        while not out.endswith(b'\x1a'):
            part = self.s.recv(65536)
            if not part:
                raise Error('отладчик закрыл соединение')
            out += part
        text = out[:-1].decode(errors='replace')
        if not text.startswith('0'):
            raise Error(f'отладчик: {text[1:].strip()}')
        return text[1:].strip()

    def read(self, addr, count):
        words = [int(x, 0) for x in self.run(f'read_memory {addr:#x} 32 {count}').split()]
        if len(words) != count:
            raise Error(f'прочитано {len(words)} слов вместо {count}')
        return words

    def write(self, addr, *values):
        self.run(f'write_memory {addr:#x} 32 {{{" ".join(map(str, values))}}}')

    def close(self):
        if getattr(self, 's', None):
            if self.proc:
                try:
                    self.s.sendall(b'shutdown\x1a')
                except OSError:
                    pass
            self.s.close()
        if self.proc:
            try:
                self.proc.wait(3)
            except subprocess.TimeoutExpired:
                self.proc.kill()


def new_file(path):
    if os.path.exists(path):
        raise Error(f'{path} уже есть, копию не перезаписываю')


def park_cpu(ocd):
    """Паркуем работающее ядро в вечный цикл в SRAM через NMI, не останавливая его отладчиком.
    Иначе занятое ядро мешало бы DMA, а остановка отладчиком под защитой роняет ядро в сбой."""
    ocd.write(TRAP_CODE, 0x0000E7FE)                      # b .  — вечный цикл (Thumb)
    ocd.write(TRAP_VTOR + 0, 0x2000BFF0)                  # начальный SP
    ocd.write(TRAP_VTOR + 4, TRAP_CODE | 1)               # обработчик NMI -> цикл
    ocd.write(TRAP_VTOR + 8, TRAP_CODE | 1)               # обработчик HardFault -> цикл
    ocd.write(VTOR, TRAP_VTOR)                             # таблицу векторов — на нашу, в SRAM
    ocd.write(ICSR, 0x80000000)                           # NMIPENDSET — запустить NMI
    time.sleep(0.05)                                      # дать ядру войти в цикл


def dma_dump(ocd):
    """Один проход копии внутренней flash: паркуем ядро, затем DMA по кускам flash→SRAM, читаем SRAM."""
    park_cpu(ocd)
    chunk = 1024                                          # 4 КБ за раз
    ocd.write(RCU_AHBENR, ocd.read(RCU_AHBENR, 1)[0] | 1 | 1 << 2)   # подать такт на DMA1 и на SRAM
    words = []
    for off in range(0, FLASH_SIZE, chunk * 4):
        ocd.write(DMA_CH1, 0)                             # выключить канал: иначе адреса и счётчик не примутся
        ocd.write(DMA_CH1 + 8, FLASH + off)               # откуда: flash
        ocd.write(DMA_CH1 + 12, BUF)                      # куда: SRAM
        ocd.write(DMA_CH1 + 4, chunk)                     # сколько слов
        if ocd.read(DMA_CH1 + 4, 1)[0] != chunk:
            raise Error('DMA не настраивается: проверь провода к ESP32 и питание прибора')
        ocd.write(DMA_CH1, DMA_M2M32)                     # пуск: в режиме память→память копирование идёт само
        start = time.time()
        while ocd.read(DMA_CH1 + 4, 1)[0]:                # ждём, пока счётчик слов дойдёт до нуля
            if time.time() - start > 2:
                raise Error(f'DMA завис на {FLASH + off:#010x}')
        ocd.write(DMA_CH1, 0)                             # выключить канал
        ocd.write(DMA1 + 4, 0xF)                          # сбросить флаги канала 1
        words += ocd.read(BUF, chunk)
    data = struct.pack(f'<{len(words)}I', *words)
    stack, entry = struct.unpack_from('<2I', data)        # в начале flash должна быть таблица векторов
    if not RAM <= stack <= RAM + RAM_SIZE or not FLASH <= entry < FLASH + FLASH_SIZE:
        raise Error('в копии нули/мусор вместо flash. Так бывает, если ядро не работало: выключи и включи прибор, '
                    'дождись стокового экрана и повтори, не сбрасывая прибор')
    return data


def dump(ocd, path):
    new_file(path)
    data = dma_dump(ocd)
    if data != dma_dump(ocd):
        raise Error('два чтения не совпали, копия не сохранена. Попробуй --speed 400')
    with open(path, 'wb') as f:
        f.write(data)
    print(f'{path}: {len(data)} байт, CRC32 {zlib.crc32(data):08x}, прочитано дважды')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('out', help='куда сохранить копию внутренней flash, .bin')
    p.add_argument('--esp32', metavar='АДРЕС', required=True, help='ESP32 с wireless-esp8266-dap, IP или имя')
    p.add_argument('--port', type=int, help='подключиться к уже запущенному OpenOCD или эмулятору')
    p.add_argument('--speed', type=int, default=1000, help='частота SWD, кГц')
    a = p.parse_args()
    ocd = None
    try:
        ocd = OpenOcd(a.port or 6666, a.port is None, a.speed, a.esp32)
        dump(ocd, a.out)
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    finally:
        if ocd:
            ocd.close()


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    main()
