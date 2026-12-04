import { fileURLToPath } from 'node:url';
import { build } from 'esbuild';

const root = new URL('../', import.meta.url);
await build({
  absWorkingDir: fileURLToPath(root),
  entryPoints: ['lib/api.ts'],
  bundle: true,
  platform: 'neutral',
  target: 'es2020',
  format: 'iife',
  globalName: 'bridge',
  keepNames: true,
  banner: { js: '// Generated from lib/ with npm run build.\n(function () {\n"use strict";' },
  footer: {
    js: 'if (typeof module === "object" && module.exports) module.exports = bridge.default;\nelse globalThis.ArkTS = bridge.default;\n})();',
  },
  outfile: 'build/index.js',
});
