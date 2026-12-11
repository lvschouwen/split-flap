#pragma once
// FollowerBus.h — the follower's I2C unit bus (#298): trimmed port of v1's
// ServiceFlapFunctions.ino + ServiceFirmwareFunctions.ino onto the v2
// UnitFacts model. The superloop (loop() in main.cpp) is the ONLY caller —
// async web handlers never touch Wire.
//
// Twiboot quirks honored (v1 #88): the boot probe waits out the 1500 ms
// twiboot window (main.cpp), and busProbeInhibitedUntilMs() arms after a
// reboot-to-bootloader op — every loop-drained probe waits it out. The
// reflash job's internal probes are the documented exception (#205
// semantics: pinned units are immediately flashed + exited).

#include <Arduino.h>

#include "FollowerConfig.h"  // UNITS_AMOUNT
#include "FollowerOps.h"
#include "UnitHealth.h"
#include "UnitProtocolHelpers.h"  // UnitSelfTestReading
#include "BootDump.h"            // #522 boot-section dump slot + CRC + JSON
#include "BootUpdatePlan.h"      // #499 decision logic (includes BootUpdateReport)

// Per-slot facts (probe + health poll truth) and the derived row width.
extern UnitFacts unitFacts[UNITS_AMOUNT];
extern int displayWidth;
extern int detectedUnitCount;
extern ReflashProgress reflashProgress;

void busInit();

// Full bus scan: state, version (vs the bundled rev), offset, odometer per
// slot; recomputes displayWidth. Blocking (~2 ms/unit) — loop() only.
void busProbe();
// Same probe without the scan log lines — the #488 empty-row recovery
// re-probes every backoff step and must not flood the ring.
void busProbeQuiet(bool quiet);

// CMD_GET_STATUS + odometer refresh for every sketch-mode unit, plus a
// heartbeat-freshness stamp per slot (#310). loop() only.
void busPollHealth();

// Reads one unit's health block (status + odometer + vitals) into unitFacts[i];
// returns whether CMD_GET_STATUS succeeded — the heartbeat liveness signal
// (#310). loop() only.
bool busPollHealthOne(int i);

// One opportunistic heartbeat read per HEARTBEAT_TICK_MS (#310): round-robins
// one unit, updates its miss counter / stale flag. Self-throttling; skipped in
// a twiboot window or during a reflash. Called every loop() pass.
void followerHeartbeatTick();

// Staggered batched boot-home (#309): homes the unhomed sketch units in
// bounded batches with a rail-settle between them. setup() only (blocking).
void followerBootHome();

// How many renders have settled since boot (#640): bumped once the row has
// stopped and every drivable unit's health — its drum letter included — was
// read again, so a unit facts document built after it shows what the row
// shows. Wraps; compare for change only.
uint32_t busRendersSettled();

// True while any drivable unit of the row reports moving — and, without
// touching the bus, while the probe-inhibit is armed or a reflash streams.
// One I2C read per unit — loop() only, and not in rescue mode (no bus there).
bool busRowMoving();

// Renders one pre-positioned segment verbatim: pad/truncate to the probed
// width, write per-unit letter indexes, wait, verify + resend (v1 #106).
// Blocking for the whole flap time — loop() only.
void busShowSegment(const String& segment, int webSpeed);
// #689: would rendering `segment` command what the units already show? True
// only after a render whose every write landed and read back, with no unit
// job or re-show since (FollowerPolicy.h followerFrameUnchanged), and every
// drivable unit reading back its letter now. A few I2C reads, no motion.
bool busShowsFrame(const String& segment);
// #689: do the units show the last frame rendered? (busShowsFrame on it;
// false when there is none.)
bool busUnitsShowLastFrame();
// A unit job is about to run: a drum may move, so the last render no longer
// speaks for what the row shows.
void busFrameUnsure();

// Probe-inhibit deadline (v1 #88): armed by the reboot-to-bootloader op so
// runtime probes never hit the twiboot window and pin it alive.
uint32_t busProbeInhibitedUntilMs();
void busArmProbeInhibit(uint32_t untilMs);

