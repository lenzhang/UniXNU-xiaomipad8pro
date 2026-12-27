// SPDX-License-Identifier: MIT
// The browser workload for Dawn, which has no JavaScript here.
//   node record.mjs trace  TRACE [ROUNDS [ORDER [ID,...]]]   runs page/workload.js against a stand-in and writes down its WebGPU calls
//   replay TRACE ANSWERS                             (replay.mm) makes the same calls on Dawn's Metal backend
//   node record.mjs result TRACE ANSWERS RESULT      runs the workload again, now with Dawn's bytes and errors
// The workload never branches on what it reads, so both runs make the same calls; the second one checks that.
import { readFileSync, writeFileSync } from 'node:fs';
import { createRequire } from 'node:module';
const { runWorkload, interfaces } = createRequire(import.meta.url)('../page/workload.js');

const flags = {
  GPUBufferUsage: { MAP_READ: 1, MAP_WRITE: 2, COPY_SRC: 4, COPY_DST: 8, INDEX: 16, VERTEX: 32, UNIFORM: 64, STORAGE: 128, INDIRECT: 256, QUERY_RESOLVE: 512 },
  GPUTextureUsage: { COPY_SRC: 1, COPY_DST: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16 },
  GPUMapMode: { READ: 1, WRITE: 2 },
};
Object.assign(globalThis, flags);

function standIn(calls, answers) {
  const ids = new WeakMap();
  let next = 0, check = 0;
  const plain = value => {
    if (value === null || typeof value !== 'object') return value;
    if (ids.has(value)) return { $: ids.get(value) };
    if (ArrayBuffer.isView(value)) return { b: Buffer.from(value.buffer, value.byteOffset, value.byteLength).toString('base64') };
    if (Array.isArray(value)) return value.map(plain);
    return Object.fromEntries(Object.entries(value).map(([key, item]) => [key, plain(item)]));
  };
  const call = (self, method, args, result) => {
    const line = { s: ids.get(self), m: method, a: args.map(plain) };
    if (result) line.r = ids.get(result);
    const index = calls.length;
    calls.push(line);
    if (answers && JSON.stringify(line) !== JSON.stringify(answers.trace[check++]))
      throw new Error(`call ${index} (${method}) differs from the trace`);
    return answers?.of[index];
  };
  const returning = new Set(['createBuffer', 'createTexture', 'createShaderModule', 'createComputePipeline', 'createRenderPipeline',
    'getBindGroupLayout', 'createBindGroup', 'createSampler', 'createView', 'createCommandEncoder', 'createRenderBundleEncoder',
    'beginComputePass', 'beginRenderPass', 'finish']);
  const object = (fields = {}) => {
    const target = { ...fields };
    const self = new Proxy(target, { get(_, name) {
      if (name in target || typeof name === 'symbol' || name === 'then') return target[name];
      return (...args) => {
        if (name === 'getMappedRange') return Uint8Array.from(Buffer.from(target.bytes ?? '', 'base64')).buffer;
        const result = returning.has(name) ? object(name === 'createBuffer' ? { size: args[0].size } : {}) : undefined;
        const answer = call(self, name, args, result);
        if (name === 'mapAsync') {
          target.bytes = answer?.bytes ?? Buffer.alloc(target.size).toString('base64');
          return answer?.error ? Promise.reject(new Error(answer.error)) : Promise.resolve();
        }
        if (name === 'popErrorScope') return Promise.resolve(answer?.error ? { message: answer.error } : null);
        return result;
      };
    } });
    ids.set(self, next++);
    return self;
  };
  const queue = object(), lost = new Promise(resolve => { if (answers?.lost) resolve({ message: answers.lost }); });
  const device = object({ queue, lost });
  const features = new Set(['texture-compression-bc', 'shader-f16']);
  const adapter = { features, info: answers?.adapter ?? {}, requestDevice: async () => device };
  const gpu = { requestAdapter: async () => adapter, getPreferredCanvasFormat: () => 'bgra8unorm' };
  // A canvas is a texture here: Dawn's part of it. Presenting is the browser's.
  const canvas = (width, height) => ({ width, height, getContext: () => {
    let texture;
    return { configure({ format, usage }) { texture = device.createTexture({ format, usage, size: [width, height] }); },
             getCurrentTexture: () => texture };
  } });
  const scope = { ...flags };
  for (const name of interfaces) {
    const [type, method] = name.split('.');
    scope[type] ??= class {};
    if (method) scope[type].prototype[method] = () => {};
  }
  return { client: 'dawn', gpu, scope, canvas, now: () => performance.now() };
}

const [mode, trace, ...rest] = process.argv.slice(2);
if (mode === 'trace') {
  const calls = [], [rounds = 1, order = 'listed', ids] = rest;
  const options = { rounds: Number(rounds), order, only: ids?.split(',') };
  await runWorkload(standIn(calls), options);
  writeFileSync(trace, JSON.stringify({ options, calls }));
  console.log(`${calls.length} calls`);
} else if (mode === 'result') {
  const recorded = JSON.parse(readFileSync(trace)), answers = JSON.parse(readFileSync(rest[0])), calls = [];
  const env = standIn(calls, { ...answers, trace: recorded.calls });
  // An error scope is around each case: its two ends are Dawn's own clock.
  const times = answers.scopes;
  let ends = 0;
  env.now = () => times[ends++] ?? 0;
  const result = await runWorkload(env, recorded.options);
  writeFileSync(rest[1], JSON.stringify(result));
  console.log(`${Object.keys(result.cases).length} cases on ${result.adapter?.device || result.adapter?.description}`);
} else {
  throw new Error('usage: record.mjs trace TRACE [ROUNDS [ORDER [ID,...]]] | result TRACE ANSWERS RESULT');
}
