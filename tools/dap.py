"""Связь с прибором прямо через ESP32 с нашей прошивкой (esp32/), без OpenOCD.

OpenOCD на каждое обращение к памяти ходит по Wi-Fi несколько раз, а своя прошивка ESP32 умеет прочитать кусок памяти или забрать
весь ответ прибора за один обмен. Команды описаны в esp32/src/dap.hpp, вторая их половина: web/src/dap.ts.
Внутреннюю flash отсюда не трогаем: прошить, снять защиту и сделать копию умеет только OpenOCD.
"""
import socket, struct, time

PORT = 3240
TAR, DRW_WRITE, DRW_READ, CSW, CSW_GROW = 0x05, 0x0D, 0x0F, 0x01, 0x23000012   # доступ к памяти словами, адрес растёт сам
RAM, WORDS = 0x20000000, 2000                                # ответ ESP32 не длиннее 8 КБ
OK, UNSURE, NO_TARGET = 1, 0x80, 7
SPEEDS = (5000, 1900, 1000)                                  # кГц; медленнее для длинных проводов


class Foreign(Exception):
    """На ESP32 не наша прошивка: быстрых команд она не знает."""


class Esp32:
    patience = 10                                            # сколько секунд терпеть стоящие часы прибора

    def __init__(self, host, speed, error, port=PORT):
        """speed: частота SWD в кГц, None = самая высокая, которую держат провода. error: какой ошибкой сообщать."""
        self.host, self.port, self.error, self.s, self.retries = host, port, error, None, 0
        self.speeds, self.lost = (speed,) if speed else SPEEDS, False
        try:
            self.open()
        except BaseException:
            self.close()
            raise

    # --- обмен

    def fail(self, text):
        return self.error(f'отладчик: {text}')

    def open(self):
        """Соединиться и включить SWD. Процессор не останавливается и не сбрасывается."""
        for left in range(4, -1, -1):                        # прошлое соединение ESP32 могла ещё не закрыть
            try:
                self.s = socket.create_connection((self.host, self.port), 5)
                self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                self.s.sendall(b'\x8aelp' + struct.pack('>2I', 0, 1))      # приветствие elaphureLink
                self.exactly(12)
                break
            except OSError as e:
                self.close()
                if not left or not isinstance(e, ConnectionError):
                    raise self.fail(f'ESP32 {self.host} не отвечает ({e}): она в другой сети или занята другой программой')
                time.sleep(1)
        try:                                                 # без конверта: так ответит любая прошивка
            self.s.sendall(b'\x00\x09')
            name = self.exactly(self.exactly(2)[1])
        except OSError as e:
            raise self.fail(f'связь с ESP32 пропала ({e})')
        if not name.startswith(b'open-dsoPro'):
            raise Foreign()
        self.send(struct.pack('<3BI', 0x10, 0x80, 0x80, 20_000))          # отпустить сброс: прошлая программа могла его держать
        for khz in self.speeds:
            try:
                self.start(khz * 1000)
                for _ in range(2 if khz > 2000 else 0):      # выдерживают ли такую частоту провода
                    self.bulk(RAM, WORDS)
                return
            except self.error:
                if khz == self.speeds[-1] or not self.s:
                    raise

    def exactly(self, n):
        out = b''
        while len(out) < n:
            part = self.s.recv(n - len(out))
            if not part:
                raise ConnectionError('соединение закрыто')
            out += part
        return out

    def send(self, *commands):
        """Команды одной отправкой. Возвращает ответ последней; каждая в конверте elaphureLink: там есть длина."""
        try:
            self.s.sendall(b''.join(b'\x88\x01' + struct.pack('>H', len(c)) + c for c in commands))
            return [self.reply(c) for c in commands] if len(commands) > 1 else self.reply(commands[0])
        except OSError as e:                                 # опоздавший ответ достался бы следующей команде, поэтому начнём заново
            self.close()
            raise self.fail(f'связь с ESP32 пропала ({e})')

    def reply(self, command):
        mark, status, size = struct.unpack('>2BH', self.exactly(4))
        data = self.exactly(size)
        if mark != 0x88 or status or data[:1] != command[:1]:
            raise ConnectionError('ответ не на ту команду')
        return data

    def check(self, ack):
        if ack != OK:
            raise self.fail('прибор не отвечает по SWD: выключен, или отошёл провод' if ack == NO_TARGET else f'сбой обмена по SWD, код {ack}')

    def simple(self, command):
        if self.send(command)[1]:
            raise self.fail(f'ESP32 отказалась от команды {command[0]:#x}')

    def register(self, request, value=None):
        r = self.send(bytes([5, 0, 1, request]) + (b'' if value is None else struct.pack('<I', value)))
        self.check(r[2])
        return struct.unpack('<I', r[3:7])[0] if value is None else 0

    def start(self, hz):
        if self.send(b'\x02\x01')[1] != 1:
            raise self.fail('ESP32 не включила SWD')
        self.simple(struct.pack('<BI', 0x11, hz))
        self.simple(struct.pack('<2B2H', 4, 0, 100, 100))    # повторов, пока память занята
        self.simple(b'\x13\x00')
        self.attach()

    def attach(self):
        # Переключение с JTAG на SWD: не меньше 50 единиц, код 0xE79E, снова единицы, затем нули.
        self.simple(bytes([0x12, 136]) + b'\xff' * 7 + b'\x9e\xe7' + b'\xff' * 7 + b'\0')
        self.register(0x02)
        self.register(0x00, 0x1E)                            # сбросить старые ошибки
        self.register(0x08, 0)
        self.register(0x04, 0x50000000)                      # питание отладочной части
        for _ in range(20):
            if self.register(0x06) >> 28 & 0xA == 0xA:
                break
        else:
            raise self.fail('отладочная часть прибора не включилась')
        self.register(CSW, CSW_GROW)
        self.lost = False

    def ready(self):
        """После сбоя режим доступа мог остаться чужим: сначала восстановить связь."""
        if not self.s:
            self.open()
        elif self.lost:
            self.attach()
        self.lost = True                                     # снимет тот, у кого обмен удался

    # --- память прибора

    def bulk(self, addr, count):
        r = self.send(struct.pack('<BIH', 0x80, addr, count))
        self.check(r[1])
        if len(r) != 4 + count * 4:
            raise self.fail('ответ короче, чем нужно')
        return list(struct.unpack_from(f'<{count}I', r, 4))

    def read(self, addr, count):
        out = []
        while len(out) < count:
            for left in (2, 1, 0):                           # повтор чтения ничего не портит
                try:
                    self.ready()
                    out += self.bulk(addr + len(out) * 4, min(WORDS, count - len(out)))
                    self.lost = False
                    break
                except self.error:
                    if not left:
                        raise
                    self.retries += 1
                    time.sleep(0.02)
        return out

    @staticmethod
    def encode(ops):
        body, n = b'', 0
        for addr, values in ops:
            for i, v in enumerate(values):
                if not i or not addr + i * 4 & 0x3FF:        # сам адрес растёт только внутри 1 КБ
                    body += struct.pack('<BI', TAR, addr + i * 4)
                    n += 1
                body += struct.pack('<BI', DRW_WRITE, v)
                n += 1
        if n > 255:
            raise ValueError('столько записей в одну команду не помещается')
        return bytes([5, 0, n]) + body

    def write(self, addr, *values):
        command = self.encode([(addr, values)])
        self.ready()
        r = self.send(command)
        self.check(r[2])
        self.lost = False

    def stream(self, ops, flag, count):
        """Записать ops, затем отдавать куски по count слов, которые прибор выкладывает за словом flag. Забирает их сама ESP32."""
        ask = struct.pack('<BIH', 0x81, flag, count)
        self.ready()
        begun, r = self.send(self.encode(ops), ask)          # вдогонку, не дожидаясь ответа
        self.check(begun[2])
        errors, moved = 0, time.time()
        while True:
            chunks, ack, last = r[1:4]
            if chunks:
                errors, moved = 0, time.time()
            done = chunks and last == 2 and not ack & UNSURE  # забрано всё, даже если потом был сбой
            if done:
                self.lost = ack != OK
            for i in range(chunks):
                yield struct.unpack_from(f'<{count}I', r, 4 + i * count * 4)
            if done:
                return
            if ack != OK:
                errors += 1
                if ack & UNSURE or errors > 20:              # неясно, узнал ли прибор, что кусок забрали
                    self.check(ack & ~UNSURE or 8)
                    raise self.fail('неясно, дошёл ли кусок ответа')
                self.retries += 1
                self.attach()
                self.lost = True
            elif time.time() - moved > 15:
                raise self.error('прибор не ответил')
            r = self.send(ask)

    def run(self, command, limit=0):
        raise self.error(f'«{command}» умеет только OpenOCD')

    def close(self):
        if self.s:
            self.s.close()
        self.s = None
