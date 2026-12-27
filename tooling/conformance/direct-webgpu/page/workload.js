// SPDX-License-Identifier: MIT
// A deterministic WebGPU workload on the public browser API. Every case reads its result back and records the bytes; the
// verdict is compare.py's, against reference.py, never this file's. Buffers a copy writes into hold a sentinel first, so
// that the bytes beside the result count too. ../record.mjs runs the same file for Dawn.
'use strict';

const SENTINEL = 0xee;
const cases = [];
const add = (id, run, needs = []) => cases.push({ id, run, needs });

// Never 0 and never the sentinel; the same function is in reference.py.
function noise(count, seed) {
  const bytes = new Uint8Array(count);
  for (let i = 0; i < count; ++i) bytes[i] = ((i * 167 + seed * 59 + (i >> 8) * 13 + 1) & 0x7f) | 1;
  return bytes;
}
const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');
// The runs that differ from the sentinel, as [offset, hex], and the length.
function sparse(bytes) {
  const runs = [];
  for (let i = 0; i < bytes.length;) {
    if (bytes[i] === SENTINEL) { ++i; continue; }
    let end = i;
    while (end < bytes.length && bytes[end] !== SENTINEL) ++end;
    runs.push([i, hex(bytes.subarray(i, end))]);
    i = end;
  }
  return { length: bytes.length, runs };
}

class Test {
  constructor(device, env) {
    this.device = device;
    this.env = env;
    this.outputs = {};
    this.garbage = [];
  }
  keep(object) { this.garbage.push(object); return object; }
  buffer(contents, usage) {
    const size = typeof contents === 'number' ? contents : contents.byteLength;
    const buffer = this.keep(this.device.createBuffer({ size, usage: usage | GPUBufferUsage.COPY_DST | GPUBufferUsage.COPY_SRC }));
    this.device.queue.writeBuffer(buffer, 0, typeof contents === 'number' ? new Uint8Array(size).fill(SENTINEL) : contents);
    return buffer;
  }
  texture(format, size, usage, more = {}) {
    return this.keep(this.device.createTexture({ format, size, usage: usage | GPUTextureUsage.COPY_SRC, ...more }));
  }
  submit(encode) {
    const encoder = this.device.createCommandEncoder();
    encode(encoder);
    this.device.queue.submit([encoder.finish()]);
  }
  async out(name, buffer) {
    const staging = this.keep(this.device.createBuffer({ size: buffer.size, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST }));
    this.submit(encoder => encoder.copyBufferToBuffer(buffer, 0, staging, 0, buffer.size));
    await staging.mapAsync(GPUMapMode.READ);
    this.outputs[name] = sparse(new Uint8Array(staging.getMappedRange().slice(0)));
    staging.unmap();
  }
  compute(code, entryPoint = 'main') {
    return this.device.createComputePipeline({ layout: 'auto', compute: { module: this.device.createShaderModule({ code }), entryPoint } });
  }
  bind(pipeline, resources, group = 0) {
    return this.device.createBindGroup({ layout: pipeline.getBindGroupLayout(group),
      entries: resources.map((r, binding) => ({ binding, resource: r })) });
  }
  dispatch(encoder, pipeline, group, ...counts) {
    const pass = encoder.beginComputePass();
    pass.setPipeline(pipeline);
    pass.setBindGroup(0, group);
    pass.dispatchWorkgroups(...counts);
    pass.end();
  }
  destroy() { for (const object of this.garbage) object.destroy(); }
}

// ---- buffers (W-163): each copy reads what the write or copy before it wrote

for (const bytes of [16, 64, 144, 192, 4096])
  add(`buffer.chain.${bytes}`, async t => {
    const data = noise(bytes, bytes);
    const first = t.buffer(data, 0), second = t.buffer(bytes, 0), third = t.buffer(bytes + 16, 0);
    await t.out('written', first); // before any other use of it
    t.submit(encoder => {
      encoder.clearBuffer(second);
      encoder.copyBufferToBuffer(first, 0, second, 0, bytes);
      encoder.copyBufferToBuffer(second, 0, third, 0, bytes);
    });
    await t.out('copied', third);
  });

add('buffer.rewrite', async t => {
  // One buffer written four times and copied after each write, none of it waited for.
  const source = t.buffer(64, 0), all = t.buffer(256, 0);
  for (let i = 0; i < 4; ++i) {
    t.device.queue.writeBuffer(source, 0, noise(64, i));
    t.submit(encoder => encoder.copyBufferToBuffer(source, 0, all, 64 * i, 64));
  }
  await t.out('all', all);
});

// ---- compute: the type layouts of ComputeLayoutMemoryBufferTests.NonStructMember

