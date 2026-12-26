// Item #38 Stage 1: host ASan/UBSan tests for the eDP backlight user-vs-transient state machine and
// the phxfb.cpp wiring around it.
//
// The state machine under test is the exact production header-compiled class
// (src/phxaccel/accel/phx_backlight_power.h). No IOKit, no MMIO, no hardware.
//
// The wiring assertions read src/phxaccel/accel/phxfb.cpp as text and pin the
// safety properties that a behavioural unit test cannot reach on the host:
//   * the PhxFBBacklightDiag write happens after fBlLock is dropped (snapshot,
//     then format/publish), never while the lock is held;
//   * every state-machine mutation goes through fBlLock;
//   * no sysctl handler can return EAGAIN (XNU's sysctl_root() retries it);
//   * the old single-value fBlSaved/fBlDark capture is gone;
//   * restore is wired into controller enable, mode-set and display rebind.

#include "../src/phxaccel/accel/phx_backlight_power.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#ifndef PHX_BACKLIGHT_PHXFB_SOURCE
#define PHX_BACKLIGHT_PHXFB_SOURCE "src/phxaccel/accel/phxfb.cpp"
#endif

using phx::backlight::Action;
using phx::backlight::Diag;
using phx::backlight::PowerState;
using phx::backlight::Request;

static unsigned gChecks = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::abort();
    }
    ++gChecks;
}

static void checkWrite(const Request &r, uint32_t level, const char *what) {
    check(r.action == Action::kWrite, what);
    check(r.level == level, what);
}

static void checkNone(const Request &r, const char *what) {
    check(r.action == Action::kNone, what);
    check(r.level == 0, what);
}

static void checkZero(const Request &r, const char *what) {
    check(r.action == Action::kWriteZero, what);
    check(r.level == 0, what);
}

// ---- state machine ---------------------------------------------------------

static void testAdoptionAndClamping() {
    {
        PowerState s;
        Request r = s.adopt(700, true);
        checkNone(r, "adopt: matching readable hardware needs no write");
        check(s.userBrightness() == 700, "adopt: readable hardware becomes the user target");
        check(s.activeBrightness() == 700, "adopt: active follows hardware");
        check(s.initialized(), "adopt: marks initialized");
        check(!s.dimmed(), "adopt: readable non-zero is not dimmed");
    }
    {
        // A PWM left at 0 (the panel was blanked) must not persist black.
        PowerState s;
        Request r = s.adopt(0, true);
        checkWrite(r, 512, "adopt: dark readable PWM falls back to the safe default");
        check(s.userBrightness() == 512, "adopt: fallback default is the user target");
        check(s.snapshot().fallbackAdoptionCount == 1, "adopt: fallback counted");
        check(s.snapshot().adoptionCount == 1, "adopt: adoption counted");
    }
    {
        // An unreadable PWM has no level to adopt and nothing to write.
        PowerState s;
        Request r = s.adopt(123, false);
        checkNone(r, "adopt: unreadable PWM writes nothing");
        check(s.userBrightness() == 512, "adopt: unreadable PWM uses the safe default");
        check(s.activeBrightness() == 0, "adopt: unreadable PWM has no active level");
        check(s.dimmed(), "adopt: unreadable PWM reports dimmed");
        check(s.snapshot().fallbackAdoptionCount == 1, "adopt: unreadable counted as fallback");
    }
    {
        // Custom [min,max]: unreadable reading of 5 clamps up and is programmed.
        PowerState c(10, 1000, 500);
        Request r = c.adopt(5, true);
        checkWrite(r, 10, "adopt: below-min hardware clamps and is reconciled");
        check(c.userBrightness() == 10, "adopt: below-min clamps to min");
        Request hi = c.adopt(5000, true);
        checkWrite(hi, 1000, "adopt: above-max clamps and is reconciled");
        check(c.userBrightness() == 1000, "adopt: above-max clamps to max");
        Request in = c.adopt(400, true);
        checkNone(in, "adopt: in-range hardware needs no write");
        check(c.userBrightness() == 400, "adopt: in-range adopted exactly");
    }
}

static void testBootBrightness() {
    using phx::backlight::bootLevel;
    check(bootLevel(nullptr, 3) == 0, "boot: absent variable");
    for (const char *s : {"", "0", "001", "-1", "1 ", "1x", "1025", "65536"})
        check(bootLevel(reinterpret_cast<const uint8_t *>(s), std::strlen(s)) == 0, "boot: invalid level");
    for (unsigned level = 1; level <= 1024; ++level) {
        char value[5];
        const int length = std::snprintf(value, sizeof value, "%u", level);
        check(bootLevel(reinterpret_cast<const uint8_t *>(value), length) == level, "boot: NVRAM round trip");
    }
    PowerState s;
    checkWrite(s.adopt(1024, true, 813), 813, "boot: replace firmware full duty");
    checkWrite(s.restore(), 813, "boot: display bind publishes saved target");
    checkNone(s.adopt(813, true, 813), "boot: matched panel needs no write");
    checkNone(s.adopt(1024, true, 0), "boot: opt-out adopts PWM");
    check(s.userBrightness() == 1024, "boot: opt-out keeps firmware level");
    checkNone(s.adopt(0, false, 813), "boot: never drive an unreadable PWM");
    check(s.userBrightness() == 512, "boot: keep safe unreadable fallback");
}

