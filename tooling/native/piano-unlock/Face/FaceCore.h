// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026 erhai-face contributors (MIT: the limits marked "erhai-face"; see NOTICE)
//
// What face unlock decides, without any system call, so tests/face_core_test.cpp can hold it to its word: which picture counts, when
// 128 numbers are the enrolled face, when the camera must stop, when face pauses, who may ask for what, and how the numbers are kept.
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "PianoUnlockCore.h"

namespace piano_face {

constexpr size_t kFaceDim = 128;
constexpr char kFaceModel[] = "opencv-sface-2021dec";
// Measured on 2,901 portraits of 1,297 people (README.md): 1 stranger in 19,000 passes and 1.1 % of the right ones are refused. At
// OpenCV's published 0.363 (opencv_zoo sface.py) it is 1 in 460, with the same 1.1 %.
constexpr float kFaceCosine = 0.45f;

constexpr float kFaceMinScore = 0.65f;        // erhai-face: YuNet's confidence
constexpr float kFaceMinWidth = 0.12f;        // erhai-face: of the picture's long side
constexpr float kFaceMinBrightness = 0.08f;   // erhai-face: the aligned face's mean
constexpr uint32_t kCheckMs = 4000;           // erhai-face: one check's camera time, from the camera's start
constexpr uint32_t kStartMs = 2500;           // from the helper's start to the camera's: power-up, and reading the model
constexpr uint32_t kCheckFaces = 10;          // erhai-face: faces compared in one check
constexpr uint32_t kCheckFrames = 120;        // pictures of any kind in one check: 4 s at the sensor's 30
constexpr uint32_t kCheckAgree = 2;           // pictures that must match before the check says so
constexpr uint32_t kCheckWrong = 3;           // clear faces that did not match: fewer than this is not a wrong face
constexpr uint32_t kPauseFailures = 5;        // wrong faces in a row
constexpr uint32_t kEnrollMs = 60000;
constexpr uint32_t kEnrollFrames = 1800;
constexpr uint32_t kEnrollPictures = 5;
constexpr uint32_t kEnrollGapMs = 700;        // between two kept pictures, so they are not the same one five times
constexpr uint32_t kMaxTemplates = 10;
constexpr uint64_t kWakeWindowMs = 10000;     // a login window that comes up this long after the display went on belongs to that wake
constexpr uint64_t kMatchHoldMs = 8000;       // an early match waits this long for the login window

using Embedding = std::array<float, kFaceDim>;

// What the camera helper says about one picture.
struct FaceObservation {
    float x = 0, y = 0, width = 0, height = 0, score = 0, brightness = 0;
    std::array<float, 10> points{};   // left eye, right eye, nose, left and right mouth corner, as seen in the picture
    Embedding embedding{};
};

inline bool normalise(Embedding &e) {
    float sum = 0;
    for (float v : e) sum += v * v;
    if (!std::isfinite(sum) || sum < 1e-12f) return false;
    const float by = 1.f / sqrtf(sum);
    for (float &v : e) v *= by;
    return true;
}

inline float cosine(const Embedding &a, const Embedding &b) {
    float sum = 0;
    for (size_t i = 0; i < kFaceDim; ++i) sum += a[i] * b[i];
    return sum;
}

enum class Look : uint32_t { None = 0, TooSmall, TooDark, Turned, Good };

// Turned: the nose far from the middle of the eyes. Whoever looks past the tablet does not unlock it.
inline Look judge(const FaceObservation &f, bool found, uint32_t longSide) {
    if (!found || !longSide || !(f.score >= kFaceMinScore)) return Look::None;
    if (!(f.width >= kFaceMinWidth * float(longSide))) return Look::TooSmall;
    const float ex = f.points[2] - f.points[0], ey = f.points[3] - f.points[1], eyes = ex * ex + ey * ey;
    if (!(eyes > 1.f)) return Look::Turned;
    const float nx = f.points[4] - (f.points[0] + f.points[2]) / 2, ny = f.points[5] - (f.points[1] + f.points[3]) / 2;
    if (!(fabsf((nx * ex + ny * ey) / eyes) <= 0.35f)) return Look::Turned;
    if (!(f.brightness >= kFaceMinBrightness)) return Look::TooDark;
    return Look::Good;
}

// ---- the templates: numbers, an account name and the model they belong to ---------------------------------------------------------
struct Templates {
    std::string username;
    std::vector<Embedding> faces;
};

// Their mean, as one face. It is steadier than the nearest of them: the more templates, the more chances a stranger would have.
inline bool centre(const std::vector<Embedding> &faces, Embedding &out) {
    out = {};
    for (const Embedding &f : faces)
        for (size_t i = 0; i < kFaceDim; ++i) out[i] += f[i];
    return !faces.empty() && normalise(out);
}

inline bool sameFace(const Embedding &probe, const Embedding &enrolled) {
    return cosine(probe, enrolled) >= kFaceCosine;   // false for NaN
}

inline std::string serializeTemplates(const Templates &t) {
    std::string out = "{\n  \"version\": 1,\n  \"model\": \"" + std::string(kFaceModel) + "\",\n  \"username\": \"" +
                      piano_unlock::json_detail::escape(t.username) + "\",\n  \"count\": " + std::to_string(t.faces.size());
    for (size_t i = 0; i < t.faces.size(); ++i)
        out += ",\n  \"face" + std::to_string(i) + "\": \"" +
               piano_unlock::toHex(reinterpret_cast<const uint8_t *>(t.faces[i].data()), sizeof(Embedding)) + "\"";
    return out + "\n}\n";
}

// All of it or nothing: a file that is damaged, of another model or without an owner enrols nobody.
inline bool parseTemplates(const std::string &json, Templates &out) {
    using namespace piano_unlock::json_detail;
    Templates t;
    std::string model;
    uint64_t version = 0, count = 0;
    if (!findJsonU64(json, "version", version) || version != 1 || !findJsonString(json, "model", model) || model != kFaceModel ||
        !findJsonString(json, "username", t.username) || t.username.empty() || !findJsonU64(json, "count", count) || !count ||
        count > kMaxTemplates) return false;
    for (uint64_t i = 0; i < count; ++i) {
        std::string hex;
        std::vector<uint8_t> raw;
        if (!findJsonString(json, "face" + std::to_string(i), hex) || !piano_unlock::fromHex(hex, raw) || raw.size() != sizeof(Embedding))
            return false;
        Embedding e;
        memcpy(e.data(), raw.data(), sizeof(e));
        if (!normalise(e)) return false;
        t.faces.push_back(e);
    }
    out = std::move(t);
    return true;
}

// ---- one check, picture by picture -------------------------------------------------------------------------------------------------
enum class Verdict { Going, Match, Wrong, Nobody };

class Check {
public:
    explicit Check(const Embedding &enrolled) : enrolled_(enrolled) {}

