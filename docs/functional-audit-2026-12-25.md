# RV3032-C7 functional bug audit

2026-12-25 · [`main` at `d414842e5bf1`](https://github.com/janhavelka/RV3032-C7/commit/d414842e5bf1c157e1c340c4371c60f7c9c4fa11)

**1 confirmed functional bug.**

> **Reviewed 2026-12-27 · retain #1 at medium severity.**
> A separate host probe reproduced the stale ESYN write for CLKDE, edge and
> debounce, including a request that leaves CLKDE unchanged. Rejecting writes
> while armed would change behavior expected by the native and HIL tests.
> [Individual verdicts, reproduction and regression coverage](https://github.com/janhavelka/RV3032-C7/blob/main/test/audit-coverage.md)

## Scope and evidence

Calendar and alarm encoding, cooperative calendar and configuration state machines, mixed Control/Status register operations, timestamp capture/reset, backup and generic persistence admission and cleanup.

Reviewed API contracts, register masks, fake chip behavior, and Application Manual Rev. 1.3 sections 3.12 and 4.21.3. A focused C++17 probe using the existing FakeRv3032 ran the public CLKDE setter with one callback per poll and simulated the specified ESYN hardware self-clear between the read and write. The operation returned OK and register 0x15 ended at 0x81, where 0x80 was expected. Hardware timing was not measured. The native Unity suite passed 142 cases and the fake ESP-IDF suite passed 14 using MinGW GCC in C++17 mode. The first build produced inconsistent build times in the help transcript. The rerun used the revision timestamp for SOURCE_DATE_EPOCH across translation units and the fake IDF include path.

[`src/RV3032.cpp:423-717`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L423-L717) · [`src/RV3032.cpp:1093-1270`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L1093-L1270) · [`src/RV3032.cpp:1634-1774`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L1634-L1774) · [`src/RV3032.cpp:2818-3016`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L2818-L3016) · [`src/RV3032.cpp:3982-4224`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L3982-L4224) · [`src/RV3032.cpp:5759-5960`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L5759-L5960) · [`docs/DEVICE_REFERENCE.md:50-96`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/docs/DEVICE_REFERENCE.md#L50-L96)

## 1. Unrelated EVI configuration can re-arm one-shot clock synchronization

**Medium severity.** An event between the read and write can turn an unrelated update into a second synchronization request. The test established the register write. Its effect on the clock requires another qualifying event.

[`src/RV3032.cpp:1107-1167`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L1107-L1167) · [`src/RV3032.cpp:1168-1180`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L1168-L1180) · [`src/RV3032.cpp:3982-4004`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L3982-L4004) · [`src/RV3032.cpp:4071-4075`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/src/RV3032.cpp#L4071-L4075) · [`include/RV3032/CommandTable.h:411-418`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/include/RV3032/CommandTable.h#L411-L418) · [`docs/DEVICE_REFERENCE.md:50-76`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/docs/DEVICE_REFERENCE.md#L50-L76) · [`docs/reference-pdfs/RV-3032-C7_App-Manual.pdf`](https://github.com/janhavelka/RV3032-C7/blob/d414842e5bf1c157e1c340c4371c60f7c9c4fa11/docs/reference-pdfs/RV-3032-C7_App-Manual.pdf)

**Reproduction** Arm ESYN with EIE disabled and call setClkoutStopDelayEnabled(true). Poll once to read EVI Control with ESYN=1 and CLKDE=0. Allow an external event to consume the armed synchronization and automatically clear ESYN. Poll again to perform the write. The same stale-bit preservation occurs in the edge and debounce setters.

**Observed behavior** The generic read-modify-write preserves the sampled ESYN=1 along with unrelated configuration. The write sets CLKDE as requested but also re-arms a synchronization that the chip already consumed. According to the manual, a subsequent qualifying event can reset the prescalers and hundredths again. The test stopped at the register write. EIE=0 suppresses interrupt signaling while event detection remains active, so the existing interrupt guard does not prevent this behavior.

**Recommended fix** Handle ESYN as a one-shot command in all EVI Control mutations. For setters that do not explicitly arm it, reject reconfiguration while ESYN is observed armed and require the caller to quiesce or explicitly disarm synchronization before changing the other fields. Preserve an observed cleared ESYN and exclude it from stale configuration replay.

**Regression test** Start with EVI Control 0x01, EIE=0 and CLKDE disabled. Admit the CLKDE setter and poll with a budget of one. Inject the hardware ESYN clear before another poll and verify that no write re-arms ESYN. Repeat for edge and debounce setters. Verify ordinary changes with ESYN cleared still succeed and explicit synchronization arm/disarm remains functional.
