# Handoff: valves sticking to weaker hubs

Branch `fix/remove-prev-hub-stickiness`, off `master` @ `43f2829` (the build in production).
Delete this file before merging.

## Problem

Since `43f2829` ("Choose hub on both link directions; only accept NACK from own hub"), some valves stay
paired with what look like weaker hubs. It happened occasionally before that commit; it is worse now.

## Cause

`43f2829` added a preference for the previously paired hub (`prevHub`, `ROAM_MARGIN_DB = 3`) in
`main/net/esp-now.cpp`. `unpair()` recorded the current hub as `prevHub`, and `pair_with_hub()` then kept
that hub unless another scored at least 3 dB better. Nobody asked for this: it was added during the
two-way scoring work, and the only reasons recorded are code comments about "spurious disconnects" and
"flapping". It works against the reasons a valve re-pairs:

- **A failed send to the hub** (`data_send_callback` → `unpair()`). That is evidence the hub is a poor
  choice, but the valve was pulled back to it.
- **A NACK from the hub.** This covers a manual MQTT delete, and the hubs' own MQTT rule that unpairs a
  device when another hub hears it better (`enumerateDevices` in now-hub). Since now-hub `fe5f200`, a
  hub that NACKed a device drops its record when it hears the device's scan JOIN, and joins the scan
  again. So the valve rejoined the hub that had just kicked it off.
- Scores are averaged over only about 2 PACKs per hub, so a 3 dB margin is within noise. The previous
  hub nearly always won.

Ruled out: hubs on old firmware (old-style PACKs are scored optimistically). All hubs run now-hub
`fe5f200` (PACK v1).

## Change on this branch

`main/net/esp-now.cpp` only. `prevHub`, `ROAM_MARGIN_DB`, the "Staying with previous hub" override and
the `(previous)` debug tag are removed. The valve now always pairs with the hub that scores best. What
`43f2829` added otherwise is kept: the two-way min(down, up) score, home-channel-only sampling, the
second sample, waiting for loser NACKs to send, and honouring a NACK only from our own hub.

Removing an `RTC_DATA_ATTR` variable changes the RTC data layout. That is fine across OTA: the
bootloader reloads RTC data on any boot except a wake from deep sleep.

## Not done yet

1. **Not compiled.** The laptop has ESP-IDF 5.5.1 only, while `dependencies.lock` pins 5.5.6. It also
   lacks `../components` (`MatAtBread/FreeHouse-components`, needed by `EXTRA_COMPONENT_DIRS`). Build the
   `TRV1` preset (`build-TRV1`) on the machine that has both.
2. Flash or OTA the valves that stick, then check which hub they settle on, using the hub web UI rssi
   column and MQTT.
3. Optional, for later: field diagnostics without serial access. Keep a small ring buffer of pairing
   events in `RTC_DATA_ATTR` memory: the candidate hubs (down, up, samples, score) and the reason for
   each unpair (NACK, send failure, power off). That memory survives deep sleep and does not wear
   flash. Attach the buffer as a field in the normal ESP-NOW state JSON after the next successful
   pairing. No WiFi attach is needed and pairing timing does not change. The buffer is lost on a
   power-on reset.

## Other notes

- The laptop has a local-only, unpushed branch `wip/pcbrev-pre-sync`. It holds older uncommitted
  PcbRev-detection work based on `1020ef4`, 129 commits behind master. It is unrelated to this fix and
  needs reapplying by hand if wanted, because `main.cpp` and `trv-state.cpp` changed a lot upstream.
- The laptop's `now-hub` checkout is 9 commits behind origin. It was fetched but not updated.