static void testUserSetSeparation() {
    PowerState s;
    (void)s.adopt(100, true);

    Request r = s.userSet(600);
    checkWrite(r, 600, "user: non-zero writes immediately while powered");
    check(s.userBrightness() == 600, "user: non-zero updates the user target");
    check(s.activeBrightness() == 600, "user: non-zero updates the active level");
    check(!s.dimmed(), "user: non-zero clears dim");

    r = s.userSet(9000);
    checkWrite(r, 1024, "user: above-max clamps");
    check(s.userBrightness() == 1024, "user: above-max clamps the user target");

    // A zero is the system's transient blank level: dim now, remember the user.
    r = s.userSet(0);
    checkZero(r, "user: zero dims the powered panel");
    check(s.userBrightness() == 1024, "user: zero never overwrites the user target");
    check(s.activeBrightness() == 0, "user: zero drives the active level to 0");
    check(s.dimmed(), "user: zero marks dimmed");
    check(s.snapshot().suppressedZeroCount == 1, "user: zero suppression counted");

    r = s.userSet(800);
    checkWrite(r, 800, "user: a later non-zero un-dims and writes");
    check(s.userBrightness() == 800, "user: later non-zero replaces the target");
    check(!s.dimmed(), "user: later non-zero clears dim");
}

static void testTransientDimSleepWakeRestoresExactUnquantisedUserLevel() {
    PowerState s;
    (void)s.adopt(600, true);
    (void)s.userSet(637);   // deliberately not a value the 1 % PWM floor would quantise cleanly

    // macOS fades to 0 for panel sleep: the user target must survive the fade.
    Request dim = s.userSet(0);
    checkZero(dim, "sleep: fade-to-0 dims");
    check(s.userBrightness() == 637, "sleep: fade-to-0 preserves the exact user target");

    Request off = s.power(false);
    checkZero(off, "sleep: power-off blanks");
    check(s.userBrightness() == 637, "sleep: power-off preserves the exact user target");
    check(s.activeBrightness() == 0, "sleep: power-off active is 0");

    Request on = s.power(true);
    checkZero(on, "wake: keeps the panel dark while waiting for the first frame");
    check(s.wakePending(), "wake: first-frame hold is pending");
    Request frame = s.firstFrameAfterWake();
    checkWrite(frame, 637, "wake: first frame restores the exact user target, not a PWM-quantised value");
    check(s.activeBrightness() == 637, "wake: active is the user target");
    check(!s.dimmed() && !s.wakePending(), "wake: clear dim and pending hold");
    check(s.snapshot().restoreCount == 1, "wake: restore counted");
}

static void testSleepFadeNeverOverwritesUserTarget() {
    PowerState s;
    (void)s.adopt(768, true);

    // AppleBacklightDisplay's fade channel goes to 1 then 0. Neither value is
    // a persistent user request.
    checkWrite(s.transientSet(1), 1, "fade: minimum fade step writes the active PWM only");
    check(s.userBrightness() == 768, "fade: minimum fade step preserves the user target");
    check(s.dimmed(), "fade: minimum fade step marks transient dim");
    checkZero(s.transientSet(0), "fade: zero blank");
    check(s.userBrightness() == 768, "fade: zero preserves the user target");

    checkZero(s.power(false), "fade: power-off blanks");
    checkZero(s.power(true), "fade: wake arms the dark hold");
    checkWrite(s.firstFrameAfterWake(), 768, "fade: first wake frame restores 768, not the fade level 1");
    check(s.activeBrightness() == 768, "fade: active returns to the persistent target");
}

