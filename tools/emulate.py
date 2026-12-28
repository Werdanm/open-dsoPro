#!/usr/bin/env python3
"""Запускает настоящую прошивку платы (firmware.elf) на ПК, в эмуляторе процессора Unicorn.

  pip install unicorn
  pio run -e dsopro
  python tools/emulate.py                     включение, самопроверка, все режимы: дошло ли до конца
  python tools/emulate.py --port 6666         изображает OpenOCD: scope.py --port 6666 info shot=a.png
  python tools/emulate.py --shot a.png        ещё и снимок того, что ушло на ножки экрана

Тесты ядра и симулятор собраны для ПК. Здесь исполняются те самые команды, что лягут на плату: таблица
векторов, запуск, регистры, прерывания. Ловится падение, зависание, обращение мимо памяти.
НЕ проверяется: сколько тактов идут команды, успевает ли DMA, задержки АЦП и всё аналоговое.
"""
import argparse, math, os, random, re, socket, struct, sys, time

from scope import ELF, Elf, Error, write_png

try:
    from unicorn import (Uc, UcError, UC_ERR_FETCH_UNMAPPED, UC_ERR_READ_UNMAPPED, UC_ERR_WRITE_UNMAPPED, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB, UC_HOOK_BLOCK, UC_HOOK_CODE)
    from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR,
                                   UC_ARM_REG_PC, UC_ARM_REG_SP, UC_ARM_REG_XPSR, UC_ARM_REG_PRIMASK, UC_ARM_REG_IPSR, UC_CPU_ARM_CORTEX_M3)
except ImportError:
    sys.exit('нет эмулятора, поставить: pip install unicorn')

FLASH, RAM, RAM_SIZE, PAD = 0x08000000, 0x20000000, 48 * 1024, 0x1FFE0000
HZ = 120_000_000
KEYS = ['acdc', 'up', 'menu', 'run', 'left', 'ok', 'right', 'auto', 'probe', 'down', 'trig', 'half']
KEY_PINS = [7, 6, 5, 2, 4, 3, 31, 24, 28, 27, 26, 25]             # как в hal::keys(): PB, затем PA + 16
FRAME = [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_XPSR]


class Crash(Exception):
    pass


def encode_raw(c):                                                   # как в src/core/adc_code.hpp
    return ((c & 0x80) << 6 | (c & 0x40) << 8 | (c & 0x20) << 10 | (c & 0x10) >> 4 |
            (c & 8) >> 2 | (c & 4) | (c & 2) << 2 | (c & 1) << 5)


