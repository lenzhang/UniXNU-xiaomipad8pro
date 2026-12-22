// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. A loan's budget starts BEFORE changing roles.
#pragma once
#include <stdint.h>
#include "SmmuIdentity.h"
#include "UsbHostHw.h"
namespace pianousbhost {
enum class LoanPhase:uint8_t { idle, starting, host, returning, parked, device, held };
enum class LoanEnd:uint8_t { none, timeout, unplug, role, relay, failure, overcurrent, smmuFault, release, suspend };

inline bool loanEndVoluntary(LoanEnd end)
{
  return end == LoanEnd::timeout || end == LoanEnd::release || end == LoanEnd::suspend;
}

struct LoanFaults {
  uint32_t portsc = 0, fsr = 0;
  bool domainUnavailable = false;
};

inline bool loanDomainReady(bool verified, bool requireGadgetLink, bool configured, bool network)
{
  // A diagnostic loan proves the gadget link before interrupting it. A real UFP can arrive after that link has already dropped.
  return verified && (!requireGadgetLink || (configured && network));
}

// Voluntary stops respect open media below this controller. Hardware/role
// faults still revoke immediately, even when a client has media open.
inline bool loanMustDefer(LoanEnd reason, bool mediaOpen)
{
  return mediaOpen && loanEndVoluntary(reason);
}

struct AppleStartWait {
  uint64_t until;

  bool pending(uint64_t now, bool current)
  {
    if (!current && now < until && until - now > 2000) until = now + 2000;
    return now < until;
  }
};

struct ControllerLoan {
  LoanPhase phase=LoanPhase::idle;
  uint64_t deadline=0;
  bool diagnostic=false,sawDevice=false,latched=false;
  bool canBegin() const { return !latched && (phase==LoanPhase::idle || phase==LoanPhase::device); }
  bool begin(uint64_t now,uint32_t budgetMs,bool test) {
    if(!budgetMs || budgetMs>3600000 || !canBegin())return false;
    diagnostic=test;deadline=now+budgetMs;sawDevice=false;latched=true;phase=LoanPhase::starting;return true;
  }
  void started() {if(phase==LoanPhase::starting)phase=LoanPhase::host;}
  LoanEnd end(uint64_t now, bool relay, bool connected, bool hostRole, bool devicePresent, bool fault = false,
              bool strict = false, const LoanFaults &live = {}, LoanEnd requested = LoanEnd::none) {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return LoanEnd::none;
    if (strict && (live.portsc & kPortOvercurrent)) return LoanEnd::overcurrent;
    if (strict && (live.fsr & kFsrFaults)) return LoanEnd::smmuFault;
    if (strict && live.domainUnavailable) return LoanEnd::failure;
    if(fault)return LoanEnd::failure;
    if (!relay && (!diagnostic || strict)) return LoanEnd::relay;
    if (!diagnostic || strict) {
      if (!connected) return LoanEnd::unplug;
      if (!hostRole) return LoanEnd::role;
    }
    if (diagnostic) {
      if (devicePresent) sawDevice = true;
      if (sawDevice && !devicePresent) return LoanEnd::unplug;
    }
    return requested != LoanEnd::none ? requested : now >= deadline ? LoanEnd::timeout : LoanEnd::none;
  }
  bool returning() {
    if(phase!=LoanPhase::starting && phase!=LoanPhase::host)return false;
    phase=LoanPhase::returning;return true;
  }
  void deferReturn() { if (phase == LoanPhase::returning) phase = LoanPhase::host; }
  void returned(bool stopped,bool deviceRole,bool reclaimed) {
    phase=stopped&&deviceRole&&reclaimed?LoanPhase::device:LoanPhase::held;deadline=0;
  }
  void parked(bool safe) {
    phase = safe ? LoanPhase::parked : LoanPhase::held;
    deadline = 0;
  }
  // A failed admission that came back to device mode safely may be tried again on the same cable (RoleSwitch's bounded retry);
  // a completed loan, a held or a parked controller still waits for the unplug.
  void retryAdmission() { if (phase == LoanPhase::device) latched = false; }
  void disconnected() {if (phase != LoanPhase::held && phase != LoanPhase::parked) latched = false;}
};

enum class ReturnCheckpoint : uint8_t {
  appleStart, dp, preDrain, launch, terminate, retired, drain, stop, phy, role, source, reclaim, waitReclaim, lease, complete
};
enum class ReturnStep : uint8_t { pending, passed, deferred, held };
inline constexpr uint32_t kReturnConfirmationMs = 2000;
inline constexpr uint32_t kReturnMilestonesMs[] = {kReturnConfirmationMs, 10000, 60000};
inline constexpr uint32_t kTerminateMilestonesMs[] = {100, 1000, kReturnConfirmationMs};

// Apple start, terminate, source retirement and gadget reclaim have wake
// publishers. IOKit retirement, the MMIO checks and PHY release can still
// finish without a publisher, so keep their quick confirmation watchdog.
constexpr uint32_t returnWatchdogMs(ReturnCheckpoint checkpoint, uint64_t elapsed)
{
  if (elapsed >= kReturnMilestonesMs[2]) return 1000;
  if (elapsed >= kReturnConfirmationMs) return 100;
  switch (checkpoint) {
  case ReturnCheckpoint::appleStart:
  case ReturnCheckpoint::terminate:
  case ReturnCheckpoint::source:
  case ReturnCheckpoint::waitReclaim:
    return 100;
  default:
    return 10;
  }
}

struct ReturnMilestones {
  unsigned next = 0;