static void testCancelledFadeRestoresWithoutPowerCycle() {
    {
        PowerState s;
        (void)s.adopt(768, true);
        // Fade begins, then the display sleep is interrupted before power(false).
        checkWrite(s.transientSet(1), 1, "cancel: fade down");
        checkWrite(s.power(true), 768, "cancel: repeated power-on while dimmed restores the user target");
        check(s.activeBrightness() == 768 && !s.dimmed(), "cancel: panel is bright again");
        check(s.snapshot().restoreCount == 1, "cancel: restore counted");
    }
    {
        PowerState s;
        (void)s.adopt(768, true);
        checkZero(s.transientSet(0), "cancel: fade to dark");
        checkWrite(s.transientSet(1), 1, "cancel: fade minimum after dark");
        checkWrite(s.power(true), 768, "cancel: repeated power-on restores from active dim");
        check(s.userBrightness() == 768, "cancel: user target untouched");
    }
    {
        // A persistent linear user request of 1 is still a real user target.
        PowerState s;
        (void)s.adopt(768, true);
        checkWrite(s.userSet(1), 1, "user level one: persistent write");
        check(s.userBrightness() == 1, "user level one: adopted as target");
        checkZero(s.power(false), "user level one: off");
        checkZero(s.power(true), "user level one: wake hold");
        checkWrite(s.firstFrameAfterWake(), 1, "user level one: wake restores 1");
    }
}

static void testLateBrightnessDuringIdleDisplaySleep() {
    PowerState s;
    (void)s.adopt(1024, true);

    // The panel fades to 1 then 0. CoreDisplay can replay the full linear
    // brightness target after the framebuffer has gone to sleep.
    checkWrite(s.transientSet(1), 1, "idle: fade to minimum");
    check(s.userBrightness() == 1024, "idle: fade did not overwrite the user target");
    checkZero(s.transientSet(0), "idle: fade to zero");
    checkZero(s.power(false), "idle: framebuffer powers down");
    checkNone(s.userSet(1024), "idle: late persistent brightness updates the target while asleep");
    check(s.userBrightness() == 1024, "idle: late persistent target remembered");
    checkNone(s.restore(), "idle: rebind waits for wake");
    check(!s.powered() && s.dimmed() && s.activeBrightness() == 0, "idle: panel stays dark");
    checkZero(s.power(true), "idle: wake arms the dark hold");
    checkNone(s.userSet(1000), "idle: a user change while wake-pending waits for the first frame");
    check(s.userBrightness() == 1000, "idle: user change while wake-pending is remembered");
    check(s.activeBrightness() == 0, "idle: user change while wake-pending stays dark");
    checkWrite(s.firstFrameAfterWake(), 1000, "idle: first frame restores the replayed target");
}

static void testWakeHoldAndTimeoutFallback() {
    PowerState s;
    (void)s.adopt(640, true);

    checkZero(s.power(false), "wake hold: off");
    checkZero(s.power(true), "wake hold: on stays dark");
    check(s.wakePending(), "wake hold: pending");
    checkNone(s.transientSet(1), "wake hold: fade cannot light the panel");
    checkNone(s.userSet(500), "wake hold: persistent write waits for first frame");
    check(s.userBrightness() == 500 && s.activeBrightness() == 0, "wake hold: target updated, active dark");
    checkNone(s.restore(), "wake hold: rebind does not bypass the hold");
    checkWrite(s.firstFrameAfterWake(), 500, "wake hold: first frame restores the updated target");
    checkNone(s.firstFrameAfterWake(), "wake hold: second frame is a no-op");
    check(s.snapshot().restoreCount == 1, "wake hold: one restore");

    // The timeout path uses the same release; without it a dark hold is bounded.
    checkZero(s.power(false), "timeout: off");
    checkZero(s.power(true), "timeout: on stays dark");
    checkWrite(s.firstFrameAfterWake(), 500, "timeout: bounded release restores the user target");
    check(s.snapshot().restoreCount == 2, "timeout: counted restore");

    // Re-sleeping while the hold is pending clears it and re-arms on the next wake.
    checkZero(s.power(false), "pending: off");
    checkZero(s.power(true), "pending: on");
    check(s.wakePending(), "pending: armed");
    checkZero(s.power(false), "pending: re-sleep clears the hold");
    check(!s.wakePending(), "pending: hold cleared");
    checkZero(s.power(true), "pending: next on re-arms the hold");
    checkWrite(s.firstFrameAfterWake(), 500, "pending: next first frame restores");
}

static void testRepeatedSleepWakeCycles() {
    PowerState s;
    (void)s.adopt(400, true);
    (void)s.userSet(511);
    for (unsigned i = 0; i < 25; ++i) {
        checkZero(s.power(false), "cycles: each power-off blanks");
        check(s.userBrightness() == 511, "cycles: power-off never changes the user target");
        checkZero(s.power(true), "cycles: every wake arms the dark hold");
        check(s.wakePending(), "cycles: wake hold pending");
        checkWrite(s.firstFrameAfterWake(), 511, "cycles: every first frame restores exactly");
        check(s.userBrightness() == 511, "cycles: wake never changes the user target");
        // An extra off/on while already in that state is a no-op (no re-save, no re-write).
        checkNone(s.power(true), "cycles: repeated on is idempotent");
    }
    check(s.snapshot().restoreCount == 25, "cycles: one restore per wake");
}

