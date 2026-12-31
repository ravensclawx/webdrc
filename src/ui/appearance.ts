import type { GamePadEngine } from '../runtime/gamepad_engine.js';
import { savePrefs } from '../runtime/storage.js';
import { ICONS } from './icons.js';

const modes = [
  ['system', 'System', ICONS.system],
  ['light', 'Light', ICONS.sun],
  ['dark', 'Dark', ICONS.moon],
] as const;

export const appearancePicker = `<div class="appearance" role="group" aria-label="Appearance">
  ${modes.map(([mode, label, icon]) =>
    `<button type="button" data-mode="${mode}" title="${label}" aria-label="${label}">${icon}<span>${label}</span></button>`
  ).join('')}
</div>`;

export function bindAppearance(root: HTMLElement, engine: GamePadEngine, redraw: () => void) {
  const system = matchMedia('(prefers-color-scheme: dark)');
  const buttons = root.querySelectorAll<HTMLButtonElement>('[data-mode]');
  const apply = () => {
    const mode = engine.prefs.appearance;
    const dark = mode === 'system' ? system.matches : mode === 'dark';
    document.documentElement.dataset.theme = dark ? 'dark' : 'light';
    document.querySelector('meta[name="theme-color"]')?.setAttribute('content', getComputedStyle(root).getPropertyValue('--stage-bg').trim());
    buttons.forEach(button => button.setAttribute('aria-pressed', String(button.dataset.mode === mode)));
    redraw();
  };
  buttons.forEach(button => button.addEventListener('click', () => {
    const match = modes.find(([id]) => id === button.dataset.mode);
    if (!match) return;
    engine.prefs.appearance = match[0];
    savePrefs(engine.prefs);
    apply();
  }));
  system.addEventListener('change', apply);
  apply();
}
