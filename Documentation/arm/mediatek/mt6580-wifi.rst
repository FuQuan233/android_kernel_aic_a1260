MT6580 AHB Wi-Fi and BTIF connectivity
====================================

The A1260 uses the integrated MT6580 AHB WLAN interface, not SDIO. The GPL
Gen2 driver and WMT/STP core are ported from OpenWatchProject's MT6580
android-8.1 tree, commit 65340b8dd12c602802ebb3933aebfa4e8f9f8433.
Source provenance and shipped-artifact comparison boundaries are recorded in
the SOURCE.md files beside both drivers. No original firmware or factory
calibration is distributed in the kernel repository.

Resource ownership
------------------

SCPSYS owns the CONN power domain and the shared TOPRGU consumer owns MCU
reset bit12. AXI bus protection is established before reset/power-off.
The native platform uses MT6350 VCN18, VCN28 and separate BT/WLAN VCN33
consumers. Real firmware EFUSE selects 3.3/3.4/3.5/3.6V on the shared VCN33
selector, with readback and failure rollback. VCN28 is enabled during the
original initialization EFUSE window. The board's RF clock buffer remains
hardware controlled; another chip's CONNMCU_BUS gate is not substituted.

Two independent EMI MPU windows are mandatory even when PDMA is disabled:

* region5: reserved_base .. reserved_base+0x7ffff, permission 0xa2d;
  CONN may access WLAN firmware memory, AP/MD/MM may not.
* region6: reserved_base+0x80000 .. reserved_base+0xfffff, permission 0xa28;
  AP and CONN may access the shared WMT patch/debug window, MD/MM may not.

The MT6580 permission fields are D3/MM, D2/CONN, D1/MD, D0/AP. Each write
preserves its neighboring region4/7 permission field. Setup runs with MCU
reset held and checks the actual programmed bounds/permissions. It does not
clear violation evidence. These are the original two windows, not permission
to access all RAM. Reserved-memory sizing is validated before programming.

Failure evidence established why a ROM download ACK is insufficient:
MPUS=0x10470006, MPUT=0x3f880400 and MPUR=0x80 identified CONN writes blocked
by catch-all region7. The acknowledged LM patch was absent from reserved
DDR. Restoring region6 allowed WMT patch execution, EFUSE and RF calibration;
restoring the separate region5 allowed WLAN Ready and actual scanning.
The old region5 setup happened inside HifPdmaInit, but it is unrelated to
whether the new transport uses DMA or PIO.

Transport and userspace
-----------------------

The native BTIF path uses the real FIFO/IRQ protocol with a software RX
queue and process-context STP parsing. Software FIFO overflow and raw LSR
hardware indications are counted separately. WAKE must go low for 64--96us
then high, following the original BSP, before waiting for the real firmware
wake response. A repeated write of one fails after firmware idle.

After that real sleep acknowledgement, the transport synchronizes/disables
its RX IRQ, masks IER and waits at most 100ms for TX empty. Unread RX bytes
or pending/running parser work veto idle. Only an empty transport releases
its CCF clock vote. Wake restores the clock and IER/IRQ before the firmware
wake request; no FIFO reset is performed across this retained idle state.
Close handles both active and gated states without an unbalanced IRQ depth
or a gated-register access. Debug reads also refuse gated MMIO. All process
I/O and clock transitions share a mutex, but RX work is never flushed while
holding it because an STP callback may need to send an ACK.

The read-only ``btif_state`` attribute beside the native platform ``state``
reports cached transport ownership, gate/restore/wake counters, idle vetoes,
timeouts and RX overruns. Reading it does not wake BTIF or access its gated
registers. Check ``mt6580_btif_bus`` in CCF and TOPCG_CTRL1 bit12 separately
for the physical gate, rather than treating cached flags as hardware proof.

The source Android dispatcher configures BTIF and validates/responds to
real srh_patch requests. It does not take the original launcher's permanent
LPBK vote. Firmware/configuration loading occurs on function-on after vendor
filesystems exist. The factory WIFI record remains unchanged; an empty MAC
does not invalidate its RF calibration. A valid NIC address is preferred,
otherwise the fallback is explicitly a locally administered random address.
Only setting the already active address is supported, not a simulated
firmware MAC update. AES-CMAC is exposed only when the management-frame
protection key path is compiled in; the station bring-up configuration leaves
it disabled.

Android uses an AIDL service with a minimal truthful nl80211 legacy HAL,
wificond and a current wpa_supplicant. Supported capabilities are restricted
to 2.4GHz STA. Unsupported AP/P2P, PMF/WPA3, PNO, advanced vendor offload and
statistics are not advertised. The HAL retries the signed regulatory database
after /vendor mounts instead of hardcoding country/channel permissions.

