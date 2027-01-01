// Поддельный Wi-Fi платы ESP32: отвечает на команды из esp32/src/net.hpp. Радио в нём нет, качество связи задаёт тест.
export interface NetSim {
  ssid: string; connected: boolean; power: number; kept: number; why: string;
  around: Record<string, string>;                            // сети вокруг и их пароли
  lost: (power: number) => number;                           // сколько из 20 запросов потеряет роутер; 20 на пробе: плата выпала из сети
  mute: boolean;                                             // роутер не отвечает на проверку
  trialMs: number;                                           // через сколько неподтверждённая мощность вернётся
  build: string;
  spoilt: boolean;                                           // новая прошивка не заработает, плата вернёт прежнюю
  away: number;                                              // сколько раз после перезапуска не ответить
  take(image: Uint8Array): string | null;                    // обновление самой платы; строка: почему не взяла
  log: string[];
  hear(command: string, cable: boolean): { ok: boolean; text: string };
}

export function netSim(): NetSim {
  let nets: string[] = [], scan = 0, ping = 0, joining = 0, next = '', rejoin = 0, trial = 0;
  let since = Date.now() - 1e6;
  const check = { running: false, sent: 0, got: 0, ms: 0, worst: 0 };
  /** Сменить мощность. На негодной плата выпадает из сети, а возвращается не сразу: ищет сеть раз в 12 с. */
  const tune = (p: number) => {
    sim.power = p;
    if (sim.lost(p) === 20) { sim.connected = false; rejoin = 0; } else if (!sim.connected && sim.ssid && !sim.why) rejoin = 6;
  };
  const sim: NetSim = {
    ssid: '', connected: false, power: 34, kept: 34, why: '', around: { home: 'password', cafe: '' }, lost: () => 0, mute: false, log: [], trialMs: 30_000, build: '00000000', spoilt: false, away: 0,
    take(d) {
      if (d[0] !== 0xE9 || d.length < 65536) return 'Not a firmware of this board';
      if (!sim.spoilt) sim.build = [...d.subarray(176, 180)].map(b => b.toString(16).padStart(2, '0')).join('');
      since = Date.now();
      sim.away = 2;
      return null;
    },
    hear(command, cable) {
      const [word, name = '', password = ''] = command.split('\n'), no = (text: string) => ({ ok: false, text });
      if (word !== 'state') sim.log.push(word);
      if (sim.power !== sim.kept && Date.now() - trial > sim.trialMs) tune(sim.kept);
      if (word === 'state') {
        if (rejoin && !--rejoin) sim.connected = true;
        if (scan && !--scan) nets = Object.keys(sim.around);
        if (joining && !--joining) { sim.connected = sim.around[sim.ssid] === next; sim.why = sim.connected ? '' : sim.ssid in sim.around ? 'probably a wrong password' : 'network not found'; }
        if (ping && !--ping) { check.running = false; check.sent = 20; check.got = sim.mute ? 0 : 20 - sim.lost(sim.power); check.ms = 4; check.worst = 9; }
      } else if (word === 'ping') {
        if (!sim.connected) return no('The board is not connected to a network');
        check.running = true;
        ping = 2;
      } else if (word.startsWith('power ')) {
        const p = Number(word.slice(6));
        if (![8, 20, 34, 44, 52, 60, 68, 78].includes(p)) return no('No such transmit power');
        tune(p);
        trial = Date.now();
      } else if (word.startsWith('keep ')) {
        if (Number(word.slice(5)) !== sim.power) return no('The trial of the transmit power is over');
        sim.kept = sim.power;
      }
      else if (cable && word === 'scan') { nets = []; scan = 3; }
      else if (cable && word === 'wifi') {
        if (!name.trim() || name.length > 32) return no('The network name is missing or too long');
        if (password && password.length < 8) return no('A Wi-Fi password has 8 to 63 characters');
        sim.ssid = name.trim();
        next = password;
        sim.connected = false;
        joining = 3;
      } else return no('Unknown command');
      return { ok: true, text: JSON.stringify({ version: '0.4', build: sim.build, up: Math.floor((Date.now() - since) / 1000), ssid: sim.ssid, connected: sim.connected, ip: sim.connected ? '192.168.1.50' : '', why: sim.why, file: false,
        rssi: sim.connected ? -60 : 0, power: sim.power, kept: sim.kept, scan: scan ? 'running' : 'done', nets, ping: check }) };
    },
  };
  return sim;
}