const layouts = [ // name, WGSL type, bytes
  ['vec3i', 'vec3<i32>', 12], ['vec3f', 'vec3<f32>', 12], ['vec2f', 'vec2<f32>', 8], ['array-u32-2', 'array<u32, 2>', 8],
  ['array-vec3f-3', 'array<vec3<f32>, 3>', 48], ['mat2x2f', 'mat2x2<f32>', 16], ['mat2x3f', 'mat2x3<f32>', 32],
  ['mat3x3f', 'mat3x3<f32>', 48], ['mat4x2f', 'mat4x2<f32>', 32], ['mat4x3f', 'mat4x3<f32>', 64], ['mat4x4f', 'mat4x4<f32>', 64],
  ['array-mat3x3f-3', 'array<mat3x3<f32>, 3>', 144], ['array-mat4x3f-3', 'array<mat4x3<f32>, 3>', 192],
  ['mat4x2h', 'mat4x2<f16>', 16], ['mat4x4h', 'mat4x4<f16>', 32],
];
for (const [name, type, bytes] of layouts)
  for (const space of ['storage', 'uniform']) {
    const half = type.includes('f16');
    if (space === 'uniform' && name === 'array-u32-2') continue; // its stride is no uniform layout
    add(`compute.layout.${space}.${name}`, async t => {
      const pipeline = t.compute(`${half ? 'enable f16;' : ''}
        @group(0) @binding(0) var<${space === 'uniform' ? 'uniform' : 'storage, read'}> source: ${type};
        @group(0) @binding(1) var<storage, read_write> result: ${type};
        @compute @workgroup_size(1) fn main() { result = source; }`);
      // Normal numbers of either width: a NaN or a denormal need not keep its bits.
      const data = half ? Uint16Array.from({ length: bytes / 2 }, (_, i) => 0x3c00 + 0x51 * i) : noise(bytes, 21);
      const source = t.buffer(data, space === 'uniform' ? GPUBufferUsage.UNIFORM : GPUBufferUsage.STORAGE);
      const result = t.buffer((bytes + 31) & ~15, GPUBufferUsage.STORAGE);
      await t.out('source', source);
      t.submit(encoder => t.dispatch(encoder, pipeline, t.bind(pipeline, [{ buffer: source }, { buffer: result }]), 1));
      await t.out('result', result);
    }, half ? ['shader-f16'] : []);
  }

add('compute.copy-between-passes', async t => {
  // Pass, copy, pass, copy: each copy takes the state between the two passes around it.
  const pipeline = t.compute(`@group(0) @binding(0) var<storage, read_write> words: array<u32, 16>;
    @compute @workgroup_size(16) fn main(@builtin(local_invocation_index) i: u32) { words[i] = words[i] * 3u + i; }`);
  const words = t.buffer(new Uint32Array(16).fill(1), GPUBufferUsage.STORAGE), kept = t.buffer(192, 0);
  t.submit(encoder => {
    for (let i = 0; i < 3; ++i) {
      t.dispatch(encoder, pipeline, t.bind(pipeline, [{ buffer: words }]), 1);
      encoder.copyBufferToBuffer(words, 0, kept, 64 * i, 64);
    }
  });
  await t.out('kept', kept);
});

add('compute.indirect', async t => {
  // The counts come from writeBuffer, then from a shader, then from a copy.
  const count = t.compute(`@group(0) @binding(0) var<storage, read_write> hits: array<atomic<u32>, 16>;
    @compute @workgroup_size(1) fn main(@builtin(workgroup_id) id: vec3<u32>) {
      atomicAdd(&hits[id.x + 4u * id.y], 1u + id.z);
    }`);
  const make = t.compute(`@group(0) @binding(0) var<storage, read_write> counts: array<u32, 4>;
    @compute @workgroup_size(1) fn main() { counts[0] = 2u; counts[1] = 3u; counts[2] = 2u; }`);
  const counts = t.buffer(new Uint32Array([4, 1, 1, 0]), GPUBufferUsage.INDIRECT | GPUBufferUsage.STORAGE);
  const next = t.buffer(new Uint32Array([1, 4, 3, 0]), 0);
  const hits = t.buffer(new Uint32Array(16), GPUBufferUsage.STORAGE), kept = t.buffer(192, 0);
  const group = t.bind(count, [{ buffer: hits }]);
  const run = (encoder, i) => {
    encoder.clearBuffer(hits);
    const pass = encoder.beginComputePass();
    pass.setPipeline(count);
    pass.setBindGroup(0, group);
    pass.dispatchWorkgroupsIndirect(counts, 0);
    pass.end();
    encoder.copyBufferToBuffer(hits, 0, kept, 64 * i, 64);
  };
  t.submit(encoder => {
    run(encoder, 0);
    t.dispatch(encoder, make, t.bind(make, [{ buffer: counts }]), 1);
    run(encoder, 1);
    encoder.copyBufferToBuffer(next, 0, counts, 0, 16);
    run(encoder, 2);
  });
  await t.out('kept', kept);
});

