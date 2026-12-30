// Язык страницы. Тексты лежат в locale/ru.json и locale/en.json под общими ключами: в коде t('ключ', { имя }), в index.html
// data-i18n="ключ". Язык меняется без перезагрузки, чтобы не рвать связь с прибором и не терять снятые копии.
import en from './locale/en.json' with { type: 'json' };
import ru from './locale/ru.json' with { type: 'json' };

export type Lang = 'ru' | 'en';
export type Key = keyof typeof ru;                           // опечатку в ключе и пропуск в en.json ловит tsc
const texts: Record<Lang, Record<Key, string>> = { ru, en };

export let lang: Lang = 'ru';                                // в тестах и сборке остаётся русским

/** Строка по ключу; {имя} в ней заменяется значением из values. */
export const t = (key: Key, values: Record<string, unknown> = {}) =>
  texts[lang][key].replace(/\{(\w+)\}/g, (whole, name: string) => name in values ? String(values[name]) : whole);
export const locale = () => t('format.locale');
/** Дробная часть с тем знаком, что принят в языке. */
export const decimal = (s: string) => s.replace('.', t('format.decimal'));

const bound = new Map<Element, () => void>();                // что перерисовать при смене языка

export function bind(el: Element, apply: () => void) {
  bound.set(el, apply);
  apply();
}

/** Текст, который пишет код. Элемент, однажды получивший текст так, дальше получает его только так. */
export const put = (el: Element, text: () => string) => bind(el, () => { el.textContent = text(); });

export function setLang(next: Lang) {
  lang = next;
  document.documentElement.lang = next;
  const each = (mark: string, apply: (el: Element, text: string) => void) => {
    for (const el of document.querySelectorAll(`[${mark}]`)) apply(el, t(el.getAttribute(mark) as Key));
  };
  each('data-i18n', (el, text) => { el.textContent = text; });
  each('data-i18n-label', (el, text) => el.setAttribute('aria-label', text));
  each('data-i18n-alt', (el, text) => el.setAttribute('alt', text));
  for (const [el, apply] of bound) if (el.isConnected) apply(); else bound.delete(el);   // после разметки: эти тексты новее
}