static void testZeroWhileAsleepNeverClobbers() {
    PowerState s;
    (void)s.adopt(700, true);
    (void)s.userSet(700);
    (void)s.power(false);

    // The OS may publish the panel-sleep value while already asleep.
    Request zero = s.userSet(0);
    checkNone(zero, "asleep: zero writes nothing while powered off");
    check(s.userBrightness() == 700, "asleep: zero does not clobber the saved target");
    check(s.snapshot().suppressedZeroCount == 1, "asleep: suppression counted");

    checkZero(s.power(true), "asleep: wake arms the dark hold");
    checkWrite(s.firstFrameAfterWake(), 700, "asleep: first frame restores the saved target");
}

static void testUserChangeWhileAsleepIsRememberedNotWritten() {
    PowerState s;
    (void)s.adopt(500, true);
    (void)s.power(false);

    Request r = s.userSet(900);
    checkNone(r, "asleep: a user change while off is not written");
    check(s.userBrightness() == 900, "asleep: a user change while off is remembered");
    check(s.activeBrightness() == 0, "asleep: active stays dark while off");
    check(s.dimmed(), "asleep: still dimmed while off");

    checkZero(s.power(true), "asleep: wake arms the dark hold");
    checkWrite(s.firstFrameAfterWake(), 900, "asleep: first frame applies the remembered user change");
}

static void testModeSetAndRebindRestore() {
    PowerState s;
    (void)s.adopt(555, true);
    (void)s.userSet(723);
    (void)s.userSet(0);   // a transient dim is active at the moment of the mode switch

    Request rebind = s.restore();
    checkWrite(rebind, 723, "rebind: re-programs the saved user target");
    check(s.activeBrightness() == 723, "rebind: active returns to the user target");
    check(!s.dimmed(), "rebind: transient dim is cleared");
    check(s.snapshot().restoreCount == 1, "rebind: restore counted");

    (void)s.power(false);
    Request deferred = s.restore();
    checkNone(deferred, "rebind: while off the restore is deferred");
    check(s.userBrightness() == 723, "rebind: off restore keeps the target");
    check(s.activeBrightness() == 0, "rebind: off restore does not light the panel");
    checkZero(s.power(true), "rebind: wake arms the dark hold");
    checkNone(s.restore(), "rebind: deferred while the wake hold is pending");
    checkWrite(s.firstFrameAfterWake(), 723, "rebind: the first wake frame restores the target");
}

static void testPowerIdempotenceAndCounters() {
    PowerState s;
    (void)s.adopt(300, true);
    check(s.powered(), "power: adoption starts powered");
    checkNone(s.power(true), "power: on while on is a no-op");
    checkNone(s.power(true), "power: repeated on stays a no-op");
    check(s.snapshot().restoreCount == 0, "power: no restore for an idempotent on");
    checkZero(s.power(false), "power: first off blanks");
    checkNone(s.power(false), "power: repeated off is a state no-op");
    // The repeated off does not re-save or re-write anything.
    check(s.snapshot().restoreCount == 0, "power: off does not count as a restore");
    checkZero(s.power(true), "power: on arms the wake dark hold");
    checkWrite(s.firstFrameAfterWake(), 300, "power: first frame restores");
    check(s.snapshot().restoreCount == 1, "power: one restore");
    // Zero suppression is independent of power transitions.
    check(s.snapshot().suppressedZeroCount == 0, "power: power transitions do not suppress");
}

static void testDiagnosticFormatter() {
    PowerState s;
    (void)s.adopt(640, true);
    (void)s.userSet(0);
    (void)s.power(false);

    Diag d = s.snapshot();
    char buf[192];
    const unsigned n = phx::backlight::formatDiag(d, buf, sizeof buf);
    check(n == std::strlen(buf), "diag: returns the written length");
    check(std::strstr(buf, "user=640") != nullptr, "diag: user field");
    check(std::strstr(buf, "active=0") != nullptr, "diag: active field");
    check(std::strstr(buf, "pwr=0") != nullptr, "diag: power field");
    check(std::strstr(buf, "dim=1") != nullptr, "diag: dim field");
    check(std::strstr(buf, "restores=") != nullptr, "diag: restore field");
    check(std::strstr(buf, "supzero=1") != nullptr, "diag: suppressed-zero field");
    check(std::strstr(buf, "range=1-1024") != nullptr, "diag: range field");
    check(std::strstr(buf, "curve=1") != nullptr, "diag: curve field");
    check(std::strstr(buf, "floor=655") != nullptr, "diag: floor field");

    // Truncation is always NUL-terminated and never overruns the buffer.
    char small[12];
    std::memset(small, 'X', sizeof small);
    const unsigned m = phx::backlight::formatDiag(d, small, sizeof small);
    check(m == sizeof small - 1, "diag: truncated length");
    check(small[sizeof small - 1] == '\0', "diag: truncated output is terminated");
    check(phx::backlight::formatDiag(d, nullptr, 10) == 0, "diag: null buffer");
    check(phx::backlight::formatDiag(d, small, 0) == 0, "diag: zero capacity");
}

