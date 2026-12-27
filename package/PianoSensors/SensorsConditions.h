// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Worker-only reads of the subscribed providers. Included once by PianoSensors.cpp.
// A number or boolean property of a watched service: its value, or fallback when absent.
int64_t property(IOService *s, const char *key, int64_t fallback)
{
  OSObject *o = s ? s->copyProperty(key) : nullptr;
  int64_t v = fallback;
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) v = int64_t(n->unsigned64BitValue());
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) v = b->isTrue() ? 1 : 0;
  OSSafeReleaseNULL(o);
  return v;
}

const char *gLightWhy = "?", *gAccelWhy = "?";

SsConditions readConditions()
{
  SsConditions c;
  IOService *keyboard = gWatch.keyboard(), *backlight = gWatch.backlight();
  if (backlight && gArgs.backlightAndroid) selectLightCurve(backlight);
  c.display = gWatch.displayState();   // unknown (not yet published) counts as on
  c.lid = int(property(keyboard, "piano-keyboard-hall", -1));
  c.attached = property(keyboard, "piano-keyboard-attached", 0) == 1;
  // The light: PianoBacklight's automatic mode takes the targets (piano-backlight=2, piano-backlight-auto=1), unless the user chose a
  // level (its published piano-backlight-auto false after a target was taken: manual by choice, until set to 1 again).
  if (gArgs.als == 0) {
    c.light_consumer = 0;
    gLightWhy = "piano-sensors-als=0";
  } else if (gArgs.als >= 2) {
    c.light_consumer = 1;
    gLightWhy = "piano-sensors-als=2";
  } else if (gArgs.backlight < 2 || gArgs.backlightAuto != 1) {
    c.light_consumer = 0;
    gLightWhy = "no automatic brightness (piano-backlight=2 piano-backlight-auto=1)";
  } else if (backlight) {
    c.light_consumer = property(backlight, "piano-backlight-auto-requested", 0) == 1 &&
                       property(backlight, "piano-backlight-control", 0) == 1;
    gLightWhy = c.light_consumer ? "PianoBacklight requests automatic light" : "PianoBacklight manual or control fault";
  } else {
    c.light_consumer = 0;
    gLightWhy = "no PianoBacklight service";
  }
  // The accelerometer: piano-rotated reads the edge (piano-rotate>=1) unless it tests with its own edges (piano-rotate-test=1).
  ss_rotation_demand(&c, gArgs.rotate, gArgs.rotateAgent && PianoRotationClient::subscribed(),
                     gArgs.rotateTest == 1, gArgs.rotateCover == 0, gArgs.accelCover);
  gAccelWhy = gArgs.rotate == 0 ? "piano-sensors-rotate=0" : gArgs.rotate >= 2 ? "piano-sensors-rotate=2"
              : c.accel_consumer ? "piano-rotated" : "no rotation subscriber";
  static int lastDisplay = -2, lastLid = -2, lastAttached = -2, lastWanted = -1;
  const int wanted = ss_accel_wanted(&c);
  if (gArgs.conditionTrace && (c.display != lastDisplay || c.lid != lastLid || c.attached != lastAttached || wanted != lastWanted)) {
    note("conditions: display=%d lid=%d attached=%d consumer=%d accel=%s (%s) with-cover=%d", c.display, c.lid, c.attached,
         c.accel_consumer, wanted ? "wanted" : "off", wanted ? "display on/cover permitted" : ss_accel_blocker(&c),
         c.accel_with_cover);
    lastDisplay = c.display; lastLid = c.lid; lastAttached = c.attached; lastWanted = wanted;
  }
  return c;
}
