# Item 252 — Read-only ThinkBook EC fan RPM in `SMCPhxSensor.kext` (`FNum`/`F0Ac`/`F1Ac`)

Status: **offline implementation, offline kext build, host tests and staging bundle only**
(no live kext/EFI/AuxKC/NVRAM/EC mutation; no hardware acceptance claim).

## Stage 1 — live ACPI audit (read-only)

The live ACPI tables were read without root through the read-only `AppleACPIPlatformExpert`
`"ACPI Tables"` IORegistry property and compared with the decompiled reference set. Only the expected OpenCore deltas differ (`DSDT` checksum + `_PTS(5)` `PWDE` patch;
`SSDT-1` checksum + `DINI -> XINI`; locally loaded `SSDT-DYTC-50W`). Findings:

* `\_TZ.VFAN._FST` is a **static placeholder** driven by `\_SB.FANL` (0/1 → 0, 2 → 2500, 3 → 3500,
  4 → 4500 RPM); it reads no EC register and is **not used**.
* `VPC0` has no fan-RPM getter; `DYTC`/`ALIB` remain owned by `PhxCPPC.kext`.
* Real fan speeds are `EC0.FA1S` and `EC0.FA2S`, 8-bit fields in EC0's SystemMemory OperationRegion
  `CCMM` (`0xFC7E0400`) at offsets `0x104` / `0x12B`, in units of 100 RPM. The OEM WMI device
  `\_SB.GZFD` exposes them through the read-only `WMAE` getter branch:
  `Arg1 = 0x11`, `Arg2 = {TYP0 = 1|2, 0, FEA0 = 0x03, DEV0 = 0x04}` → `FAxS * 100` RPM.
  That branch only reads the two fields; it performs no EC writes and never calls the mutating
  `ERCD`/`ERWT`/`ERRD`/`EIDW` mailbox paths.
* No companion SSDT is required.
* `DSDT` `EIDR`/`EIDW`/`FANG`/`FANW` (EC mailbox writes) and raw `0x62`/`0x66` I/O are rejected.

## Stage 2 — implementation (`SMCPhxSensor.kext 1.2.0`, fixed in 1.2.1)

* Dedicated `IOWorkLoop` + `IOTimerEventSource` polls `\_SB.GZFD.WMAE` every 2000 ms; no ACPI call
  runs inside an AppleSMC key-read callback (`readAccess()` only copies atomics / encodes `fpe2`).
* `FNum` (`ui8 `) is 0 until a valid sample (fail closed when `GZFD`/`WMAE` is absent), 1 for
  `FA1S`, and 2 when `FA2S` is also valid. In 1.2.1 the fan count follows channel validity only
  (not `rpm > 0`), so two installed fans stopped at `0 RPM` still report `FNum = 2` and a readable
  `F1Ac = 0x0000`; `FAxS = 0xFF` (`25500`) is rejected as the absent sentinel. VirtualSMC's Generic provider ships
  `FNum = 0` ("Total fan number, this should be put to a plugin"); `VirtualSMCKeystore::loadPlugin()`
  permits this one-time core-key override, so there is no conflict.
* `F0Ac` / `F1Ac` (`fpe2`, big-endian `rpm << 2`) sanitize `WMAE` results: reject
  `0xFF00`/`0xFFFF`/`0xFFFFFFFF` sentinels, clamp to `[0, 10000]` RPM.
* `F0ID` / `F1ID` (`{fds`, 16 bytes) carry space-padded `CPU Fan` / `System Fan` descriptors;
  `F0Md` / `F1Md` (`ui8 `) are static `0` (automatic); `F0Mn`/`F0Mx`/`F0Sf`/`F0Tg` (and `F1*`)
  are static `0` because the EC exposes no limits (nothing is fabricated).
* All fan keys are read-only (`SMC_KEY_ATTRIBUTE_READ` only, never `WRITE`); there is no fan-control
  path. All 11 existing CPU/GPU keys are preserved untouched.
* `OSBundleLibraries` adds `com.apple.iokit.IOACPIFamily`; strict 0-`wrmsr` and single
  `configWrite32` (SMN index latch) contracts are unchanged.
* Read-only sysctls: `debug.phx_smc_fan_count`, `debug.phx_smc_fan0_rpm`,
  `debug.phx_smc_fan1_rpm`, `debug.phx_smc_fan_samples`, `debug.phx_smc_fan_errors`.

## Verification (offline)

* `test_smcphx` (ASan/UBSan): fan `fpe2`/`{fds`/WMAE request helpers, sentinel/clamp rules and
  26-key ascending order.
* `tests/test_smcphx_fan.py`: Stats v3.1.5 fan key schema, encoding parity, fail-closed behavior,
  strict read-only source contract and 0-`wrmsr` disassembly.
* `src/smcphx/build.sh` under `nice -n 15`: `codesign --verify --deep --strict` PASS, 0 `wrmsr`,
  max frame 120 B.
