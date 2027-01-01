// Собирает страницу в один файл dist/scope.html. Он ложится в прошивку ESP32, его же можно открыть с диска.
// Прошивки осциллографа внутри нет: она лежит в ESP32 отдельно, см. src/store.ts.
// Ещё собирает сайт dist/site: страницу первой прошивки платы и рядом ту же страницу прибора. Файл esp32c3-full.bin кладут туда отдельно.
import { copyFile, mkdir, readFile, writeFile } from 'node:fs/promises';
import { build } from 'esbuild';

const here = import.meta.dirname;
async function page(name, script, to) {
  const { outputFiles } = await build({ entryPoints: [`${here}/src/${script}`], bundle: true, minify: true, charset: 'utf8',
                                        target: 'es2022', format: 'iife', write: false });
  const html = await readFile(`${here}/src/${name}`, 'utf8');
  const mark = `<!-- ${script} -->`;
  if (!html.includes(mark)) throw new Error(`в ${name} нет места для кода: ${mark}`);
  const code = outputFiles[0].text.replaceAll('</script', '<\\/script');
  const text = html.replace(mark, () => `<script>${code}</script>`);
  await writeFile(`${here}/dist/${to}`, text);
  console.log(`dist/${to}: ${Buffer.byteLength(text)} байт`);
}
await mkdir(`${here}/dist/site`, { recursive: true });
await page('index.html', 'main.ts', 'scope.html');
await page('install.html', 'install-main.ts', 'site/index.html');
await copyFile(`${here}/dist/scope.html`, `${here}/dist/site/scope.html`);
// Чужой код на странице прошивки: его лицензии должны лежать рядом.
const foreign = { 'esptool-js': ['LICENSE'], 'esp-flasher-stub': ['LICENSE-APACHE', 'LICENSE-MIT'], pako: ['LICENSE'], 'atob-lite': ['LICENSE.md'] };
const texts = await Promise.all(Object.entries(foreign).flatMap(([name, files]) => files.map(async f =>
  `${name}, ${f}\n\n${await readFile(`${here}/node_modules/${name}/${f}`, 'utf8')}`)));
await writeFile(`${here}/dist/site/licenses.txt`, texts.join(`\n${'='.repeat(78)}\n\n`));