// Diagnostics counters for the master's Status (#306): sketch-protocol read
// transactions + failures since boot, and the since-boot minimum free heap.
// followerDiagTick() folds the current heap into the min each loop pass.
uint32_t followerBusTxCount();
uint32_t followerBusErrCount();
uint32_t followerMinHeap();
// Row-wide I2C bus-death detector + recovery counters (#488), fed by the
// heartbeat and acted on from followerHeartbeatTick(). Read-only view.
struct BusRecoveryState;
const BusRecoveryState& followerBusRecovery();
void followerDiagTick();

// Short single-unit ops (loop() executes the staged {"seq":N} op).
int busWriteOffset(uint8_t i2cAddress, int16_t value);
int busJog(uint8_t i2cAddress, int steps);
int busHome(uint8_t i2cAddress);
int busIdentify(uint8_t i2cAddress);
int busResetOdometer(uint8_t i2cAddress);
// Persists the unit's UNIT_GATE_* byte and verifies it via GET_LIFETIME
// (#409) — UNIT_BUS_GATES_UNVERIFIED / _MISMATCH when it did not land.
int busSetGates(uint8_t i2cAddress, uint8_t gates);
int busRebootToBootloader(uint8_t i2cAddress);
// Stores a bus address in the unit, or clears the stored one (back to its
// switches). The unit restarts through its bootloader either way: the caller
// arms the probe-inhibit and judges the outcome by a rescan.
int busSetAddress(uint8_t i2cAddress, uint8_t newAddress);
int busClearAddress(uint8_t i2cAddress);
// Every unit finds home again: a full row of '-', two seconds, a full row of
// '.' (the way round takes each drum past its home position), then the text
// the row was showing. Blocking for three renders — loop() only.
void busHomeAll();
// Shows the row's present frame again on the next loop pass: after a job that
// left a drum at home (#575). The show waits for the row to stand still.
void busReshowLastFrame();
// A fresh status read of one unit. False when no checked reply came.
bool busReadStatus(uint8_t i2cAddress, UnitStatus& out);
// Every drivable unit's own word on its home (HomeWait.h), for the job that
// sent the whole row home.
MaintGrade busGradeHomeAll();
int busStartSelfTest(uint8_t i2cAddress);
bool busReadSelfTest(uint8_t i2cAddress, UnitSelfTestReading& out);

// In-system twiboot update primitives (#499).
bool busReadBootInfo(uint8_t i2cAddress, BootUpdateReport& out);
int busBootUpdate(uint8_t i2cAddress, uint8_t stage);
void busRunBootUpdate(uint32_t seq, uint8_t addr, MaintResult& result);
// A unit sent into twiboot: stop serving its offset/status/odometer until the
// next probe finds it back in its sketch.
void busInvalidateUnitReads(uint8_t i2cAddress);
// The reflash progress of the last job, graded for the op-result contract.
MaintGrade busLastReflashGrade();

// Boot-section dump (#522): reads the unit's twiboot image over I2C.
// The unit passes through its bootloader and restarts; nothing is written.
// Fills `slot` with the outcome and `outBytes` with the raw 1 KB section
// when the read succeeds.
void busRunBootDump(uint32_t seq, uint8_t addr,
                    BootDumpSlot& slot, uint8_t* outBytes);

// The full bundled-hex reflash job (each unit into its bootloader for its
// own flash, throttled PROGMEM flash, batch settle). Blocking for many seconds —
// loop() only; progress lands in reflashProgress.
// onlyAddr 0 = every unit that needs it; otherwise exactly that unit (#513).
// force: reflash `onlyAddr` even when it reports the bundled rev; ignored
// without an address.
void busRunReflashJob(uint8_t onlyAddr = 0, bool force = false);
// Boot pass: update the boot section of every unit that is on the bundled
// firmware and reports another image than the current one.
void busAutoUpdateBootSections();

// Boot-time provisioning/auto-update (v1 semantics): flash every unit the
// probe found sitting in twiboot; push provably-outdated sketch units
// through the same path.
void busAutoInstallBootloaderUnits();
void busAutoUpdateOutdatedUnits();