* Full `tools/nullarc_offline_ci.py` and `.github/scripts/privacy_audit.py` (0 violations).
* Staging bundle: `/Users/Shared/nullarc-fan-stage-20261222/` (`ACPI-FAN-AUDIT.md`,
  `SMCPhxSensor.kext 1.2.0`, `install-fan-stage.sh`, `rollback-fan-stage.sh`, `MANIFEST.txt`).
  Both scripts `--dry-run` rc=0; zero live mutations.

## Wave 14C Fix #2 (`SMCPhxSensor.kext 1.2.1`)

Live Wave 14B S2B acceptance found two real-hardware defects in 1.2.0; both are fixed offline in 1.2.1:

* **`PCPG`/`PG0R` truncated to 2 bytes** — 1.2.0 used `VirtualSMCAPI::valueWithFp(0, SmcKeyTypeFloat, ...)`,
  which encodes a 2-byte `fp`/`sp` payload and advertised `dataSize=2`, so AppleSMC returned only the
  lower 2 bytes of the little-endian float32. 1.2.1 registers both keys with
  `VirtualSMCAPI::valueWithFlt(0.0f, ...)` (`encodeFlt()` is `uint32_t`; `valueWithData` gets size `4`,
  type `SmcKeyTypeFloat`, attrs `READ`). Disassembly of the 1.2.1 image confirms `%esi = 4` and type
  `0x20746c66` (`flt `) for both keys. Golden vectors: `6236 mW -> 50 8d c7 40`,
  `10925 mW -> cd cc 2e 41`, `0 mW -> 00 00 00 00`.
* **`FNum` dropped to 1 at 0 RPM** — `sampleFans()` required `fan1.rpm > 0` to count fan 2, so when both
  fans stopped at idle `FNum` became 1 and `F1Ac` returned `SmcNotFound`. `computeFanTopology()` now
  derives the count from channel validity only: both channels valid -> `count = 2`, `FNum = 2`,
  `F0Ac`/`F1Ac` readable at `0 RPM`; single-fan (fan 2 `0xFF` sentinel / ACPI error) -> `count = 1`;
  absent `GZFD`/`WMAE` -> fail-closed `count = 0`. All `F0*`/`F1*` keys stay registered unconditionally,
  so a cool boot at `0 RPM` still publishes both fans. `F0Mn`/`F0Mx`/`F1Mn`/`F1Mx` remain truthful `0`.

Offline verification: `test_smcphx` (ASan/UBSan) and `tests/test_smcphx_fan.py` cover the 4-byte `flt `
metadata/vectors, all 9 untouched CPU/GPU keys, and the five fan-topology cases; full offline CI and
privacy audit pass; staged kext at `/Users/Shared/nullarc-smcphx-1.2.1-stage-20261222/`.

## 21J2 update (`SMCPhxSensor.kext 1.3.0`) — ITE IT5571 tachometer fallback

Live Arch Linux probe on the ThinkBook 16 G5+ APO (`21J2`) showed that `\_SB.GZFD` exists but
`WMAE` is absent, so the 1.2.x fan path stayed fail-closed there. EC RAM 0x06/0xFE were constant
(41/0) while both fans spun; the ITE IT5571 internal tachometer at Super I/O `0x4E/0x4F` is the
real source (chip ID `0x5571`, I2EC window via SIO `0x2E/0x2F`, Fan1 at XRAM `0x181E/0x181F`,
Fan2 at `0x1820/0x1821`, `RPM = 2156250 / count`; count `0`/`0xFFFF` means stopped).

* `1.3.0` keeps `GZFD.WMAE` as the first backend for G6+ AHP compatibility. When WMAE fails, it
  probes the ITE chip ID (must equal `0x5571`) and reads the two tach channels with a stable
  high-byte double-read retry (5 attempts); the other path is never written.
* Only Super I/O index/data ports `0x4E/0x4F` are touched. Writes select the SIO/I2EC address
  registers (`0x2E/0x2F`, `0x10/0x11/0x12`); no PWM, control, tachometer or EC (`0x62/0x66`)
  register is written. The strict 0-`wrmsr`, single `configWrite32` (SMN index latch) contracts
  are unchanged.
* Count decode: `0` and `0xFFFF` → valid 0 RPM (stopped); other counts divide `2156250` and clamp
  at `10000` RPM. Both valid channels → `FNum=2` even at 0 RPM (same topology rule as 1.2.1).
  A failed channel is invalid (fail closed) instead of fabricated.
* New read-only sysctls: `debug.phx_smc_fan_source` (0 none / 1 WMAE / 2 ITE),
  `debug.phx_smc_ite_chip_id`, `debug.phx_smc_fan0_count`, `debug.phx_smc_fan1_count`.
* Golden decode vectors from the 2026-12-26 Live capture: `0x03A8 (936) → 2303 RPM`,
  `0x058E (1422) → 1516 RPM`, `0x028E (654) → 3297 RPM`. Offline tests cover constants, decode,
  chip-ID-before-tach ordering, read-only SIO port restriction and fallback order.
* Built kext 1.3.0 disassembly contains `inb/outb` only on ports `$0x4e`/`$0x4f`; no `wrmsr`.
  Ready for real-device verification after rebuilding the EFI/kext; live system was not modified
  by the offline build.
