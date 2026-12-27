// SPDX-License-Identifier: MIT
// The shapes that MLX's, PyTorch's and MPS's kernels take, written for these tests. ml_test.rs and
// shapes.py have the other half. Buffers: 0 input, 1 output, 2 parameters.
#include <metal_stdlib>
#include <metal_simdgroup>
using namespace metal;

#define UNROLL _Pragma("clang loop unroll(full)")

// ---- 6-bit weights: three bytes hold four of them.
template <int N> static void unpack6(const device uint8_t *w, thread float *q, float scale, float bias) {
    UNROLL for (int i = 0; i < N / 4; i++, w += 3) {
        q[4 * i] = scale * (w[0] & 0x3f) + bias;
        q[4 * i + 1] = scale * (((w[0] >> 6) & 0x03) + ((w[1] & 0x0f) << 2)) + bias;
        q[4 * i + 2] = scale * (((w[1] >> 4) & 0x0f) + ((w[2] & 0x03) << 4)) + bias;
        q[4 * i + 3] = scale * ((w[2] >> 2) & 0x3f) + bias;
    }
}

// y = x W, W of 32 columns in groups of 32 with a scale and a bias each. A tile in registers, as MLX keeps it.
kernel void quantized_row6(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], constant uint2 &size [[buffer(2)]],
                           uint column [[thread_position_in_grid]], uint lane [[thread_index_in_simdgroup]]) {
    const uint rows = size.x, groups = size.y;
    const device float *scales = x + rows, *biases = scales + rows * groups;
    const device uint8_t *w = (const device uint8_t *)(biases + rows * groups);
    float result[8] = {0}, q[8];
    const uint group = column / 4, block = column % 4;
    for (uint r = 0; r < rows; r++) {
        const uint g = r * groups + group;
        unpack6<8>(w + (g * 32 + block * 8) / 4 * 3, q, scales[g], biases[g]);
        UNROLL for (int i = 0; i < 8; i++) result[i] += x[r] * q[i];
    }
    UNROLL for (int i = 0; i < 8; i++) y[column * 8 + i] = result[i];
}

// y = W x by rows, through a simdgroup's sum.
kernel void quantized_column6(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], constant uint2 &size [[buffer(2)]],
                              uint row [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]]) {
    const uint columns = size.x, groups = columns / 32;
    const device float *scales = x + columns, *biases = scales + size.y * groups;
    const device uint8_t *w = (const device uint8_t *)(biases + size.y * groups);
    float sum = 0;
    for (uint at = lane * 8; at < columns; at += 256) {
        float q[8];
        const uint g = row * groups + at / 32;
        unpack6<8>(w + (row * columns + at) / 4 * 3, q, scales[g], biases[g]);
        UNROLL for (int i = 0; i < 8; i++) sum += x[at + i] * q[i];
    }
    sum = simd_sum(sum);
    if (lane == 0) y[row] = sum;
}

// ---- a tile of a matrix product in private memory, for any element.
template <typename T, int M, int N> struct Tile {
    T at[M * N];
    void clear() { UNROLL for (int i = 0; i < M * N; i++) at[i] = T(0); }
    void load(const device T *from, int stride, int rows, int columns) {
        UNROLL for (int i = 0; i < M; i++) UNROLL for (int j = 0; j < N; j++)
            at[i * N + j] = i < rows && j < columns ? from[i * stride + j] : T(0);
    }
};
template <typename T, int M, int K, int N>
static void multiply(thread Tile<T, M, N> &c, thread Tile<T, M, K> &a, thread Tile<T, K, N> &b) {
    UNROLL for (int m = 0; m < M; m++) UNROLL for (int k = 0; k < K; k++) UNROLL for (int n = 0; n < N; n++)
        c.at[m * N + n] += a.at[m * K + k] * b.at[k * N + n];
}
struct Product { int rows, inner, columns; };
template <typename T>
kernel void product(const device T *x [[buffer(0)]], device T *y [[buffer(1)]], constant Product &size [[buffer(2)]],
                    uint2 tile [[thread_position_in_grid]]) {
    const device T *b = x + size.rows * size.inner;
    const int row = tile.y * 4, column = tile.x * 4;
    Tile<T, 4, 4> total, left, right;
    total.clear();
    for (int k = 0; k < size.inner; k += 4) {
        left.load(x + row * size.inner + k, size.inner, size.rows - row, size.inner - k);
        right.load(b + k * size.columns + column, size.columns, size.inner - k, size.columns - column);
        multiply(total, left, right);
    }
    for (int i = 0; i < 4 && row + i < size.rows; i++)
        for (int j = 0; j < 4 && column + j < size.columns; j++) y[(row + i) * size.columns + column + j] = total.at[i * 4 + j];
}
template [[host_name("product_f32")]] kernel void product<float>(const device float *, device float *, constant Product &, uint2);
template [[host_name("product_f16")]] kernel void product<half>(const device half *, device half *, constant Product &, uint2);
template [[host_name("product_bf16")]] kernel void product<bfloat>(const device bfloat *, device bfloat *, constant Product &, uint2);