  template <unsigned N> uint32_t due(uint64_t elapsed, const uint32_t (&thresholds)[N])
  {
    return next < N && elapsed >= thresholds[next] ? thresholds[next++] : 0;
  }
  template <unsigned N> uint64_t deadline(uint64_t start, const uint32_t (&thresholds)[N]) const
  {
    return next < N ? start + thresholds[next] : 0;
  }
};

// Owned by the port worker. A pending checkpoint is revisited in place.
// Only a passed checkpoint advances, so a request already issued is never replayed.
struct ControllerReturn {
  ReturnCheckpoint checkpoint = ReturnCheckpoint::complete;
  ReturnStep outcome = ReturnStep::passed;
  LoanEnd end = LoanEnd::none;
  bool failedStart = false, detached = false, force = false, faultReclaim = false;
  uint64_t began = 0;

  void begin(uint64_t now, LoanEnd reason, bool startFailed, bool cableGone, bool clearFault)
  {
    checkpoint = ReturnCheckpoint::appleStart;
    outcome = ReturnStep::pending;
    end = reason;
    failedStart = startFailed;
    detached = cableGone;
    force = !loanEndVoluntary(reason);
    faultReclaim = clearFault;
    began = now;
  }

  bool pending() const { return outcome == ReturnStep::pending; }

  template <class Step> void advance(Step step)
  {
    while (pending()) {
      const ReturnStep result = step(checkpoint);
      if (result != ReturnStep::passed || checkpoint == ReturnCheckpoint::lease) {
        outcome = result;
        if (result == ReturnStep::passed) checkpoint = ReturnCheckpoint::complete;
        return;
      }
      checkpoint = static_cast<ReturnCheckpoint>(static_cast<unsigned>(checkpoint) + 1);
    }
  }
};

enum class TerminateResult : uint32_t { pending, accepted, refused, mediaDeferred, startFailed };

struct ServiceRetirement {
  bool inactive = true, client = false, provider = false;
  bool retired() const { return inactive && !client && !provider; }
};
// The loan END lines of one loan: a return that is deferred (a DP claim still pins the shared USB 3 route) runs the END pass
// again every ~100 ms. Log a reason once per loan (and again when it changes), the deferral once, and how many passes were
// quiet when the return finally goes through (pad1 S36p28b 2026-12-13: ~600 END + strict lines a minute while DP held the route).
struct LoanEndLog {
  LoanEnd last = LoanEnd::none;
  unsigned quiet = 0;
  bool deferralNoted = false;
  bool admit(LoanEnd e)
  {
    if (e == last) {
      ++quiet;
      return false;
    }
    last = e;
    return true;
  }
  bool deferred()
  {
    if (deferralNoted) return false;
    deferralNoted = true;
    return true;
  }
  // The return went through (or the loan is gone): the passes that were not logged, and a fresh state for the next loan.
  unsigned settle()
  {
    const unsigned n = quiet;
    *this = {};
    return n;
  }
};

// Whether a loan's end bars its connection from another loan until the partner goes away (RoleSwitch::failedThisConnection): an
// unplug (the Type-C partner gone, a real loan's) is the partner gone, the next connection a new one; a diagnostic loan's unplug
// is its device on the root port, the cable may still be in (onepluspad-2pro-macos 6414644 loanEndBars, BSD-2-Clause-Patent).
inline bool loanEndBars(LoanEnd e, bool diagnostic = false) { return e != LoanEnd::unplug || diagnostic; }
inline const char *loanEndName(LoanEnd e) {
  switch(e) {case LoanEnd::timeout:return "deadline";case LoanEnd::unplug:return "unplug";
    case LoanEnd::role:return "role";case LoanEnd::relay:return "relay";case LoanEnd::failure:return "failure";
    case LoanEnd::release:return "release";case LoanEnd::suspend:return "suspend";
    case LoanEnd::overcurrent:return "overcurrent";case LoanEnd::smmuFault:return "smmu-fault";default:return "none";}
}
} // namespace pianousbhost
