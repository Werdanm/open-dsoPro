#!/usr/bin/env python3
"""Сигналы для показа прибора на видео: одна сцена, одна функция. Выдаёт их ESP32 DevKit с прошивкой tools/generator.

  pio run -d tools/generator -t upload --upload-port COM7      один раз прошить генератор, нужна восьмая версия
  python tools/demo.py                                         плата найдётся сама: на USB, а если там нет, по Wi-Fi
  python tools/demo.py --gen wifi                              сразу по Wi-Fi, сеть задаёт tools/generator_wifi.py
  python tools/demo.py --gen COM7 3                            сразу с третьей сцены
  python tools/demo.py --list                                  только список, плата не нужна

↑ ↓ выбрать параметр, ← → изменить крупно, A D мелко, R вернуть как было.
Пробел следующая сцена, Backspace предыдущая, номер и Enter перейти, Enter выдать заново, Q выход.
Провода те же, что у bench.py: щуп X1 на GPIO25 (D25), его земля на GND той же платы.
Настройки прибора скрипт не трогает: их крутят руками в кадре. Нужны Windows и pyserial (pip install pyserial).
"""
import argparse, base64, math, os, random, shutil, sys, textwrap
from dataclasses import dataclass, field

from bench import GEN_HELP, open_generator
from scope import Error
from signals import find_generator

TABLE = 4096                                                         # байт в таблице генератора, gen::kSamples
RATE_MIN, RATE_MAX = 20_000, 640_000                                 # скорость ЦАП, те же границы в command.hpp
PER_CARRIER, PER_PEAK = 20, 16                                       # точек на период несущей: в среднем и на самой высокой частоте ЧМ
DAC_LOW, DAC_SPAN = 80, 3100                                         # милливольты: ноль и ход ЦАП, как в симуляторе
CHUNK = 384                                                          # байт в одной команде data


class Unable(Exception):
    """Генератор такого не выдаст. Текст показываем, прежнее значение остаётся."""


# --- формы: x место в периоде 0...1, ответ -1...1

def ecg(x):
    def bump(at, width):
        return math.exp(-((x - at) / width) ** 2)
    v = 0.2 + 0.12 * bump(.2, .03) - 0.1 * bump(.36, .008) + 0.8 * bump(.39, .01) - 0.18 * bump(.42, .009) + 0.22 * bump(.65, .05)
    return 2 * v - 1


def ring(x):
    t = x % 0.5
    v = 0.3 * math.exp(-t * 40) * math.cos(math.tau * 64 * t)
    return 0.6 - 2 * v if x < 0.5 else 2 * v - 0.6


SHAPES = {
    'синус': lambda x, duty: math.sin(math.tau * x),
    'треугольник': lambda x, duty: 1 - 4 * abs((x + 0.25) % 1 - 0.5),
    'пила': lambda x, duty: 2 * x - 1,
    'меандр': lambda x, duty: 1 if x < duty else -1,
    'лестница': lambda x, duty: 2 * math.floor(x * 8) / 7 - 1,
    'звон': lambda x, duty: ring(x),
    'кардиограмма': lambda x, duty: ecg(x),
}
CARRIERS = ('синус', 'треугольник', 'пила', 'меандр')
FINE_DETAIL = {'звон': 512, 'кардиограмма': 512}                     # меньше точек на период: подробности пропадут


def shape(name, x, duty=0.5):
    return SHAPES[name](x % 1, duty)


# --- параметры

def number(v, unit):
    return f'{v:.4g} {unit}'.replace('.', ',')


def hertz(v):
    return number(v / 1e6, 'МГц') if v >= 1e6 else number(v / 1e3, 'кГц') if v >= 1000 else number(v, 'Гц')


def volts(v):
    return f'{v / 1000:.2f} В'.replace('.', ',')


def percent(v):
    return f'{v / 10:g}%'.replace('.', ',')


def nanos(v):
    return number(v / 1e6, 'мс') if v >= 1e6 else number(v / 1e3, 'мкс') if v >= 1000 else f'{v} нс'


