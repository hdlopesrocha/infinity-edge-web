import { defineConfig } from 'vitest/config';
import { sharedShaderPlugin } from './tools/vite-shader-plugin.mjs';

export default defineConfig({
  plugins: [sharedShaderPlugin()],
  test: {
    include: ['tests/**/*.test.ts'],
    environment: 'node',
    // The converted assets under shared/assets are read from disk by the model
    // test; everything else is pure logic (no DOM needed).
    testTimeout: 20000,
  },
});
