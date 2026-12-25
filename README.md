# ACP6x PDM Microphone for macOS


> **Prebuilt binaries:** [`acp6x-pdm-1.1.0.zip`](https://github.com/Game-5040/acp6x-pdm-macos/releases/download/v1.1.0/acp6x-pdm-1.1.0.zip) — `ACPCapture.kext` (v0.2.0) + `ACPMicPlugin.driver` (dual-mic GSC + MCRA-2) + `INSTALL.md`.  
> **Latest source (`main`):** `ACPCapture.kext` **v0.2.3** adds full **S0ix / Deep Idle sleep & wake recovery** (`setPowerState` + `ensureAcpPoweredOn()`); build from `capture/` with `./build.sh` if you use macOS S0ix sleep.

**English** | [简体中文](README.zh-CN.md)

A microphone driver for the **AMD ACP6x / ACP6.3 PDM (digital MEMS) microphone array** found in
Ryzen laptops, written from scratch for macOS 15/26 (Hackintosh or otherwise). It consists of a small
PCI kext that programs the ACP DMA engine, and an input-only userspace HAL plugin that makes the
result show up as a normal CoreAudio input device.

Tested on an **HP OMEN 16-ap1xxx** (board `8F06`, Ryzen 9 9955HX, RTX 5070 Laptop, macOS 26.7.3):

| Thing | Status |
|---|---|
| Capture 48 kHz / 2ch / S32_LE from the PDM array | ✅ works |
| System input device (Voice Memos, QuickTime, Zoom, browser…) | ✅ works |
| Built-in microphone in Siri | ✅ works (needs the `'imic'` data source control, see below) |
| macOS Dictation | ✅ works |
| Dual-mic beamforming & noise suppression | ✅ works (GSC + coherence post-filter + MCRA-2 noise floor, ~15 µs/block) |
| Hardware AEC | ❌ not implemented (use `VoiceProcessingIO` in apps) |
| Sleep/wake recovery (S0ix / Deep Idle) | ✅ works (`ACPCapture.kext` v0.2.3: stops DMA & clears BME on sleep, restores PGFSM/reset & resumes on wake; verified with [`s0ix-sleep-macos`](https://github.com/Game-5040/s0ix-sleep-macos) v2.10.0) |

No Apple developer account, no Xcode and no DriverKit entitlement are needed: everything builds with
the Command Line Tools and `clang`.

## Why this exists

On many Ryzen laptops the analog codec (e.g. Realtek ALC245) has **no microphone wired to it** — the
built-in mic is a PDM array that hangs off the AMD Audio CoProcessor. Windows drives it through the
ACPDM endpoint; Linux does via `snd_pci_acp6x` + `dmic-codec`; macOS has neither, so the codec's
input node appears but records pure silence.

The ACPI on these machines frequently never declares the PDM device at all (`_WOV` missing,
no `acp-audio-device-type` property), which is why the Linux quirk for this exact board exists
([`acp6x-omen-dkms`](https://github.com/NevetScar/acp6x-omen-dkms) matches `DMI_BOARD_NAME = "8F06"`
and skips the ACPI check). This driver skips ACPI entirely and talks to the registers directly.

## Requirements

- macOS 15 (Sequoia) or 26 (Tahoe), x86_64, OpenCore with kernel injection (`Lilu` not required).
- A machine whose ACP PCI device is `pci1022,15e2` and whose `ACP_PIN_CONFIG` reads outside
  `{0,1,2,3,9,15}` (that is the PDM-mode indicator — see `probe/`).
- SIP such that kext injection works, and the ability to install a HAL plugin into
  `/Library/Audio/Plug-Ins/HAL`.

## Install

```sh
# 1. diagnose first (read only): build and inject the probe kext
cd probe && ./build.sh
cd .. && sudo ./tools/install-probe.sh install
# reboot, then
ioreg -rc ACPProbe -l | grep -E "pinConfig|pgfsmStatus|barLen"

# 2. capture kext
cd capture && ./build.sh
cd .. && sudo ./tools/install-capture.sh install
# reboot

# 3. HAL plugin → the device appears in Sound settings (supports status / rollback)
cd plugin && ./build.sh && sudo ./install.sh
```

`plugin/install.sh` backs up any existing `.driver` to `plugin/backup/`, verifies `Info.plist` and
code signature after copying, and auto-rolls back on failure (`sudo ./install.sh rollback` restores
the previous version in one second without rebooting).

Under OpenCore, `tools/install-capture.sh` adds `Kexts/ACPCapture.kext` plus the matching
`Kernel → Add` entry in `config.plist` (backing up both `config.plist` and any previous kext,
validating with `ocvalidate`, and supporting `sudo ./tools/install-capture.sh rollback`). If you
use a different bootloader, inject `ACPCapture.kext` yourself.

`ACPCapture.kext` **v0.2.3** keeps `start()` strictly lazy (zero hardware register access at boot),
serializes control/timer paths with `IOCommandGate`, uses tear-free 64-bit `LINEARPOSITIONCNTR`
reads with 8-byte stereo frame alignment, always re-arms the 10 ms timer on stalled ticks,
throttles IORegistry status publishing on the hot `GetStatus` path, and joins the IOKit PM tree
(`setPowerState`) to cleanly survive **S0ix / Deep Idle** sleep cycles:

- **On sleep (`powerStateOrdinal == 0`)**: stops PDM DMA if running, remembers active capture state,
  and clears PCI Bus Master Enable (`setBusMasterEnable(false)`) so ACP reports idle to the SMU.
- **On wake (`powerStateOrdinal == 1`) & lazy first init**: runs `ensureAcpPoweredOn()` (re-enables
  PCI MSE/BME, checks `ACP_PGFSM_STATUS`, executes the PGFSM power-on + `ACP_SOFT_RESET` sequence if
  powered down) and automatically resumes capture if it was running before sleep (`sleepCount` /
  `wakeCount` are exposed in IORegistry).
- **Pairing with [`s0ix-sleep-macos`](https://github.com/Game-5040/s0ix-sleep-macos)**: keep
  `kern.s0halt_acpd3=0` (default) so `SleepHalt` does not force PCI D3hot underneath an already
  initialized `ACPCapture` instance; verified across consecutive lid-close/open cycles on HP OMEN 16
  (`8F06`, `SleepHalt` v2.10.0).

Quick check without booting anything special:

```sh
cd tools/acpcap && clang -O2 -o acpcap acpcap.c -framework IOKit -framework CoreFoundation
./acpcap --status          # ring/linear counters from the kext
./acpcap 5 /tmp/test.wav   # 5 seconds, DC-blocked WAV
```

## How it works

```
userspace  ACPMicPlugin.driver (HAL plugin)
             │  IOServiceOpen(ACPCapture) + IOConnectMapMemory64(ring) + scalar methods
             ▼
kext       ACPCapture.kext (IOService on pci1022,15e2)
             │  BAR0 mmio: PTE table → ring buffer → PDM enable
             ▼
hardware   AMD ACP6x PDM DMA engine → digital MEMS microphone array
```

Key registers (offsets relative to BAR0, see `regs/acp63_regs.h`):

| Offset | Register | Note |
|---|---|---|
| `0x01028` | `ACP_PGFSM_STATUS` | read `0` = already powered on, no power sequence needed |
| `0x01440` | `ACP_PIN_CONFIG` | outside `{0,1,2,3,9,15}` ⇒ PDM mode |
| `0x02C04` | `ACP_WOV_PDM_ENABLE` | |
| `0x02C08` | `ACP_WOV_PDM_DMA_ENABLE` | poll for bit 1 = enabled |
| `0x02C0C` | `ACP_WOV_RX_RINGBUFADDR` | |
| `0x02C14` | `ACP_WOV_RX_LINKPOSITIONCNTR` | |
| `0x02C18/1C` | `ACP_WOV_RX_LINEARPOSITIONCNTR` | absolute byte counter |
| `0x02C24` | `ACP_WOV_PDM_FIFO_FLUSH` | write before enabling, removes the startup pop |
| `0x02C28` | `ACP_WOV_PDM_NO_OF_CHANNELS` | write `0` (TWO_CH); the firmware leaves `1` behind |
| `0x02C2C` | `ACP_WOV_PDM_DECIMATION_FACTOR` | write `2` |
| `0x02C5C` | `ACP_WOV_MISC_CTRL` | gain in bits 4:3 |
| `0x02C60` | `ACP_WOV_CLK_CTRL` | write `7` |
| `0x0010000` | `ACP_SCRATCH_REG_0` | page table entries (low, high\|BIT31), 8 bytes per 4K page |

The DMA buffer is not addressed directly: the engine walks a page table in the ACP SRAM window,
which the kext fills page by page. See `docs/DESIGN.md` for the full write-up, including the register
dump of this machine and the three assumptions that turned out to be wrong.

### The Siri trap

Siri refuses a microphone that does not identify itself as a built-in mic, **no matter how well it
records**. `+[AVVCAudioDeviceManager IsDeviceBuiltIn:]` wants `transport == 'bltn'` and the input
`kAudioDevicePropertyDataSources` (`'ssc#'`) to contain `'imic'`; `CSSiriRecordingInfo` additionally
requires `'imic'`/`'emic'` for `'bltn'` transports (USB/Bluetooth/Line are exempt, which is why those
microphones always worked).

Those two properties cannot be answered directly: coreaudiod **synthesises** them from a
`kAudioDataSourceControlClassID` (`'dsrc'`) control in the device's `kAudioObjectPropertyControlList`.
The plugin therefore exposes object 6:

| Property | Value |
|---|---|
| `BaseClass` | `'slct'` |
| `Class` | `'dsrc'` |
| `AvailableItems` | one item, `'imic'` |
| `CurrentItem` | `'imic'` (settable) |
| `ItemKind` | `'dsrc'` |
| device `ControlList` | `4, 5, 6` |

After that, `AudioObjectGetPropertyData('ssrc')` returns `'imic'` and Siri starts listening.

## DSP pipeline (beamforming & noise floor)

The userspace DSP lives in a standalone, RT-safe C module (`plugin/dsp/acp_dsp.{h,c}`, zero heap
allocation in the IO thread, accelerated with macOS `Accelerate/vDSP`, ~15 µs per 512-frame block):

1. **Front-end & calibration**: `double`-precision first-order DC blocker (primed on frame 0 to
   remove the −0.145 / −0.430 FS DC offset without startup pops) + 170 Hz second-order Butterworth
   HPF + hardware L/R orientation fix (`swap_lr`, verified by off-axis TDOA on HP OMEN 8F06) +
   slow adaptive channel gain matching (`g_R ≈ 0.954`).
2. **Fixed-frame STFT (512-pt / 256-hop = 5.33 ms, `sqrt(Hann)` OLA)**: decouples all DSP time
   constants from CoreAudio's `BufferFrameSize` and reports the real input latency (`1280` frames).
3. **Dual-mic broadside GSC + spatial coherence post-filter**: frequency-domain Generalized
   Sidelobe Canceller (`Y0 = (L+R)/2`, `U = (L-R)/2`, scale-invariant Leaky-NLMS frozen during
   active speech to avoid target cancellation) plus mid/high-frequency complex coherence gating
   calibrated to the measured `2.6–3.0 cm` capsule spacing.
4. **Dual-window MCRA-2 noise floor + asymmetric DD sqrt-Wiener**: tracks sudden fan-speed steps
   (measured `12.4 dB` jump) within ~1.5 s with `0 %` false VAD triggers (`-69.5 dBFS` quiet floor),
   while freezing noise updates during strong speech and sustained tonal vowels (harmonic crest +
   broadside coherence guard) so long steady notes never fade out. Asymmetric Decision-Directed
   SNR (~9 ms fast attack / 50 ms release) + square-root Wiener + speech-only `+7 dB @ 3.6 kHz`
   presence preserve crisp consonants.
5. **Speech-gated AGC & soft limiter**: AGC and speech envelope freeze during silence (no idle
   hiss creep), paired with a `-26 dB` idle expander, per-sample gain ramping, and `tanh` soft clip.

You can calibrate another laptop's capsule spacing / gain mismatch and run offline A/B benchmarks
against raw hardware WAVs with `tools/calib/record-calib.sh` and `tools/dsp-bench/dsp_bench.c`.
Live mode switching (`beam` / `ns` / `raw`) is optionally supported via `/Users/Shared/acpmic-mode.txt`
(read once on `StartIO`).

## Known limitations

- **No hardware AEC.** Dual-mic broadside beamforming and spectral noise suppression are implemented
  in userspace (outputting 2ch Dual-Mono for full app/Siri compatibility); use `VoiceProcessingIO`
  in your app if you need acoustic echo cancellation.
- **DC offset is huge** (L ≈ −0.145 FS, R ≈ −0.430 FS on this unit). It is removed in `acp_dsp.c`
  before STFT; without it the real AC signal is barely 1 % of full scale.
- **Tuning defaults are calibrated to HP OMEN 16 (`8F06`).** All DSP knobs live in
  `acp_dsp_default_config()` inside `plugin/dsp/acp_dsp.c`; run `tools/calib/record-calib.sh record`
  if you port to another chassis.
- **Only one PDM instance** is handled, and only at 48 kHz (the hardware decimation factor is fixed).
- `start()` must stay lazy: writing the page table from `start()` resets the machine on some units.

## Credits

Prior art that made this possible:

- [`NevetScar/acp6x-omen-dkms`](https://github.com/NevetScar/acp6x-omen-dkms) — the Linux patch for
  this exact board (shows the DMI bypass and the `ACP_PIN_CONFIG` test).
- Linux `sound/soc/amd/ps/ps-pdm-dma.c` and `include/sound/acp63_chip_offset_byte.h` — the register
  sequence.
- [`shubhambanekar/LatSOFAudio`](https://github.com/shubhambanekar/LatSOFAudio) — HAL plugin structure
  and the analysis of Siri's `'imic'` gate.
- [`DexterSLamb/CmlSOFAudio`](https://github.com/DexterSLamb/CmlSOFAudio) — the kext
  `IODMACommand` + `IOConnectMapMemory64` pattern.

## Related projects

- Complete HP OMEN 16 (`8F06`, Ryzen 9 9955HX + RTX 5070) Hackintosh archive: [`Game-5040/hackintosh-hp-8f06-macos26`](https://github.com/Game-5040/hackintosh-hp-8f06-macos26)
- macOS S0ix / Deep Idle sleep (`SleepHalt.kext` v2.10.0, `< 10 W` true 32-core CC6): [`Game-5040/s0ix-sleep-macos`](https://github.com/Game-5040/s0ix-sleep-macos)

## License

MIT — see `LICENSE`.
