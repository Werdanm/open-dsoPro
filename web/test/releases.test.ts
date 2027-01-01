// Какие выпуски предлагает страница прошивки: web/releases.ts.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { choose } from '../releases.ts';

const release = (tag: string, more = {}, name = 'esp32c3-full.bin') => ({
  tag_name: tag, draft: false, prerelease: false, published_at: '2027-01-02T10:00:00Z',
  assets: [{ name: 'scope.html' }, { name, browser_download_url: `https://x/${tag}`, digest: 'sha256:1' }], ...more });
const versions = (...list: ReturnType<typeof release>[]) => choose(list).map(f => f.entry.version);

test('новые выпуски первыми, по номеру, а не по алфавиту и не по порядку в ответе', () => {
  assert.deepEqual(versions(release('v0.5'), release('v0.10'), release('v0.5.1'), release('v0.9')), ['0.10', '0.9', '0.5.1']);   // и не больше трёх
});
test('не предлагаются черновики, пробные, старые, чужие метки и выпуски без файла', () => {
  assert.deepEqual(versions(release('v0.6', { draft: true }), release('v0.7', { prerelease: true }), release('v0.4'), release('v0.4.9'),
    release('test'), release('v1.x'), release('v0.8', {}, 'firmware.bin')), []);
});
test('файл на сайте назван по версии', () => {
  const [f] = choose([release('v0.5.1')]);
  assert.deepEqual(f.entry, { version: '0.5.1', date: '2027-01-02', file: 'esp32c3-0.5.1.bin' });
});