// ---- texture copies: padded rows, layers, volumes, aspects

const rows = [['r8unorm', 1], ['rg8unorm', 2], ['rgba8unorm', 4], ['rgba16uint', 8], ['rgba32float', 16]];
for (const [format, texel] of rows)
  add(`texture.padded.${format}`, async t => {
    const image = t.texture(format, [9, 8, 2], GPUTextureUsage.COPY_DST);
    const source = t.buffer(noise(16 * texel + 256 * 6 * 2, texel), 0), back = t.buffer(32 * texel + 512 * 7 * 2, 0);
    const at = { texture: image, origin: [2, 1, 0] }, size = [7, 5, 2];
    t.submit(encoder => {
      encoder.copyBufferToTexture({ buffer: source, offset: 16 * texel, bytesPerRow: 256, rowsPerImage: 6 }, at, size);
      encoder.copyTextureToBuffer(at, { buffer: back, offset: 32 * texel, bytesPerRow: 512, rowsPerImage: 7 }, size);
    });
    await t.out('back', back);
  });

add('texture.write-texture', async t => {
  // The client's rows are neither 256 bytes nor even; the second write lies inside the first.
  const image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.COPY_DST), back = t.buffer(256 * 8, 0);
  t.device.queue.writeTexture({ texture: image }, noise(71 * 8, 5), { bytesPerRow: 71 }, [16, 8]);
  t.device.queue.writeTexture({ texture: image, origin: [3, 2] }, noise(4 + 21 * 3, 6), { offset: 4, bytesPerRow: 21 }, [5, 3]);
  t.submit(encoder => encoder.copyTextureToBuffer({ texture: image }, { buffer: back, bytesPerRow: 256 }, [16, 8]));
  await t.out('back', back);
});

add('texture.volume', async t => {
  const image = t.texture('rgba8unorm', [8, 6, 5], GPUTextureUsage.COPY_DST, { dimension: '3d' });
  const source = t.buffer(noise(256 * 5 * 3, 9), 0), back = t.buffer(256 * 4 * 3, 0);
  t.submit(encoder => {
    encoder.copyBufferToTexture({ buffer: source, bytesPerRow: 256, rowsPerImage: 5 }, { texture: image, origin: [1, 2, 1] }, [6, 4, 3]);
    encoder.copyTextureToBuffer({ texture: image, origin: [1, 2, 1] }, { buffer: back, bytesPerRow: 256, rowsPerImage: 4 }, [6, 4, 3]);
  });
  await t.out('back', back);
});

add('texture.between-mips', async t => {
  const source = t.texture('rgba8unorm', [16, 16], GPUTextureUsage.COPY_DST, { mipLevelCount: 3 });
  const target = t.texture('rgba8unorm', [8, 8, 2], GPUTextureUsage.COPY_DST), back = t.buffer(256 * 8 * 2, 0);
  t.device.queue.writeTexture({ texture: source, mipLevel: 1 }, noise(256, 31), { bytesPerRow: 32 }, [8, 8]);
  t.device.queue.writeTexture({ texture: target }, noise(512, 32), { bytesPerRow: 32, rowsPerImage: 8 }, [8, 8, 2]);
  t.submit(encoder => {
    encoder.copyTextureToTexture({ texture: source, mipLevel: 1, origin: [1, 2] }, { texture: target, origin: [3, 4, 1] }, [4, 3]);
    encoder.copyTextureToBuffer({ texture: target }, { buffer: back, bytesPerRow: 256, rowsPerImage: 8 }, [8, 8, 2]);
  });
  await t.out('back', back);
});

// A format with one aspect may be named by it: WebKit passes that on to Metal.
for (const [format, texel, aspects] of [['depth16unorm', 2, ['all', 'depth-only']], ['stencil8', 1, ['all', 'stencil-only']],
                                        ['depth24plus-stencil8', 1, ['stencil-only']]])
  for (const aspect of aspects) {
    add(`aspect.${format}.${aspect}.buffer`, async t => {
      const image = t.texture(format, [5, 3, 2], GPUTextureUsage.COPY_DST);
      const source = t.buffer(noise(256 * 4 * 2, 41), 0), back = t.buffer(512 * 3 * 2, 0);
      t.submit(encoder => {
        encoder.copyBufferToTexture({ buffer: source, bytesPerRow: 256, rowsPerImage: 4 }, { texture: image, aspect }, [5, 3, 2]);
        encoder.copyTextureToBuffer({ texture: image, aspect }, { buffer: back, bytesPerRow: 512, rowsPerImage: 3 }, [5, 3, 2]);
      });
      await t.out('back', back);
    });
    add(`aspect.${format}.${aspect}.queue`, async t => {
      const image = t.texture(format, [5, 3], GPUTextureUsage.COPY_DST), back = t.buffer(256 * 3, 0);
      t.device.queue.writeTexture({ texture: image, aspect }, noise(6 * texel * 3, 42), { bytesPerRow: 6 * texel }, [5, 3]);
      t.submit(encoder => encoder.copyTextureToBuffer({ texture: image, aspect }, { buffer: back, bytesPerRow: 256 }, [5, 3]));
      await t.out('back', back);
    });
  }

