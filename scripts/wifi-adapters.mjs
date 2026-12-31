import fs from 'node:fs';

// Keep the WebUSB picker and setup list in sync with the native driver's allowlist.
export function readWifiAdapters() {
  const source = fs.readFileSync(new URL('../core/src/host/radio/rtw8822bu_ids.h', import.meta.url), 'utf8');
  const table = source.match(/kRtw8822buDevices\[\]\s*=\s*\{([^;]+)\};/)?.[1];
  if (!table?.trim()) throw new Error('Missing Wi-Fi adapter table');
  const ids = new Set();
  return table.trim().split(/\r?\n/).map(row => {
    const entry = row.match(/^\s*\{\s*(0x[\da-f]{4}),\s*(0x[\da-f]{4}),\s*"([^"<>]+)"\s*\},\s*$/i);
    if (!entry) throw new Error(`Invalid Wi-Fi adapter entry: ${row}`);
    const [, vendor, product, name] = entry;
    const id = `${vendor}:${product}`.toLowerCase();
    if (ids.has(id)) throw new Error(`Duplicate USB ID: ${id}`);
    ids.add(id);
    return { vid: Number(vendor), pid: Number(product), name, category: 'wifi' };
  });
}
