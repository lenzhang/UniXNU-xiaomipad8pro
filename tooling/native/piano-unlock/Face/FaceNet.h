// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026 erhai-face contributors (MIT: which face counts, the alignment to 112 x 112; see NOTICE)
//
// The two networks of face unlock on the CPU, without a framework: a root helper runs them before anyone has logged in, so there is no
// model compiler, no cache directory, no GPU and no Neural Engine in it. YuNet finds the largest face and its five points; SFace
// turns the aligned face into 128 numbers. make-face-model.py writes the file; tests/face_net_test.py compares with ONNX Runtime.
#pragma once

#include <arm_neon.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "FaceCore.h"

namespace piano_face {

// An 8-bit RGB picture, rows without padding.
struct Picture {
    int width = 0, height = 0;
    std::vector<uint8_t> rgb;
    const uint8_t *at(int x, int y) const { return rgb.data() + (static_cast<size_t>(y) * width + x) * 3u; }
};

// PICTURE turned clockwise by QUARTERS x 90 degrees.
inline Picture turned(const Picture &p, int quarters) {
    quarters &= 3;
    if (!quarters) return p;
    Picture out;
    out.width = (quarters & 1) ? p.height : p.width;
    out.height = (quarters & 1) ? p.width : p.height;
    out.rgb.resize(p.rgb.size());
    uint8_t *d = out.rgb.data();
    for (int y = 0; y < out.height; ++y)
        for (int x = 0; x < out.width; ++x, d += 3) {
            const uint8_t *s = quarters == 1 ? p.at(y, p.height - 1 - x)
                             : quarters == 2 ? p.at(p.width - 1 - x, p.height - 1 - y)
                                             : p.at(p.width - 1 - y, x);
            d[0] = s[0], d[1] = s[1], d[2] = s[2];
        }
    return out;
}

struct Tensor {
    int c = 0, h = 0, w = 0;
    std::vector<float> v;
    void shape(int channels, int height, int width) {
        c = channels, h = height, w = width;
        v.resize(static_cast<size_t>(c) * h * w);
    }
    float *plane(int i) { return v.data() + static_cast<size_t>(i) * h * w; }
    const float *plane(int i) const { return v.data() + static_cast<size_t>(i) * h * w; }
};

class Net {
public:
    // Reads one network at P (moved past it). Every size is checked against END.
    bool load(const uint8_t *&p, const uint8_t *end, const char tag[4]) {
        uint32_t head[3];
        if (end - p < 16 || memcmp(p, tag, 4) != 0) return false;
        memcpy(head, p + 4, 12);
        p += 16;
        if (!head[0] || head[0] > 512 || head[1] > 512 || head[2] > 64 || static_cast<size_t>(end - p) < head[2] * 4u) return false;
        tensors_.assign(head[0], {});
        outputs_.resize(head[2]);
        memcpy(outputs_.data(), p, head[2] * 4u);
        p += head[2] * 4u;
        for (uint32_t o : outputs_)
            if (o >= head[0]) return false;
        ops_.assign(head[1], {});
        for (Op &op : ops_)
            if (!op.load(p, end, head[0])) return false;
        return true;
    }

    Tensor &input() { return tensors_[0]; }
    const Tensor &output(size_t i) const { return tensors_[outputs_[i]]; }

    bool run() {
        for (const Op &op : ops_) {
            const Tensor &x = tensors_[op.x];
            Tensor &out = tensors_[op.out];
            if (op.kind == kFull ? x.v.size() != op.cin : x.c != static_cast<int>(op.cin)) return false;
            switch (op.kind) {
            case kConv: convolve(op, x, out); break;
            case kDepthwise: depthwise(op, x, out); break;
            case kPool: pool(x, out); break;
            case kUpAdd: {
                const Tensor &y = tensors_[op.y];
                if (y.c != x.c || y.h * 2 != x.h || y.w * 2 != x.w) return false;
                out.shape(x.c, x.h, x.w);
                for (int c = 0; c < x.c; ++c)
                    for (int r = 0; r < x.h; ++r) {
                        const float *a = x.plane(c) + r * x.w, *b = y.plane(c) + (r / 2) * y.w;
                        float *d = out.plane(c) + r * x.w;
                        for (int i = 0; i < x.w; ++i) d[i] = a[i] + b[i / 2];
                    }
                break;
            }
            case kScale:
                out.shape(x.c, x.h, x.w);
                for (int c = 0; c < x.c; ++c) {
                    const float s = op.scale[c], b = op.bias[c], *a = x.plane(c);
                    float *d = out.plane(c);
                    for (int i = 0, n = x.h * x.w; i < n; ++i) d[i] = a[i] * s + b;
                }
                break;
            case kFull:
                out.shape(static_cast<int>(op.cout), 1, 1);
                for (uint32_t o = 0; o < op.cout; ++o) out.v[o] = dot(op.w.data() + size_t(o) * op.cin, x.v.data(), op.cin) + op.bias[o];
                break;
            default: return false;
            }
        }
        return true;
    }

private:
    enum : uint32_t { kConv = 1, kDepthwise, kPool, kUpAdd, kScale, kFull };
    enum : uint32_t { kPlain = 0, kRelu, kPrelu };
    static constexpr int kTile = 8;   // pixels, and output channels, of one step of the convolution's kernel

