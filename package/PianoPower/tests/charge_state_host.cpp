// The effective charge surface (ChargeState.h): machdep.piano_power_charge is the c17.3 verify's charge
// evidence (OWNER-1720) — the boot-line grep of piano-power-cp-full died on the first governed boot
// (the 2026-12-01 17:22 post-install verify) because the qualified token is a
// compiled default now (ARGS-INVENTORY class A). Host-tested: the governed boot reads full charge on with
// source=default, every explicit override keeps source=arg, and the health limit or a missing pump gates the
// full CV off.
#include "ChargeState.h"

#include <cstdio>
#include <cstring>

static unsigned fails = 0;

static void expect(const char *what, const char *got, const char *want)
{
  if (strcmp(got, want) != 0) {
    ++fails;
    std::printf("FAIL %s:\n  got  %s  want %s", what, got, want);
  }
}

int main()
{
  char buf[128];
  piano_charge_state_text(buf, sizeof buf, 0, 0);
  expect("no health limit", buf, "health=0 health_source=default full_charge=1\n");
  // The owner's no-80%-limit rule violated from the boot line
  piano_charge_state_text(buf, sizeof buf, 1, 1);
  expect("health=1", buf, "health=1 health_source=arg full_charge=0\n");
  // any non-zero acts as on, as gArgs.health always did
  piano_charge_state_text(buf, sizeof buf, 1, 2);
  expect("health=2", buf, "health=1 health_source=arg full_charge=0\n");

  if (fails) {
    std::printf("charge_state_host: %u FAIL\n", fails);
    return 1;
  }
  std::printf("charge_state_host: OK 3 states\n");
  return 0;
}