add('depth16.oversized-rows', async t => {
  // DepthCopyFromBufferTests: a row length above Metal's limit of 2^18.
  const bytesPerRow = (1 << 18) + 256, size = bytesPerRow + 8;
  const image = t.texture('depth16unorm', [4, 2], GPUTextureUsage.COPY_DST);
  const data = new Uint8Array(size).fill(SENTINEL);
  data.set(noise(8, 51), 0);
  data.set(noise(8, 52), bytesPerRow);
  const source = t.buffer(data, 0), back = t.buffer(size, 0);
  t.submit(encoder => {
    encoder.copyBufferToTexture({ buffer: source, bytesPerRow }, { texture: image }, [4, 2]);
    encoder.copyTextureToBuffer({ texture: image }, { buffer: back, bytesPerRow }, [4, 2]);
  });
  await t.out('back', back);
});

add('depth16.sampled', async t => {
  // The stored 16 bits as a shader sees them, scaled back.
  const image = t.texture('depth16unorm', [8, 1], GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING);
  const source = t.buffer(new Uint16Array([0, 1, 255, 256, 15073, 32767, 32768, 65535]), 0);
  const result = t.buffer(48, GPUBufferUsage.STORAGE);
  const pipeline = t.compute(`@group(0) @binding(0) var image: texture_depth_2d;
    @group(0) @binding(1) var<storage, read_write> result: array<u32>;
    @compute @workgroup_size(8) fn main(@builtin(local_invocation_index) i: u32) {
      result[i] = u32(round(textureLoad(image, vec2<u32>(i, 0u), 0) * 65535.0));
    }`);
  t.submit(encoder => {
    encoder.copyBufferToTexture({ buffer: source, bytesPerRow: 256 }, { texture: image }, [8, 1]);
    t.dispatch(encoder, pipeline, t.bind(pipeline, [image.createView(), { buffer: result }]), 1);
  });
  await t.out('result', result);
});

// ---- block formats: a mip of one texel holds a whole block, and a block's neighbours stay

const blocks = { // one block that decodes to opaque red (BC4 and BC5 have no alpha: it reads as 1)
  'bc1-rgba-unorm': '00f800f800000000', 'bc3-rgba-unorm-srgb': 'ffff00000000000000f800f800000000',
  'bc4-r-snorm': '7f7f000000000000', 'bc5-rg-snorm': '7f7f0000000000000000000000000000',
  'bc6h-rgb-ufloat': 'e33d0000780000000000000000000000', 'bc6h-rgb-float': '031f00003e0000000000000000000000',
};
const fromHex = text => Uint8Array.from(text.match(/../g), pair => parseInt(pair, 16));
for (const [format, text] of Object.entries(blocks)) {
  const block = fromHex(text);
  add(`block.${format}.1x1`, async t => {
    const image = t.texture(format, [4, 4], GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING, { mipLevelCount: 3 });
    const source = t.buffer(block, 0), back = t.buffer(256, 0), result = t.buffer(16, GPUBufferUsage.STORAGE);
    const pipeline = t.compute(`@group(0) @binding(0) var image: texture_2d<f32>;
      @group(0) @binding(1) var<storage, read_write> result: array<u32>;
      @compute @workgroup_size(1) fn main() { result[0] = pack4x8unorm(textureLoad(image, vec2<u32>(0u, 0u), 2)); }`);
    t.submit(encoder => {
      encoder.copyBufferToTexture({ buffer: source, bytesPerRow: 256 }, { texture: image, mipLevel: 2 }, [4, 4]);
      t.dispatch(encoder, pipeline, t.bind(pipeline, [image.createView(), { buffer: result }]), 1);
      encoder.copyTextureToBuffer({ texture: image, mipLevel: 2 }, { buffer: back, bytesPerRow: 256 }, [4, 4]);
    });
    await t.out('sampled', result);
    await t.out('back', back);
  }, ['texture-compression-bc']);
  add(`block.${format}.neighbours`, async t => {
    const bytes = block.length, image = t.texture(format, [12, 8], GPUTextureUsage.COPY_DST);
    const other = t.texture(format, [8, 8], GPUTextureUsage.COPY_DST), back = t.buffer(512, 0);
    t.device.queue.writeTexture({ texture: image }, noise(bytes * 6, 61), { bytesPerRow: bytes * 3 }, [12, 8]);
    t.device.queue.writeTexture({ texture: other }, noise(bytes * 4, 62), { bytesPerRow: bytes * 2 }, [8, 8]);
    t.submit(encoder => {
      encoder.copyTextureToTexture({ texture: other, origin: [4, 4] }, { texture: image, origin: [4, 0] }, [4, 4]);
      encoder.copyTextureToBuffer({ texture: image }, { buffer: back, bytesPerRow: 256 }, [12, 8]);
    });
    await t.out('back', back);
  }, ['texture-compression-bc']);
}