    // MS: since the camera's start. After anything but Going the camera must stop.
    Verdict feed(Look look, const Embedding &face, uint64_t ms) {
        if (done_ != Verdict::Going) return done_;
        if (ms >= kCheckMs) return done_ = end();
        ++frames_;
        if (look == Look::Good) {
            ++faces_;
            if (sameFace(face, enrolled_)) {
                if (++agree_ >= kCheckAgree) return done_ = Verdict::Match;
            } else {
                agree_ = 0;
                ++wrong_;
            }
        }
        if (faces_ >= kCheckFaces || frames_ >= kCheckFrames) return done_ = end();
        return Verdict::Going;
    }

    // The time is over, or the helper is gone.
    Verdict end() const { return done_ == Verdict::Match ? done_ : wrong_ >= kCheckWrong ? Verdict::Wrong : Verdict::Nobody; }

private:
    Embedding enrolled_;
    Verdict done_ = Verdict::Going;
    uint32_t frames_ = 0, faces_ = 0, agree_ = 0, wrong_ = 0;
};

// The five pictures of an enrolment: good ones, apart in time, and all of one person.
class Enrolment {
public:
    enum class Step { Wait, Kept, Another, Done };

    Step feed(Look look, const Embedding &face, uint64_t ms) {
        if (look != Look::Good || (!faces_.empty() && ms < last_ + kEnrollGapMs)) return Step::Wait;
        Embedding mean;
        if (centre(faces_, mean) && !sameFace(face, mean)) return Step::Another;
        faces_.push_back(face);
        last_ = ms;
        return faces_.size() >= kEnrollPictures ? Step::Done : Step::Kept;
    }
    const std::vector<Embedding> &faces() const { return faces_; }

private:
    std::vector<Embedding> faces_;
    uint64_t last_ = 0;
};

// ---- when a check may run ------------------------------------------------------------------------------------------------------------
// The password that a match releases is only in the service's memory, from the last PIN, pattern or password on (ARMED). Pausing drops it,
// so a paused service has nothing it could release.
struct Policy {
    bool enrolled = false, armed = false, displayOn = true;
    uint32_t failures = 0;
    uint64_t wokeAt = 0;      // when the display went on; 0: not since the last check, or since it went off
    uint64_t matchedAt = 0;   // a match nobody has taken yet

