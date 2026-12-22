/// <reference types="vitest/config" />
import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';
import { mockDevicePlugin } from './mock/plugin.ts';

// `npm run dev` proxies /api and /ws to a controller (DEVICE_URL, default http://rd6024.local);
// `npm run dev:mock` and `npm run preview:mock` serve the mock device in web/mock instead.
export default defineConfig(({ mode }) => {
  const mock = mode === 'mock';
  const device = process.env.DEVICE_URL ?? 'http://rd6024.local';
  return {
    plugins: [react(), ...(mock ? [mockDevicePlugin()] : [])],
    // the unit tests read the recording format's golden files (tools/tests/data) as data URLs
    assetsInclude: mode === 'test' ? ['**/*.rec', '**/*.bin', '**/tools/tests/data/*.csv'] : undefined,
    server: {
      host: true,
      proxy: mock
        ? undefined
        : {
            '/api': { target: device, changeOrigin: true },
            '/ws': { target: device, ws: true, changeOrigin: true },
          },
    },
    preview: { host: true },
    build: {
      outDir: 'dist',
      target: 'es2022',
      // the firmware serves every file gzipped: no source maps, no inlined module preload helper
      sourcemap: false,
      assetsInlineLimit: 4096,
      modulePreload: { polyfill: false },
      reportCompressedSize: true,
      rolldownOptions: {
        output: {
          // /assets/<name>.<hash>.<ext> (docs/spec/api.md: hashed, served immutable)
          entryFileNames: 'assets/[name].[hash].js',
          chunkFileNames: 'assets/[name].[hash].js',
          assetFileNames: 'assets/[name].[hash][extname]',
        },
      },
    },
    test: {
      include: ['test/**/*.test.ts'],
      environment: 'node',
      css: true,
    },
  };
});