// ---- rendering. Every rectangle has whole-pixel edges and every colour is a multiple of 1/255: the result is exact.

const attachment = (view, loadOp = 'clear', more = {}) =>
  ({ colorAttachments: [{ view, loadOp, storeOp: 'store', clearValue: [0, 0, 0, 1], ...more }] });

// A 16x8 image of rectangles: corner and size in pixels and a colour for each instance.
const rectangles = `struct Rect { box: vec4<f32>, color: vec4<f32> }
  struct Out { @builtin(position) at: vec4<f32>, @location(0) @interpolate(flat) color: vec4<f32> }
  @group(0) @binding(0) var<RECTS> rects: array<Rect, 4>;
  @vertex fn vs(@location(0) corner: vec2<f32>, @builtin(instance_index) i: u32) -> Out {
    let p = rects[i].box.xy + corner * rects[i].box.zw;
    return Out(vec4<f32>(p.x / 8.0 - 1.0, 1.0 - p.y / 4.0, 0.0, 1.0), rects[i].color);
  }
  @fragment fn fs(in: Out) -> @location(0) vec4<f32> { return in.color; }`;
const corners = new Float32Array([0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1]);
// Frame f: a rectangle that moves and one that grows, in colours of their own.
function rects(f) {
  const color = (r, g, b) => [r / 255, g / 255, b / 255, 1];
  return new Float32Array([
    f, 1, 2, 3, ...color(20 + 40 * f, 200, 30), 8, f, f + 1, 2, ...color(10, 60 * f, 250),
    12, 6, 4, 1, ...color(255, 255, 0), f * 2, 7, 1, 1, ...color(0, 255, 255)]);
}
class Scene {
  constructor(t, format = 'rgba8unorm', space = 'uniform') {
    this.t = t;
    this.format = format;
    const module = t.device.createShaderModule({ code: rectangles.replace('RECTS', space === 'uniform' ? 'uniform' : 'storage, read') });
    this.pipeline = t.device.createRenderPipeline({ layout: 'auto', vertex: { module, entryPoint: 'vs',
      buffers: [{ arrayStride: 8, attributes: [{ shaderLocation: 0, offset: 0, format: 'float32x2' }] }] },
      fragment: { module, entryPoint: 'fs', targets: [{ format }] } });
    this.vertices = t.buffer(corners, GPUBufferUsage.VERTEX);
    this.data = t.buffer(rects(0), GPUBufferUsage.UNIFORM | GPUBufferUsage.STORAGE);
    this.group = t.bind(this.pipeline, [{ buffer: this.data }]);
  }
  bundle(draw, group = this.group) {
    const encoder = this.t.device.createRenderBundleEncoder({ colorFormats: [this.format] });
    encoder.setPipeline(this.pipeline);
    encoder.setVertexBuffer(0, this.vertices);
    encoder.setBindGroup(0, group);
    draw(encoder);
    return encoder.finish();
  }
  render(encoder, view, bundles, loadOp) {
    const pass = encoder.beginRenderPass(attachment(view, loadOp));
    pass.executeBundles(bundles);
    pass.end();
  }
}
const imageBytes = 256 * 8;
const keepImage = (encoder, texture, buffer, index) =>
  encoder.copyTextureToBuffer({ texture }, { buffer, offset: index * imageBytes, bytesPerRow: 256 }, [16, 8]);

add('bundle.repeated', async t => {
  // One bundle in five submissions whose arguments change between them. Nothing waits for the GPU.
  const scene = new Scene(t), image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.RENDER_ATTACHMENT);
  const bundle = scene.bundle(b => { b.draw(6, 2); b.draw(6, 1, 0, 2); }), all = t.buffer(imageBytes * 5, 0);
  for (let f = 0; f < 5; ++f) {
    t.device.queue.writeBuffer(scene.data, 0, rects(f));
    t.submit(encoder => { scene.render(encoder, image.createView(), [bundle]); keepImage(encoder, image, all, f); });
  }
  await t.out('frames', all);
});

