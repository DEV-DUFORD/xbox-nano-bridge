# Bonded controller reconnection

## Decision

Use Zephyr's software Link Layer and direct reconnects as the default in
`build.sh`. Keep Nordic's SoftDevice Controller (SDC) and its Filter Accept
List (FAL) experiment available for comparison. This is a pragmatic choice,
not a demonstrated fix or a controlled proof that one stack is better.
The SDK marks `BT_LL_SW_SPLIT` experimental.

The [Bluepad32 BLE implementation](https://github.com/ricardoquesada/bluepad32/blob/d49ff7afb30ea29317d913b1fdea4434515cfe6e/src/components/bluepad32/bt/uni_bt_le.c)
uses BTstack, not Zephyr. The useful lessons were to trust saved keys, bound
setup time, distinguish missing keys from generic failures, and resume scanning
after HID setup. Passive scanning did not transfer well to this bridge.
The direct path stops active scanning before initiation. An advertisement
containing the HID service is not proof of lost keys. The bridge keeps its
per-peer, bounded inactive-host recovery rather than clearing all bonds.

## Reliability run

Hardware: nice!nano v2 with nice!view, nRF Connect SDK 3.4.2, Xbox Nano
(`0B4F`) and One S (`0B20`) already connected. A bonded Series (`0B13`)
joined as player 3. A second, receive-only board counted Series advertising
events and connection requests on channels 37–39. It could miss packets
and did not identify the initiator or follow established connections.

Use normal power-on, not Pair. Keep the other two players connected and
the Series in the same position. Wait five seconds after the slot clears
or the controller goes off. Allow ten seconds for a connection, move a
stick, and verify live HID input rather than just a connected indicator.
Four sets of five followed an exploratory 5/6 run, which is **not** included.

| Attempts | Results in order (S = live input, M = miss) | Successes |
| --- | --- | ---: |
| 1–5 | S S S S S | 5 |
| 6–10 | S S S S M | 4 |
| 11–15 | M S S M S | 3 |
| 16–20 | M S S S M | 3 |

**15/20 (75%)** on the instrumented Zephyr build. Median time from the
bridge's first Series advertisement report to first live HID input was
1.77 s (1.61–2.03 s) on successes. This excludes time before detection
and is not input latency. All successful links settled at 7.5 ms with zero
peripheral latency. Neither existing player disconnected; both produced
new input at the end. This was not a four-player test or a release-binary
benchmark. The test image logged extra events and suppressed automatic
bond removal even for a missing key. No missing-key event occurred.

| Attempt | Evidence |
| --- | --- |
| 10, 11, 20 | Connectable advertisement received, then a three-second create timeout (`0x02` after cancellation). On 20 the observer also saw a connection request; its sender was unknown. |
| 14 | Initial link failed (`0x3e`) before successful encryption. The accompanying security error was not evidence of a stale bond. |
| 16 | Neither receiver reported a Series advertisement. This does not prove that none was sent. |

## Other experiments and limits

- With SDC and the same two established peers, a direct/FAL/FAL/direct
  comparison (three power-ons per block) yielded 1/6 direct and 2/6 FAL.
  The direct scanner saw all six attempts. A later saved-only block with
  ordinary scanning confirmed off produced 0/3 versus 2/3 direct. Earlier
  promising short runs did not repeat reliably.
- Re-arming FAL when Zephyr recycles a failed link rescued some `0x3e`
  failures. Passive scanning, increasing transmit power, manual initiator
  restarts, USB extension, and longer waits did not establish a reliable
  fix. The bridge's external low-frequency crystal was running. Forcing
  slower gameplay intervals was not an acceptable trade-off.
- With the bridge unplugged, requests addressed to the Series were
  observed on two of three power-ons, then one of three in a different
  location. Other hosts may compete, but that does not explain every
  failure. Disabling the test computer's Bluetooth did not eliminate misses.
- The SDC comparison uses different scan and initiator windows to avoid
  [Nordic DRGN-30633](https://github.com/nrfconnect/sdk-nrf/blob/2afeec80350b7c90b99abee0e3b1f60c7aebbeda/doc/nrf/releases_and_maturity/known_issues.rst#L5798).
  No assertion matching that issue was observed.

## Reproducing the profiles

See the [build commands](../README.md#ble-controller-profiles). The default
uses [the Zephyr HCI overlay](../boards/nice_nano_zephyr_ll.overlay) and
[controller settings](../conf/zephyr_ll.conf). Both stacks use 0 dBm,
active scanning for 25 ms every 30 ms, default 60/60 ms initiation and
7.5–15 ms requested connection intervals with zero peripheral latency.
Zephyr prefers 1,500 us central spacing and can adjust reservations for
PHY/data length. SDC uses a 1,500 us event budget and spacing with event
extension. Their schedulers are not equivalent.

For a future comparison, alternate equally sized blocks on each stack
under the same conditions. Record missed advertisements separately from
create timeouts and failed initial links. Do not attribute a request to
the bridge based on timing alone.
