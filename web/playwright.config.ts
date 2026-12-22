import { defineConfig } from '@playwright/test';

// Browser tests against the built UI and the mock device (vite preview --mode mock).
// E2E_PORT: another port, so two checkouts can run their tests at the same time.
const PORT = Number(process.env.E2E_PORT ?? 4179);

export default defineConfig({
  testDir: 'e2e',
  timeout: 90_000,
  expect: { timeout: 10_000 },
  fullyParallel: false,
  workers: 1,
  retries: process.env.CI ? 1 : 0,
  reporter: process.env.CI ? [['list'], ['github']] : 'list',
  use: {
    baseURL: `http://127.0.0.1:${PORT}`,
    trace: 'retain-on-failure',
  },
  projects: [{ name: 'chromium', use: { browserName: 'chromium' } }],
  webServer: {
    command: `npx vite build --logLevel warn && npx vite preview --mode mock --port ${PORT} --strictPort --host 127.0.0.1`,
    env: { MOCK_PIN: 'on' }, // the tests exercise the admin PIN prompts (mock/plugin.ts)
    url: `http://127.0.0.1:${PORT}/api/status`,
    reuseExistingServer: !process.env.CI,
    timeout: 120_000,
  },
});
