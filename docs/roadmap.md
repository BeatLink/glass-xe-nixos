# Roadmap

Open work on the Glass port, by area. The README's [Status](../README.md#status) table lists what
works today.

## Suspend

Suspend-to-idle (s2idle) is the only sleep state. Mainline doesn't support device OFF mode on this
HS OMAP4430, and it doesn't program the PMIC sleep handshake that stock used (CLKREQ/PWRREQ,
TWL6030 sleep sequences).

Working and tested:

- Sleep and RTC alarm wake: 40 of 40 30 s sleeps with USB networking busy, plus 5-minute sleeps, with
  no bus errors. Wi-Fi and USB networking come back after every one.
- The CPUs reach their deepest idle state (C3) while asleep.
- Wake by putting the Glass on (glasshub), by touch (RMI4 touchpad) and by the power button.

Built, not yet tested on the final kernel:

- The sleep policy in `glass-display`: sleep after 5 min idle (`glass.sleep.idle`), 10 s after the
  Glass is taken off (`glass.sleep.whenRemoved`), and on swipe down from the showcase home card.
  Apps keep the Glass awake with a logind sleep inhibitor (`systemd-inhibit --what=sleep`).

Open:

- **Battery drain.** Measured once before the idle fix: 450 mA asleep (CPUs spinning) against 261 mA
  awake with the screen off. Needs measuring again with the fix, on battery, because charging can't be
  held off over USB (the charger rejects a 0 mA input limit). `glass-battery-log` now records every
  sleep's charge use and the awake drain in daily use; `glass-battery-log report` sums it up.
- **Two warnings on every cycle:** `omap_plane_atomic_check` (omapdrm) at suspend and
  `Unbalanced enable for IRQ` on the SGX interrupt (pvrsrvkm) at resume. They do no harm so far.
- **Deeper sleep.** Stock reached device OFF through the secure monitor. Until mainline supports
  that, sleep drains more than stock did.
- **Awake idle power** is high too (261 mA, screen off); see Idle power below.

Fixed along the way (see the README's hardware notes): forced idle polling in suspend-to-idle, the
GPMC re-init and the MUSB gadget access that caused bus errors while asleep, the charger poll during
suspend, the head sensor's SIM pad cells, and Wi-Fi reconnecting after resume.

Test tooling: `omap_wdt.keep_in_suspend=1` (a small test patch, not in the tree) kept WDT2 counting
through suspend so a hang ended in a warm reset, and ramoops then kept the log. The watchdog timeout
has to outlast the longest sleep, or every long sleep ends in a reset.

## Camera

OV5680 on I2C2 (0x36) feeding CSI2-A, through mainline's old `omap4iss` staging driver (removed after
6.12) ported to 6.18, opt-in through `glass.camera.enable`. Sensor detection, the clock (auxclk1), power and the CSI-2 link work: frames
decode at about 56 fps with no lane or ECC errors.

Open: the CSI2 output FIFO overflows continuously, and only one buffer ever gets a partial frame.
Ruled out so far: the ISS clock rate, ISS and CSI2 standby modes, the CAM clock domain's static
dependencies, CPU idle states, and CSI2 burst/posted-write settings. No L3 errors are logged. Next
ideas: how the CAM initiator reaches memory on this HS chip (stock drove the ISS only through the
Ducati M3 and TILER buffers) and buffers below 0xb0000000.

## Other hardware

- **Microphone:** records only about 9 dB above its noise floor. Stock ran it through the ABE DSP,
  which mainline lacks.
- **Winks:** the glasshub MCU's own wink detector stays silent without stock's per-user
  calibration. The showcase detects winks in software from the raw eye-sensor reading.
- **Upper GiB of RAM:** the bootloader reports 2 GiB, but writes above 1 GiB abort (secure
  carveouts). Plan: map out the bad ranges with a RAM test, then reserve only those.
- **GPU:** killing a GL client mid-frame and starting another at once has hung the Glass once.
- **Colour after a warm reset:** the display has come up blue after a watchdog (warm) reset.
  Probably display FPGA state that survives the reset.
- **Idle power:** cpufreq stays at 800–1008 MHz, and Wi-Fi's SDIO interrupt fires about 50 times a
  second.
- **TWL6030 differences from stock:** CLK32KG off, VMMC and VDAC on. None affect anything that works.
