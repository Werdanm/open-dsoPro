// Собирает страницу в один файл dist/scope.html: его открывают с диска, позже он же ляжет в ESP32.
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { gzipSync } from 'node:zlib';
import { build } from 'esbuild';
import { parseImage } from './src/flash.ts';

const here = import.meta.dirname;
const { outputFiles } = await build({ entryPoints: [`${here}/src/main.ts`], bundle: true, minify: true, charset: 'utf8',
                                      target: 'es2022', format: 'iife', write: false });
const html = await readFile(`${here}/src/index.html`, 'utf8');
const mark = '<!-- main.ts -->';
if (!html.includes(mark)) throw new Error(`в index.html нет места для кода: ${mark}`);
const code = outputFiles[0].text.replaceAll('</script', '<\\/script');
// Прошивка, если её собрали: pio run -e dsopro. Страница сможет записать её в прибор без других файлов.
let image = '', about = 'без прошивки: сначала pio run -e dsopro';
try {
  const bin = await readFile(`${here}/../.pio/build/dsopro/firmware.bin`), { version, id } = parseImage(bin);
  image = `<script type="text/plain" id="image">${gzipSync(bin, { level: 9 }).toString('base64')}</script>`;
  about = `прошивка ${version}, сборка ${id}`;
} catch (e) { if (e.code !== 'ENOENT') throw e; }
const page = html.replace(mark, () => `${image}<script>${code}</script>`);
await mkdir(`${here}/dist`, { recursive: true });
await writeFile(`${here}/dist/scope.html`, page);
console.log(`dist/scope.html: ${Buffer.byteLength(page)} байт, ${about}`);
