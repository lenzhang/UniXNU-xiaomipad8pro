// SPDX-License-Identifier: BSD-2-Clause-Patent
// The cover's authentication (MiAuth): one round is the cover's request (0x24), our init (0x31), its UID (0x31), our s3t1 (0x32), its
// challenge (0x32), the token from the tablet's own devauth application (DevauthSession.h) and our s5t1 (0x33). The round logic
// follows UniXNU-sheng's struct wn8030_auth (Wn8030.c; UPSTREAM), with what piano needs added: the token service starts only when a
// cover asks, so a request that comes before it is ready is owed an init, sent as soon as it is.
//
// Why it is finished at all: a cover without a touchpad stops sending key reports after its series of about eight requests has gone
// without a valid token, about eight minutes after it was attached; its MCU, accelerometer and command replies go on (measured on the
// Pad 6S Pro's cover by UniXNU-sheng, pull request 145; reported on piano as issue 28). piano's cover with a touchpad sends the same
// series (0x01 twice, then 0x64 six times 61 s apart) but keeps typing without a token (measured, 135 logged starts).
//
// Portable, no I/O: the driver sends the frames; tests/cover_auth_host.cpp runs it. The UID, the challenge and the token live here
// only between two steps, are wiped after use, and are never logged or published.
#ifndef PIANO_KEYBOARD_COVER_AUTH_H
#define PIANO_KEYBOARD_COVER_AUTH_H
#include <stdint.h>

namespace pianokeyboard {

constexpr unsigned kAuthBytes = 16;            // the UID, the challenge and the token
constexpr uint32_t kAuthRoundMs = 5000;        // a round that stands still this long is over (Linux waits 5 s for the token)

// Zeroes through a volatile pointer: the compiler cannot drop it as a dead store.
inline void authWipe(void *p, unsigned n)
{
  volatile uint8_t *v = static_cast<volatile uint8_t *>(p);
  while (n--) *v++ = 0;
}

enum class AuthService : uint8_t { off, starting, ready, failed };
inline const char *authServiceName(AuthService s)
{
  switch (s) {
  case AuthService::off: return "not started";
  case AuthService::starting: return "starting";
  case AuthService::ready: return "ready";
  case AuthService::failed: return "FAILED";
  }
  return "?";
}

class CoverAuth {
public:
  enum class Stage : uint8_t { idle, sentInit, sentS3t1, wantToken, done };
  // What the driver does next. startService: ask for the token service; its state then comes through service().
  enum class Do : uint8_t { nothing, startService, sendInit, sendS3t1, askToken, sendToken };

  struct Counters {
    uint32_t requests;      // 0x24 frames
    uint32_t first;         // of them with value 0x00 or 0x01 (the rest are repeats, 0x64)
    uint32_t unanswered;    // requests no token has followed since the cover came or last got one: at about 8 a cover may lock
    uint32_t inits, challenges;
    uint32_t tokens;        // s5t1 sent
    uint32_t failed;        // rounds that ended without a token: refused, timed out, a command not acknowledged
    uint32_t stale;         // tokens that came for a round that was over
  };

  Stage stage() const { return fStage; }
  uint32_t round() const { return fRound; }
  const Counters &counters() const { return fCount; }
  uint64_t lastRequestMs() const { return fLastRequestMs; }   // 0: none yet
  uint64_t lastTokenMs() const { return fLastTokenMs; }
  uint8_t lastValue() const { return fLastValue; }
  bool open() const { return fStage != Stage::idle && fStage != Stage::done; }
  const uint8_t *uid() const { return fUid; }
  const uint8_t *challenge() const { return fChallenge; }

  // A request. Counted also with authentication off (enabled false), which answers nothing.
  Do request(uint8_t value, bool enabled, AuthService service, uint64_t now)
  {
    ++fCount.requests;
    ++fCount.unanswered;
    if (value != 0x64) ++fCount.first;
    fLastValue = value;
    fLastRequestMs = now;
    if (!enabled || service == AuthService::failed) return Do::nothing;
    if (service != AuthService::ready) {
      fOwed = true;
      return service == AuthService::off ? Do::startService : Do::nothing;
    }
    return begin(now);
  }

