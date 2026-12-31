// Собирает страницу в один файл dist/scope.html. Он ложится в прошивку ESP32, его же можно открыть с диска.
// Прошивки осциллографа внутри нет: она лежит в ESP32 отдельно, см. src/store.ts.
import { mkdir, readFile, writeFile } from 'node:fs/promises';
import { build } from 'esbuild';

const here = import.meta.dirname;
const { outputFiles } = await build({ entryPoints: [`${here}/src/main.ts`], bundle: true, minify: true, charset: 'utf8',
                                      target: 'es2022', format: 'iife', write: false });
const html = await readFile(`${here}/src/index.html`, 'utf8');
const mark = '<!-- main.ts -->';
if (!html.includes(mark)) throw new Error(`в index.html нет места для кода: ${mark}`);
const code = outputFiles[0].text.replaceAll('</script', '<\\/script');
const page = html.replace(mark, () => `<script>${code}</script>`);
await mkdir(`${here}/dist`, { recursive: true });
await writeFile(`${here}/dist/scope.html`, page);
console.log(`dist/scope.html: ${Buffer.byteLength(page)} байт`);