add('bundle.copied-arguments', async t => {
  // The arguments change inside one command buffer: pass, copy, pass, copy, pass.
  const scene = new Scene(t), image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.RENDER_ATTACHMENT);
  const bundle = scene.bundle(b => b.draw(6, 4)), all = t.buffer(imageBytes * 3, 0);
  const next = [1, 2].map(f => t.buffer(rects(f), 0));
  t.submit(encoder => {
    for (let f = 0; f < 3; ++f) {
      if (f) encoder.copyBufferToBuffer(next[f - 1], 0, scene.data, 0, 128);
      scene.render(encoder, image.createView(), [bundle]);
      keepImage(encoder, image, all, f);
    }
  });
  await t.out('frames', all);
});

add('bundle.rebuilt', async t => {
  // A new argument buffer and bundle for each frame, the old buffer destroyed at once: its memory can come back.
  const scene = new Scene(t), image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.RENDER_ATTACHMENT);
  const all = t.buffer(imageBytes * 5, 0);
  for (let f = 0; f < 5; ++f) {
    const data = t.device.createBuffer({ size: 128, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
    t.device.queue.writeBuffer(data, 0, rects(4 - f));
    const bundle = scene.bundle(b => b.draw(6, 3), t.bind(scene.pipeline, [{ buffer: data }]));
    t.submit(encoder => { scene.render(encoder, image.createView(), [bundle]); keepImage(encoder, image, all, f); });
    data.destroy();
  }
  await t.out('frames', all);
});

add('bundle.order', async t => {
  // Two bundles over each other in both orders, then a pass that loads this image and runs one of them twice.
  const scene = new Scene(t), image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.RENDER_ATTACHMENT);
  const over = t.buffer(new Float32Array([0, 0, 8, 4, 0, 0, 1, 1, ...new Array(24).fill(0)]), GPUBufferUsage.UNIFORM);
  const first = scene.bundle(b => b.draw(6, 2)), second = scene.bundle(b => b.draw(6, 1), t.bind(scene.pipeline, [{ buffer: over }]));
  const third = scene.bundle(b => b.draw(6, 1, 0, 3));
  const all = t.buffer(imageBytes * 3, 0);
  t.device.queue.writeBuffer(scene.data, 0, rects(3));
  t.submit(encoder => {
    scene.render(encoder, image.createView(), [first, second]);
    keepImage(encoder, image, all, 0);
    scene.render(encoder, image.createView(), [second, first]);
    keepImage(encoder, image, all, 1);
    scene.render(encoder, image.createView(), [second, third, second], 'load');
    keepImage(encoder, image, all, 2);
  });
  await t.out('frames', all);
});

add('bundle.indirect', async t => {
  // A bundle of indirect draws. A shader writes their arguments before each pass that replays it.
  const scene = new Scene(t, 'rgba8unorm', 'storage'), image = t.texture('rgba8unorm', [16, 8], GPUTextureUsage.RENDER_ATTACHMENT);
  const indices = t.buffer(new Uint16Array([0, 1, 2, 3, 4, 5]), GPUBufferUsage.INDEX);
  const args = t.buffer(new Uint32Array(12), GPUBufferUsage.INDIRECT | GPUBufferUsage.STORAGE);
  const frame = t.buffer(new Uint32Array(4), GPUBufferUsage.UNIFORM);
  const make = t.compute(`@group(0) @binding(0) var<storage, read_write> args: array<u32, 12>;
    @group(0) @binding(1) var<uniform> frame: vec4<u32>;
    @compute @workgroup_size(1) fn main() {
      args[0] = 6u; args[1] = frame.x % 3u;            // draw: vertices, instances
      args[4] = 6u; args[5] = 3u + (frame.x & 1u);     // drawIndexed: indices, instances
    }`);
  const plain = scene.bundle(b => b.drawIndirect(args, 0)), indexed = scene.bundle(b => {
    b.setIndexBuffer(indices, 'uint16');
    b.drawIndexedIndirect(args, 16);
  });
  const all = t.buffer(imageBytes * 6, 0);
  for (let f = 0; f < 3; ++f) {
    t.device.queue.writeBuffer(scene.data, 0, rects(f + 1));
    t.device.queue.writeBuffer(frame, 0, new Uint32Array([f, 0, 0, 0]));
    t.submit(encoder => {
      t.dispatch(encoder, make, t.bind(make, [{ buffer: args }, { buffer: frame }]), 1);
      [plain, indexed].forEach((bundle, i) => {
        scene.render(encoder, image.createView(), [bundle]);
        keepImage(encoder, image, all, 2 * f + i);
      });
    });
  }
  await t.out('frames', all);
});

