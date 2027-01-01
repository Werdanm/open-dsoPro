#!/usr/bin/env python3
"""Подключить генератор сигналов (tools/generator) к Wi-Fi. Один раз, по USB: дальше плата помнит сеть сама.

  python tools/generator_wifi.py               показать сети, выбрать, ввести пароль
  python tools/generator_wifi.py --state       к чему плата подключена сейчас
  python tools/generator_wifi.py --forget      забыть сеть и выключить радио
  python tools/generator_wifi.py --gen COM7    если плат на USB несколько

Потом плату можно питать от чего угодно, а скриптам говорить --gen wifi.
Пароль идёт только по кабелю и хранится в памяти платы незашифрованным.
Нужен pyserial (pip install pyserial).
"""
import argparse, getpass, sys, time

from bench import NetGenerator, SerialGenerator, usb_port
from scope import Error

REASONS = {2: 'скорее всего, не подошёл пароль', 15: 'скорее всего, не подошёл пароль', 202: 'скорее всего, не подошёл пароль',
           204: 'скорее всего, не подошёл пароль', 201: 'сеть не найдена', 210: 'не подходит защита сети', 211: 'не подходит защита сети'}


def state(gen):
    """('off',), ('connecting', причина, имя) или ('online', адрес, сигнал, имя)."""
    words = gen.ask('wifi').split(' ', 1)
    if words[0] != 'ok' or len(words) < 2:
        raise Error(f'генератор ответил «{" ".join(words)}»')
    kind = words[1].split(' ', 1)[0]
    return tuple(words[1].split(' ', {'online': 3, 'connecting': 2}.get(kind, 0)))


def tell(s):
    if s[0] == 'online':
        return f'Генератор в сети «{s[3]}», адрес {s[1]}, сигнал {s[2]} дБм'
    if s[0] == 'connecting':
        return f'Сеть «{s[2]}» задана, но связи нет: {REASONS.get(int(s[1]), "причина " + s[1]) if s[1] != "0" else "ещё подключается"}'
    return 'Сеть не задана, радио выключено'


def choose(gen):
    print('Ищу сети...')
    answer = gen.ask('scan', 20)
    if not answer.startswith('ok'):
        raise Error(f'поиск сетей не удался: «{answer}»')
    names = list(dict.fromkeys(answer.split('\t')[1:]))              # самые сильные первыми, повторы это точки одной сети
    for n, name in enumerate(names, 1):
        print(f'{n:3}  {name}')
    print('Видны только сети 2,4 ГГц: 5 ГГц эта плата не умеет.' if names else 'Сетей не нашлось.')
    text = input('Номер из списка или имя сети: ').strip()
    return names[int(text) - 1] if text.isdecimal() and 1 <= int(text) <= len(names) else text


def setup(gen):
    name = choose(gen)
    password = getpass.getpass('Пароль (на экране не виден, у открытой сети пусто): ')
    if not 1 <= len(name.encode()) <= 32 or '\t' in name:
        raise Error('в имени сети от 1 до 32 байт')
    if password and not 8 <= len(password.encode()) <= 63:
        raise Error('в пароле Wi-Fi от 8 до 63 знаков')
    if (answer := gen.ask(f'wifi {name}\t{password}')) != 'ok':
        raise Error(f'генератор не принял сеть: «{answer}»')
    print('Подключаюсь...')
    end = time.time() + 40                                           # три попытки платы
    while (s := state(gen))[0] != 'online' and time.time() < end:
        time.sleep(1)
    print(tell(s))
    if s[0] != 'online':
        raise Error('не подключился. Плата будет пробовать дальше; другую сеть можно задать, запустив скрипт ещё раз')
    for where in ('wifi', s[1]):
        try:
            NetGenerator(where).close()
        except (Error, OSError) as e:
            print(f'--gen {where}: {e}')
            continue
        print(f'По Wi-Fi отвечает. Кабель больше не нужен: python tools/signals.py --gen {where}')
        return
    raise Error('плата в сети, но отсюда не видна. Компьютер в той же сети? Роутер не разделяет клиентов (гостевая сеть)?')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--gen', metavar='ПОРТ', help='порт DevKit, например COM7')
    p.add_argument('--state', action='store_true', help='показать состояние и выйти')
    p.add_argument('--forget', action='store_true', help='забыть сеть, выключить радио')
    a = p.parse_args()
    gen = None
    try:
        gen = SerialGenerator(a.gen or usb_port())
        if gen.version < 10:
            raise Error('в генераторе прошивка без Wi-Fi: pio run -d tools/generator -t upload --upload-port ПОРТ')
        if a.forget and (answer := gen.ask('wifi off')) != 'ok':
            raise Error(f'генератор ответил «{answer}»')
        if a.forget or a.state:
            print(tell(state(gen)))
        else:
            setup(gen)
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    except (KeyboardInterrupt, EOFError):
        sys.exit('\nПрервано')
    finally:
        if gen:
            gen.close()


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    sys.stderr.reconfigure(encoding='utf-8', errors='replace')
    main()
