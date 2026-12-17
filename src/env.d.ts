/// <reference types="vite/client" />

interface ImportMetaEnv {
  readonly BASE_URL: string;
}

interface ImportMeta {
  readonly env: ImportMetaEnv;
}

declare module '*.vue' {
  import type { DefineComponent } from 'vue';
  const component: DefineComponent<object, object, unknown>;
  export default component;
}

// Shared shader sources are transformed by tools/vite-shader-plugin.mjs into
// modules exporting the resolved WebGL 2 GLSL ES 3.00 source.
declare module '*.vert' { const src: string; export default src; }
declare module '*.frag' { const src: string; export default src; }
declare module '*.glsl' { const src: string; export default src; }
