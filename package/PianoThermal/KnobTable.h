// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "Perf.h"
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace pianothermal::knobs {

using perf::PowerState;
constexpr unsigned kStates = unsigned(PowerState::batteryLow) + 1;
static_assert(kStates == 6);

struct Row {
  uint32_t values[kStates];
};

struct Spec {
  const char *name;
  uint32_t min, max;
  Row defaults;
  bool zeroOff = false;

  uint32_t clamp(int64_t value) const
  {
    if (zeroOff && value <= 0) return 0;
    return value < min ? min : value > max ? max : uint32_t(value);
  }
};

inline bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

inline bool parseValues(const char *&p, const Spec &spec, Row &row)
{
  unsigned count = 0;
  do {
    if (count) ++p;
    const bool negative = *p == '-';
    if (negative || *p == '+') ++p;
    if (*p < '0' || *p > '9') return false;
    // Saturate while consuming all digits, including numbers too large for an integer.
    uint32_t value = 0;
    do {
      const uint64_t next = uint64_t(value) * 10 + unsigned(*p - '0');
      value = next > spec.max ? spec.max : uint32_t(next);
      ++p;
    } while (*p >= '0' && *p <= '9');
    row.values[count++] = spec.clamp(negative ? -int64_t(value) : value);
  } while (count < kStates && *p == ',');
  if (count == 1)
    for (unsigned i = 1; i < kStates; ++i) row.values[i] = row.values[0];
  return count == 1 || count == kStates;
}

template <unsigned N>
class Table {
 public:
  constexpr explicit Table(const Spec (&specs)[N]) : specs_(specs)
  {
    for (unsigned i = 0; i < N; ++i) rows_[i] = specs[i].defaults;
  }

  // A caller serializes mutations with its application of the effective values.
  PowerState state() const { return state_; }
  void select(PowerState state) { state_ = state; }
  uint32_t effective(unsigned i) const { return overridden(i) ? overrides_[i] : rows_[i].values[unsigned(state_)]; }
  bool overridden(unsigned i) const { return mask_ & (1u << i); }
  unsigned overrideCount() const { return unsigned(__builtin_popcount(mask_)); }
  void setOverride(unsigned i, uint32_t value)
  {
    overrides_[i] = value;
    mask_ |= 1u << i;
  }
  void clearOverrides() { mask_ = 0; }

  bool setRow(unsigned i, const char *values)
  {
    Row row{};
    if (!parseValues(values, specs_[i], row) || *values) return false;
    rows_[i] = row;
    return true;
  }

  // Compatibility values from the old boot readers have already been normalized. 0 keeps the compiled row where 0 is no value of it.
  void fillRow(unsigned i, uint32_t value)
  {
    if (!value && specs_[i].min) return;
    for (auto &column : rows_[i].values) column = value;
  }

  __attribute__((noinline)) bool replace(const char *p)
  {
    Row rows[N];
    for (unsigned i = 0; i < N; ++i) rows[i] = rows_[i];
    while (space(*p)) ++p;
    if (!*p) return false;
    do {
      unsigned i = 0;
      for (; i < N; ++i) {
        const char *name = specs_[i].name;
        const char *end = p;
        while (*name && *end == *name) { ++end; ++name; }
        if (!*name && *end == '=') { p = end + 1; break; }
      }
      if (i == N || !parseValues(p, specs_[i], rows[i]) || (*p && !space(*p))) return false;
      while (space(*p)) ++p;
    } while (*p);
    for (unsigned i = 0; i < N; ++i) rows_[i] = rows[i];
    return true;
  }

  // Rows are space-separated so sysctl(8) shows the whole table on one line.
  __attribute__((noinline)) size_t format(char *buffer, size_t size, bool withState = false) const
  {
    size_t at = 0;
    for (unsigned i = 0; i < N; ++i) {
      const auto &v = rows_[i].values;
      const int n = snprintf(buffer + at, size - at, "%s%s=%u,%u,%u,%u,%u,%u", i ? " " : "", specs_[i].name,
                             v[0], v[1], v[2], v[3], v[4], v[5]);
      if (n < 0 || size_t(n) >= size - at) return 0;
      at += size_t(n);
    }
    if (withState) {
      const int n = snprintf(buffer + at, size - at, " knob_state=%s", perf::powerStateName(state_));
      if (n < 0 || size_t(n) >= size - at) return 0;
      at += size_t(n);
    }
    return at;
  }

 private:
  static_assert(N <= 32);
  const Spec (&specs_)[N];
  Row rows_[N]{};
  uint32_t overrides_[N]{};
  unsigned mask_ = 0;
  PowerState state_ = PowerState::batteryAuto;
};

}  // namespace pianothermal::knobs
