# ESP Web Tools 10.5.2

The installer page loads these files from here and from nowhere else. They are the `dist/web` folder of the published npm package `esp-web-tools@10.5.2` by the ESPHome maintainers ([esphome/esp-web-tools](https://github.com/esphome/esp-web-tools)), copied byte for byte with no change.

| What | Value |
| --- | --- |
| Source | `https://registry.npmjs.org/esp-web-tools/-/esp-web-tools-10.5.2.tgz` |
| Tarball integrity, as the registry publishes it | `sha512-i5qsHv1bnrb/9gmKEN7qIaDTMOMy6OctrgFVXStrU2s79erY2Z7IKydveNk0eDhQTarfwyR4eXspOUIF6kYawg==` |
| Files | 24 JavaScript files, each with its SHA-256 in [`SHA256SUMS`](SHA256SUMS) |
| Licence | Apache-2.0, in [`LICENSE`](LICENSE) |
| What the build bundles | [`THIRD-PARTY-NOTICES.txt`](THIRD-PARTY-NOTICES.txt) gives each package in it with its version, licence, copyright line, source and full licence text |

The build bundles lit, Material Web, the Improv Wi-Fi serial SDK, tslib and esptool-js. esptool-js brings pako, atob-lite and the flasher stubs it uploads to each chip. The stubs are the esp-flasher-stub 1.2.2 builds (Apache-2.0 or MIT): we compared all 14 with that release.

## The hashes in the page's policy

ESP Web Tools 10.5.2 sets three inline styles that the page's content security policy would otherwise block. `index.html` allows each one by its SHA-256 and nothing else inline:

| Inline style | Directive | Hash |
| --- | --- | --- |
| The `<style>` block of the logs console (`ewt-console`) | `style-src` | `sha256-jLz4m+bQtRRNYT1KB+4CQl0MJ8YH9uvYCYIZTXRQYXM=` |
| `style="width: 28px; vertical-align: middle;"` on the icons of the no-port dialog | `style-src-attr` with `'unsafe-hashes'` | `sha256-w68cv7ZL7DW/1c2v0g4i6aPlMi0iRw663JuMxEmNmU4=` |
| `style="fill:currentColor;"` on the paths inside those icons | `style-src-attr` with `'unsafe-hashes'` | `sha256-2PZQPqAcY6IE7H879XiZ2Hm3cBUNVB41T1m3kjNvN6E=` |

A hash covers the exact text, so it changes whenever a new version changes that style. The console's block holds the logs view's dark background and its scrolling (`.log` in `install-dialog-ChRWE6GU.js`), so a browser that drops it shows the logs unstyled. 10.4.0 needed `sha256-b2Omuoh2JkOIanVTAfAZHwUz9plh5wcKDvK2buVGrFQ=` for the same block.

To find the hashes for a new version, run the page test in [`../../e2e`](../../e2e) against it. Each check that fails names the hash it expected. A hash can also be worked out by hand: it is the base64 SHA-256 of the attribute's value or of the text between `<style>` and `</style>`, for example

```bash
printf '%s' 'fill:currentColor;' | openssl dgst -sha256 -binary | openssl base64 -A
```

## Checking the copy or moving to a new version

Run this from this folder. `npm pack` checks the download against the integrity the registry lists. The `openssl` line prints the tarball's own integrity to compare with the one written above.

```bash
work=$(mktemp -d)
npm pack esp-web-tools@10.5.2 --pack-destination "$work"
printf 'sha512-%s\n' "$(openssl dgst -sha512 -binary "$work/esp-web-tools-10.5.2.tgz" | openssl base64 -A)"
tar -xzf "$work/esp-web-tools-10.5.2.tgz" -C "$work"
(export LC_ALL=C; cd "$work/package/dist/web" && shasum -a 256 *.js) | diff - SHA256SUMS
rm -r "$work"
```

A new version goes in a new folder named after it, with its own licence, checksums, notices and this file. The same change points `index.html` at it, puts the new hashes in its policy and in the page test, then runs that test.