Qualification and remaining scope
---------------------------------

On 2026-10-28, kernel #191 cold-booted the Android stack without manual MMIO,
reported real EFUSE level2 / VCN33=3500000uV and zero MPU violations. Both
raw nl80211 and Android delivered ten BSS scan results. Settings completed
WPA2 association and DHCP. DNS, default-route HTTPS200 and repeated gateway /
external ICMP traffic passed; steady five-packet samples had no loss and
netdev TX/RX errors remained zero. Firmware-idle Wi-Fi disable released CONN
and its radio supply; re-enable and scanning passed.

SPM refuses DDR/infra/MAINPLL removal while CONN is on. Complete connected
deep sleep, long throughput/pressure runs, persistent fallback MAC and advanced wireless
features remain separate work. No permanent test wakelock is required.

The final #192 image also tightens that cipher advertisement. MIUI HTTP and
HTTPS generate_204 probes are configured at the user request and actually
validate the Android network. After validation, a subsequent radio cycle
automatically re-associated, acquired DHCP and passed three gateway probes.
Apple time.apple.com SNTP returned a real cached time result; no test server
override was installed.

Kernel #193 follows the BSP TX-drain/BTIF CCF gate ordering. On a connected
radio, idle reported one successful gate, CCF prepare/enable=0/0 with
hardware=N and TOPCG_CTRL1 changed from 0x98a18a3c to 0x98a19a3c (bit12).
With that gate still closed, gateway and external ICMP samples each received
all five packets and default-route HTTPS returned 200. Initial probes made
before boot-time DHCP had no route; these are retained in the evidence and
not counted as successful connectivity tests. Radio disable restored BTIF
and issued a real wake pulse before releasing CONN and the radio supply;
re-enable associated and acquired DHCP, then gated BTIF again. No RX FIFO
overflow, raw hardware overrun, idle timeout or MPU violation was observed.

At the #193 checkpoint Android lacked disconnected screen-off scan fallback:
it requests unsupported hardware PNO and retries, while waking the screen
allows an ordinary scan and reconnect. Software PNO configuration/qualification
was still pending at that checkpoint. The later software fallback described
below does not advertise a nonexistent firmware offload.

The physical unplug/screen-off/replug experiment completed and restored a
validated network with five of five gateway replies, but it did not complete
system suspend: success=0, fail=3, including two device-suspend aborts with
``WLAN TX THREAD`` pending. With WoWLAN deliberately unadvertised,
``wiphy_suspend()`` calls ``cfg80211_leave_all()``; the disconnect OID wakes
the TX thread and aborts the transition. The inherited AHB platform
suspend/resume callbacks are no-ops. Integrating qualified cfg80211/WoWLAN,
firmware suspend/ownership and wake IRQ handling is required next. No claim
of retained connected suspend or deeper DDR/PLL collapse follows from this
experiment. BTIF remained gated with zero overruns/timeouts/MPU violations
and the kernel remained untainted after recovery.

Retained STA suspend
--------------------

The cfg80211 PM bridge implements only ``WIPHY_WOWLAN_ANY``. In this
standard mode the radio continues normal operation, and its ordinary AHB
HIF interrupt can wake the host. The supplicant overlay requests
``wowlan_triggers=any``; a configured cfg80211 suspend therefore keeps the
STA association instead of issuing the disconnect OID observed on #193.
The physical WLAN device is wake-capable. Suspend enables IRQ wake and
resume balances it, including unwind after another device aborts suspend.
IRQ teardown also releases an outstanding wake vote. Unsupported wake
patterns, magic packet, GTK rekey and ARP offloads are not advertised.

The bridge does not call the legacy IP-filter suspend helpers: their IPv6
cast is invalid, and enabling unqualified offloads would change the meaning
of ANY. Genuine firmware sleepy events and ownership handshakes/readback
continue in the original driver. Neither firmware ownership nor a firmware
sleep acknowledgement is manufactured. The cached netdev ``pm_state``
attribute records suspend/resume, IRQs observed while armed, and suspend-time
ownership/WHLPCR. Reading it does not perform MMIO. Check system suspend
statistics, SPM state and wake reasons independently of callback counts.

CONN and DDR remain powered under the existing SPM guard. This retained
mode is separate from complete connected DDR/infra/MAINPLL collapse.