// ---- perceptual Gamma-2.2 curve & inverse adoption -------------------------

static void testGamma22CurveAndInverse() {
    using phx::backlight::CurveMode;
    using phx::backlight::dutyFracToLevel;
    using phx::backlight::kDefaultMaxLevel;
    using phx::backlight::kDefaultMinDutyFrac;
    using phx::backlight::kDutyFracFull;
    using phx::backlight::kMaxAllowedDutyFrac;
    using phx::backlight::kMinAllowedDutyFrac;
    using phx::backlight::levelToDutyFrac;
    using phx::backlight::sanitizeMinDutyFrac;

    // 0 -> 0 strictly preserved (panel blank / sleep) for both curves.
    check(levelToDutyFrac(0, kDefaultMaxLevel, CurveMode::kGamma22) == 0u,
          "gamma22: level 0 maps strictly to 0 duty (sleep/blank preserved)");
    check(levelToDutyFrac(0, kDefaultMaxLevel, CurveMode::kLinear) == 0u,
          "linear: level 0 maps strictly to 0 duty (sleep/blank preserved)");
    check(dutyFracToLevel(0, kDefaultMaxLevel, CurveMode::kGamma22) == 0u,
          "gamma22: 0 duty inverse-maps strictly to level 0");
    check(dutyFracToLevel(0, kDefaultMaxLevel, CurveMode::kLinear) == 0u,
          "linear: 0 duty inverse-maps strictly to level 0");

    // Full scale endpoint exact.
    check(levelToDutyFrac(kDefaultMaxLevel, kDefaultMaxLevel, CurveMode::kGamma22) == kDutyFracFull,
          "gamma22: max level maps strictly to 0x10000");
    check(levelToDutyFrac(kDefaultMaxLevel + 500u, kDefaultMaxLevel, CurveMode::kGamma22) == kDutyFracFull,
          "gamma22: above-max clamps to 0x10000");
    check(levelToDutyFrac(kDefaultMaxLevel, kDefaultMaxLevel, CurveMode::kLinear) == kDutyFracFull,
          "linear: max level maps strictly to 0x10000");
    check(dutyFracToLevel(kDutyFracFull, kDefaultMaxLevel, CurveMode::kGamma22) == kDefaultMaxLevel,
          "gamma22: 0x10000 duty inverse-maps to max level");

    // Floor clamping safety bounds [0.5%, 5.0%].
    check(sanitizeMinDutyFrac(0u) == kMinAllowedDutyFrac, "floor: 0 clamps up to 0.5%");
    check(sanitizeMinDutyFrac(10000u) == kMaxAllowedDutyFrac, "floor: excessive floor clamps down to 5.0%");
    check(sanitizeMinDutyFrac(kDefaultMinDutyFrac) == kDefaultMinDutyFrac, "floor: default 1.0% preserved");

    // Level 1 honors anti-flicker minimum floor and stays strictly above 0.
    const uint32_t f1 = levelToDutyFrac(1, kDefaultMaxLevel, CurveMode::kGamma22, kDefaultMinDutyFrac);
    check(f1 >= kDefaultMinDutyFrac, "gamma22: level 1 >= anti-flicker floor (655 = 1.0%)");
    check(f1 < 0x1000u, "gamma22: level 1 stays gentle in dark room (<6.25% duty)");

    // Midpoint (50% slider = 512) matches ~22.5% optical duty (vs 50% linear).
    const uint32_t fMid = levelToDutyFrac(512, kDefaultMaxLevel, CurveMode::kGamma22, kDefaultMinDutyFrac);
    check(fMid >= 14500u && fMid <= 15000u, "gamma22: 50% slider maps to ~22.5% duty (~14776/65536)");
    check(levelToDutyFrac(512, kDefaultMaxLevel, CurveMode::kLinear) == 32768u,
          "linear: 50% slider maps to exact 50% duty (32768/65536)");

    // Exhaustive monotonicity, accuracy vs true u^2.2, and round-trip inverse across all 0..1024.
    uint32_t prevGamma = 0u;
    uint32_t prevLinear = 0u;
    double maxAbsErr = 0.0;
    for (uint32_t lvl = 1; lvl <= kDefaultMaxLevel; ++lvl) {
        const uint32_t fg = levelToDutyFrac(lvl, kDefaultMaxLevel, CurveMode::kGamma22, kDefaultMinDutyFrac);
        const uint32_t fl = levelToDutyFrac(lvl, kDefaultMaxLevel, CurveMode::kLinear, kDefaultMinDutyFrac);
        check(fg >= prevGamma, "gamma22: monotonically non-decreasing");
        check(fl >= prevLinear, "linear: monotonically non-decreasing");
        check(fg >= kDefaultMinDutyFrac && fg <= kDutyFracFull, "gamma22: bounded in [floor, full]");
        check(fl >= kDefaultMinDutyFrac && fl <= kDutyFracFull, "linear: bounded in [floor, full]");
        prevGamma = fg;
        prevLinear = fl;

        const double u = static_cast<double>(lvl) / static_cast<double>(kDefaultMaxLevel);
        const double fmin = static_cast<double>(kDefaultMinDutyFrac) / static_cast<double>(kDutyFracFull);
        const double expected = fmin + (1.0 - fmin) * std::pow(u, 2.2);
        const double actual = static_cast<double>(fg) / static_cast<double>(kDutyFracFull);
        const double err = std::fabs(actual - expected);
        if (err > maxAbsErr) maxAbsErr = err;

        // Round-trip inverse check for levels above the flat bottom quantisation region.
        const uint32_t inv = dutyFracToLevel(fg, kDefaultMaxLevel, CurveMode::kGamma22, kDefaultMinDutyFrac);
        check(inv >= 1u && inv <= kDefaultMaxLevel, "gamma22: inverse stays in [1, max]");
        if (lvl >= 32u) {
            const uint32_t diff = inv >= lvl ? (inv - lvl) : (lvl - inv);
            check(diff <= 1u, "gamma22: inverse round-trips within +/-1 LSB for lvl >= 32");
        }
    }
    check(maxAbsErr < 0.0005, "gamma22: max absolute error vs true u^2.2 is < 0.05%");

    // Inverse adoption sanity: 22.55% duty (14776) adopts back to 512 (50% slider).
    const uint32_t adoptedMid = dutyFracToLevel(fMid, kDefaultMaxLevel, CurveMode::kGamma22, kDefaultMinDutyFrac);
    check(adoptedMid == 512u, "gamma22: inverse adoption of midpoint duty returns exact 512");
}