// Whole matrices in private memory, as Winograd's transforms and small solvers keep them. Eight by eight floats
// are more than the registers hold; unrolled, 24 by 24 are 37714 instructions.
template <typename T, int N>
kernel void tiles(const device T *x [[buffer(0)]], device T *y [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    Tile<T, N, N> total, left, right;
    left.load(x + i * 2 * N * N, N, N, N);
    right.load(x + (i * 2 + 1) * N * N, N, N, N);
    total.clear();
    multiply(total, left, right);
    UNROLL for (int j = 0; j < N * N; j++) y[i * N * N + j] = total.at[j];
}
#define TILES(name, T, N) template [[host_name(name)]] kernel void tiles<T, N>(const device T *, device T *, uint);
TILES("tiles4_f32", float, 4) TILES("tiles6_f32", float, 6) TILES("tiles8_f32", float, 8) TILES("tiles16_f32", float, 16) TILES("tiles24_f32", float, 24)
TILES("tiles8_f16", half, 8) TILES("tiles8_bf16", bfloat, 8)

// ---- complex products: the real and imaginary tiles add up as a line of scalars.
struct Complex { float real, imag; };
kernel void complex_product(const device float2 *x [[buffer(0)]], device float2 *y [[buffer(1)]], constant Product &size [[buffer(2)]],
                            uint2 at [[thread_position_in_grid]]) {
    const device float2 *b = x + size.rows * size.inner;
    float2 sums[4] = {0, 0, 0, 0};
    for (int k = 0; k < size.inner; k += 4) {
        float2 tiles[4] = {0, 0, 0, 0};
        UNROLL for (int i = 0; i < 4; i++)
            if (k + i < size.inner) {
                const float2 p = x[at.y * size.inner + k + i], q = b[(k + i) * size.columns + at.x];
                tiles[i] = float2(p.x * q.x - p.y * q.y, p.x * q.y + p.y * q.x);
            }
        UNROLL for (int i = 0; i < 8; i++) ((thread float *)sums)[i] += ((thread float *)tiles)[i];
    }
    float2 all = 0;
    for (int i = 0; i < 8; i++) all[i & 1] += ((thread float *)sums)[i];
    y[at.y * size.columns + at.x] = all;
}

// ---- padded convolutions.
struct Convolution { int width, height, channels, filters, kw, kh, sx, sy, px, py, dx, dy, ow, oh; };
// The window's pointer starts before the picture and moves with the loops.
kernel void convolve(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], constant Convolution &p [[buffer(2)]],
                     uint3 at [[thread_position_in_grid]]) {
    const device float *w = x + p.width * p.height * p.channels + at.z * p.kw * p.kh * p.channels;
    const int left = int(at.x) * p.sx - p.px, top = int(at.y) * p.sy - p.py;
    const device float *row = x + (long(top) * p.width + left) * p.channels;
    float sum = 0;
    for (int j = 0; j < p.kh; j++, row += p.dy * p.width * p.channels) {
        const device float *cell = row;
        for (int i = 0; i < p.kw; i++, cell += p.dx * p.channels, w += p.channels) {
            const int cx = left + i * p.dx, cy = top + j * p.dy;
            if (cx < 0 || cy < 0 || cx >= p.width || cy >= p.height) continue;
            for (int c = 0; c < p.channels; c++) sum += cell[c] * w[c];
        }
    }
    y[(at.y * p.ow + at.x) * p.filters + at.z] = sum;
}
// The same window gathered into threadgroup memory first, as MLX's blocked convolutions do.
kernel void convolve_blocked(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], constant Convolution &p [[buffer(2)]],
                             threadgroup float *window [[threadgroup(0)]], uint3 at [[threadgroup_position_in_grid]],
                             uint thread_ [[thread_index_in_threadgroup]], uint3 local [[threads_per_threadgroup]]) {
    const uint threads = local.x;
    const int left = int(at.x) * p.sx - p.px, top = int(at.y) * p.sy - p.py, cells = p.kw * p.kh;
    const device float *start = x + (top * p.width + left) * p.channels;
    for (int n = thread_; n < cells; n += threads) {
        const int i = n % p.kw, j = n / p.kw, cx = left + i * p.dx, cy = top + j * p.dy;
        const bool in = cx >= 0 && cy >= 0 && cx < p.width && cy < p.height;
        const device float *cell = start + (j * p.dy * p.width + i * p.dx) * p.channels;
        for (int c = 0; c < p.channels; c++) window[n * p.channels + c] = in ? cell[c] : 0;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const device float *w = x + p.width * p.height * p.channels + at.z * cells * p.channels;
    float sum = 0;
    for (int n = thread_; n < cells * p.channels; n += threads) sum += window[n] * w[n];
    sum = simd_sum(sum);
    if (thread_ == 0) y[(at.y * p.ow + at.x) * p.filters + at.z] = sum;
}

// ---- reductions to an index: the lane that holds the smallest or largest, the first of equals.
struct Best { float value; uint index; };
template <bool largest> static Best better(Best a, Best b) {
    const bool take = largest ? b.value > a.value : b.value < a.value;
    if (take || (a.value == b.value && b.index < a.index)) return b;
    return a;
}
template <bool largest>
kernel void arg_reduce(const device float *x [[buffer(0)]], device uint *y [[buffer(1)]], constant uint2 &size [[buffer(2)]],
                       uint row [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]], uint lanes [[threads_per_simdgroup]]) {
    Best best{largest ? -INFINITY : INFINITY, 0xffffffffu};
    for (uint i = lane; i < size.x; i += lanes) best = better<largest>(best, Best{x[row * size.x + i], i});
    for (ushort far = lanes / 2; far > 0; far /= 2) {
        Best other;
        other.value = simd_shuffle_down(best.value, far);
        other.index = simd_shuffle_down(best.index, far);
        best = better<largest>(best, other);
    }
    // Upwards, a lane without a partner below it.
    Best back = best;
    for (ushort far = 1; far < lanes; far *= 2) {
        Best other{simd_shuffle_up(back.value, far), simd_shuffle_up(back.index, far)};
        back = better<largest>(back, other);
    }
    if (lane == 0) y[row * 2] = best.index;
    if (lane == lanes - 1) y[row * 2 + 1] = back.index;
}
template [[host_name("arg_min")]] kernel void arg_reduce<false>(const device float *, device uint *, constant uint2 &, uint, uint, uint);
template [[host_name("arg_max")]] kernel void arg_reduce<true>(const device float *, device uint *, constant uint2 &, uint, uint, uint);
// Which lanes get what from off the end, by a count that is one for all.
kernel void past_the_end(device uint *y [[buffer(1)]], constant uint &far [[buffer(2)]], uint t [[thread_position_in_grid]],
                         uint lane [[thread_index_in_simdgroup]]) {
    const uint v = t + 1000;
    const uint down = simd_shuffle_down(v, ushort(far)), lanes = simd_sum(1u);
    y[t * 4] = lane + far >= lanes && lane + far < 32 ? 0xabababab : down;
    y[t * 4 + 1] = simd_shuffle_up(v, ushort(far));
    y[t * 4 + 2] = quad_shuffle_down(v, ushort(far & 3));
    y[t * 4 + 3] = quad_shuffle_up(v, ushort(far & 3));
}

