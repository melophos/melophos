import { defineConfig, devices } from "@playwright/test";

// the installer page is plain files, so each test serves the folder itself (see installer.e2e.ts) and nothing is built.
// Chromium only: Web Serial is what the page relies on and Chrome and Edge are the browsers it tells people to use
export default defineConfig({
  testDir: ".",
  testMatch: "*.e2e.ts",
  fullyParallel: true,
  forbidOnly: Boolean(process.env["CI"]),
  // no retries: a test that fails once has found something, so it fails the run
  retries: 0,
  reporter: [["list"]],
  projects: [{ name: "chromium", use: { ...devices["Desktop Chrome"] } }],
});
