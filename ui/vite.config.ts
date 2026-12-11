import { fileURLToPath } from 'node:url';
import vue from '@vitejs/plugin-vue';
import { defineConfig } from 'vite';
import { chatMock } from './dev/chatMock.ts';

export default defineConfig({
  base: './',
  plugins: [vue(), chatMock()],
  build: {
    outDir: fileURLToPath(new URL('../web/dist', import.meta.url)),
    emptyOutDir: true,
  },
});
