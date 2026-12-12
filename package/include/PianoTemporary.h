/* SPDX-License-Identifier: MIT */
#pragma once

// Per-invocation storage for large, short-lived records in sleepable
// driver paths. Preserve array bounds and run member constructors, including
// on host builds. Check allocation before taking locks or changing state.
template<class T> class PianoTemporary final {
    struct Storage { T value; };
    Storage *storage_ = new Storage{};
public:
    PianoTemporary() = default;
    template<class Make> explicit PianoTemporary(Make make) : storage_(new Storage{make()}) {}
    PianoTemporary(const PianoTemporary &) = delete;
    PianoTemporary &operator=(const PianoTemporary &) = delete;
    ~PianoTemporary() { delete storage_; }
    explicit operator bool() const { return storage_ != nullptr; }
    T &get() { return storage_->value; }
};