    struct Op {
        uint32_t kind = 0, act = 0, x = 0, y = 0, out = 0, cin = 0, cout = 0, k = 1, stride = 1;
        std::vector<float> w, scale, bias, slope;

        bool load(const uint8_t *&p, const uint8_t *end, uint32_t tensors) {
            uint32_t f[8];
            if (static_cast<size_t>(end - p) < sizeof(f)) return false;
            memcpy(f, p, sizeof(f));
            p += sizeof(f);
            kind = f[0] & 255u, act = f[0] >> 8, x = f[1], y = f[2], out = f[3], cin = f[4], cout = f[5], k = f[6], stride = f[7];
            if (kind < kConv || kind > kFull || act > kPrelu || x >= tensors || y >= tensors || out >= tensors || out == x || !cin ||
                cin > 65536 || !cout || cout > 4096 || (k != 1 && k != 2 && k != 3) || (stride != 1 && stride != 2)) return false;
            if (kind != kConv && kind != kFull && cin != cout) return false;
            size_t n = 0;
            if (kind == kConv) n = size_t(cin) * cout * k * k;
            if (kind == kDepthwise) n = size_t(cout) * k * k;
            if (kind == kFull) n = size_t(cin) * cout;
            const size_t bytes = (n * 2u + 3u) & ~size_t(3);
            if (static_cast<size_t>(end - p) < bytes) return false;
            w.resize(n);
            for (size_t i = 0; i < n; ++i) {
                __fp16 half;
                memcpy(&half, p + i * 2u, 2);
                w[i] = half;
            }
            p += bytes;
            const auto floats = [&](std::vector<float> &v) {
                if (static_cast<size_t>(end - p) < cout * 4u) return false;
                v.resize(cout);
                memcpy(v.data(), p, cout * 4u);
                p += cout * 4u;
                return true;
            };
            if (kind == kScale && !floats(scale)) return false;
            if (kind != kPool && kind != kUpAdd && !floats(bias)) return false;
            if (act == kPrelu && !floats(slope)) return false;
            if (kind == kConv) pack();
            return true;
        }

        // The weights in blocks of kTile output channels, one input after the other, so the kernel reads them in a row.
        void pack() {
            const size_t in = size_t(cin) * k * k, blocks = (cout + kTile - 1) / kTile;
            std::vector<float> packed(blocks * in * kTile, 0.f);
            for (size_t o = 0; o < cout; ++o)
                for (size_t i = 0; i < in; ++i) packed[(o / kTile * in + i) * kTile + o % kTile] = w[o * in + i];
            w.swap(packed);
        }
    };

    static float dot(const float *a, const float *b, size_t n) {
        float32x4_t s[4] = {vdupq_n_f32(0), vdupq_n_f32(0), vdupq_n_f32(0), vdupq_n_f32(0)};
        size_t i = 0;
        for (; i + 16 <= n; i += 16)
            for (int j = 0; j < 4; ++j) s[j] = vfmaq_f32(s[j], vld1q_f32(a + i + 4 * j), vld1q_f32(b + i + 4 * j));
        float sum = vaddvq_f32(vaddq_f32(vaddq_f32(s[0], s[1]), vaddq_f32(s[2], s[3])));
        for (; i < n; ++i) sum += a[i] * b[i];
        return sum;
    }