    bool paused() const { return failures >= kPauseFailures; }
    bool ready() const { return enrolled && armed && !paused(); }
    bool mayStart(bool lockedOut) const { return ready() && displayOn && !lockedOut; }

    void displayWent(bool on, uint64_t now) {
        displayOn = on;
        wokeAt = on ? now : 0;
        matchedAt = 0;
    }
    // A login window that is up asks: does a wake still call for a check? Locking the tablet does not, or it would open again at once.
    bool wakePending(uint64_t now) const { return wokeAt && now - wokeAt < kWakeWindowMs; }
    void started() { wokeAt = 0, matchedAt = 0; }

    // True when this ended face unlock until the next secret: the caller wipes the password.
    bool finished(Verdict v, uint64_t now) {
        if (v == Verdict::Match) matchedAt = now ? now : 1;
        if (v != Verdict::Wrong) return false;
        ++failures;
        if (!paused()) return false;
        armed = false;
        return true;
    }
    // Once, and only while it is fresh.
    bool takeMatch(uint64_t now) {
        const bool fresh = matchedAt && now - matchedAt < kMatchHoldMs && ready() && displayOn;
        matchedAt = 0;
        if (fresh) failures = 0;
        return fresh;
    }
    void secretAccepted() { failures = 0, armed = true, matchedAt = 0; }
};

// ---- who may ask ------------------------------------------------------------------------------------------------------------------------
// The caller is what the kernel says about the other end of the socket (audit token), never what the request says. There is no command
// that brings a picture, numbers or "it matched": those come from the helper the service starts itself, from the camera driver.
enum class Ask { Wait, Enroll, Delete };

inline bool mayAsk(Ask what, const piano_unlock::PeerRights &may, bool consoleUser, bool passwordOk) {
    switch (what) {
    case Ask::Wait: return may.lockScreen;                                      // the one that is given the password: SecurityAgentHelper
    case Ask::Enroll: return may.pianoMonitor && consoleUser && passwordOk;     // it also shows the camera's picture
    case Ask::Delete: return may.root || (may.pianoMonitor && consoleUser);
    }
    return false;
}

// ---- the helper's messages, over a socket pair the service made ---------------------------------------------------------------------------
constexpr uint32_t kPacketMagic = 0x31434650;   // "PFC1"
enum : uint32_t { kPacketLook = 1, kPacketPreview = 2, kPacketError = 3, kPacketStarted = 4 };
constexpr uint32_t kPreviewSide = 320;

struct PacketHead {
    uint32_t magic, kind, bytes;
};
struct LookPacket {
    uint32_t look;
    uint32_t quarters;   // how the picture was turned: the next check starts with this
    Embedding embedding;
};
struct PreviewPacket {   // followed by width x height x 3 bytes, RGB
    uint32_t width, height, look;
    float x, y, w, h;    // the face, in parts of the picture; w = 0 without one
};
constexpr uint32_t kMaxPacket = sizeof(PreviewPacket) + kPreviewSide * kPreviewSide * 3;

inline bool packetFits(const PacketHead &h) {
    if (h.magic != kPacketMagic) return false;
    switch (h.kind) {
    case kPacketLook: return h.bytes == sizeof(LookPacket);
    case kPacketPreview: return h.bytes > sizeof(PreviewPacket) && h.bytes <= kMaxPacket;
    case kPacketError: return h.bytes == 4;
    case kPacketStarted: return h.bytes == 0;
    }
    return false;
}

inline bool previewFits(const PreviewPacket &p, uint32_t bytes) {
    return p.width && p.height && p.width <= kPreviewSide && p.height <= kPreviewSide && bytes == sizeof(p) + p.width * p.height * 3;
}

} // namespace piano_face