// ---- phxfb.cpp wiring assertions ------------------------------------------

static std::string readSource() {
    std::ifstream in(PHX_BACKLIGHT_PHXFB_SOURCE, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "FAILED: cannot read %s\n", PHX_BACKLIGHT_PHXFB_SOURCE);
        std::abort();
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string bodyOf(const std::string &src, const std::string &signature) {
    const size_t at = src.find(signature);
    if (at == std::string::npos) return std::string();
    const size_t open = src.find('{', at);
    if (open == std::string::npos) return std::string();
    int depth = 0;
    for (size_t i = open; i < src.size(); ++i) {
        if (src[i] == '{') ++depth;
        else if (src[i] == '}') {
            --depth;
            if (depth == 0) return src.substr(open, i - open + 1);
        }
    }
    return std::string();
}

static size_t countOccurrences(const std::string &haystack, const std::string &needle) {
    size_t n = 0, at = 0;
    while ((at = haystack.find(needle, at)) != std::string::npos) { ++n; at += needle.size(); }
    return n;
}

// Remove comments while preserving string/char literals, so structural checks
// do not trip over prose (e.g. a comment naming EAGAIN or a brace in text).
static std::string stripComments(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    bool line = false, block = false, inStr = false, inChr = false, esc = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (line) {
            if (c == '\n') { line = false; out += c; }
            continue;
        }
        if (block) {
            if (c == '*' && i + 1 < s.size() && s[i + 1] == '/') { block = false; ++i; }
            continue;
        }
        if (inStr || inChr) {
            out += c;
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (inStr && c == '"') inStr = false;
            else if (inChr && c == '\'') inChr = false;
            continue;
        }
        if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') { line = true; ++i; continue; }
        if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') { block = true; ++i; continue; }
        if (c == '"') inStr = true;
        else if (c == '\'') inChr = true;
        out += c;
    }
    return out;
}