// ---- grids of more groups than 16 bits count.
kernel void softmax_rows(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], constant uint2 &size [[buffer(2)]],
                         uint row [[threadgroup_position_in_grid]]) {
    const uint columns = size.x;
    const device float *in = x + row % size.y * columns;
    device float *out = y + row * columns;
    float most = in[0], sum = 0;
    for (uint i = 1; i < columns; i++) most = max(most, in[i]);
    for (uint i = 0; i < columns; i++) sum += fast::exp2(in[i] - most);
    for (uint i = 0; i < columns; i++) out[i] = fast::exp2(in[i] - most) / sum + row;
}
kernel void group_stride(device uint *y [[buffer(1)]], constant uint4 &stride [[buffer(2)]], uint3 group [[threadgroup_position_in_grid]],
                         uint3 groups [[threadgroups_per_grid]], uint3 at [[thread_position_in_grid]]) {
    const uint3 far = group * stride.xyz;
    y[(far.x + far.y + far.z) & 1023] = groups.x * stride.w + groups.y * stride.w + groups.z * stride.w + at.x + at.y * 3 + at.z * 5 + far.x;
}

// ---- the rest: atomics on floats, quads, barriers, alignment, resources inside resources.
kernel void scatter_add(const device float *x [[buffer(0)]], device atomic_float *y [[buffer(1)]], constant uint &bins [[buffer(2)]],
                        uint i [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&y[i % bins], x[i], memory_order_relaxed);
}
kernel void quads(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], uint i [[thread_position_in_grid]],
                  uint lane [[thread_index_in_quadgroup]]) {
    y[i * 4] = quad_sum(x[i]);
    y[i * 4 + 1] = quad_max(x[i]) - quad_min(x[i]);
    y[i * 4 + 2] = quad_shuffle(x[i], ushort(3 - lane));
    y[i * 4 + 3] = quad_broadcast(x[i], 2);
}
kernel void barriers(const device float *x [[buffer(0)]], device float *y [[buffer(1)]], threadgroup float *t [[threadgroup(0)]],
                     uint i [[thread_index_in_threadgroup]], uint n [[threads_per_threadgroup]], uint group [[threadgroup_position_in_grid]]) {
    t[i] = x[group * n + i];
    for (uint far = 1; far < n; far *= 2) {
        threadgroup_barrier(mem_flags::mem_threadgroup);
        const float a = t[i], b = t[(i + far) % n];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        t[i] = a + b;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    y[group * n + i] = t[i];
}
struct Packed { packed_float3 a; uint8_t b; packed_half3 c; };
kernel void aligned(const device Packed *x [[buffer(0)]], device packed_float3 *y [[buffer(1)]], uint i [[thread_position_in_grid]]) {
    y[i] = float3(x[i].a) * float(x[i].b) + float3(half3(x[i].c));
}
// One step of gradient descent on y = W x under a squared error, W rows by columns: forward, back, update.
kernel void linear_step(device float *w [[buffer(0)]], const device float *x [[buffer(1)]], const device float *want [[buffer(2)]],
                        constant uint3 &size [[buffer(3)]], device float *loss [[buffer(4)]], uint row [[threadgroup_position_in_grid]],
                        uint lane [[thread_index_in_simdgroup]], uint lanes [[threads_per_simdgroup]]) {
    const uint columns = size.x, samples = size.y;
    device float *weights = w + row * columns;
    float errors[4], squares = 0;
    for (uint s = 0; s < samples; s++) {
        float y = 0;
        for (uint c = lane; c < columns; c += lanes) y += weights[c] * x[s * columns + c];
        errors[s] = simd_sum(y) - want[s * size.z + row];
        squares += errors[s] * errors[s];
    }
    simdgroup_barrier(mem_flags::mem_device);
    for (uint c = lane; c < columns; c += lanes) {
        float slope = 0;
        for (uint s = 0; s < samples; s++) slope += errors[s] * x[s * columns + c];
        weights[c] -= slope * 0.125f;
    }
    if (lane == 0) loss[row] = squares;
}
// Buffers inside a table inside a buffer.
struct Layer { const device float *weights; const device float *bias; uint next; };
struct Network { const device Layer *layers; device float *out; uint first, count; };
kernel void nested(constant Network &net [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    float v = float(i);
    for (uint at = net.first, n = 0; n < net.count; n++) {
        const device Layer &layer = net.layers[at];
        v = v * layer.weights[i & 3] + layer.bias[i];
        at = layer.next;
    }
    net.out[i] = v;
}