    static void activate(const Op &op, int c, float *d, int n) {
        if (op.act == kRelu)
            for (int i = 0; i < n; ++i) d[i] = d[i] > 0.f ? d[i] : 0.f;
        else if (op.act == kPrelu)
            for (int i = 0; i < n; ++i) d[i] = d[i] > 0.f ? d[i] : d[i] * op.slope[c];
    }

    void convolve(const Op &op, const Tensor &x, Tensor &out) {
        const int k = int(op.k), s = int(op.stride), pad = k / 2, in = int(op.cin) * k * k;
        out.shape(int(op.cout), (x.h + 2 * pad - k) / s + 1, (x.w + 2 * pad - k) / s + 1);
        const int n = out.h * out.w;
        gather_.resize(size_t(in) * kTile);
        for (int p = 0; p < n; p += kTile) {
            const int live = std::min(kTile, n - p);
            float *g = gather_.data();
            for (int c = 0; c < x.c; ++c) {
                const float *a = x.plane(c);
                if (k == 1 && s == 1 && live == kTile) {
                    memcpy(g, a + p, sizeof(float) * kTile);
                    g += kTile;
                    continue;
                }
                for (int ky = 0; ky < k; ++ky)
                    for (int kx = 0; kx < k; ++kx, g += kTile)
                        for (int t = 0; t < kTile; ++t) {
                            const int r = (p + t) / out.w * s + ky - pad, q = (p + t) % out.w * s + kx - pad;
                            g[t] = t < live && r >= 0 && r < x.h && q >= 0 && q < x.w ? a[r * x.w + q] : 0.f;
                        }
            }
            for (uint32_t o = 0; o < op.cout; o += kTile) {
                float32x4_t acc[kTile][2];
                for (auto &row : acc) row[0] = row[1] = vdupq_n_f32(0);
                const float *w = op.w.data() + size_t(o) * in;
                const float *v = gather_.data();
                for (int i = 0; i < in; ++i, w += kTile, v += kTile) {
                    const float32x4_t w0 = vld1q_f32(w), w1 = vld1q_f32(w + 4), v0 = vld1q_f32(v), v1 = vld1q_f32(v + 4);
#define PIANO_FACE_ROW(j, wv, lane) \
                    acc[j][0] = vfmaq_laneq_f32(acc[j][0], v0, wv, lane); \
                    acc[j][1] = vfmaq_laneq_f32(acc[j][1], v1, wv, lane)
                    PIANO_FACE_ROW(0, w0, 0); PIANO_FACE_ROW(1, w0, 1); PIANO_FACE_ROW(2, w0, 2); PIANO_FACE_ROW(3, w0, 3);
                    PIANO_FACE_ROW(4, w1, 0); PIANO_FACE_ROW(5, w1, 1); PIANO_FACE_ROW(6, w1, 2); PIANO_FACE_ROW(7, w1, 3);
#undef PIANO_FACE_ROW
                }
                for (uint32_t j = 0; j < kTile && o + j < op.cout; ++j) {
                    float row[kTile];
                    vst1q_f32(row, acc[j][0]);
                    vst1q_f32(row + 4, acc[j][1]);
                    float *d = out.plane(int(o + j)) + p;
                    for (int t = 0; t < live; ++t) d[t] = row[t] + op.bias[o + j];
                }
            }
        }
        for (uint32_t c = 0; c < op.cout; ++c) activate(op, int(c), out.plane(int(c)), n);
    }

    static void depthwise(const Op &op, const Tensor &x, Tensor &out) {
        const int s = int(op.stride);
        out.shape(x.c, (x.h - 1) / s + 1, (x.w - 1) / s + 1);
        for (int c = 0; c < x.c; ++c) {
            const float *a = x.plane(c), *w = op.w.data() + c * 9;
            float *d = out.plane(c);
            for (int r = 0; r < out.h; ++r, d += out.w) {
                for (int q = 0; q < out.w; ++q) d[q] = op.bias[c];
                for (int ky = 0; ky < 3; ++ky) {
                    const int y = r * s + ky - 1;
                    if (y < 0 || y >= x.h) continue;
                    const float *line = a + y * x.w;
                    const float w0 = w[ky * 3], w1 = w[ky * 3 + 1], w2 = w[ky * 3 + 2];
                    const int last = out.w - 1, lx = last * s;   // the edges have neighbours outside the picture
                    d[0] += w1 * line[0] + (x.w > 1 ? w2 * line[1] : 0.f);
                    if (s == 1) for (int q = 1; q < last; ++q) d[q] += w0 * line[q - 1] + w1 * line[q] + w2 * line[q + 1];
                    else for (int q = 1; q < last; ++q) d[q] += w0 * line[2 * q - 1] + w1 * line[2 * q] + w2 * line[2 * q + 1];
                    if (last > 0) d[last] += w0 * line[lx - 1] + w1 * line[lx] + (lx + 1 < x.w ? w2 * line[lx + 1] : 0.f);
                }
            }
            activate(op, c, out.plane(c), out.h * out.w);
        }
    }