add('render.resolve-twice', async t => {
  // MultisampledRenderingTest.ResolveOneMultisampledTextureTwice, with rectangles that cover whole pixels.
  const device = t.device, module = device.createShaderModule({ code: `
    @vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> {
      return vec4<f32>(select(-1.0, 0.0, (i & 1u) == 1u), select(-1.0, 1.0, i > 1u), 0.0, 1.0);
    }
    @fragment fn fs() -> @location(0) vec4<f32> { return vec4<f32>(0.0, 0.8, 0.0, 0.8); }` });
  const pipeline = device.createRenderPipeline({ layout: 'auto', vertex: { module, entryPoint: 'vs' }, primitive: { topology: 'triangle-strip' },
    multisample: { count: 4 }, fragment: { module, entryPoint: 'fs', targets: [{ format: 'rgba8unorm' }] } });
  const samples = t.texture('rgba8unorm', [8, 4], GPUTextureUsage.RENDER_ATTACHMENT, { sampleCount: 4, usage: GPUTextureUsage.RENDER_ATTACHMENT });
  const [one, two] = [0, 1].map(() => t.texture('rgba8unorm', [8, 4], GPUTextureUsage.RENDER_ATTACHMENT));
  const all = t.buffer(256 * 4 * 2, 0);
  t.submit(encoder => {
    const draw = encoder.beginRenderPass(attachment(samples.createView(), 'clear', { resolveTarget: one.createView() }));
    draw.setPipeline(pipeline);
    draw.draw(4);
    draw.end();
    encoder.beginRenderPass(attachment(samples.createView(), 'load', { resolveTarget: two.createView() })).end();
    [one, two].forEach((texture, i) =>
      encoder.copyTextureToBuffer({ texture }, { buffer: all, offset: 1024 * i, bytesPerRow: 256 }, [8, 4]));
  });
  await t.out('resolved', all);
});

// ---- canvases

const present = { // a texture of 4x4 texels over the whole canvas, texel edges on pixel edges
  code: `struct Out { @builtin(position) at: vec4<f32>, @location(0) uv: vec2<f32> }
    @group(0) @binding(0) var image: texture_2d<f32>;
    @group(0) @binding(1) var nearest: sampler;
    @vertex fn vs(@builtin(vertex_index) i: u32) -> Out {
      let p = vec2<f32>(f32(i & 1u), f32(i >> 1u));
      return Out(vec4<f32>(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0), p);
    }
    @fragment fn fs(in: Out) -> @location(0) vec4<f32> { return textureSample(image, nearest, in.uv); }`,
  texels(frame) { // full channels only: colour management leaves them alone
    const bytes = new Uint8Array(64);
    for (let i = 0; i < 16; ++i)
      bytes.set([(i + frame) & 1 ? 255 : 0, (i >> 1) + frame & 1 ? 255 : 0, i >> 2 & 1 ? 255 : 0, 255], 4 * i);
    return bytes;
  },
  setup(t, usage) {
    const canvas = t.env.canvas(16, 16), context = canvas.getContext('webgpu'), format = t.env.gpu.getPreferredCanvasFormat();
    context.configure({ device: t.device, format, usage, alphaMode: 'opaque' });
    const module = t.device.createShaderModule({ code: this.code });
    const pipeline = t.device.createRenderPipeline({ layout: 'auto', vertex: { module, entryPoint: 'vs' }, primitive: { topology: 'triangle-strip' },
      fragment: { module, entryPoint: 'fs', targets: [{ format }] } });
    const image = t.texture('rgba8unorm', [4, 4], GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING);
    const encoder = t.device.createRenderBundleEncoder({ colorFormats: [format] });
    encoder.setPipeline(pipeline);
    encoder.setBindGroup(0, t.bind(pipeline, [image.createView(), t.device.createSampler()]));
    encoder.draw(4);
    const bundle = encoder.finish();
    return { canvas, context, format, draw: (frame, more = () => {}) => {
      t.device.queue.writeTexture({ texture: image }, this.texels(frame), { bytesPerRow: 16 }, [4, 4]);
      t.submit(commands => {
        const texture = context.getCurrentTexture(), pass = commands.beginRenderPass(attachment(texture.createView()));
        pass.executeBundles([bundle]);
        pass.end();
        more(commands, texture);
      });
    } };
  },
};

add('canvas.textured', async t => {
  // The canvas's own texture, read by WebGPU before the page presents it. Its bytes are in the canvas's format.
  const { format, draw } = present.setup(t, GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC), back = t.buffer(256 * 16, 0);
  draw(1, (encoder, texture) => encoder.copyTextureToBuffer({ texture }, { buffer: back, bytesPerRow: 256 }, [16, 16]));
  await t.out(format, back);
});

