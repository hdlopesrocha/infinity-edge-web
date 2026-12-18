// Type declarations for the generated Emscripten module `ie_wasm.js`
// (`npm run wasm:build`). The generated file is committed so normal Web builds
// do not need Emscripten installed.

export interface IEWasmModule {
  HEAPU8: Uint8Array;
  HEAP32: Int32Array;
  HEAPF32: Float32Array;
  _malloc(size: number): number;
  _free(ptr: number): void;
  ccall(
    ident: string,
    returnType: 'number' | 'string' | null,
    argTypes: string[],
    args: unknown[],
  ): unknown;
  UTF8ToString(ptr: number, maxLength?: number): string;
}

declare function createIEWasm(moduleArg?: Record<string, unknown>): Promise<IEWasmModule>;
export default createIEWasm;