class Board:
    """Регистры, которыми пользуется прошивка. Время в тактах идёт примерно: по байтам исполненных команд."""

    def __init__(self, image, spi=None, freq=1000, volts=2.0, bad15=None):
        self.bad15, self.drew = bad15, False
        self.t = 0
        self.regs = {}
        self.pressed = 0
        self.spi = bytearray(spi or b'\xff' * (2 << 20))
        self.cmd, self.answer, self.enabled, self.busy_until = [], 0xFF, False, 0
        self.odr = {'A': 0, 'B': 0, 'C': 0, 'D': 0}
        self.screen, self.lcd_cmd, self.lcd_args, self.win, self.at, self.hi = [0] * 76800, 0, [], [0, 319, 0, 239], [0, 0], None
        self.lcd_on = False
        self.requests, self.done, self.start, self.fast, self.reads = 0, 0, None, False, 0
        self.isr, self.pending, self.next_lap = 0, 0, 1 << 62
        self.freq, self.volts, self.tables = freq, volts, {}
        self.crash, self.handled, self.delay, self.min_sp = None, 0, 0, RAM + RAM_SIZE
        self.unknown = set()
        self.written = set()                                         # тронутые секторы SPI-флеш
        self.epoch, self.failure, self.by_pins = 0, None, 0
        uc = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M3)
        uc.mem_map(FLASH, 0x40000, 5)                                # только чтение и исполнение
        uc.mem_write(FLASH, bytes(image))
        uc.mem_map(RAM, RAM_SIZE)
        uc.mem_write(RAM, b'\xA5' * RAM_SIZE)                        # после включения в памяти мусор, а не нули
        uc.mem_map(PAD, 0x1000, 5)
        uc.mem_write(PAD, b'\xfe\xe7' * 2048)                        # сюда «возвращаются» прерывания
        for base, size in ((0x40000000, 0x24000), (0xE0000000, 0x10000)):
            uc.mmio_map(base, size, lambda u, o, n, b: self.read(b + o), base, lambda u, o, n, v, b: self.write(b + o, v), base)
        uc.hook_add(UC_HOOK_BLOCK, self.block)
        self.sp, self.pc = struct.unpack_from('<2I', image)
        uc.reg_write(UC_ARM_REG_SP, self.sp)

    # --- сигнал на входе: синус freq Гц, volts В амплитуды, предел и ноль учитываются
    def code(self, t):
        a, c = self.odr['A'], self.odr['C']
        lines = [c >> 6 & 1, c >> 7 & 1, a >> 1 & 1, c >> 8 & 1, a >> 2 & 1]
        gain = lines.index(1) if sum(lines) == 1 else 0
        per_code = [0.183, 0.092, 0.038, 0.0185, 0.00425][gain]
        zero = (self.regs.get(0x40007408, 0) - 1310) / 5
        v = self.volts * math.sin(2 * math.pi * self.freq * t / HZ) if self.freq else self.volts
        return max(0, min(255, round(zero + v / per_code)))

    def shorted(self, phase, period):
        """Замкнутый вход: код дрожит между соседними. Данные АЦП меняются через 2...4 такта после фронта,
        а DMA читает на 5 тактов позже запроса: если попал на смену, часть битов уже новая, часть старая."""
        key = ('шум', phase, period, self.regs.get(0x40007408, 0))
        if key not in self.tables:
            rnd, at = random.Random(1), (self.regs.get(0x40007408, 0) - 1310) / 5
            codes = [max(0, min(255, round(at + rnd.uniform(-0.7, 0.7)))) for _ in range(4097)]
            if (phase + 5) % period in (2, 3):
                codes = [a ^ (a ^ b) & rnd.randrange(256) for a, b in zip(codes, codes[1:] + codes[:1])]
            self.tables[key] = struct.pack('<4097H', *map(encode_raw, codes))
        return self.tables[key]

    def clock(self, phase, period):
        """DMA читает порт A, там на PA0 такт АЦП: первую половину периода высокий."""
        if self.bad15 == 'phase' and period == 8:                    # чтение гуляет: такт виден и высоким, и низким
            return struct.pack('<4096H', *(i // 7 & 1 for i in range(4096)))
        return struct.pack('<H', (phase + 5) % period < self.regs.get(0x40000034, 0)) * 4096

    def table(self, period):
        phase = self.regs.get(0x4000003C, 0)
        if self.regs.get(0x40020010) == 0x40010808 and self.chan[0] == 0:
            return self.clock(phase, period)
        if not self.freq and not self.volts and period in (8, 12):
            return self.shorted(phase, period)
        wave = round(HZ / self.freq) if self.freq else 120
        key = (period, self.odr['A'] & 6, self.odr['C'] & 0x1C0, self.regs.get(0x40007408, 0))
        if key not in self.tables:
            n = wave // math.gcd(wave, period)
            step = max(1, n // 2000)                                 # соседние точки синуса почти равны
            codes = [encode_raw(self.code(i // step * step * period)) for i in range(n)]
            self.tables[key] = struct.pack(f'<{n}H', *codes)
        return self.tables[key]

    # --- захват
    def dma(self):
        """Настроенный канал: (номер, период, адрес, размер)."""
        r = self.regs.get
        if r(0x4000000C, 0) & 0x800 and r(0x40020008, 0) & 1:
            return 0, r(0x4000002C, 0) + 1, r(0x40020014, 0), r(0x4002000C, 0)
        if r(0x4000040C, 0) & 0x100 and r(0x40020030, 0) & 1:
            return 2, (r(0x4000002C, 0) + 1) * (r(0x4000042C, 0) + 1), r(0x4002003C, 0), r(0x40020034, 0)
        return None

    def catch_up(self):
        if self.start is None:
            return
        ch, period, to, size = self.chan
        n = (self.t - self.start) // period
        if n <= self.done:
            return
        i = max(self.done, n - size)                                 # более старые уже затёрты
        table = self.table(period)
        while i < n:
            m, k = i % size, i % (len(table) // 2)
            part = min(n - i, size - m, len(table) // 2 - k)
            self.uc.mem_write(to + m * 2, table[k * 2:(k + part) * 2])
            i += part
        if n // size > self.done // size:
            self.isr |= 0xF << (ch * 4) & (3 << (ch * 4))
            self.pending |= 1 << (11 + ch)
        self.done = n
        self.next_lap = self.start + (n // size + 1) * size * period

    def run_timer(self, on):
        self.catch_up()
        r = self.regs
        if on:
            ch = self.dma()
            if ch:
                self.chan, self.start, self.done, self.drew = ch, self.t, 0, False
                if ch[1] < 2 or not ch[3] or not RAM <= ch[2] <= RAM + RAM_SIZE - ch[3] * 2:
                    raise Crash(f'DMA настроен неверно: {ch}')
                self.next_lap = self.t + ch[1] * ch[3]
            elif r.get(0x4000002C) == 5:                             # 20 МГц: порт читает процессор
                self.fast, self.reads, self.phase = True, 0, r.get(0x40000024, 0)
        else:
            if self.start is not None:
                self.last = self.done
                self.left = self.chan[3] - self.done % self.chan[3]
            self.start, self.fast, self.next_lap = None, False, 1 << 62

    # --- регистры
    def read(self, a):
        self.t += 2
        r = self.regs
        if a == 0xE0001004:                                          # счётчик тактов
            if self.delay:
                self.delay -= 1
                if not self.delay:
                    self.t += self.jump
            return (self.t - self.epoch) & 0xFFFFFFFF
        if a in (0x40010808, 0x40011008, 0x40010C08):
            if self.fast:
                self.t += 4                                          # всего 6 на выборку
                self.reads += 1
                count = self.phase + 3 + self.reads * 6
                if a == 0x40010808:
                    return int(count % 6 < 3)                        # свой же такт на PA0
            if a == 0x40011008:
                return encode_raw(self.code(self.t)) | self.odr['C'] & 0x1FD0
            port = 16 if a == 0x40010808 else 0
            v = 0xFFFF
            for i, pin in enumerate(KEY_PINS):
                if self.pressed >> i & 1 and pin >= port and pin < port + 16:
                    v &= ~(1 << (pin - port))
            return v
        if a == 0x40013008:
            return 3                                                 # SPI всегда готов
        if a == 0x4001300C:
            return self.answer
        if a in (0x4002000C, 0x40020034):
            self.catch_up()
            if self.start is not None:
                return self.chan[3] - self.done % self.chan[3]
            return getattr(self, 'left', r.get(a, 0))
        if a == 0x40020000:
            self.catch_up()
            return self.isr
        if a == 0x40000824:
            self.catch_up()
            n = self.done if self.start is not None else getattr(self, 'last', 0)
            # Короткая проверка момента чтения проходит, длинная нет.
            lost = (self.bad15 == 'dma' or self.bad15 == 'draw' and self.drew) and self.chan[1] == 8 and n > 10_000
            return n + lost & 0xFFFF
        if a == 0x40021000:
            v = r.get(a, 0x83)
            return v | (v & 0x01010000) << 1
        if a == 0x40021004:
            v = r.get(a, 0)
            return v | (v & 3) << 2
        if a == 0x40012800:
            return 2
        if a == 0xE000101C:
            return self.pc & ~1
        if a == 0x4001284C:
            return 2300                                              # батарея около 60%
        if a not in r and not 0x40010000 <= a < 0x40011800 and a not in (0x40021014, 0x40021018, 0x4002101C, 0xE000EDFC, 0xE0001000):
            self.unknown.add(a)
        return r.get(a, 0)

    def write(self, a, v):
        self.t += 2
        r = self.regs
        port = {0x40010800: 'A', 0x40010C00: 'B', 0x40011000: 'C', 0x40011400: 'D'}.get(a & ~0x3FF)
        if port:
            off = a & 0x3FF
            old = self.odr[port]
            if off == 0x10:
                new = (old & ~(v >> 16)) | (v & 0xFFFF)
            elif off == 0x14:
                new = old & ~v
            elif off == 0x0C:
                new = v & 0xFFFF
            else:
                r[a] = v
                return
            self.odr[port] = new
            if port == 'D' and new & 4 and not old & 4:
                self.strobe()
            elif port == 'C':
                if old & 0x10 and not new & 0x10:
                    self.cmd = []
                elif new & 0x10 and not old & 0x10:
                    self.spi_end()
                if not new & 0x800:
                    self.lcd_on = False                              # сброс экрана
            return
        if a == 0x4001300C:
            self.answer = self.spi_byte(v & 0xFF)
        elif a == 0x40000000:
            r[a] = v
            self.run_timer(v & 1)
        elif a == 0x40020004:
            self.catch_up()
            self.isr &= ~v
        elif a == 0xE0001004:
            self.epoch = self.t - v
        elif a == 0x40012808:
            r[a] = v & ~0xC
        elif a == 0xE000E280:
            self.pending &= ~v
        elif a == 0xE000ED0C and v & 4:
            raise Crash('прошивка попросила перезапуск')
        else:
            r[a] = v

    # --- экран ST7789, как его видят ножки
    def strobe(self):
        if self.odr['C'] & 0x400:
            return
        self.drew = True
        b = self.odr['B'] >> 8
        if not self.odr['C'] & 0x1000:
            self.lcd_cmd, self.lcd_args, self.hi = b, [], None
            if b == 0x29:
                self.lcd_on = True
            if b == 0x2C:
                self.at = [self.win[0], self.win[2]]
            return
        if self.lcd_cmd == 0x2C:
            if self.hi is None:
                self.hi = b
                return
            x, y = self.at
            if x < 320 and y < 240:
                self.screen[y * 320 + x] = self.hi << 8 | b
                self.by_pins += 1
            else:
                raise Crash(f'точка мимо экрана: {x}, {y}')
            self.hi = None
            x += 1
            if x > self.win[1]:
                x, y = self.win[0], y + 1
                if y > self.win[3]:
                    y = self.win[2]
            self.at = [x, y]
        elif self.lcd_cmd in (0x2A, 0x2B):
            self.lcd_args.append(b)
            if len(self.lcd_args) == 4:
                i = 0 if self.lcd_cmd == 0x2A else 2
                self.win[i:i + 2] = struct.unpack('>2H', bytes(self.lcd_args))

    # --- SPI-флеш W25Q16
    def spi_byte(self, v):
        c = self.cmd
        c.append(v)
        op, n = c[0], len(c) - 1
        if self.odr['C'] & 0x10 or not n:
            return 0xFF
        busy = self.t < self.busy_until
        if op == 0x05:
            return int(busy)
        if busy:
            raise Crash(f'команда {op:#x} во время записи SPI-флеш')
        if op == 0x9F:
            return (0xEF, 0x40, len(self.spi).bit_length() - 1)[n - 1] if n < 4 else 0xFF
        if op == 0x03 and n > 3:
            return self.spi[((c[1] << 16 | c[2] << 8 | c[3]) + n - 4) % len(self.spi)]
        return 0xFF

    def spi_end(self):
        c, self.cmd = self.cmd, []
        if not c:
            return
        if c[0] == 0x06:
            self.enabled = True
        elif c[0] in (0x20, 0x02):
            if not self.enabled or len(c) < 4:
                raise Crash('запись SPI-флеш без разрешения или без адреса')
            self.enabled = False
            at = (c[1] << 16 | c[2] << 8 | c[3]) % len(self.spi)
            self.written.add(at >> 12)
            if c[0] == 0x20:
                self.spi[at & ~0xFFF:(at & ~0xFFF) + 4096] = b'\xff' * 4096
                self.busy_until = self.t + 45 * HZ // 1000
            else:
                for i, b in enumerate(c[4:]):
                    self.spi[at & ~0xFF | (at + i) & 0xFF] &= b
                self.busy_until = self.t + HZ // 2000

    # --- процессор
    def block(self, uc, address, size, _):
        if not self.fast:
            self.t += size >> 1
            if self.bad15 == 'find' and self.start is not None and self.chan[1] == 8:
                self.t += size >> 1                                  # команды идут вдвое дольше
        if self.t >= self.next_lap:
            self.catch_up()
        if self.pending or self.t >= self.until:
            uc.emu_stop()

    def fast_delay(self, address):
        """Пустое ожидание board::delayUs не исполняем миллионы раз, а сразу переводим часы."""
        def skip(uc, a, size, _):
            self.jump, self.delay = uc.reg_read(UC_ARM_REG_R0) * (HZ // 1_000_000), 2
        self.uc.hook_add(UC_HOOK_CODE, skip, begin=address, end=address)

    def quick_draw(self, blit, fill, tap, mirroring):
        """Первые полтора экрана идут по ножкам, как на плате. Дальше точки переносим сразу: это в сотни раз быстрее."""
        def draw(uc, a, size, _):
            if self.by_pins < 115_000 or uc.mem_read(tap, 4) != b'\0\0\0\0' or uc.mem_read(mirroring, 1) != b'\0':
                return
            x, y, w, h = (struct.unpack('<i', struct.pack('<I', uc.reg_read(r)))[0] for r in FRAME[:4])
            last = struct.unpack('<I', uc.mem_read(uc.reg_read(UC_ARM_REG_SP), 4))[0]
            if w <= 0 or h <= 0 or x < 0 or y < 0 or x + w > 320 or y + h > 240:
                raise_later(f'рисование мимо экрана: {x}, {y}, {w}, {h}')
                return
            px = struct.unpack(f'<{w * h}H', uc.mem_read(last, w * h * 2)) if a == blit else (last & 0xFFFF,) * (w * h)
            for i in range(h):
                self.screen[(y + i) * 320 + x:(y + i) * 320 + x + w] = px[i * w:i * w + w]
            self.t += w * h * 20
            self.drew = True
            uc.reg_write(UC_ARM_REG_PC, uc.reg_read(UC_ARM_REG_LR))

        def raise_later(text):
            self.failure = text
            self.uc.emu_stop()
        for a in (blit, fill):
            self.uc.hook_add(UC_HOOK_CODE, draw, begin=a, end=a)

    def interrupt(self, number, fault=False):
        """Вход в прерывание: кадр в стек, обработчик, возврат. Кадр такой же, как кладёт процессор."""
        uc = self.uc
        saved = [uc.reg_read(r) for r in FRAME]
        sp = uc.reg_read(UC_ARM_REG_SP)
        saved[6] = self.pc & ~1
        low = (sp - 32) & ~7
        self.uc.mem_write(low, struct.pack('<8I', *saved))
        uc.reg_write(UC_ARM_REG_XPSR, saved[7] & ~0x0600FC00)        # прервали посреди IT-блока: обработчик выполняется без условий
        uc.reg_write(UC_ARM_REG_SP, low)
        uc.reg_write(UC_ARM_REG_LR, 0xFFFFFFF9 if fault else PAD | 1)
        handler = struct.unpack('<I', uc.mem_read(FLASH + number * 4, 4))[0]
        if fault:
            uc.reg_write(UC_ARM_REG_IPSR, number)
            self.pc = handler
            return
        self.min_sp = min(self.min_sp, low)
        until, self.until = self.until, 1 << 62
        pc = handler
        while True:                                                  # второе прерывание ждёт конца первого
            uc.emu_start(pc | 1, PAD)
            pc = uc.reg_read(UC_ARM_REG_PC)
            if pc & ~1 == PAD:
                break
        self.until = until
        uc.reg_write(UC_ARM_REG_SP, sp)
        for reg, v in zip(FRAME, saved):
            if reg not in (UC_ARM_REG_PC, UC_ARM_REG_XPSR):
                uc.reg_write(reg, v)
        uc.reg_write(UC_ARM_REG_XPSR, saved[7])
        self.handled += 1

    def run(self, cycles):
        self.until = self.t + cycles
        while self.t < self.until:
            if self.pending and not self.uc.reg_read(UC_ARM_REG_PRIMASK) & 1:
                bit = self.pending & -self.pending
                self.pending &= ~bit
                if self.regs.get(0xE000E100, 0) & bit:
                    self.interrupt(16 + bit.bit_length() - 1)
                continue
            waiting, self.pending = self.pending, 0                  # запрещены: пусть код дойдёт до разрешения
            try:
                self.uc.emu_start(self.pc | 1, 0, count=2000 if waiting else 0)
            except UcError as e:
                self.pc = self.uc.reg_read(UC_ARM_REG_PC)
                if self.crash:
                    raise Crash(f'второй сбой подряд: {e}')
                self.crash = (self.pc, str(e))
                self.regs[0xE000ED28] = {UC_ERR_FETCH_UNMAPPED: 0x100, UC_ERR_READ_UNMAPPED: 0x200,
                                         UC_ERR_WRITE_UNMAPPED: 0x400}.get(e.errno, 0x10000)
                self.regs[0xE000ED2C] = 1 << 30
                self.interrupt(3, fault=True)
                self.until = min(self.until, self.t + HZ // 1000)
            else:
                self.pc = self.uc.reg_read(UC_ARM_REG_PC)
            self.pending |= waiting
            if self.failure:
                raise Crash(self.failure)


class Session:
    def __init__(self, path, stock=None, locked=False, **kw):
        self.elf, self.kw, self.locked = Elf(path), kw, locked
        self.rom = bytearray((stock or self.elf.image).ljust(0x40000, b'\xff'))
        self.reset()

    def reset(self):
        if hasattr(self, 'b'):
            self.kw['spi'] = self.b.spi
        self.b = Board(self.rom, **self.kw)
        self.b.regs[0x4002201C] = 2 if self.locked else 0            # защита от чтения
        if self.rom[:len(self.elf.image)] != self.elf.image:         # не наша прошивка: адреса функций неизвестны
            return
        delay = next((v for n, v in self.elf.symbols.items() if 'delayUs' in n), None)
        if delay:
            self.b.fast_delay(delay & ~1)
        names = ('_ZN3hal4blitEiiiiPKt', '_ZN3hal4fillEiiiit', '_ZN3hal3tapE', '_ZN6remote9mirroringE')
        if all(n in self.elf.symbols for n in names):
            at = [self.elf.symbols[n] for n in names]
            self.b.quick_draw(at[0] & ~1, at[1] & ~1, at[2], at[3])

    def run(self, ms):
        b = self.b
        for _ in range(max(1, int(ms))):
            b.run(HZ // 1000)
            if b.crash:
                raise Crash(f'{b.crash[1]}, место {self.elf.name(b.crash[0])}')
            if b.pc & ~1 == self.elf.symbols.get('faultHandler', 0) & ~1:
                raise Crash('прошивка попала в обработчик сбоя')

    def key(self, name, long=False):
        self.b.pressed = 1 << KEYS.index(name)
        self.run(750 if long else 60)
        self.b.pressed = 0
        self.run(60)


def serve(s, port):
    """Команды OpenOCD, которыми пользуется scope.py. Прибор тем временем работает."""
    listener = socket.create_server(('127.0.0.1', port))
    listener.settimeout(60)
    client, _ = listener.accept()
    client.setblocking(False)
    data, halted, used = b'', False, False
    while True:
        b = s.b
        try:
            try:
                part = client.recv(65536)
            except ConnectionResetError:
                part = b''
            if not part and used:
                return
            if not part:                                             # scope.py бросает попытку через секунду, а порт мог открыться
                client.close()                                       # как раз в этот миг: ждём следующую, а не выходим
                client, _ = listener.accept()
                client.setblocking(False)
                continue
            data, used = data + part, True
        except BlockingIOError:
            pass
        while b'\x1a' in data:
            line, _, data = data.partition(b'\x1a')
            command = re.search(r'catch \{(.*)\} r\]', line.decode(), re.S)[1]
            m = re.fullmatch(r'(\w+) (0x[0-9a-f]+) 32 (.*)', command, re.S)
            image = re.fullmatch(r'flash write_image erase \{(.*)\} 0x8000000 bin', command)
            try:
                if command in ('halt', 'reset halt', 'reset run') or image and halted:
                    if image:
                        new = open(image[1], 'rb').read()
                        end = -(-len(new) // 2048) * 2048            # стирается страницами
                        s.rom[:end] = new.ljust(end, b'\xff')
                    if image or command != 'halt':
                        s.reset()
                        b = s.b
                    halted = command != 'reset run'
                    client.sendall(b'0 \x1a')
                    continue
                if halted and 'stm32f1x unlock 0' in command:
                    s.rom[:], s.locked = b'\xff' * len(s.rom), False
                    client.sendall(b'0 \x1a')
                    continue
                if halted and 'resume' in command:                   # программа, загруженная отладчиком в RAM
                    for i, v in re.findall(r'reg r(\d) (\w+)', command):
                        b.uc.reg_write((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2)[int(i)], int(v, 0))
                    at = int(re.search(r'resume (\w+)', command)[1], 0)
                    end = at + bytes(b.uc.mem_read(at, 256)).index(b'\x00\xbe')
                    b.until = 1 << 62
                    b.uc.emu_start(at | 1, end)
                    client.sendall(b'0 \x1a')
                    continue
                at = int(m[2], 16)
                if s.locked and at < FLASH + len(s.rom):
                    raise TypeError('flash защищена от чтения')
                if m[1] == 'read_memory':
                    n = int(m[3])
                    if at >= 0x40000000:
                        out = '0 ' + ' '.join(hex(b.read(at + i * 4)) for i in range(n))
                    else:
                        out = '0 ' + ' '.join(map(hex, struct.unpack(f'<{n}I', b.uc.mem_read(at, n * 4))))
                else:
                    words = [int(x, 0) & 0xFFFFFFFF for x in m[3].strip('{}').split()]
                    if at >= 0x40000000:
                        b.write(at, words[0])
                    else:
                        b.uc.mem_write(at, struct.pack(f'<{len(words)}I', *words))
                    out = '0 '
            except (TypeError, UcError) as e:
                out = f'1 {e}'
            client.setblocking(True)
            client.sendall(out.encode() + b'\x1a')
            client.setblocking(False)
        if halted:
            time.sleep(0.002)
        else:
            try:
                b.run(HZ // 2000)
            except Crash as e:                                       # настоящий процессор тоже встал бы, а отладчик работает
                print(f'процессор встал: {e}', flush=True)
                halted = True


def smoke(s, part):
    """Включение и проход по режимам. Любое падение или зависание прерывает."""
    b = s.b
    step = lambda text: print(f'  {b.t / HZ:6.2f} с  {text}', flush=True)
    if part != 'save':
        modes(s, b, step)
    if part != 'modes':
        save(s, b, step)


def modes(s, b, step):
    b.pressed = 1 << KEYS.index('ok')                                # с этой кнопкой открывается самопроверка
    s.run(2500)
    if not b.lcd_on:
        raise Crash('экран не включён')
    step(f'включился с MODE/OK, прерываний {b.handled}')
    b.pressed = 0
    s.run(200)
    s.key('ok')
    s.run(500)
    if len(set(b.screen)) < 5:
        raise Crash('экран пуст')
    step('самопроверка пройдена, идёт захват')
    for key, times in (('left', 12), ('right', 8), ('trig', 3), ('up', 3), ('auto', 1), ('acdc', 2), ('probe', 2), ('half', 1)):
        for _ in range(times):
            s.key(key)
        step(f'{key} × {times}')


def save(s, b, step):
    if b.t < HZ:
        s.run(1300)
        s.key('left')                                                # есть что записать в настройки
    s.run(2100)                                                      # через 2 с сами пишутся настройки
    s.key('run')
    s.key('probe', long=True)                                        # меню сохранения
    s.key('ok')
    s.run(400)
    if 0x136 not in b.written or 0 not in b.written:
        raise Crash(f'настройки или файл не записаны: {b.written}')
    step('настройки и файл записаны')
    s.key('menu')
    s.key('down')
    s.key('ok')
    s.run(300)
    step('меню')
    foreign = [x for x in b.written if x >= 300 and x not in (0x136, 0x13B)]
    if foreign:
        raise Crash(f'запись в чужие секторы SPI-флеш: {foreign}')


def upset(s, how):
    """Нарочно испортить память работающего прибора, чтобы увидеть отчёт о сбое."""
    s.b.pressed = 0
    s.run(1500)
    at = s.elf.symbols
    if how == 'jump':                                                # вызов функции по испорченному указателю
        s.b.uc.mem_write(at['_ZN3hal3tapE'], struct.pack('<I', 0x12345679))
    else:                                                            # стек дошёл до переменных
        s.b.uc.mem_write(at['_ebss'], b'\0' * 4)
    try:
        s.run(300)
    except Crash:
        pass
    s.b.run(HZ // 20)                                                # даём отчёту нарисоваться


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('elf', nargs='?', default=ELF)
    p.add_argument('--port', type=int, help='изображать OpenOCD на этом порту')
    p.add_argument('--spi', help='копия SPI-флеш прибора вместо чистой микросхемы')
    p.add_argument('--shot', help='снимок экрана в конце')
    p.add_argument('--freq', type=float, default=1000, help='синус на входе, Гц; 0 = постоянное напряжение')
    p.add_argument('--volts', type=float, default=2, help='его амплитуда; --freq 0 --volts 0 = вход замкнут')
    p.add_argument('--flash', help='что прошито вначале, например сток: .bin на 256 КБ')
    p.add_argument('--locked', action='store_true', help='внутренняя flash защищена от чтения, как у стока')
    p.add_argument('--part', choices=['modes', 'save'], help='половина прохода: режимы или запись во флеш')
    p.add_argument('--upset', choices=['jump', 'stack'], help='устроить сбой после включения')
    p.add_argument('--bad15', choices=['phase', 'dma', 'draw', 'find'],
                   help='на 15 млн/с: гуляет момент чтения, DMA теряет выборки всегда или только при рисовании, не успевает поиск')
    a = p.parse_args()
    load = lambda path: open(path, 'rb').read() if path else None
    try:
        s = Session(a.elf, stock=load(a.flash), locked=a.locked, spi=load(a.spi), freq=a.freq, volts=a.volts, bad15=a.bad15)
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    began = time.time()
    try:
        if a.upset:
            upset(s, a.upset)
        if a.port:
            serve(s, a.port)
        elif not a.upset:
            smoke(s, a.part)
    except Crash as e:
        if a.shot:
            write_png(a.shot, s.b.screen)
        sys.exit(f'СБОЙ на {s.b.t / HZ:.3f} с: {e}')
    if a.shot:
        write_png(a.shot, s.b.screen)
    if s.b.unknown:
        print('  регистры, которых эмулятор не знает:', ' '.join(map(hex, sorted(s.b.unknown))))
    print(f'ok   emulate.py: {s.b.t / HZ:.1f} с работы прибора за {time.time() - began:.0f} с')


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    main()
