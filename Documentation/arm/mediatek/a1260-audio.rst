A1260 MT6580 / MT6350 audio
=========================

Hardware and ownership
----------------------

The MT6580 AFE at 0x11140000 supplies DL1 playback and VUL capture through
GPIO26/27/28 (AUD_CLK/MOSI/MISO, function 1). SPI 80 is the AFE interrupt.
The PMIC MFD creates the MT6350 codec; its internal Class-D amplifier drives
the speaker. The shipping Ext_Speaker_Amp_Set function does not switch an
external amplifier GPIO. Do not invent one.

The card is ``mt6580-a1260``; card 0/device 0 supports S16_LE interleaved
playback and capture, one or two channels. Playback rates are 8, 11.025, 12,
16, 22.05, 24, 32, 44.1 and 48 kHz; capture supports 8/16/32/48 kHz. DMA is
coherent, 32-bit addressed, and uses real hardware position/period interrupts.
Buffers and periods must be multiples of 64 bytes. Positive ALSA constraint
return values mean success, not an early return before acquiring runtime PM.

The AFE owns TOPCKGEN CG1 bit 25 and references the firmware-selected audio
parent (MPLL_D12 on this unit). The separate audio clock buffer owns only
SPM RF_CK_BUF's audio SET/CLR bits: enable bits 31 and 24, disable bit 31 and
retain group bit 24 as in the BSP. It does not acquire SCPSYS reset resources.
Treating SCPSYS as a generic syscon would also acquire its exclusive CONN
reset and prevent display/GPU domain registration.

Codec DAPM owns the stream clock, DAC/ADC and analogue amplifier sequences.
Speaker and headphone endpoints are mutually exclusive: their bias registers
overlap. Capture and playback share the reference clock and release it only
when both paths are inactive. Codec probe preserves the inherited PMIC digital
gate, matching the shipping probe; stream DAPM owns subsequent transactions.
SPM runtime/deep admission checks the real AFE gate before removing MAINPLL
or memory access. CCF parent reference counts alone do not protect against
SPM's physical PLL shutdown.

Controls and accessory reporting
-------------------------------

``Master Playback Switch``, ``Capture Switch``, ``Speaker Switch`` and
``Headphone Switch`` select DAPM paths. ``Capture Source`` selects Main Mic or
Headset Mic. Speaker gain uses native indices 0..11 (default 1 = 0 dB),
headphone gain 0..7 (-5..+9 dB), and microphone gain 0..5 (-6..+24 dB).
Headphone default is native 3 (+1 dB), after physical listening checks.
Microphone default is native 5 (+24 dB). The user confirmed clear recording,
with level still low but acceptable; no software AGC is claimed. Do not confuse
ADC startup transients with speech peaks when evaluating clipping.

GPIO3/function6/EINT3 reports plug presence; PMIC hwirq18 reports comparator
state. The PMIC parent owns interrupt masks. Local ACCDET acknowledge is
bounded; it does not overwrite unrelated power-key/charger/RTC masks.
Insertion debounces for 250 ms, removal for 20 ms. A provisional AB0 headphone
is allowed six seconds to become AB1 headset. Once a headset is classified,
AB0 is a button state, not a conversion to a three-pole plug.

Both extcon and EV_SW headphone/microphone events are exposed. This Lineage
framework disables its extcon audio observer, so the board framework overlay
sets config_useDevInputEventForAudioJack=true. Input switches are necessary
for Android's normal routing. Inline-button AUXADC decoding is not implemented.
This test earset currently reports AB0 only; headset microphone detection and
recording are not qualified.

Android integration and validation
----------------------------------

The board AIDL core service reuses the reference configuration, Bluetooth and
remote-submix implementation, with real primary mixer routing and blocking
ALSA I/O. Emulator frame skipping and nonblocking MonoPipe frame dropping are
not used. Apply device/aic/a1260/patches/audio-primary-analog-jacks.patch in
hardware/interfaces to admit analogue jacks with the fixed mix-port profiles.
The audio APEX continues to provide effects and its existing VINTF entries.
No telephony, offload, MMAP or low-latency capability is added.

Observed on hardware: stereo 48 kHz PCM speaker playback, user-provided MP3
through Android MediaPlayer/AudioFlinger, headphone insertion/removal, stereo
headphone playback, and five-second AudioRecord microphone capture/replay.
The user confirmed normal speaker and headphone sound. Microphone input is
clear and accepted at +24 dB, with lower level than the desired final tuning. Closing PCM
returns both AFE and RF audio clocks to zero references without PM underflow.

When the audio port took ownership of the RF reference, battery AUXADC
conversions timed out until that reference had been enabled. An RF-buffer
on/off experiment restored sampling. The battery driver now acquires the same
shared clock for each complete conversion transaction, including startup, and
releases it afterwards; it does not keep audio clocks permanently enabled.
Cold boot with the shared-clock fix reports valid battery voltage before audio
playback, without the earlier ADC timeout messages. No factory calibration or
identity partition was written.