    static void pool(const Tensor &x, Tensor &out) {
        out.shape(x.c, x.h / 2, x.w / 2);
        for (int c = 0; c < x.c; ++c)
            for (int r = 0; r < out.h; ++r) {
                const float *a = x.plane(c) + 2 * r * x.w, *b = a + x.w;
                float *d = out.plane(c) + r * out.w;
                for (int q = 0; q < out.w; ++q) d[q] = std::max(std::max(a[2 * q], a[2 * q + 1]), std::max(b[2 * q], b[2 * q + 1]));
            }
    }

    std::vector<Tensor> tensors_;
    std::vector<uint32_t> outputs_;
    std::vector<Op> ops_;
    std::vector<float> gather_;
};

class FaceNets {
public:
    static constexpr int kDetect = 320;   // YuNet's input: 10 to 300 pixel faces, so from 3 % of the picture's long side on
    static constexpr int kAligned = 112;

    bool load(const uint8_t *data, size_t size) {
        static const uint8_t magic[12] = {'P', 'F', 'A', 'C', 'E', '1', 0, 0, 2, 0, 0, 0};
        const uint8_t *p = data, *end = data + size;
        if (size < sizeof(magic) || memcmp(p, magic, sizeof(magic)) != 0) return false;
        p += sizeof(magic);
        return detector_.load(p, end, "YUNT") && recogniser_.load(p, end, "SFAC") && p == end;
    }

    // The largest confident face of P: its box and points in P's pixels. False without one.
    bool detect(const Picture &p, FaceObservation &out) {
        const float scale = float(kDetect) / float(std::max(p.width, p.height));
        Tensor &in = detector_.input();
        in.shape(3, kDetect, kDetect);
        std::fill(in.v.begin(), in.v.end(), 0.f);
        const int dw = std::min(kDetect, int(lrintf(p.width * scale))), dh = std::min(kDetect, int(lrintf(p.height * scale)));
        const float back = 1.f / scale;
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                float c[3];
                sample(p, (x + .5f) * back - .5f, (y + .5f) * back - .5f, c);
                const size_t i = size_t(y) * kDetect + x;
                in.plane(0)[i] = c[2], in.plane(1)[i] = c[1], in.plane(2)[i] = c[0];   // OpenCV's order: BGR
            }
        if (!detector_.run()) return false;
        float best = 0.f;
        for (int s = 0; s < 3; ++s) {
            const int stride = 8 << s, grid = kDetect / stride;
            const Tensor &cls = detector_.output(s), &obj = detector_.output(3 + s), &box = detector_.output(6 + s), &kps = detector_.output(9 + s);
            if (cls.c != 1 || obj.c != 1 || box.c != 4 || kps.c != 10 || cls.w != grid || cls.h != grid) return false;
            for (int r = 0; r < grid; ++r)
                for (int q = 0; q < grid; ++q) {
                    const int i = r * grid + q;
                    const float score = sqrtf(sigmoid(cls.v[i]) * sigmoid(obj.v[i]));
                    if (!(score >= kFaceMinScore)) continue;
                    const float w = expf(box.plane(2)[i]) * stride, h = expf(box.plane(3)[i]) * stride;
                    if (!(w * h * score > best) || !std::isfinite(w * h)) continue;
                    best = w * h * score;
                    out.score = score;
                    out.width = w / scale, out.height = h / scale;
                    out.x = (q + box.plane(0)[i]) * stride / scale - out.width / 2;
                    out.y = (r + box.plane(1)[i]) * stride / scale - out.height / 2;
                    for (int k = 0; k < 5; ++k) {
                        out.points[2 * k] = (q + kps.plane(2 * k)[i]) * stride / scale;
                        out.points[2 * k + 1] = (r + kps.plane(2 * k + 1)[i]) * stride / scale;
                    }
                }
        }
        return best > 0.f;
    }