add('canvas.presented', async t => {
  // Four presented frames as the page sees them: a 2D canvas takes each one before and after its present.
  const { canvas, draw } = present.setup(t, GPUTextureUsage.RENDER_ATTACHMENT);
  for (let frame = 0; frame < 4; ++frame) {
    draw(frame);
    t.outputs[`drawn${frame}`] = sparse(t.env.pixels(canvas));
    await t.env.presented();
    t.outputs[`presented${frame}`] = sparse(t.env.pixels(canvas));
  }
}, ['presentation']);

// ---- running

// The browser API a case may call. A missing one is a result, not an exception somewhere in a case.
const interfaces = ['GPUBufferUsage', 'GPUTextureUsage', 'GPUMapMode', 'GPUDevice.createRenderBundleEncoder', 'GPUDevice.createComputePipeline',
  'GPUDevice.createRenderPipeline', 'GPURenderPassEncoder.executeBundles', 'GPURenderBundleEncoder.drawIndirect',
  'GPURenderBundleEncoder.drawIndexedIndirect', 'GPUComputePassEncoder.dispatchWorkgroupsIndirect', 'GPUCommandEncoder.clearBuffer',
  'GPUCommandEncoder.copyBufferToBuffer', 'GPUCommandEncoder.copyBufferToTexture', 'GPUCommandEncoder.copyTextureToBuffer',
  'GPUCommandEncoder.copyTextureToTexture', 'GPUQueue.writeBuffer', 'GPUQueue.writeTexture', 'GPUCanvasContext.getCurrentTexture'];
function missingInterfaces(scope) {
  return interfaces.filter(name => {
    const [type, method] = name.split('.');
    return !(type in scope) || (method && !(method in scope[type].prototype));
  });
}

// OPTIONS: rounds, order ('listed', 'reverse', or a seed), only (a list of ids). ENV: client, gpu, scope, now(),
// canvas(width, height) and, where a page presents, presented() and pixels(canvas). Returns { client, adapter, missing, cases: { id: { status, variants: [{ rounds, outputs | error }], ms } } }.
async function runWorkload(env, options = {}, progress = () => {}) {
  const report = { workload: 1, client: env.client, order: String(options.order ?? 'listed'), rounds: options.rounds ?? 1, cases: {} };
  if (options.only) report.only = options.only;
  report.missing = env.gpu ? missingInterfaces(env.scope) : ['navigator.gpu'];
  const adapter = env.gpu && await env.gpu.requestAdapter();
  if (!adapter) return { ...report, missing: [...report.missing, 'adapter'].slice(0, env.gpu ? undefined : 1) };
  const { vendor = '', architecture = '', device: name = '', description = '' } = adapter.info ?? {};
  report.adapter = { vendor, architecture, device: name, description };
  const features = ['texture-compression-bc', 'shader-f16'].filter(f => adapter.features.has(f));
  const device = await adapter.requestDevice({ requiredFeatures: features });
  report.features = features;
  device.lost.then(info => { report.lost = info.message || info.reason || 'lost'; });
  if (env.presented) features.push('presentation');

  let list = cases.filter(c => !options.only || options.only.includes(c.id));
  if (options.order === 'reverse') list.reverse();
  else if (options.order !== undefined && options.order !== 'listed') {
    let state = Number(options.order) >>> 0; // a linear congruential shuffle: the seed names the order
    for (let i = list.length - 1; i > 0; --i) {
      state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
      const j = state % (i + 1);
      [list[i], list[j]] = [list[j], list[i]];
    }
  }
  report.sequence = list.map(c => c.id);
  for (let round = 0; round < report.rounds; ++round)
    for (const { id, run, needs } of list) {
      const absent = needs.filter(f => !features.includes(f));
      if (absent.length) {
        report.cases[id] = { status: 'unsupported', needs: absent };
        continue;
      }
      const entry = report.cases[id] ??= { status: 'ran', variants: [], ms: [] };
      const t = new Test(device, env), begun = env.now();
      let result;
      device.pushErrorScope('out-of-memory');
      device.pushErrorScope('validation');
      try {
        await run(t);
        result = { outputs: t.outputs };
      } catch (error) {
        result = { error: `${error?.name}: ${error?.message}`, outputs: t.outputs };
      }
      for (let i = 0; i < 2; ++i) {
        const error = await device.popErrorScope();
        if (error && !result.error) result.error = error.message;
      }
      t.destroy();
      entry.ms.push(Math.round((env.now() - begun) * 1000) / 1000);
      const key = JSON.stringify(result), same = entry.variants.find(v => v.key === key);
      if (same) same.rounds.push(round);
      else entry.variants.push({ key, rounds: [round], ...result });
      progress(id, round);
      if (report.lost) break;
    }
  for (const entry of Object.values(report.cases)) entry.variants?.forEach(v => delete v.key);
  return report;
}

if (typeof module !== 'undefined') module.exports = { runWorkload, cases, interfaces };
