// Кладёт на сайт прошивки ESP32 из выпусков GitHub и их список releases.json: из него страница прошивки предлагает версию.
// Качать прямо из выпусков страница не может: GitHub не разрешает это чужим сайтам.
// Запуск: node web/releases.ts web/dist/site. Его делает .github/workflows/build.yml, когда публикует сайт.
import { createHash } from 'node:crypto';
import { copyFile, writeFile } from 'node:fs/promises';
import { pathToFileURL } from 'node:url';

const kFile = 'esp32c3-full.bin', kList = 'https://api.github.com/repos/Werdanm/open-dsoPro/releases?per_page=100';
const kMost = 3;                                              // сколько последних выпусков предлагать
const kOldest = [0, 5];                                      // раньше прошивка не отвечала по USB: страница бы её не дождалась

interface Release { tag_name: string; draft: boolean; prerelease: boolean; published_at: string; assets: { name: string; browser_download_url?: string; digest?: string | null }[] }

const numbers = (tag: string) => /^v\d+(\.\d+)*$/.test(tag) ? tag.slice(1).split('.').map(Number) : null;
function compare(a: number[], b: number[]) {
  for (let i = 0; i < Math.max(a.length, b.length); i++) if ((a[i] ?? 0) !== (b[i] ?? 0)) return (a[i] ?? 0) - (b[i] ?? 0);
  return 0;
}

/** Последние выпуски, которые можно предложить, новые первыми. releases: ответ GitHub. */
export function choose(releases: Release[]) {
  return releases.flatMap(r => {
    const number = numbers(r.tag_name), asset = r.assets.find(a => a.name === kFile);
    if (r.draft || r.prerelease || !number || !asset?.browser_download_url || compare(number, kOldest) < 0) return [];
    const version = r.tag_name.slice(1);
    return [{ number, url: asset.browser_download_url, digest: asset.digest, entry: { version, date: r.published_at.slice(0, 10), file: `esp32c3-${version}.bin` } }];
  }).sort((a, b) => compare(b.number, a.number)).slice(0, kMost);
}

async function get(url: string, headers: Record<string, string> = {}) {
  const r = await fetch(url, { headers });
  if (!r.ok) throw new Error(`${url}: ${r.status}`);
  return r;
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const to = process.argv[2], token = process.env.GH_TOKEN;
  const found = choose(await (await get(kList, token ? { Authorization: `Bearer ${token}` } : {})).json() as Release[]);
  if (!found.length) throw new Error('нет ни одного подходящего выпуска');
  for (const { url, digest, entry } of found) {
    const data = Buffer.from(await (await get(url)).arrayBuffer()), sum = `sha256:${createHash('sha256').update(data).digest('hex')}`;
    if (digest && digest !== sum) throw new Error(`${entry.file}: сумма не сошлась`);
    await writeFile(`${to}/${entry.file}`, data);
    console.log(`${entry.file}: ${data.length} байт, ${entry.date}`);
  }
  await writeFile(`${to}/releases.json`, JSON.stringify(found.map(f => f.entry)));
  await copyFile(`${to}/${found[0].entry.file}`, `${to}/${kFile}`);   // под старым именем лежит самая новая
}
