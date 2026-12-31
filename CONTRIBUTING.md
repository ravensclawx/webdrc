# Suggest a USB Wi-Fi adapter

Open **Issues → New issue → Suggest a Wi-Fi adapter** on GitHub. Include the exact model and hardware revision. USB vendor and product IDs help distinguish models sold under the same name. Leave out serial numbers, network names, keys and firmware.

## Add a model for review

1. Confirm the hardware revision uses RTL8822BU. Include a source or test results in your pull request. Other chipsets need separate driver support.
2. Add one row to [the driver's device table](core/src/host/radio/rtw8822bu_ids.h) using the existing format. Use four hexadecimal digits for each ID and a readable brand, model and revision.
3. Run `npm ci` and `npm run build`. Check the setup list and try the browser picker with the device. Describe which steps you could test, including whether the Wii U paired.
4. Open a pull request against main and link the report. The automated check catches malformed or duplicate IDs. A maintainer reviews hardware evidence before merging.

The next Pages build uses the merged table for the driver, browser picker and setup list. Reports alone never enable devices.

## Other changes

Run `npm ci`, `npm run build`, `npx playwright install chromium` and `npm test` before submitting changes. Describe how to reproduce the issue and which browsers or devices you tested. For interface changes, include light and dark screenshots with private information removed.

Use your preferred public Git name and a GitHub no-reply address. Check both author and committer details before pushing. Never include settings files, console dumps, local build directories or access credentials.