    // The clearest face of the four ways the tablet can be held. Four looks, not the first that finds one: YuNet also finds upside-down
    // faces and gives them points as if they were upright, which describe nobody, but it is less sure of them than of the upright one.
    bool find(const Picture &seen, int &quarters, Picture &upright, FaceObservation &out) {
        int best = -1;
        FaceObservation f;
        for (int q = 0; q < 4; ++q) {
            Picture p = turned(seen, q);
            if (!detect(p, f)) continue;
            const float ex = f.points[2] - f.points[0], ey = f.points[3] - f.points[1];
            if (!(ex > 0 && fabsf(ey) < ex) || (best >= 0 && f.score <= out.score)) continue;
            best = q, out = f, upright = std::move(p);
        }
        if (best < 0) upright = turned(seen, quarters);
        else quarters = best;
        return best >= 0;
    }

    // The face of OUT.points, upright at 112 x 112, and its 128 numbers. False when it cannot be computed.
    bool describe(const Picture &p, FaceObservation &out) {
        float a, b, tx, ty;
        if (!similarity(out.points, a, b, tx, ty)) return false;
        Tensor &in = recogniser_.input();
        in.shape(3, kAligned, kAligned);
        double light = 0;
        for (int y = 0; y < kAligned; ++y)
            for (int x = 0; x < kAligned; ++x) {
                const float fx = a * x - b * y + tx, fy = b * x + a * y + ty;
                float c[3] = {0, 0, 0};
                if (fx > -1.f && fy > -1.f && fx < p.width && fy < p.height) sample(p, fx, fy, c);
                light += .299 * c[0] + .587 * c[1] + .114 * c[2];
                const size_t i = size_t(y) * kAligned + x;
                for (int j = 0; j < 3; ++j) in.plane(j)[i] = c[j];
            }
        out.brightness = float(light / (255.0 * kAligned * kAligned));
        if (!recogniser_.run() || recogniser_.output(0).v.size() != kFaceDim) return false;
        std::copy(recogniser_.output(0).v.begin(), recogniser_.output(0).v.end(), out.embedding.begin());
        return normalise(out.embedding);
    }

private:
    static float sigmoid(float v) { return 1.f / (1.f + expf(-v)); }

    static void sample(const Picture &p, float fx, float fy, float c[3]) {
        fx = std::min(std::max(fx, 0.f), float(p.width - 1)), fy = std::min(std::max(fy, 0.f), float(p.height - 1));
        const int x = int(fx), y = int(fy), x1 = std::min(x + 1, p.width - 1), y1 = std::min(y + 1, p.height - 1);
        const float u = fx - x, v = fy - y;
        const uint8_t *s[4] = {p.at(x, y), p.at(x1, y), p.at(x, y1), p.at(x1, y1)};
        for (int i = 0; i < 3; ++i) c[i] = (s[0][i] * (1 - u) + s[1][i] * u) * (1 - v) + (s[2][i] * (1 - u) + s[3][i] * u) * v;
    }

    // From erhai-face's ort_shim.c (MIT): the least-squares similarity from the 112 x 112 template's points to the picture's. The
    // template is the one OpenCV's FaceRecognizerSF::alignCrop uses for SFace.
    static bool similarity(const std::array<float, 10> &points, float &a, float &b, float &tx, float &ty) {
        static const float dst[5][2] = {{38.2946f, 51.6963f}, {73.5318f, 51.5014f}, {56.0252f, 71.7366f},
                                        {41.5493f, 92.3655f}, {70.7299f, 92.2041f}};
        float dx = 0, dy = 0, sx = 0, sy = 0;
        for (int i = 0; i < 5; ++i) dx += dst[i][0] / 5, dy += dst[i][1] / 5, sx += points[2 * i] / 5, sy += points[2 * i + 1] / 5;
        float na = 0, nb = 0, den = 0;
        for (int i = 0; i < 5; ++i) {
            const float x = dst[i][0] - dx, y = dst[i][1] - dy, u = points[2 * i] - sx, v = points[2 * i + 1] - sy;
            na += x * u + y * v, nb += x * v - y * u, den += x * x + y * y;
        }
        a = na / den, b = nb / den, tx = sx - (a * dx - b * dy), ty = sy - (b * dx + a * dy);
        return std::isfinite(a) && std::isfinite(b) && std::isfinite(tx) && std::isfinite(ty) && a * a + b * b > 1e-6f;
    }

    Net detector_, recogniser_;
};

} // namespace piano_face
