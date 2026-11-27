A1260 RGB indicator and external infrared
========================================

The same-unit shipping 3.18.79 boot, reconstructed with recovered kallsyms,
is the reference. Native REA function evidence and original source-byte
projections are retained outside Git under ``out/a1260-indicator-ir``.
This is board-specific integration, not an MT6580 on-chip IRTX driver.

AW9106 RGB indicator
-------------------

Original ``aw9106_led_set`` at c0658ba4 maps red/green/blue to OUT0/1/2.
OUT3 and OUT4 are existing remote keys. The GPIO driver now reserves LED
children before publishing its GPIO chip and rejects GPIO requests for
those outputs. Both functions share one regmap and lock. Per-light changes
never reset SHDN or overwrite whole direction/interrupt registers.

The original probe sets GCR=0x13. Low bits GCC=3 select its lowest current
range; bit4 is the OUT4/5 GPIO electrical mode, not a chip-enable bit.
The new driver preserves that electrical mode and sets only GCC bits.
LED children use ordinary dimming, PATEN clear and DIM=0x20+OUT. DIM is
write-only; LED class supplies its cached brightness. Initialization
clears DIM before switching those channels from GPIO to LED mode.

Original level handling is boolean smart-fade. Its config helper writes
0x17+OUT despite the documented DIM bank at 0x20..25; that suspicious write
is not transplanted. Global hardware pattern timers are shared, so the
implementation uses standard LED core timer triggers rather than claiming
independent hardware breathing. Software RGB updates are sequential.

AWINIC's AW9106C V1.0 register descriptions confirm ordinary DIM and the
GCC/GPMD distinction. C-version typical current is not a measurement of
this board, and chip ID 0x23 does not establish the package suffix.

External IR transport
---------------------

Original ``remote_ctrl_probe`` c0d348c4 forces client.addr=0x50, overriding
its misleading firmware DT reg=0x10. Original pinctrl defines GPIO67 as
power enable, GPIO69 as active-low reset, and GPIO65 as handshake/mode.
The new DT names the real 7-bit address and uses GPIO descriptors.

Ordinary writes preserve the original low10ms/high10ms handshake and one
I2C transaction. Raw ioctl writes preserve the separate no-handshake path.
Read/write lengths are bounded to 2048 bytes with checked user pointers,
serialized control sequences and real transfer error propagation. Legacy
firmware updates and unchecked factory commands are outside this port.
The original suspend/resume does not remove power; that retention policy
is preserved pending separate learning/power qualification.

MT6580 has separate 16-bit transfer/auxiliary registers. Its original DMA
driver permits 65532-byte single transfers; using MT6577's 255-byte quirk
would reject longer IR packets. A separate MT6580 quirk restores that
hardware bound; combined-transfer restrictions remain unchanged. The IR
consumer itself retains the narrower 2048-byte ABI bound.

Pulse units and the reported slow transmission
----------------------------------------------

The original factory ioctl builds a 150-byte packet: sequence0, one-byte
length148, command0, BE24 carrier38000, 71 BE16 pulse words and a BE16
additive byte checksum0x0b61. The first two bytes are not a BE16 length.
Original RemoteIrService.transmit_unit splits the payload into at most250-byte
fragments, each with its own sequence, length and checksum. A short fragment
ends a message; an exact250-byte final chunk needs an empty terminating frame.
Each fragment uses an ordinary write and its GPIO handshake. The source loop copies 72 pulse words but overwrites the final one
with the checksum. That fixed loop is not used as a general encoder.

Its first values342/171/21/64 match NEC 9ms/4.5ms/553us/1684us when
interpreted as 38kHz carrier periods. This is strong static evidence for
period-count encoding, not a captured waveform. Android microseconds
must therefore convert with round(us * carrier_hz / 1000000), using a
wide intermediate. Passing microseconds unchanged would stretch pulses
by roughly26.3 at38kHz. The new source AIDL service explicitly converts
units, bounds pulse counts and waits for the requested duration after
upload. Repeat semantics and actual optical timing still need
receiver or appliance qualification.

The user reports that a third-party app directly writing the original
kernel node controlled appliances correctly, whereas the original HAL
path appeared slow. The observed native HAL/JNI merely forwards bytes;
this does not establish the precise faulty caller or justify changing
the working raw-node pulse values. Raw writes remain unmodified.

Evidence anchors
----------------

* AW9106 mapping: ev_71a8d08070ce96e0ef40389df4ddcdd46594e387e38a61c0037ac06c7bff3a44
* AW9106 configuration: ev_54dce7d6ab24315947ce6c6aeb5f76b2ed7b4c2cf90528b98f31451d261b74aa
* IR probe/address: ev_5a5cb4ac607efd03c95c32679399d749359ab245a9eb321e4c9bbe9a5ec24443
* IR ordinary write: ev_6c7c4968654fbb3cefdd7d3bf0be5768eb22e13ae87cec739a9bf5c059a252e9

These are static observations with bounded function projections. They
do not by themselves qualify LED colors, optical TX, learning, standby
current or remote wake. The host encoder check exactly reconstructs the
150-byte reference fixture from microseconds and checks invalid/max-size
inputs; it cannot measure light output.

Runtime qualification
---------------------

The user confirmed all three LED colors, fully off and unchanged keys on #200.
AIDL light priority/timer handling also passed. With the correct userspace
fragment protocol, the user's original Xiaomi38000Hz/300-pulse request completes
as three frames with zero transport errors, and the user confirmed actual
appliance control without the previous app crash. A second Xiaomi code at
38070Hz/156 pulses also uploaded successfully. These observations qualify those
app/code paths; they do not measure optical timing for every protocol or
learning/standby behavior.

The optional learning-test APK subsequently received TV codes at38462Hz/67
pulses and AC codes at37736Hz/279 and299 pulses. AC messages contain three
verified receive fragments. A10ms delay between254-byte reads lets the MCU
prepare each continuation; this delay is local to the IR receiver client,
not the shared I2C adapter. The user confirmed learned AC replay controls
the appliance. Capture records persist privately in the test app, and
cancellation/timeout restores transmit mode with bounded wake-lock lifetime.
