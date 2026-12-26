// The effective charge surface (ChargeState.h): machdep.piano_power_charge is the c17.3 verify's charge
// evidence (OWNER-1720): the state, not the boot line. Without the 80 % health limit the battery fills at the
// stock float; source= says whether the health value came from the boot line or is the compiled default.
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