def plain(v):
    return str(v)


@dataclass
class Param:
    key: str
    label: str
    start: object
    options: tuple = ()                                              # список значений; пусто: число от low до high
    low: int = 0
    high: int = 0
    text: object = plain
    steps: tuple = ()                                                # крупный и мелкий шаг; пусто: меняется первая или вторая цифра
    grid: int = 1                                                    # мельче генератор не умеет
    off: object = None                                               # функция от значений: почему параметр сейчас не действует, или ''

    def turned(self, v, up, small):
        if self.options:
            return self.options[(self.options.index(v) + (1 if up else -1)) % len(self.options)]
        if self.steps:
            unit = self.steps[small]
        else:
            unit = 10 ** (len(str(v if up else max(v - 1, 1))) - 1)
            unit = max(unit // 10 if small else unit, self.grid)
        v = (v // unit + 1) * unit if up else (v - 1) // unit * unit
        return min(max(v, self.low), self.high)


def freq(key, label, start, low, high):
    return Param(key, label, start, low=low, high=high, text=hertz)


def span(key, label, start, low, high):
    return Param(key, label, start, low=low, high=high, text=nanos, grid=100)


AMPLITUDE = Param('amp', 'размах', 3000, low=100, high=DAC_SPAN, text=volts, steps=(200, 50))
CENTER = Param('mid', 'середина', DAC_LOW + DAC_SPAN // 2, low=100, high=3150, text=volts, steps=(200, 50))
NOISE = Param('noise', 'шум', 0, low=0, high=1000, text=volts, steps=(100, 20))
DUTY = Param('duty', 'заполнение', 500, low=20, high=980, text=percent, steps=(50, 10))
FIXED = Param('fixed', 'размах', 3300, text=volts, off=lambda v: 'всегда 0 и 3,3 В: цифровой вывод')


@dataclass
class Output:
    command: str
    table: bytes = b''
    note: str = ''


# --- как из параметров получается сигнал

def quantized(points, v):
    """Точки -1...1 в байты ЦАП. Не помещается: отказываемся, а не срезаем верхушки молча."""
    amp, mid, noise = v['amp'], v['mid'], v.get('noise', 0)
    half = (amp + noise) / 2
    if mid - half < DAC_LOW - 1 or mid + half > DAC_LOW + DAC_SPAN + 1:
        raise Unable(f'не помещается в {volts(DAC_LOW)}...{volts(DAC_LOW + DAC_SPAN)}: уменьшить размах или шум, сдвинуть середину')
    rnd = random.Random(1)
    out = bytearray()
    for p in points:
        mv = mid + p * amp / 2 + (rnd.random() - 0.5) * noise
        out.append(min(max(round((mv - DAC_LOW) * 255 / DAC_SPAN), 0), 255))
    return bytes(out)


def sampled(at, count, over=4):
    """Среднее за время каждой точки: фронт, попавший между точками, не прыгает на целую точку от периода к периоду."""
    return [sum(at((i + (j + 0.5) / over) / count) for j in range(over)) / over for i in range(count)]


def wave(v):
    hz, size = v['hz'], TABLE
    while hz * size > RATE_MAX:
        size //= 2
    if size < FINE_DETAIL.get(v['shape'], 0):
        raise Unable(f'{v["shape"]}: выше {hertz(RATE_MAX // FINE_DETAIL[v["shape"]])} мелкие детали пропадут')
    points = sampled(lambda x: shape(v['shape'], x, v['duty'] / 1000), size)
    if v['noise']:                                                   # шум в каждом периоде свой, иначе усреднение его не уберёт
        points *= TABLE // size
    return Output(f'table {hz * size} {len(points)}', quantized(points, v), f'{size} точек на период')


def grid(fc, fm, peak):
    """Таблица крутится по кругу, поэтому в ней целое число периодов и несущей, и модуляции.
    Ответ: периодов несущей, периодов модуляции, скорость ЦАП."""
    if fm * 2 > fc:
        raise Unable('модуляция должна быть хотя бы вдвое медленнее несущей')
    best = None
    for m in range(1, TABLE):
        base = fm / m                                                # столько раз в секунду повторяется вся таблица
        rate = round(base * TABLE)
        if rate < RATE_MIN:
            break
        k = round(fc / base)
        if rate > RATE_MAX or k * PER_CARRIER > TABLE or peak / base * PER_PEAK > TABLE:
            continue
        rank = (round(abs(k * base - fc) / fc, 3), k)                # сначала точнее, потом больше точек на период
        if best is None or rank < best[0]:
            best = rank, k, m, rate
    if not best:
        raise Unable(f'на такое не хватает точек: несущая до {TABLE // PER_CARRIER} раз быстрее модуляции, '
                     f'а у ЧМ наибольшая частота до {TABLE // PER_PEAK} раз и до {hertz(RATE_MAX // PER_PEAK)}')
    return best[1:]


def described(k, m, rate):
    return f'несущая {hertz(k * rate / TABLE)}, модуляция {hertz(m * rate / TABLE)}, {TABLE / k:.0f} точек на период'


def am(v):
    k, m, rate = grid(v['fc'], v['fm'], 0)
    depth = v['depth'] / 1000

    def at(x):
        loud = 1 - depth * (1 - shape(v['mod'], x * m)) / 2
        return loud * shape(v['shape'], x * k)
    return Output(f'table {rate} {TABLE}', quantized(sampled(at, TABLE), v), described(k, m, rate))


def fm(v):
    if v['dev'] > v['fc'] * 0.8:
        raise Unable('размах частоты не больше 80% несущей')
    k, m, rate = grid(v['fc'], v['fm'], v['fc'] + v['dev'])
    over = 4
    n = TABLE * over
    # Частота в каждый миг своя, фаза её накапливает. Среднее вычитаем, чтобы конец таблицы сошёлся с началом.
    push = [shape(v['mod'], (i + 0.5) * m / n) for i in range(n)]
    mean = sum(push) / n
    swing = v['dev'] * TABLE / rate                                  # на столько периодов за таблицу уходит частота
    phase, fine = 0.0, []
    for p in push:
        step = (k + swing * (p - mean)) / n
        fine.append(shape(v['shape'], phase + step / 2))
        phase += step
    points = [sum(fine[i:i + over]) / over for i in range(0, n, over)]
    low, high = v['fc'] - v['dev'], v['fc'] + v['dev']
    return Output(f'table {rate} {TABLE}', quantized(points, v), f'{described(k, m, rate)}, гуляет {hertz(low)}...{hertz(high)}')


def burst(v):
    k, m, rate = grid(v['fc'], v['rep'], 0)
    each = k / m
    if v['count'] >= each:
        raise Unable('пачка длиннее своего периода: тишины не останется')

    def at(x):
        n = x * m % 1 * each
        return shape(v['shape'], n) if n < v['count'] else 0
    base = rate / TABLE
    return Output(f'table {rate} {TABLE}', quantized(sampled(at, TABLE), v),
                  f'пачка {nanos(round(v["count"] / (k * base) * 1e9))}, повтор {nanos(round(1e9 / (m * base)))}')


def square(v):
    return Output(f'square {v["hz"]} {v["duty"]}')


def train(v):
    for key in ('width', 'odd'):
        if v['period'] - v[key] < 100:
            raise Unable('импульс должен быть короче периода')
    n, period = v['every'], v['period']
    return Output(f'train {n - 1}x{v["width"]}/{period - v["width"]} 1x{v["odd"]}/{period - v["odd"]}',
                  note=f'особый импульс раз в {nanos(n * period)}')


def pulses(v):
    period = v['period'] // 1000
    if period < 100 + v['width'] // 1000:
        raise Unable('период должен быть длиннее импульса хотя бы на 100 мкс')
    return Output(f'pulses {v["width"]} {period} 0 0 0')


def single(v):
    return Output(f'pulses {v["width"]} 100000 1 0 0', note='импульс выйдет через 0,1 с после Enter')


def uart(v):
    bits = []
    for byte in v['text'].encode():
        bits += [0] + [byte >> i & 1 for i in range(8)] + [1]        # стартовый бит, младший бит первый, стоповый
    runs = []
    for b in bits:
        if runs and runs[-1][0] == b:
            runs[-1][1] += 1
        else:
            runs.append([b, 1])
    runs.pop()                                                       # последний стоповый сливается с тишиной
    ns = [2_000_000] + [round(n * 1e7 / v['baud']) * 100 for _, n in runs]
    return Output('train ' + ' '.join(f'1x{h}/{low}' for h, low in zip(ns[::2], ns[1::2])),
                  note=f'бит {nanos(round(1e9 / v["baud"]))}, коды ' + ' '.join(f'0x{b:02X}' for b in v['text'].encode()))


def shaped(options=CARRIERS, label='несущая'):
    return Param('shape', label, options[0], options)


KINDS = {
    'wave': ('Обычный сигнал, ЦАП', wave, (
        shaped(tuple(SHAPES), 'форма'), freq('hz', 'частота', 1000, 5, 20_000), AMPLITUDE, CENTER,
        Param('duty', 'заполнение', 500, low=20, high=980, text=percent, steps=(50, 10),
              off=lambda v: '' if v['shape'] == 'меандр' else 'бывает только у меандра'), NOISE)),
    'am': ('АМ: меняется громкость', am, (
        shaped(), freq('fc', 'частота несущей', 16_000, 100, 20_000), Param('mod', 'модуляция', 'синус', CARRIERS),
        freq('fm', 'частота модуляции', 100, 5, 5000), Param('depth', 'глубина', 900, low=0, high=1000, text=percent, steps=(100, 10)),
        AMPLITUDE, CENTER, NOISE)),
    'fm': ('ЧМ: гуляет частота', fm, (
        shaped(), freq('fc', 'частота несущей', 9600, 100, 20_000), Param('mod', 'модуляция', 'синус', CARRIERS),
        freq('fm', 'частота модуляции', 150, 5, 5000), freq('dev', 'размах частоты ±', 1900, 0, 16_000), AMPLITUDE, CENTER, NOISE)),
    'burst': ('Пачки с паузой', burst, (
        shaped(), freq('fc', 'частота в пачке', 6400, 100, 20_000), Param('count', 'периодов в пачке', 8, low=1, high=100, steps=(1, 1)),
        freq('rep', 'пачек в секунду', 100, 5, 2000), AMPLITUDE, CENTER)),
    'square': ('Быстрый меандр, цифровой вывод', square, (freq('hz', 'частота', 1_000_000, 10, 10_000_000), DUTY, FIXED)),
    'train': ('Импульсы, один из них особый', train, (
        span('width', 'ширина обычных', 5000, 100, 1_000_000), span('odd', 'ширина особого', 500, 100, 1_000_000),
        span('period', 'период', 10_000, 1000, 2_000_000), Param('every', 'особый каждый', 500, low=2, high=500, text='{}-й'.format), FIXED)),
    'pulses': ('Редкие импульсы', pulses, (
        span('width', 'ширина', 1000, 100, 1_000_000),
        Param('period', 'период', 30_000_000, low=200_000, high=1_000_000_000, text=nanos, grid=1000), FIXED)),
    'single': ('Один импульс по Enter', single, (span('width', 'ширина', 5000, 100, 1_000_000), FIXED)),
    'uart': ('Последовательный порт 8N1', uart, (
        Param('text', 'буквы', 'OK', ('OK', 'A', 'U', 'Hi')), Param('baud', 'бит в секунду', 115_200, (9600, 19_200, 38_400, 57_600, 115_200)), FIXED)),
}


@dataclass
class Scene:
    name: str
    kind: str
    point: str = ''                                                  # зачем функция нужна, одной фразой для рассказа
    setup: str = ''                                                  # до начала съёмки. Названия меню английские, как в README
    steps: tuple = ()                                                # что сделать в кадре и что станет видно
    values: dict = field(default_factory=dict)                       # чем начальные значения отличаются от обычных


SCENES = [
    Scene('AUTO, измерения, курсоры', 'wave',
          'Одна кнопка настраивает прибор на незнакомый сигнал.',
          'Сбить развёртку и вольты.', (
              ('AUTO', 'меандр встал, 1,000 кГц, Vpp около 3 В, заполнение 50%'),
              ('здесь: частота, размах, заполнение', 'цифры на приборе меняются следом'),
              ('MODE/OK долго, затем стрелки', 'курсоры: период и размах, измеренные вручную, совпадают с цифрами прибора')),
          {'shape': 'меандр'}),
    Scene('Phosphor: яркость внутри одной записи', 'am',
          'Чем дольше луч был в точке, тем она ярче. Видна и огибающая, то есть контур громкости, и заполнение.',
          'AC, 2 мс/дел, 1 В/дел. Trigger, Holdoff: 5ms. Уровень около 1,25 В.', (
              ('Display, Trace: Normal', 'сплошные жёлтые «веретёна», внутри ничего не разобрать'),
              ('Trace: Phosphor', 'заливка стала прозрачной: широкие места бледные, узкие яркие'),
              ('здесь: несущая меандр', 'ярче всего края: меандр почти всё время вверху или внизу'),
              ('здесь: модуляция меандр, глубина', 'громкость меняется скачком'),
              ('R, развёртка 50 мкс/дел', 'из чего состоит заливка: отдельные периоды несущей'))),
    Scene('Persistence: много захватов сразу', 'fm',
          'Кадры накладываются друг на друга. Видно, насколько гуляет фронт.',
          '20 мкс/дел, 1 В/дел, 50%. Trigger, Noise rej.: High.', (
              ('Display, Trace: Normal', 'синус дышит: то шире, то уже'),
              ('Trace: Persistence', 'в центре линии сходятся, к краям расходятся веером'),
              ('здесь: размах частоты', 'веер шире или уже. Около нуля синус стоит'),
              ('MENU зажать, ↑↓', 'Fade: сколько секунд держится след'),
              ('здесь: модуляция меандр', 'вместо веера две яркие кривые, частот всего две, и бледные переходы между ними'))),
    Scene('Average: убрать шум', 'wave',
          'Повторяющийся сигнал складывается, случайный шум гасит сам себя.',
          '200 мкс/дел, 1 В/дел, 50%. Trigger, Noise rej.: High.', (
              ('Display, Trace: Normal', 'лохматый синус'),
              ('Trace: Average 4, 16, 64', 'с каждым шагом шум вдвое меньше, вверху растёт счётчик кадров'),
              ('здесь: шум', 'больше шума: Average всё равно находит синус')),
          {'amp': 2000, 'noise': 800}),
    Scene('Триггер: Rise, Fall, Both', 'wave',
          'Триггер решает, какой момент сигнала окажется в центре экрана.',
          '200 мкс/дел, 1 В/дел, 50%.', (
              ('Trigger, Type: Rise', 'в центре пологий подъём'),
              ('Type: Fall', 'в центре крутой спад'),
              ('Type: Both', 'картинка двоится: срабатывает и там и там, так и должно быть'),
              ('MODE/OK до уровня, ↑↓', 'точка срабатывания едет по склону, выше сигнала картинка срывается')),
          {'shape': 'пила'}),
    Scene('Триггер по ширине импульса', 'train',
          'Найти один плохой импульс среди сотен хороших.',
          '10 мкс/дел, 1 В/дел, 50%. Type: Rise.', (
              ('Normal, Type: Rise', 'ровный ряд импульсов, плохого не видно'),
              ('Trigger, Type: Pulse high, Pulse: Shorter, Width: 10us', 'в центре всегда узкий импульс'),
              ('здесь: ширина особого больше 10 мкс', 'прибор молчит: таких импульсов больше нет'),
              ('R, затем Type: Rise, Trace: Persistence, Fade: Never', 'второй способ: узкий проступает бледным среди ярких')),
          {'width': 20_000, 'odd': 3000, 'period': 50_000}),
    Scene('Holdoff: остановить пачки', 'burst',
          'Пауза после запуска, чтобы прибор не цеплялся за середину пачки.',
          '1 мс/дел, 1 В/дел, уровень около 2,4 В.', (
              ('Trigger, Holdoff: Off', 'картинка скачет: в пачке много подходящих фронтов'),
              ('Holdoff: 5ms', 'пачка встала, начало всегда в одном месте'),
              ('здесь: периодов в пачке, до 30', 'конец пачки двигается, начало стоит')),
          {'count': 24, 'rep': 110}),
    Scene('Single: поймать один импульс', 'single',
          'Событие случилось один раз, а запись осталась вместе с тем, что было до него.',
          '2 мкс/дел, 1 В/дел, уровень 1,6 В, Rise. 20MSa/s: Off, иначе импульс можно пропустить.', (
              ('TRIG до Single, RUN', 'WAIT: прибор ждёт'),
              ('Enter здесь', 'импульс в центре, STOP'),
              ('стрелки: масштаб и положение', 'запись листается и растягивается, видно и время до импульса'),
              ('1X/10X долго', 'сохранить снимок и запись'))),
    Scene('Peak: не терять короткое на медленной развёртке', 'pulses',
          'На медленной развёртке между точками большие промежутки. Peak запоминает и то, что было между ними.',
          'Auto, 10 мс/дел, 1 В/дел, уровень 1,6 В.', (
              ('Acquire: Normal', 'часть импульсов пропадает'),
              ('Acquire: Peak', 'видны все, на полную высоту, через 3 клетки'),
              ('здесь: ширина меньше 400 нс', 'теряются и в Peak: это его предел'))),
    Scene('Reference: сравнить с образцом', 'wave',
          'Запомнить кривую и увидеть, что изменилось.',
          '100 мкс/дел, 500 мВ/дел, 50%. Сдвинуть луч вниз или включить AC.', (
              ('Display, Reference: On', 'под живой кривой осталась бледно-зелёная'),
              ('здесь: размах, форма, частота', 'живая кривая уходит от образца'),
              ('сменить развёртку или вольты', 'образец остаётся на своих вольтах и миллисекундах')),
          {'shape': 'треугольник', 'hz': 2000, 'amp': 1200, 'mid': 1600}),
    Scene('Лента: медленный сигнал', 'wave',
          'Медленный сигнал едет по экрану без разрывов, как на бумаге.',
          'DC, 1 В/дел.', (
              ('100 мс/дел', 'пять ударов на экран, картинка едет справа налево'),
              ('RUN/STOP, затем стрелки', 'запись остановилась и листается назад'),
              ('RUN, здесь: частота', 'пульс чаще или реже')),
          {'shape': 'кардиограмма', 'hz': 5}),
    Scene('Splines, Lines, Dots: где правда', 'square',
          'На быстром сигнале точек мало, остальное дорисовывает прибор.',
          'AUTO, затем 100 нс/дел.', (
              ('Display, Curve: Splines', 'плавная волна'),
              ('Curve: Lines', 'те же точки, соединённые прямыми'),
              ('Curve: Dots', 'только настоящие измерения: всего 5 на период'),
              ('здесь: частота вниз', 'точек на период больше, проступает меандр')),
          {'hz': 3_000_000}),
    Scene('20MSa/s и ложная частота', 'square',
          'Если точек меньше двух с половиной на период, частоте верить нельзя, и прибор так и пишет.',
          'Menu, 20MSa/s: On. 100 нс/дел, 2 В/дел, 50%.', (
              ('20MSa/s: On', '8,00 МГц, вместо заполнения прочерк'),
              ('20MSa/s: Off', 'красные 7.00MHz?: это отражение, 15 млн точек для 8 МГц мало'),
              ('On, здесь: D, выше 8,05 МГц', 'частота красная со знаком вопроса')),
          {'hz': 8_000_000}),
    Scene('Красный глаз: прибор может пропустить', 'pulses',
          'Прибор честно показывает, какую долю времени смотрит на вход.',
          'Normal, 250 нс/дел, 1 В/дел, уровень около 1 В, Rise.', (
              ('Menu, 20MSa/s: Off', 'узкий пик 100 нс стоит в центре'),
              ('поднять уровень до 3,9 В, выше импульса', 'прибор ждёт, глаз не красный: вход виден без перерывов'),
              ('20MSa/s: On', 'красный глаз и доля меньше 50%: одиночное событие можно пропустить')),
          {'width': 100, 'period': 1_000_000}),
    Scene('Прочитать UART глазами', 'uart',
          'Из уровней напряжения складываются буквы.',
          'Normal, 50 мкс/дел, 1 В/дел, уровень 1,6 В, Fall. Trigger, Holdoff: 1ms.', (
              ('посмотреть на первый спад', 'стартовый бит, за ним 8 бит буквы, младший первый'),
              ('курсоры на один бит', '8,7 мкс, то есть 115200 бит в секунду'),
              ('здесь: буквы, скорость', 'рисунок другой. На 9600 развёртка 500 мкс/дел'))),
    *(Scene('Свободно: ' + KINDS[k][0], k) for k in ('wave', 'am', 'fm', 'burst', 'square', 'train', 'pulses')),
]


class Player:
    """Сцена, её значения и что сейчас на выходе. С экраном и клавишами не связан: его же гоняет tools/check_demo.py."""

    def __init__(self, gen):
        self.gen, self.loaded = gen, b''
        self.open(0)

    def open(self, n):
        self.n = n % len(SCENES)
        self.scene = SCENES[self.n]
        self.title, self.build, self.params = KINDS[self.scene.kind]
        self.at = 0
        self.reset()

    def reset(self):
        self.values = {p.key: p.start for p in self.params} | self.scene.values
        self.play(fire=False)

    def play(self, fire=True):
        """fire: выдать и одиночный импульс. Сам, без Enter, он не выходит: прибор сначала должен начать ждать."""
        self.error, self.out = '', self.build(self.values)
        self.send(self.out if fire or self.scene.kind != 'single' else Output('off'))

    def send(self, out):
        if out.table and out.table != self.loaded:
            self.loaded = b''                                        # оборвётся на середине: в генераторе смесь
            for i in range(0, len(out.table), CHUNK):
                self.ask(f'data {i} {base64.b64encode(out.table[i:i + CHUNK]).decode()}')
            self.loaded = out.table
        self.ask(out.command)

    def ask(self, line):
        answer = self.gen.ask(line)
        if answer != 'ok':
            raise Error(f'генератор на «{line[:40]}» ответил «{answer}»')

    def select(self, step):
        self.at = (self.at + step) % len(self.params)

    def turn(self, up, small):
        p = self.params[self.at]
        if p.off and (why := p.off(self.values)):
            self.error = f'{p.label}: {why}'
            return
        old = self.values
        self.values = old | {p.key: p.turned(old[p.key], up, small)}
        if self.values == old:
            self.error = f'{p.label}: дальше некуда'
            return
        try:
            self.play(fire=False)
        except Unable as e:
            self.values = old
            self.error = str(e)

    def actual(self):
        """Что вышло на самом деле. Меандр генератор делит из 80 МГц, и частота бывает не ровно та, что просили."""
        if self.scene.kind == 'square':
            answer = self.gen.ask('freq').split()
            if len(answer) == 3 and answer[0] == 'ok':
                return f'{int(answer[1]) / 1e6:.6f} МГц, заполнение {int(answer[2]) / 10:.1f}%'.replace('.', ',')
        return self.out.note


def screen(pl, typed='', width=100):
    s, bold, dim, off = pl.scene, '\x1b[1m', '\x1b[2m', '\x1b[0m'
    out = ['', f'  \x1b[1;33m{pl.n + 1}/{len(SCENES)}  {s.name}{off}']

    def add(text, first='', style=''):
        for i, line in enumerate(textwrap.wrap(text, width - 6 - len(first))):
            out.append(f'  {first if not i else " " * len(first)}{style}{line}{off}')
    if s.point:
        add(s.point)
    out += ['', f'  \x1b[36m{pl.title}{off}']
    for i, p in enumerate(pl.params):
        why = p.off(pl.values) if p.off else ''
        text = f'{p.label:20} {p.text(pl.values.get(p.key, p.start))}'
        out.append(f'  {"►" if i == pl.at else " "} ' + (f'{dim}{text}   {why}{off}' if why else f'{bold}{text}{off}' if i == pl.at else text))
    if note := pl.actual():
        add(note, 'на выходе: ', dim)
    out.append(f'  \x1b[31m{pl.error}{off}' if pl.error else '')
    if s.setup:
        add(s.setup, 'До съёмки: ')
        out.append('')
    for i, (do, see) in enumerate(s.steps, 1):
        add(do, f'{i}. ', bold)
        add(see, '   → ')
    out += ['', f'  {dim}↑↓ параметр   ←→ крупно   A D мелко   R как было   Enter выдать заново{off}',
            f'  {dim}Пробел дальше   Backspace назад   номер+Enter перейти   Q выход{off}']
    if typed:
        out.append(f'  перейти к сцене: {typed}')
    return '\n'.join(out)


RUSSIAN = dict(zip('фвкйФВКЙ', 'adrqadrq'))


def read_key():
    import msvcrt
    ch = msvcrt.getwch()
    if ch in '\0\xe0':                                               # стрелки приходят двумя кодами
        return {'H': 'up', 'P': 'down', 'K': 'left', 'M': 'right'}.get(msvcrt.getwch(), '')
    return {' ': 'next', '\b': 'back', '\r': 'enter', '\x1b': 'q', '\x03': 'q'}.get(ch, RUSSIAN.get(ch, ch.lower()))


def pressed(pl, key, typed):
    """Одна клавиша. Ответ: набранный номер сцены или None, если выходим."""
    if key.isdigit():
        return (typed + key)[-2:]
    if typed and key == 'back':
        return typed[:-1]
    if key == 'q':
        return None
    if key == 'enter' and typed:
        if 1 <= int(typed) <= len(SCENES):
            pl.open(int(typed) - 1)
    elif key == 'enter':
        pl.play()
    elif key in ('next', 'back'):
        pl.open(pl.n + (1 if key == 'next' else -1))
    elif key in ('up', 'down'):
        pl.select(1 if key == 'down' else -1)
    elif key in ('left', 'right', 'a', 'd'):
        pl.turn(key in ('right', 'd'), key in ('a', 'd'))
    elif key == 'r':
        pl.reset()
    return ''


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('number', nargs='?', type=int, default=1, help='с какой сцены начать')
    p.add_argument('--gen', metavar='ГДЕ', help=GEN_HELP)
    p.add_argument('--list', action='store_true', help='показать список и выйти')
    a = p.parse_args()
    if a.list:
        for n, s in enumerate(SCENES, 1):
            print(f'{n:2}  {s.name}')
        return
    if not 1 <= a.number <= len(SCENES):
        p.error(f'сцены с 1 по {len(SCENES)}')
    if os.name != 'nt':
        sys.exit('Клавиши читаются только в Windows')
    os.system('')                                                    # включает цвета в старой консоли Windows
    gen = None
    try:
        gen = open_generator(a.gen) if a.gen else find_generator()
        if gen.version < 8:
            raise Error('в генераторе старая прошивка: pio run -d tools/generator -t upload --upload-port ПОРТ')
        try:
            pl, typed = Player(gen), ''
            pl.open(a.number - 1)
            while typed is not None:
                print('\x1b[2J\x1b[H' + screen(pl, typed, min(110, shutil.get_terminal_size().columns)), flush=True)
                typed = pressed(pl, read_key(), typed)
        finally:
            gen.ask('off')
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    except KeyboardInterrupt:
        pass
    finally:
        if gen:
            gen.close()


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    sys.stderr.reconfigure(encoding='utf-8', errors='replace')
    main()