Kernel #194 qualification (2026-10-28): the physical unplug/screen-off/replug
cycle completed with seven successful system suspends and seven balanced
cfg80211 suspend/resume callbacks. Each wake was recorded as IRQ99
``AHB_SLAVE_HIF`` by the kernel, not inferred from callback counts. Before
suspend, firmware-owned=1, sleepy=1, flags=0 and WHLPCR=0x1
agreed with the real firmware ownership protocol. SPM recorded state3,
cpu0_mode=0, fallback=1 and r0 blocker=0x4: the CONN guard correctly selected
retained standby instead of removing DDR/infra/MAINPLL. One unplug-time
``mt6350-usb`` wake event canceled suspend; no WLAN TX THREAD abort remained.
The same IPv4 address was present before and after all recorder snapshots;
there was no suspend-triggered carrier-off. After replug, the network was
validated, all five gateway pings returned and HTTPS returned 200, with zero
netdev TX/RX errors. IRQ wake was disarmed on resume, BTIF remained gated,
MPU violations stayed zero and the kernel remained untainted. ANY can wake
for ordinary radio traffic; selective wake/offload, long-duration power
measurement and complete connected deep sleep remain unqualified.
An additional radio off/on cycle released CONN/LDO, restored the saved STA
connection, re-enabled ANY on the newly registered wiphy and passed three
gateway probes without loss. The wiphy index changes across function cycles;
diagnostics must resolve the current netdev's phy80211 link instead of
assuming phy0. The first post-cycle diagnostic used that stale name and was
corrected; it was not a missing wiphy or failed WoWLAN configuration.

Android software scan fallback
------------------------------

The A1260 vendor RRO enables the Wi-Fi module's permitted
``config_wifiSwPnoEnabled`` customization. The one-shot shell initializer
defaults DeviceConfig ``wifi/software_pno_enabled`` to true only if unset.
Both gates are required by this framework. Its existing ``SwPnoScanState``
uses real single scans when firmware scheduled scan is unavailable, keeping
the framework's normal mobility/fast/slow backoff and alarm cancellation.
No firmware PNO capability, polling daemon or permanent wake lock is added.
The kernel remains #194 with retained ANY-mode suspend and the CONN guard.

On 2026-10-28 the RRO and both gates survived normal boot. With the screen
asleep throughout a normal radio off/on cycle, Android explicitly entered
Software PNO, associated and acquired DHCP; five gateway probes and HTTPS200
passed with no netdev errors. A separate physical unplug/AP-off/AP-on/replug
experiment verified loss detection, scheduled 20s and 40s retries and a
return to the same test network before USB was reconnected, while wakefulness
was Asleep. AlarmManager recorded two actual software-PNO wakeups and then
canceled the pending 300s retry after connection. The system completed six
retained suspends; two additional attempts were canceled by alarmtimer with
-EBUSY. The cfg80211 wake vote was balanced across all eight callbacks and
unwind paths. Gateway probes (five of five), HTTPS200, validation, MPU and
netdev error checks passed; taint remained zero. Other saved networks were
temporarily excluded from autojoin for isolation and restored afterward.
This is not qualification of complete connected DDR/infra/MAINPLL collapse
or long-term standby current.

Factory identity
----------------

A1260's proinfo layout was checked against the original LK and an early
backup of this same unit, rather than inferred from an eMMC CID or the
ordering of two MAC addresses. The live proinfo and early proinfo backup
have the same SHA256:
``77c5f84819699b81a604ecab9655a7b2a71a129d498b4f87c9cf54640420973e``.
The original nvdata image has SHA256
``2bbb33dea7ce88e1ad1849a5116fdb59d1e0eb1f451384551faa822fcd1d932a``.
Read-only debugfs extraction establishes these relationships:

* proinfo+0x6e: six Wi-Fi octets, matching APCFG/APRDEB/WIFI+4.
* proinfo+0x68: six Bluetooth octets, matching APCFG/APRDEB/BT_Addr+0.
* proinfo+0x74: serial, up to 19 ASCII alphanumeric bytes, terminated by NUL.
  The original LK reads 19 bytes into a cleared 20-byte buffer and validates
  the alphanumeric ranges. This serial rule is corroborated independently
  of the nvdata MAC records.

Android board initialization reads only these bounded fields. It supplies
the Wi-Fi value through ``factory_mac_address`` before the first radio
start. The driver seals that selection, preserves valid NVRAM precedence
and retains the original firmware BASIC_CONFIG command. No factory
partition or RF calibration is rewritten. The Bluetooth field is documented
for later Bluetooth bring-up; this change does not initialize Bluetooth.

On an unprovisioned unit, a random local fallback is cached across radio
off/on cycles within one boot. It is not described as a factory address or
as persistent across reboot. No MAC is derived from a CID, serial or hash.

