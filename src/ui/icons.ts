function icon(paths: string) {
  return `<svg aria-hidden="true" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round">${paths}</svg>`;
}

export const ICONS = {
  wifi: icon('<path d="M2 8a15 15 0 0 1 20 0M5.5 12a10 10 0 0 1 13 0M9 16a5 5 0 0 1 6 0M12 20h.01"/>'),
  camera: icon('<path d="M3 7h4l2-3h6l2 3h4a1 1 0 0 1 1 1v11a1 1 0 0 1-1 1H3a1 1 0 0 1-1-1V8a1 1 0 0 1 1-1Z"/><circle cx="12" cy="13" r="4"/>'),
  mic: icon('<rect x="9" y="2" width="6" height="13" rx="3"/><path d="M5 11a7 7 0 0 0 14 0M12 18v4m-3 0h6"/>'),
  antenna: icon('<path d="M5 5a10 10 0 0 0 0 14M19 5a10 10 0 0 1 0 14M8 8a6 6 0 0 0 0 8M16 8a6 6 0 0 1 0 8"/><circle cx="12" cy="12" r="1.5"/>'),
  gamepad: icon('<rect x="1.5" y="5" width="21" height="14" rx="4"/><rect x="7.5" y="8" width="9" height="8" rx="1" fill="currentColor" stroke="none"/><path d="M3.5 12h2M4.5 11v2M19 13h.01M20 11h.01"/>'),
  settings: icon('<path d="M3 6h3m5 0h10M3 12h10m5 0h3M3 18h3m5 0h10"/><circle cx="8.5" cy="6" r="2.5"/><circle cx="15.5" cy="12" r="2.5"/><circle cx="8.5" cy="18" r="2.5"/>'),
  devices: icon('<path d="M11 16H4a2 2 0 0 1-2-2V6a2 2 0 0 1 2-2h14a2 2 0 0 1 2 2v1M9 16v4m-3 0h5"/><rect x="14" y="9" width="8" height="12" rx="2"/><path d="M17.5 18.5h1"/>'),
  controller: icon('<path d="M8 6h8q4 0 5 5l1 5c.6 3-2.6 4.3-4.5 2.3L14.5 15h-5l-3 3.3C4.6 20.3 1.4 19 2 16l1-5q1-5 5-5Z"/><path d="M6 11h4M8 9v4M15 12h.1M17 10h.1"/>'),
  close: icon('<path d="m6 6 12 12M6 18 18 6"/>'),
  plus: icon('<path d="M5 12h14M12 5v14"/>'),
  home: icon('<path d="M2 11 12 2.5 22 11M5 9v10a1 1 0 0 0 1 1h4v-6h4v6h4a1 1 0 0 0 1-1V9"/>'),
  power: icon('<path d="M12 2v10M6.5 5.5a8.5 8.5 0 1 0 11 0"/>'),
  tv: icon('<rect x="2" y="4" width="20" height="13" rx="2.5"/><path d="M8 20h8"/>'),
  sun: icon('<circle cx="12" cy="12" r="4"/><path d="M12 2v2m0 16v2M2 12h2m16 0h2M5 5l1.5 1.5m11 11L19 19M5 19l1.5-1.5m11-11L19 5"/>'),
  moon: icon('<path d="M21 14A9.2 9.2 0 0 1 10 3a9.2 9.2 0 1 0 11 11Z"/>'),
  system: icon('<circle cx="12" cy="12" r="9"/><path d="M12 3a9 9 0 0 0 0 18Z" fill="currentColor"/>'),
  folder: icon('<path d="M2 7a2 2 0 0 1 2-2h5l2 2h9a2 2 0 0 1 2 2v9a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2ZM2 10h20"/>'),
};
