// SPDX-License-Identifier: MIT
// Standalone scalar oracle for forms.metal. Read only the input records of cases.ref.
// Build with clang++ -std=c++20 -ffp-contract=off. No Metal or GPU dependencies.
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using Bytes = std::vector<uint8_t>;
static_assert(std::endian::native == std::endian::little);

template<class T> T read(const Bytes &bytes, size_t i) {
    if (i >= bytes.size() / sizeof(T)) throw std::out_of_range("read");
    T value;
    std::memcpy(&value, bytes.data() + i * sizeof(T), sizeof(T));
    return value;
}
template<class T> void write(Bytes &bytes, size_t i, T value) {
    if (i >= bytes.size() / sizeof(T)) throw std::out_of_range("write");
    std::memcpy(bytes.data() + i * sizeof(T), &value, sizeof(T));
}

float bf16(const Bytes &b, size_t i) {
    return std::bit_cast<float>(uint32_t(read<uint16_t>(b, i)) << 16);
}
uint16_t rounded(float value) {
    // The BF16 forms use finite inputs. Round ties toward the even high word.
    uint32_t bits = std::bit_cast<uint32_t>(value);
    return (bits + 0x7fff + ((bits >> 16) & 1)) >> 16;
}

Bytes expected(const std::string &kernel, const Bytes &in, Bytes out, const Bytes &im) {
    const bool half = kernel == "ab_f16_mma";
    const bool mixed = kernel == "ab_f16_f32_mma";
    const bool transpose = mixed || kernel == "bf16_mma_acc";
    const size_t stride = half ? read<uint32_t>(im, 2) : 8;
    const auto index = [=](size_t r, size_t c) { return transpose ? 8*c+r : 8*r+c; };
    for (size_t r = 0; r < 8; ++r) {
        for (size_t c = 0; c < 8; ++c) {
            size_t i = index(r, c);
            if (kernel == "ab_f32_store") {
                write(out, 16+i, 5.f);
                write(out, 80+i, r == c ? -1.5f : 0.f);
            } else if (kernel == "ab_f32_load_dyn") {
                bool fits = read<uint32_t>(im, 2) >= 120;
                size_t start = read<uint32_t>(im, 1)/4 + (fits ? 4 : 0);
                write(out, 64+i, read<float>(in, start + r*(fits ? 16 : 8) + c));
            } else if (kernel == "ab_tg_roundtrip") {
                write(out, 1+i, read<float>(in, 8*c+r));
            } else if (kernel == "bf16_scalar") {
                write(out, i, rounded(3*bf16(in, i)-2));
            } else if (half || mixed) {
                float sum = half ? float(read<_Float16>(out, i)) : read<float>(out, i);
                for (size_t k = 0; k < 8; ++k) {
                    float a = read<_Float16>(in, half ? r*stride+k : index(r,k));
                    float b = read<_Float16>(in, 64+index(k,c));
                    sum = std::fma(a, b, sum);
                    if (half) sum = _Float16(sum);
                }
                if (half) write(out, i, _Float16(sum));
                else write(out, i, sum);
            } else {
                float sum;
                if (kernel == "bf16_round") sum = bf16(in, 128+i);
                else if (kernel == "bf16_mma_zero") sum = 0;
                else if (kernel == "bf16_mma_acc" || kernel == "ab_bf16_mma") sum = bf16(out, i);
                else throw std::runtime_error(kernel);
                for (size_t k = 0; k < 8; ++k)
                    sum = std::fma(bf16(in, index(r,k)), bf16(in, 64+index(k,c)), sum);
                write(out, i, rounded(sum));
            }
        }
    }
    return out;
}

int main() {
    std::string line, name, kernel;
    Bytes in, out, im;
    while (std::getline(std::cin, line)) {
        std::istringstream fields(line);
        std::string tag, hex;
        unsigned slot;
        fields >> tag;
        if (tag == "case") {
            fields >> name >> kernel;
            in.clear();
            out.clear();
            im.clear();
        } else if (tag == "in-buffer" || tag == "in-member" || tag == "immediate") {
            if (!(fields >> slot >> hex) || hex.size()%2) return 2;
            auto &bytes = tag == "immediate" ? im : slot == 0 && kernel != "ab_f32_store" ? in : out;
            for (size_t j = 0; j < hex.size(); j += 2)
                bytes.push_back(std::stoul(hex.substr(j, 2), nullptr, 16));
        } else if (tag == "end") {
            std::cout << name << ' ';
            constexpr char digits[] = "0123456789abcdef";
            for (auto b : expected(kernel, in, out, im))
                std::cout << digits[b >> 4] << digits[b & 15];
            std::cout << '\n';
        }
    }
}