Kernel #197 qualification (2026-10-28): early provisioning preceded the
first firmware start, and the provisioned sysfs value and active wlan0 MAC
matched the original Wi-Fi record. Two complete radio off/on cycles each
released CONN and reconnected with the same factory address. A subsequent
normal reboot retained it and all three Android/USB serial properties.
Each of the four connected snapshots passed five gateway probes with no
loss and HTTPS200, with zero netdev errors and kernel taint. Invalid zero
and multicast writes returned EINVAL, a different valid address returned
EBUSY, and repeating the factory value was accepted. Proinfo and the
installed RF payload hashes were unchanged. Raw host ADB output and the
USB iSerial reported the original 16-character printable serial. The old
reported invisible character was not independently reproduced before the
fix; no USB packet-boundary root cause is claimed.

Android suspend-policy ARP filter (#217)
---------------------------------------

Android's AIDL supplicant sends SETSUSPENDMODE when screen/DHCP/high-performance
constraints change. The board driver-command library previously rejected it.
The new board-only nl80211 vendor command uses OUI 0x000ce7, subcommand
0x1260 and nested attribute 1 (u8, 0 or 1). It requires a running netdev and
does not expose the unused legacy vendor/testmode implementations.

The command updates the requested policy and submits the native eight-byte
CMD_SET_NETWORK_ADDRESS_LIST for one IPv4 address. It does not reuse the
unsafe NDIS structure walker. Missing/multiple addresses restore ordinary
reception; DHCP and IPv6 remain enabled. Resume retains this policy, while
suspend refreshes the RCU-protected address snapshot. Unchanged state avoids
another firmware command. Disabling the Android policy clears the list.
No firmware-owned state or command success is fabricated: OID completion is
submission evidence, and actual filtering requires packet qualification.

Cached pm_state includes policy/address/update/error fields and RX data,
event and warning counters. In online qualification, a 15s unfiltered window
received 25 packets, chiefly unrelated ARP; the filtered 15s window received
one IPv6 packet. Neighbour-cache flush followed by gateway 3/3, DNS and
HTTPS204 passed; Android screen transitions cleared/reapplied the filter.
Radio restart reconnected the saved network. An immediate post-DHCP probe
lost one packet; the settled repeat passed 3/3 and HTTPS204. A subsequent
12s quiet snapshot had unchanged data/event/warning counters. No warning
messages were suppressed and the 100ms HIF wake timeout was retained.
Physical unplugged standby passed. BatteryStats recorded 141.036s on battery
with 11.678s uptime, and 130.567s screen-off with 1.209s uptime: 99.07% of
the screen-off interval was suspended. Both differences equal the kernel's
independent 129.358s total, with two successes/zero failures. One HIF wake
ended a roughly 67ms interval; the next interval lasted 129.291s until PMIC
cable insertion. The network remained associated and VALIDATED afterward,
with filtering active and no error.

The polling recorder timed out before actual unplug, so offline RX-counter
deltas are unavailable. These durations come from the complete BatteryStats
history and kernel counters, not reconstructed recorder snapshots. Product
boot/kernel/vendor images are updated to #217. CONN retained standby and
overnight energy use are not qualified by this short run; see
out/a1260-wifi-suspend-20261029/result217.json for evidence and limits.

Observed overnight association on kernel #222 (2026-11-02)
--------------------------------------------------------

A read-only collection after an existing battery-powered standby interval
recorded 16h15m34.151s on battery, with 7m46.330s uptime. Screen-off time
was 16h13m51.102s, including 6m3.282s uptime: 99.3783 percent of that
screen-off interval was system-suspended. Wi-Fi was associated for
15h46m53.663s and disconnected for about 28 minutes. Reported SOC fell
from 94 to 87 percent before USB insertion (88 before the final screen
wake), approximately 0.43 percentage points/hour including short screen use.

The kernel recorded 176 successful suspend entries and 37 failed attempts,
with no resume failures. All 176 deep requests fell back to retained-run:
fallback_r0=4, with CONN the only active domain in the guarded power-status
mask. CPU0 cold-resume and MAINPLL power-down counters stayed zero.
Wi-Fi recorded 63 armed IRQ wakes; cached firmware-owned and sleepy state
were true and ARP filtering remained active with no filter error. These
are cumulative observations for this boot, not differential radio-energy
measurements. An otherwise high system-suspend residency therefore does
not establish full connected deep sleep.

The gauge still accounts for sleep with the factory's fixed 4mA estimate,
not a measured current. Charge-counter telemetry is absent. PowerProfile
correctly reports 1850mAh, while the persisted BatteryStats estimated
capacity remains 2mAh; its computed mAh totals must not be used as measured
drain. History also contains a +599.513s wall-clock adjustment, so elapsed
real/uptime counters, rather than wall-clock subtraction, provide the
duration above. No statistics were reset, no new wake lock or alarm was
created, and temporary root ADB was returned to ordinary shell. The device
was still running #222, not the newly full-built system images. Captures
and analysis are in out/a1260-wifi-standby-20261102-170523/result.json.

Connected system deep sleep on kernel #223 (2026-11-02)
------------------------------------------------------

The MT6580 BSP suspend_ctrl uses conn_mask=0. Its power-control routine
therefore sets AP_STANDBY[23], allowing CONN's clock and APSRC requests
to participate in PCM arbitration throughout suspend. Keeping the CONN
domain powered does not by itself require keeping the AP powered. The
ported system-suspend admission now checks agreement of both CONN power
status bits, the unmasked hardware request input, and inactive R13 CONN
SRCLKENA/AP_SRC requests. All other domain/request/supplier guards remain.
PCM also unmasks the BSP CONN_WDT and CONN2AP wake sources (bits 6/10).
The request input and wake mask are checked again before handing off power.
No software firmware-ownership override or CONN power-down is performed.
Runtime CPU-idle admission is unchanged.

Three explicit, battery-powered RTC suspend cycles completed with
cpu0_mode=2, fallback=0 and no errors. The physical-counter stopped times
were 5.911503, 5.187791 and 5.130292 seconds. Each cycle recorded a CPU0
cold resume and a verified MAINPLL down/up transaction; DDR/infra state
and clock context were restored. Wi-Fi retained its association and IP;
the subsequent gateway ping returned all four packets. CONN stayed on
with one firmware power-on and no power-off/reset or MPU violation.

After the test released its temporary lock, Android performed six more
automatic system suspends before USB was reinserted. The combined result
was nine successful suspends, zero failures, seven connected deep entries,
seven CPU0 cold resumes and seven MAINPLL down/up transactions. Two
requests used the guarded retained fallback; their individual blocker
snapshots were not captured. The final automatic deep interval stopped
the physical counter for 71.927941 seconds. WLAN suspend/resume counts
matched at nine, including one armed HIF interrupt wake; taint remained
zero and no Oops, PCM assertion or resume failure was observed.

These checks establish connected deep entry and recovery, not measured
battery current or overnight energy savings. The fixed-4mA sleep gauge
limitation still applies. Test locks and the RTC alarm were cleared;
ordinary shell ADB was restored. Results and captures are stored in
out/a1260-wifi-conn-deep-20261102/result.json. The normal product boot
image contains the same kernel with the existing full-build ramdisk;
the on-device test retained the previously deployed ramdisk.


Overnight follow-up on kernel #223 (2026-11-03)
---------------------------------------------

The charge-cycle window beginning 2026-11-02 22:06:51 local time recorded
11h38m12.905s on battery, with 4m1.744s uptime. Screen-off suspend residency
was 99.4329 percent. Estimated SOC fell 100 to 92 percent (0.6875 percentage
points/hour), compared with the previous run's 0.4305. These are not a
controlled energy comparison: the initial SOC differs, the factory OAM
gauge still uses fixed-4mA sleep integration, and there is no hardware
charge counter. The first 3h43m25s accounted for six percentage points;
the remaining 7h54m48s accounted for two (approximately 0.2527 points/hour).
Do not label the percentage change as measured deep-sleep savings or loss.

Cumulative counters since the #223 boot, including earlier qualification
and charging periods, reached 163 successful suspends, 34 failed entry
attempts, zero resume failures, 153 connected deep entries/CPU0 cold resumes
and 153 MAINPLL down/up transactions. WLAN suspend/resume counts matched
at 168; taint stayed zero. The long run therefore confirms repeated
connected deep operation, rather than only retained suspend.

Association lasted 10h49m19s in this charge-cycle window. At approximately
08:56:11, firmware reported EVENT_ID_BSS_BEACON_TIMEOUT. The remaining
48m54s on battery were disconnected/scanning. Reassociation occurred at
09:45:09 after a manual power-key wake at 09:45:00 and USB insertion at
09:45:05. The owner confirmed that the device had been moved out of Wi-Fi
coverage. This is expected association loss, not evidence of a reconnect
defect, and no investigation is pending for this event. Captures and analysis are in
out/a1260-wifi-standby-20261103/result.json. No stats were reset and no new
wake lock, alarm or persistent power setting was installed.
