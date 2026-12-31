import { SUPPORTED_RTL8822BU_DEVICES } from '../runtime/webusb_bridge.js';

function adapterList(): string {
  const models = new Map<string, Set<string>>();
  for (const adapter of SUPPORTED_RTL8822BU_DEVICES) {
    const [brand, ...model] = adapter.name.replace(/ \(RTL8822BU\)$/, '').split(' ');
    if (!models.has(brand)) models.set(brand, new Set());
    models.get(brand)!.add(model.join(' '));
  }
  return [...models].sort(([a], [b]) => a.localeCompare(b))
    .map(([brand, names]) => `<div><dt>${brand}</dt><dd>${[...names].join(', ')}</dd></div>`).join('');
}

function communityLinks(): string {
  const repo = __GITHUB_REPOSITORY__;
  const link = (url: string, title: string) =>
    `<a href="${url}" target="_blank" rel="noopener noreferrer">${title} ↗</a>`;
  return `${link(repo + '/issues/new?template=wifi-adapter.yml', 'Suggest one on GitHub')}
    or ${link(repo + '/blob/main/CONTRIBUTING.md', 'open a pull request')}.`;
}

export const adapterGuide = `
  <dl class="adapter-list">${adapterList()}</dl>
  <div class="community">Don’t see yours? ${communityLinks()}</div>
`;
