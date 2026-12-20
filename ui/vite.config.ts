import { fileURLToPath } from 'node:url';
import vue from '@vitejs/plugin-vue';
import { defineConfig } from 'vite';

const target = process.env.SWARM_API_TARGET ?? 'http://127.0.0.1:1042';

export default defineConfig({
  base: './',
  plugins: [vue()],
  server: {
    proxy: {
      '/api/v1': target,
    },
  },
  build: {
    outDir: fileURLToPath(new URL('../web/dist', import.meta.url)),
    emptyOutDir: true,
  },
});
