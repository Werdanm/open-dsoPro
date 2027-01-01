// Поддельный Wi-Fi платы ESP32: отвечает на команды из esp32/src/net.hpp. Радио в нём нет, качество связи задаёт тест.
export interface NetSim {
  ssid: string; connected: boolean; power: number; kept: number; why: string;
  around: Record<string, string>;                            // сети вокруг и их пароли
  lost: (power: number) => number;                           // сколько из 20 запросов потеряет роутер; 20 на пробе: плата выпала из сети
  mute: boolean;                                             // роутер не отвечает на проверку
  log: string[];
  hear(command: string, cable: boolean): { ok: boolean; text: string };
}

export function netSim(): NetSim {
  let nets: string[] = [], scan = 0, ping = 0, joining = 0, next = '';
  const check = { running: false, sent: 0, got: 0, ms: 0, worst: 0 };
  const sim: NetSim = {
    ssid: '', connected: false, power: 34, kept: 34, why: '', around: { home: 'password', cafe: '' }, lost: () => 0, mute: false, log: [],
    hear(command, cable) {
      const [word, name = '', password = ''] = command.split('\n'), no = (text: string) => ({ ok: false, text });
      if (word !== 'state') sim.log.push(word);
      if (word === 'state') {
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
        sim.power = p;
        if (sim.lost(p) === 20) sim.connected = false; else sim.connected ||= !!sim.ssid && !sim.why;
      } else if (word === 'keep') sim.kept = sim.power;
      else if (cable && word === 'scan') { nets = []; scan = 3; }
      else if (cable && word === 'wifi') {
        if (!name.trim() || name.length > 32) return no('The network name is missing or too long');
        if (password && password.length < 8) return no('A Wi-Fi password has 8 to 63 characters');
        sim.ssid = name.trim();
        next = password;
        sim.connected = false;
        joining = 3;
      } else return no('Unknown command');
      return { ok: true, text: JSON.stringify({ ssid: sim.ssid, connected: sim.connected, ip: sim.connected ? '192.168.1.50' : '', why: sim.why, file: false,
        rssi: sim.connected ? -60 : 0, power: sim.power, kept: sim.kept, scan: scan ? 'running' : 'done', nets, ping: check }) };
    },
  };
  return sim;
}
