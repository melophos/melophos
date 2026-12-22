# Installer page test

A browser test of [`../index.html`](../index.html). Each test serves the installer folder the way a host would (the page, its stylesheet, the vendored ESP Web Tools and a manifest) on `127.0.0.1` and replaces Web Serial with a fake port. No test writes to a board.

| Test | What it checks |
| --- | --- |
| A port picker closed without a choice | The exact policy, the no-port dialog, no policy report, requests to the page's origin only, the icon style hashes and the link colour |
| The dashboard and the logs view | The same through the dashboard and the logs view, the console's style hash and dark background and the button colour |
| The erase question | The same on the erase question and the red of the ticked erase box |
| A library that did not load | One message and no button, never the button with both messages |

The policy in the test is the page's policy word for word, so a change to one needs the same change to the other.

```bash
cd firmware/installer/e2e
npm ci
npx playwright install chromium
npx playwright test
```

CI runs it in the firmware job.