static void testWiringSource() {
    const std::string raw = readSource();
    const std::string src = stripComments(raw);

    // The old single-value, hardware-captured state is gone.
    check(src.find("fBlSaved") == std::string::npos, "wire: no fBlSaved capture remains");
    check(src.find("fBlDark") == std::string::npos, "wire: no fBlDark flag remains");

    // Exactly one PhxFBBacklightDiag publisher, and it never formats/publishes under the lock:
    // the snapshot is taken under fBlLock and the publication happens after the unlock.
    check(countOccurrences(src, "\"PhxFBBacklightDiag\"") == 1,
          "wire: exactly one PhxFBBacklightDiag property write");
    const std::string publisher = bodyOf(src, "void publishBacklightDiag(");
    check(!publisher.empty(), "wire: publishBacklightDiag body found");
    check(publisher.find("IOLockLock") == std::string::npos,
          "wire: PhxFBBacklightDiag is never published while taking the lock");
    check(publisher.find("\"PhxFBBacklightDiag\"") != std::string::npos,
          "wire: publishBacklightDiag owns the property write");

    // Every state-machine mutation is serialised by fBlLock.
    struct Site { const char *signature; const char *mutation; };
    const Site sites[] = {
        {"bool backlightSet(", "fBlPower.userSet("},
        {"bool backlightSet(", "fBlPower.transientSet("},
        {"uint32_t backlightRestoreUser(const char *why)", "fBlPower.restore("},
        {"void displayPower(bool on)", "fBlPower.power("},
        {"void backlightNotePresentedFrame(const char *why)", "fBlPower.firstFrameAfterWake("},
    };
    for (const Site &site : sites) {
        const std::string body = bodyOf(src, site.signature);
        check(!body.empty(), site.signature);
        check(body.find("IOLockLock(fBlLock)") != std::string::npos, "wire: mutation takes fBlLock");
        check(body.find(site.mutation) != std::string::npos, "wire: expected mutation present");
        check(body.find("snapshotBacklightLocked()") != std::string::npos,
              "wire: diagnostic snapshot taken under the lock");
        const size_t unlock = body.find("IOLockUnlock(fBlLock)");
        const size_t publish = body.find("publishBacklightDiag(");
        check(unlock != std::string::npos && publish != std::string::npos && unlock < publish,
              "wire: publish happens after the lock is dropped");
    }

    // Idle display sleep can arrive through IOService PM alone.
    const std::string pm = bodyOf(src, "IOReturn setPowerState(");
    const size_t lock = pm.find("IOLockLock(fZcLock)");
    const size_t power = pm.find("displayPower(ordinal != 0)");
    const size_t unlock = pm.find("IOLockUnlock(fZcLock)");
    check(lock < power && power < unlock && unlock != std::string::npos,
          "wire: setPowerState must drive display power under fZcLock");

    // Adoption at probe/attach also snapshots and publishes outside the lock.
    const std::string startBody = bodyOf(src, "bool PhxAMDFB::start(IOService *provider)");
    check(!startBody.empty(), "wire: start body found");
    check(startBody.find("fBlPower.adopt(") != std::string::npos, "wire: adoption wired into start");
    check(startBody.find("fBlPower.adopt(bl, blReadable, fBlBootLevel)") < startBody.find("phxBacklightCreate(this)"),
          "wire: apply boot target before parameter attachment");
    const auto save = bodyOf(src, "static void saveBootBrightness(");
    check(save.find("readBootBrightness(options) == initial") < save.find("setProperty(kBlVariable,"),
          "wire: respect a manual edit or removal");
    const auto shutdown = bodyOf(src, "void systemWillShutdown(");
    const size_t forward = shutdown.find("IOFramebuffer::systemWillShutdown(specifier)");
    check(countOccurrences(src, "saveBootBrightness(") == 2 && forward != std::string::npos &&
          shutdown.find("saveBootBrightness(") < forward,
          "wire: save only at shutdown and forward the notification");
    check(startBody.find("IOLockUnlock(fBlLock)") != std::string::npos, "wire: start unlocks the state");
    check(startBody.find("publishBacklightDiag(") != std::string::npos, "wire: start publishes the diagnostic");

    // Restore is wired into controller enable, mode-set and display rebind.
    check(countOccurrences(src, "backlightRestoreUser(") >= 4,
          "wire: restore called from enable/mode-set/rebind plus its definition");
    const std::string enable = bodyOf(src, "IOReturn enableController()");
    check(enable.find("backlightRestoreUser(") != std::string::npos, "wire: enableController restores");
    const std::string modeset = bodyOf(src, "IOReturn setDisplayModeLocked(");
    check(modeset.find("backlightRestoreUser(") != std::string::npos, "wire: mode-set restores");
    const std::string setDisplay = bodyOf(src, "bool setDisplay(IODisplay *display)");
    check(setDisplay.find("backlightRestoreUser(") != std::string::npos, "wire: display rebind restores");
    check(setDisplay.find("backlightRead(&fLevel)") == std::string::npos,
          "wire: display rebind never re-reads the PWM into the user parameter");

    // Transient fade classification, wake dark hold and all frame-path hooks.
    const std::string blSet = bodyOf(src, "bool backlightSet(");
    check(blSet.find("persistent ? fBlPower.userSet(level) : fBlPower.transientSet(level)") != std::string::npos,
          "wire: non-linear brightness is transient, linear channels are persistent");
    const std::string paramSet = bodyOf(src, "bool doIntegerSet(");
    check(paramSet.find("gIODisplayUsableLinearBrightnessKey") != std::string::npos,
          "wire: usable-linear brightness is a persistent channel");
    check(paramSet.find("backlightSet(value, isLinear, isLinear)") != std::string::npos,
          "wire: brightness parameter classification wired into backlightSet");
    const std::string displayPowerBody = bodyOf(src, "void displayPower(bool on)");
    check(displayPowerBody.find("fBlPower.wakePending()") != std::string::npos,
          "wire: displayPower mirrors wake hold");
    check(displayPowerBody.find("kBlWakeTimeoutMs") != std::string::npos,
          "wire: displayPower arms the bounded wake deadline");
    const std::string vbl = bodyOf(src, "static void vblFire(");
    check(vbl.find("maybeBacklightWakeTimeout()") != std::string::npos,
          "wire: VBL worker checks the wake timeout");
    const std::string note = bodyOf(src, "void backlightNotePresentedFrame(const char *why)");
    check(note.find("fBlPower.firstFrameAfterWake()") < note.find("publishBacklightDiag(") &&
          note.find("IOLockUnlock(fBlLock)") < note.find("publishBacklightDiag("),
          "wire: first wake frame restores and publishes outside fBlLock");
    check(countOccurrences(src, "backlightNotePresentedFrame(") >= 4,
          "wire: scaled, zero-copy and CPU-copy wake frame hooks present");
    const std::string scaled = bodyOf(src, "IOReturn zcHandOffScaledLocked(");
    check(scaled.find("backlightNotePresentedFrame(\"hidpi\")") != std::string::npos,
          "wire: scaled handoff confirms the first wake frame");
    const std::string flip = bodyOf(src, "IOReturn zcFlip(");
    check(flip.find("zcWaitCurrentLatched(50)") != std::string::npos &&
          flip.find("backlightNotePresentedFrame(\"zero-copy\")") != std::string::npos,
          "wire: zero-copy waits for its own latch before restoring backlight");
    const std::string platform = bodyOf(src, "IOReturn callPlatformFunction(");
    check(platform.find("PHX_FB_FN_WAKE_FRAME_PRESENTED") != std::string::npos &&
          platform.find("backlightNotePresentedFrame(\"cpu-copy\")") != std::string::npos,
          "wire: CPU copy path reports its fresh frame to the backlight hold");

    // XNU's sysctl_root() treats EAGAIN as "retry the handler"; no handler may return it.
    // Comments may name it (they document the rule); the compiled code must not.
    check(src.find("EAGAIN") == std::string::npos, "wire: no sysctl code returns/uses EAGAIN");
    check(src.find("return EBUSY") != std::string::npos, "wire: the 10-bit gate still refuses with EBUSY");

    // Perceptual Gamma-2.2 curve wiring in phxfb.cpp: sysctl opt-out, boot-arg rollback,
    // forward write and inverse read adoption.
    check(src.find("phxfb_bl_gamma") != std::string::npos, "wire: debug.phxfb_bl_gamma sysctl present");
    check(src.find("&sysctl__debug_phxfb_bl_gamma") != std::string::npos, "wire: phxfb_bl_gamma registered in kFbOids");
    check(src.find("\"-phxbllinear\"") != std::string::npos, "wire: -phxbllinear boot-arg rollback present");
    const std::string blRead = bodyOf(src, "bool backlightRead(uint32_t *level)");
    check(blRead.find("dutyFracToLevel(") != std::string::npos, "wire: backlightRead uses dutyFracToLevel()");
    const std::string blWrite = bodyOf(src, "bool backlightWrite(uint32_t level)");
    check(blWrite.find("levelToDutyFrac(") != std::string::npos, "wire: backlightWrite uses levelToDutyFrac()");
}

int main() {
    testAdoptionAndClamping();
    testBootBrightness();
    testUserSetSeparation();
    testTransientDimSleepWakeRestoresExactUnquantisedUserLevel();
    testSleepFadeNeverOverwritesUserTarget();
    testCancelledFadeRestoresWithoutPowerCycle();
    testLateBrightnessDuringIdleDisplaySleep();
    testWakeHoldAndTimeoutFallback();
    testRepeatedSleepWakeCycles();
    testZeroWhileAsleepNeverClobbers();
    testUserChangeWhileAsleepIsRememberedNotWritten();
    testModeSetAndRebindRestore();
    testPowerIdempotenceAndCounters();
    testDiagnosticFormatter();
    testGamma22CurveAndInverse();
    testWiringSource();
    std::printf("test_phx_backlight_power: %u checks passed\n", gChecks);
    return 0;
}
