# NR neighbor measurements over RLS

Use this optional profile to see how a connected UE reports neighbors and how a serving gNB learns their cell identities. A measurement object specifies an SSB frequency. The UE must also receive a signal and system information from a running `nr-gnb` on its `gnbSearchList`.

## Try it locally

Build matching `nr-gnb`, `nr-ue` and `nr-cli` executables. Start with a working UE and serving gNB, for example `config/open5gs-ue.yaml` and `config/open5gs-gnb.yaml` with your own provisioned test subscriber and AMF. Keep the serving gNB's `linkIp` at `127.0.0.1`. Add these fields to the serving gNB:

```yaml
rlsPci: 0
rlsSsbArfcn: 631680
rlsPositionX: 50
rlsMeasArfcn: [631680, 632640, 634560]
rlsA4ThresholdDbm: -100
rlsA4HysteresisHalfDb: 2
rlsA4TimeToTriggerMs: 160
rlsMeasTimeoutMs: 2000
```

Replace the UE's `gnbSearchList` with:

```yaml
gnbSearchList:
  - 127.0.0.1
  - 127.0.0.10
  - 127.0.0.11
```

Start the serving gNB and UE. Use the serving node name from `build/nr-cli --dump`:

```sh
build/nr-cli UERANSIM-gnb-999-70-1 --exec meas-reports
build/nr-cli UERANSIM-gnb-999-70-1 --exec neighbors
```

With one connected UE, expect `configured_ues: 1` after it acknowledges the measurement configuration. Both lists should be empty. Next start a second gNB in a separate terminal:

```sh
build/nr-gnb -c config/measurement-neighbor.yaml
```

This example cell has no AMF and stays barred for access. Its RLS signal, MIB and SIB1 are still available to the connected UE. Run both queries again. Expect an A4 report for PCI 33 on ARFCN 632640, then a `reportCGI` result for that PCI with PLMN `001/01`, NCI `0x123456789` and TAC 42. `neighbors` shows the identity after the second report. The NCI is printed in decimal.

For a second neighbor, copy the example and change all three loopback addresses to `127.0.0.11`, NCI to `0x123456799` and `rlsSsbArfcn` to `634560`. Start the copy. The same PCI can be resolved independently on each frequency. For a negative control, start a fresh run with the neighbor at `rlsPositionX: 110`; it should produce no A4 report with the example settings.

## Configuration and behavior

- Omitting all `rls*` fields keeps the original RLS heartbeat format. Participating cells set `rlsPci` (0–1007), `rlsSsbArfcn` (0–3279165) and `rlsPositionX` (−100000 to 100000). RLS uses simulated distance as a power proxy. At X=83 with the UE at the origin the sample is −83 dBm, reported as SS-RSRP range 74. The optional heartbeat ACK trailer is the four-byte marker `SSB` + version 1, a two-byte PCI and a four-byte ARFCN, in network order. The UE keeps the power sample when it encounters an unknown trailer version and discards malformed v1 ACKs.
- Only a gNB with `rlsMeasArfcn` requests measurements. A single integer or a list of 1–8 distinct NR-ARFCNs selects the objects. The simulated profile uses 30 kHz SSB spacing below ARFCN 2016667 and 120 kHz from that point, filter coefficient fc0 and an A4 event with zero offsets. It does not validate band-specific SSB rasters. The defaults are −110 dBm, zero hysteresis, zero time to trigger and a 2000 ms transaction timeout.
- `rlsA4ThresholdDbm` accepts −156 to −30. `rlsA4HysteresisHalfDb` accepts 0–30 in 0.5 dB steps. Entry requires power strictly above threshold plus hysteresis. Exit requires power strictly below threshold minus hysteresis. `rlsA4TimeToTriggerMs` is one of 0, 40, 64, 80, 100, 128, 160, 256, 320, 480, 512, 640, 1024, 1280, 2560 or 5120. `rlsMeasTimeoutMs` is 100–10000 ms.
- The UE excludes the serving cell, duplicate serving identities, ambiguous PCIs on the same frequency, legacy ACKs and stale observations. It requires a heartbeat ACK within two seconds and SIB1 within five seconds. On entry it reports the eight strongest triggered cells at most. Weaker cells can remain undiscovered when a frequency is crowded. Release or radio link failure clears the UE's measurement configuration and trigger state.
- The gNB allows three attempts for the initial configuration and each CGI target. After a CGI timeout the target goes to the back of the queue. The UE requests an RLS delivery ACK for an A4 report. If the ACK is missing, it can retry once using fresh observations. Losing only the ACK can lead to a duplicate report.
- The UE supplies PLMN, 36-bit NCI and TAC from SIB1. When a new PCI appears, the gNB checks it immediately and groups repeat requests for other recently confirmed PCIs into a single recheck ten seconds after confirmation. This still catches PCI reuse when a new cell appears at the same time. The gNB drops queued targets missing from the latest report. If the report contains no new PCI, the gNB checks all listed PCIs again immediately.
- `meas-reports` returns the last eight accepted UL-DCCH messages, with local UE ID, measurement ID, receipt time and UPER bytes. For one-based object `i`, A4 uses ID `2i−1` and CGI uses `2i`. `neighbors` retains the last 32 distinct CGI-confirmed identities, keyed by PLMN and NCI. Observations from different UEs refresh the same entry. Both views are read-only, can outlive a signal and clear on gNB restart.

This is a simulation of RRC reporting. It does not implement physical scans, measurement gaps, RSRQ/SINR, handover decisions, Xn setup or persistent neighbor management.