  // The service changed. Ready: a request that waited for it is answered now.
  Do service(AuthService service, uint64_t now)
  {
    if (service == AuthService::failed) fOwed = false;
    if (service != AuthService::ready || !fOwed) return Do::nothing;
    return begin(now);
  }

  // The cover's reply to an init: its UID. An init this driver sent on its own (the 0x43 attach sequence) starts a round here.
  Do init(const uint8_t *uid, bool enabled, AuthService service, uint64_t now)
  {
    ++fCount.inits;
    if (!enabled || service != AuthService::ready) return Do::nothing;
    if (fStage != Stage::sentInit) {
      if (open()) return Do::nothing;
      ++fRound;
    }
    copy(fUid, uid);
    set(Stage::sentS3t1, now);
    return Do::sendS3t1;
  }

  Do challenge(const uint8_t *challenge, uint64_t now)
  {
    ++fCount.challenges;
    if (fStage != Stage::sentS3t1) return Do::nothing;
    copy(fChallenge, challenge);
    set(Stage::wantToken, now);
    return Do::askToken;
  }

  // The UID and the challenge have gone to the service (or nowhere): nothing of them stays.
  void asked() { wipe(); }

  // The service's answer for `round`. Do::sendToken: the token is still this round's.
  Do token(uint32_t round, bool ok)
  {
    if (round != fRound || fStage != Stage::wantToken) {
      ++fCount.stale;
      return Do::nothing;
    }
    if (ok) return Do::sendToken;
    fail();
    return Do::nothing;
  }

  void tokenSent(uint64_t now)
  {
    set(Stage::done, now);
    ++fCount.tokens;
    fCount.unanswered = 0;
    fLastTokenMs = now;
  }

  // This round is over without a token (a command was not acknowledged, the service refused).
  void fail()
  {
    if (open()) ++fCount.failed;
    ++fRound;
    fStage = Stage::idle;
    wipe();
  }

  // The cover went, or a new one came: what was owed or open belongs to nobody.
  void detach()
  {
    ++fRound;
    fStage = Stage::idle;
    fOwed = false;
    fCount.unanswered = 0;
    wipe();
  }

  // True once when an open round has stood still for kAuthRoundMs: it is over. The cover asks again about 61 s after its last request.
  bool tick(uint64_t now)
  {
    if (!open() || now < fSinceMs + kAuthRoundMs) return false;
    fail();
    return true;
  }
  uint64_t deadline() const { return open() ? fSinceMs + kAuthRoundMs : 0; }

private:
  Do begin(uint64_t now)
  {
    fOwed = false;
    if (open()) ++fCount.failed;   // superseded
    ++fRound;
    wipe();
    set(Stage::sentInit, now);
    return Do::sendInit;
  }
  void set(Stage s, uint64_t now) { fStage = s; fSinceMs = now; }
  static void copy(uint8_t *to, const uint8_t *from) { for (unsigned i = 0; i < kAuthBytes; ++i) to[i] = from[i]; }
  void wipe() { authWipe(fUid, sizeof fUid); authWipe(fChallenge, sizeof fChallenge); }

  Stage fStage = Stage::idle;
  bool fOwed = false;
  uint8_t fLastValue = 0;
  uint32_t fRound = 0;
  uint64_t fSinceMs = 0, fLastRequestMs = 0, fLastTokenMs = 0;
  Counters fCount = {};
  uint8_t fUid[kAuthBytes] = {}, fChallenge[kAuthBytes] = {};
};

inline const char *authStageName(CoverAuth::Stage s)
{
  switch (s) {
  case CoverAuth::Stage::idle: return "idle";
  case CoverAuth::Stage::sentInit: return "init sent";
  case CoverAuth::Stage::sentS3t1: return "s3t1 sent";
  case CoverAuth::Stage::wantToken: return "waiting for the token";
  case CoverAuth::Stage::done: return "done";
  }
  return "?";
}

}  // namespace pianokeyboard
#endif
