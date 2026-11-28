# HD60 Pro on macOS: findings so far

## Hardware seen from the Mac (Razer Core X, TB3)
- Enclosure authorized, PCIe tunnel up, link x1 @ 2.5 GT/s.
- Card enumerates as `pci12ab,380`, subsystem `1cfa:0003`, no driver bound.
- BAR0 (mailbox, ~1 MiB per reference RE) and BAR5 (4 KiB config) seen in `assigned-addresses`.
- MSI capability present. IOMMU (DART) is always in the path on Apple Silicon.
- DriverKit needs entitlement `com.apple.developer.driverkit.transport.pci`. SIP is currently enabled.

## Installer contents (Game_Capture_HD60_Pro_1.1.0.177.exe)
NSIS archive: `MZ0380.X64.SYS` (WDM/KS driver), `MZ0380.*.AX` (DirectShow filters),
`MZ0380.HD.HEX` / `MZ0380.SD.HEX` (gzip firmware blobs), `GameCaptureHD60Pro.inf`.
Matching IDs: `PCI\VEN_12AB&DEV_0380&SUBSYS_{00031CFA,00051CFA,00061CFA,12ABF5CF}`.

## Key external reference
https://github.com/Wolffyx/hd60pro-linux-driver (GPL; the README says GPL-2.0-or-later, but `src/mz0380-mst3367.c`,
which the receiver init is ported from, is GPL-2.0 only. Experimental, unverified by us).
Claims: card has its own ARM SoC booting from onboard flash; the host does NOT upload firmware;
host talks to it through a BAR0 command mailbox (doorbell 0x800, opcode at 0x04, status at 0x2c,
event word at 0x30 which must be acked: BAR5[0xdc]=2, BAR0[0x30]=0, BAR0[0x00]=0x400).
H.264 capture works in OBS on Linux; raw I420 reported working; audio and other resolutions not done.
Caveats from that README: repeated encoder "spawns" can wedge the mailbox until mains power is removed.
Any port derived from it inherits the GPL; because of mz0380-mst3367.c this project is GPL-2.0-only.

## Our own analysis
Ghidra (headless, auto-analysed) on `MZ0380.X64.SYS`, used to cross-check the Linux repo's register claims.
Function names below (FUN_xxxxxxxx) and line numbers refer to that local, unpublished analysis.

## Cross-check: Linux repo claims vs our driver (1.1.0.177, 2017-10-24)
Our `MZ0380.X64.SYS` (3.9 MB, sha1 e6ad17a2…) is an OLDER build than the repo's `e60MZ0380.X64.SYS` (3.7 MB).
Function addresses differ; comparison is by behaviour. Our FW.TXT says `00.77`; theirs reports `01.11`.

| Claim | Our driver | Where |
|---|---|---|
| ctx+0x108 = BAR0 mailbox, ctx+0x110 = BAR5 | Confirmed | throughout |
| Command: words to BAR0+0x04.., doorbell 0x800 at BAR0+0x00 | Confirmed | FUN_000958b0 etc. (inlined everywhere) |
| Poll STATUS BAR0+0x2c bit0, ~50 ms | Confirmed (500 x 100 µs, theirs says 50 x 1 ms) | FUN_000958b0 |
| Results read back from BAR0+0x0c..0x28 | Confirmed | FUN_000958b0 |
| Failure latch after N consecutive timeouts | Ours latches at **10**, theirs says 100 | ctx[0x17380]+0x12e0 |
| Event word BAR0+0x30; ack = BAR5[0xdc]=2, BAR0[0x30]=0, BAR0[0]=0x400 | Confirmed, exact order | FUN_00011f20 |
| Event serviced by 1 ms polling thread | **Differs**: ours is a real ISR via IoConnectInterrupt; returns 0 if word is 0 or 0xffffffff | FUN_00011f20, line ~2592 |
| Event bits: [15:8], [7:0], [23:16] dispatch DPC classes | Confirmed | FUN_00011f20 |
| BAR5[0x30]=BAR0phys+4, BAR5[0x38]=BAR0phys+0x5f | Confirmed | ~line 81972 |
| FW download: op 0x0b(size), blob to BAR0+0x60, op 0x0c, check BAR0+0x08==0 | Confirmed. Waits 5 s for 0x0b, **60 s** for 0x0c, then 100 ms | FUN_000983c0 |
| Base firmware ops 0x0e/0x0f | Present (MZ0370/0371/0381 LOADER/ZIMAGE/ROOTFS only, not MZ0380) | FUN_00097dc0 |
| Op 0x0a GET_BOARD_VERSION, success STATUS==0xaaaaaaaa, version in BAR0+0x08/0x0c | Confirmed | HwInitialize ~line 83052 |
| Upload is version-gated | Confirmed: uploads HD.HEX only if card version != FW.TXT. Subsys 1cfa → HD (not SD) | ~line 83107 |
| HD.HEX = gzip tar of ARM Linux userland incl. `drivers/ep.ko` | Confirmed locally (`yuan_demo_sdi/`, ep.ko, tinyvenc5/7, video_capture_mgr) | |
| Opcodes 0x1a/0x1b/0x1e/0x1f/0x29/0x2a/0x2d/0x31 used | All present | constant scan |
| POST_PROC fields incl. osd/mirror/flip | **Differs**: ours prints only mask/i/fps/skip/avg/di (older, shorter struct) | FUN_0009b690 |
| BAR0 is 1 MiB | **Differs on this Mac**: card's BAR0 is 32 MiB (ioreg). Repo found only 0x04..0x5c (+0x60 fw aperture) backed | ioreg |
| DMA: contiguous buffers below 4 GB | Confirmed generic Yuan SDK allocator: 128 MB windows < 4 GB, some 4 MB / 1 MB aligned | ~lines 2405-2545 |

Other findings not in the repo:
- HwInitialize runs a challenge-response against I2C chip 0xa2/0xa3 (seed 0x12345678, 4 XOR keys).
  It only sets driver-global flags that gate a code path; the Linux driver works without it, so likely not needed.
- How the card learns DMA buffer addresses (which opcode carries them) is not yet traced in our build.

Implications for macOS:
- Mailbox/handshake is consistent across both driver versions, so it's a safe first target.
- DriverKit must constrain DMA IOVAs to 32 bits (IODMACommandSpecification maxAddressBits = 32);
  4 MB alignment of IOVA may need checking.
- Firmware version matters: decide whether to read the card's running version (op 0x0a) and leave it alone
  (repo approach) rather than uploading 0.77.
- MSI/INTx: Windows uses a line-based ISR; on macOS use an IOInterruptDispatchSource and the same ack.

## DMA trace: how Windows tells the card where buffers are (our build)
All in HwInitialize (FUN_000abdf0, ~lines 82470-82646), once at device start, BEFORE any SET_VIC/streaming.
No DMA registers are programmed directly; every buffer address goes through the mailbox.

Command shape (12 words: opcode + 11), written to BAR0+0x04.. then doorbell 0x800, completion via EVENT bit11 (5 s wait):
`[op, channel, size_bytes, hi0, lo0, hi1, lo1, hi2, lo2, hi3, lo3]`  (four buffers, high dword first)

Sequence for HD60 Pro (device 0x380, subsys vendor 1cfa; not the "2/3" SD-board branch):
| op | ch | size | buffers (ctx phys fields) | role (per repo) |
|---|---|---|---|---|
| 0x02 | 0 | 0x466000 | +0x190, +0x1a0, +0x1b0, +0x1c0 | raw video slots 0-3 |
| 0x08 | 0 | 0x466000 | +0x1d0 … +0x200 (only if 4 extra buffers allocated) | raw video slots 4-7 |
| 0x03 | 0..7 (8 cmds) | 0x2000 | common buffer + ch*0x8000 + {0,0x2000,0x4000,0x6000} | small per-channel buffers (likely audio/records) |
| 0x04 | 0 | 0x34bd00 | +0x390 … +0x3c0 | encoded (H.264) main stream |
| 0x05 | 0 | 0x34bd00 | +0x590 … +0x5c0 | encoded sub stream |
(0x655000 instead of 0x466000 on MZ0370/0371 only.)

Frame completion: ISR (FUN_00011f20) acks EVENT and queues DPC FUN_00012130; consumer FUN_0009e750 reads
per-channel slot tokens from BAR0+0x40/0x44/0x48 (video) and +0x4c (audio). Matches repo (M138/M209).
Raw slot layout per repo M209: planar Y, U, V contiguous; at 1080p60 (fw=7) frame = 0x2f7600 bytes (I420).

Buffers are physically contiguous (MmAllocateContiguousMemorySpecifyCache). Addresses are passed as 64-bit hi/lo
pairs, and the Linux driver reports working with IOVAs above 4 GB, so a 32-bit IOVA limit may not be needed;
verify on hardware. On macOS each buffer must map to ONE contiguous IOVA range (single DART segment).

All of this matches the Linux repo's account; no contradictions found in the DMA path.

## Probe driver (2026-10-16)
`Driver/` + `App/`, generated by `project.yml` (XcodeGen), built and signed by `build.sh`
(output in ~/Library/Developer/HD60Probe because iCloud xattrs in ~/Documents break codesign).
Builds clean. **FIRST CONTACT 2026-10-16: it works.** Loaded on the Mac, attached to the card via the Core X, and:
- BAR0 = 32 MiB (memoryIndex 0), BAR5 = 4 KiB (memoryIndex 1). BAR0 bus/IOVA address 0x02000000 (below 4 GiB, so the 32-bit notify pointers are fine).
- Notify pointers written; CMD_INIT answered on attempt 1; EVENT 0x800 arrives and is acked.
- GET_BOARD_VERSION: card is running firmware **1.11** (same as the Linux repo's card; the installer's FW.TXT says 0.77, so never upload it).
- The open DART/enclosure routing risk did not materialise.
Gotchas hit: the dext must be built **arm64e** (arm64 gives "Exec format error"); dext logs appear under the
kernel process in the unified log (use `log show --predicate 'eventMessage CONTAINS "HD60Probe:"'`); zsh's `log` builtin
shadows /usr/bin/log. See SETUP.md.
Open risk: the card is told its own BAR0 bus address via the notify pointers. If its writes to
that address go upstream to the Mac instead of being routed back by the enclosure's switch, the
DART will block them and CMD_INIT will time out. The probe's log will show this.

## Steps 1 and 2 on hardware (2026-10-16, probe v3)
Step 1, HDMI receiver, read-only: GPIO_READ (op 0x14, mask ffffffff) word 0x0c = 000e7d30 -> pin 9 (receiver reset, active low)
is LOW and pin 3 (enable) is LOW. All sampled MST3367 bank0 registers (I2C 0x9c via op 0x1a) read 0, so the receiver is held in
reset and cannot report a signal yet. Signal detection therefore needs the bring-up sequence (GPIO reset release, ~200 register
init writes, EDID load, HPD) from the Linux repo's mz0380-mst3367.c; not attempted.

Step 2, buffer registration: 17 buffers (~64 MB) allocated with IOBufferMemoryDescriptor, each mapped by IODMACommand
(maxAddressBits 32) as ONE contiguous segment, IOVAs 0x80000000-0x83e1f000 (all < 4 GiB). All 20 commands (op 02, 08, 03 x8, 04, 05;
12 words each, 10 params so completion is via EVENT bit11) completed in ~6 ms each. 2 s later 0 of 15,824 sampled pages had changed
(no capture started, as expected) and the card still answered GET_BOARD_VERSION (fw 1.11).
Caveats: "result word" logged for SET_BUF is BAR0+0x08 = PARAM1, which is the channel echo, not a status; completion is only proven
by the event. After a Core X replug, CMD_INIT needed 11 attempts (~8 s) before answering; keep the retry loop.

Operational lessons: replacing a running dext with a new version deadlocks ("Failed to terminate dext, it is being replaced");
fix was `sudo kill <dext pid>` then replug the Thunderbolt cable to force a rematch. Next time: deactivate (and wait) before
installing a new build, or kill the old pid first.

## Step 3: HDMI receiver bring-up (2026-10-16, probe v5): SIGNAL LOCKED
Ported from the Linux repo (mz0380-mst3367.c, GPL-2.0): GPIO reset sequence, register init (~250 I2C writes via op 0x1a/0x1b), HPD.
- With the default GPIO direction sense the receiver stayed silent; retrying with the inverted sense (GPIO_DIR data = 0) revived
  it. So on this card `gpio_dir_invert = true`. Skip the first attempt next time.
- Brought up WITHOUT any EDID push, a MiSTer FPGA source locked immediately: R55=fc/7c, hperiod=0x0de7, vperiod=0x0825,
  vtotal=750, htotal=1650, hactive=1280, progressive -> 1280x720p60 (1650*750*60 = 74.25 MHz).
- The EDID push (op 0x1f to I2C 0xA0) times out on this card, and in the previous run (v4, where it ran before HPD)
  the receiver then returned 0xff for every register for the rest of the session. v5 only attempts it if the
  no-EDID attempt fails to lock. Treat the EDID push as harmful until proven otherwise; sources apparently
  transmit without it (MiSTer at least).
- Replacing a running dext still needs `sudo kill <pid>` of the old dext then a Thunderbolt replug each build.
  `systemextensionsctl uninstall` without sudo does nothing; deactivation needs an interactive admin prompt.

## Step 4: FIRST VIDEO FRAMES (2026-10-16, probe v10) 
Single capture attempt from the MiSTer at 1280x720p60, 3rd encoder spawn of this power cycle (v8 and v9 got nothing).
Sequence (Linux validated order, all via mailbox): STOP(all)+1.9 s, SET_BUF op02/op08 (raw banks) + op04 (H.264 window), SET_VIC fw=7,
re-register op04, enc_stat=0, SET_AIC, SET_ENC main+sub (op 0x2d), SET_PREVIEW_PARAMS (op 0x31, mask bit0, skip 29), seed tokens, op 0x06.
The missing piece in v8/v9 was the receiver's POST-LOCK OUTPUT COMMIT (mstCommitOutput): auto-position off, BANK2:07 bit4
timing-latch pulse, 0xb2=0, 0xab freeze, 0xb0 = (b0&0xc2)|0x21 (EMBEDDED sync; init leaves 0x20 external sync, which gives no
frames at all), unfreeze, CSC 0x92 (0x40 for RGB source). With it: 68 EVENT=0x1 events in 6 s, tokens cycling a5a5a5a0..3.
Result in the 512 MB pool: whole I420 frames landed EXACTLY at the registered addresses (no offset): pool+0x0..+0x152000 and
pool+0xd50000..+0xea2000 (op02 bank, buffers 0 and 3), each 0x152000 >= expected 0x151800 = ALIGN16(1280)*720*3/2. Luma min 11 max 254
mean 128 (real picture). Encoded H.264 landed at pool+0x4000000 (444 KB). Card healthy after STOP.
Open items: the ASCII preview was redacted by os_log (use %{public}s); the DART fault at DVA 0x90000000 is the card's first write at
CMD_INIT (every run, harmless). NOTE: HD60ProbeCapture is true in Info.plist, so every replug/boot re-runs capture = another spawn.
Budget: 3 spawns used this power cycle; recovery for a wedged card is removing Core X power for ~10 s.

## Step 5: viewer, first picture (2026-10-16, driver v12 + Tool/hd60view)
Driver now has a user client (HD60ProbeUserClient): selector 0 = one capture (costs one encoder spawn), client memory type 0 = the
128 MB frame pool. `hd60view [dir]` triggers it, maps the pool, converts I420 (BT.709 limited) and writes PNGs.
Lessons: (1) bus mastering MUST be on for the whole capture (the probe turns it off after Start); with it off the card's writes fail,
the PCIe link dropped, every register read 0xffffffff, and macOS re-enumerated the card ~16 s later (card came back fine, fw 1.11).
(2) the dext log shows only in `log show` under the kernel process; (3) a dead connection shows up as 0x10000003 (MACH_SEND_INVALID_DEST).
Result: 44 events, one whole 1280x720 frame (buffer 3, 0x152000 bytes) -> captures/hd60-frame-3.png: grey noise with a vertical
gradient = the MiSTer screensaver (confirmed visually). Colour/geometry of a real picture are not yet verified.
Spawns used this power cycle: about 5 (one session may have reset when the link dropped).
`hd60view --dump file [n]` writes raw buffer n from the last capture without a new capture.

## Step 6: LIVE VIDEO PLAYER (2026-10-16, driver v14 + Tool/hd60player)
Driver: user-client selectors 1 (start stream: same validated sequence as the capture, post mask 0, main bitrate 12 Mbit), 2 (stop),
3 (wait one card event, ack it). The driver also stops the stream when the client goes away (events must always be acked).
App: maps the pool, scans the four H.264 slots (header: [0]=len, [3]=slot id (idx+1), [4]=len copy, payload at +4096, Annex B),
feeds AVSampleBufferDisplayLayer (hardware decode, DisplayImmediately), marks consumed slots by zeroing header words 0/3/4.
KEY FIX: after the app has copied a slot the driver must write 0 to BAR0+0x50 (enc_stat). Without it the card encodes ONE frame
and skips the rest (slot 1 header len 0, slots 2/3 never written). The driver does it at the start of the next wait call.
Result: 60.0 frames/s steady, 720p60, screensaver noise content ~170 Mbit/s (incompressible noise; real content will be far smaller).
Not done: audio (SET_AIC is sent, audio window not registered), source changes/no-signal handling, 1080p60 test, latency measurement.

## Step 7: AUDIO WORKS, signal handling, crash lessons (2026-10-16, driver v16 + hd60player)
Audio: SET_AIC with the AUDIO layout word0 = 0 | (2<<8) | (16<<16) (NOT the legacy layout) plus op 0x03 buffers registered like Windows
(channels 0..7, four 0x2000 slots each, base pool+0x6000000 + ch*0x8000). Audio events = EVENT bits 16..19 (one per slot, ~46/s),
tok 0x4c = slot; each slot gets 4096 bytes of S16LE stereo 48 kHz on channel 0 only. Player pushes each slot into AVAudioEngine.
Digital silence (peak 0.000) was the screensaver/silent source; Gradius demo audio gave peak ~0.14 and audible sound. The card's
audio capture app is started by EVERY SET_AIC and never stopped (per Linux notes): do a Core X mains power-cycle before judging audio.
Signal handling: driver polls R55 when idle >100 ms; reports 4 (lost) / 5 (restored; re-runs mstCommitOutput). Player shows an overlay
and restarts the capture if frames do not resume in 3 s (8 s with no signal info). A source mode change (MiSTer went 720p -> 1080p
after a reset) is picked up automatically on restart.
Noise content at 1080p (~165 Mbit/s) overwhelms the card's encoder (bursts/stalls); real content is fine (3-30 Mbit/s).
Crash lesson: the driver used to stop the stream whenever ANY client disconnected; my diagnostic tool did that to the running player
(player then crashed on UInt64(negative kern_return)). Now only the starting client can stop it; player restarts on driver errors.
Diagnostics: `hd60view --diag` dumps receiver BANK1/BANK2 regs (HDMI vs DVI at B1[01] bit2); `--raw off len file` dumps pool memory.
Open: artifacts (smearing in motion) under investigation (settle delay + verified copy added in the player; 'unstable copies' counter),
frame rate dipping to ~50 on some content, polling wakeups (macOS flags ~600 wakes/s), audio/video sync, packaging/entitlement.

## Step 8: the "smearing" was encoder quality (2026-10-16, driver v17)
Screenshots (screencapture -x a.png b.png captures every display; the player was on the second one) showed halos around text and
speckled, ragged sprites in Gradius at the default quantizer 24 (the Windows value). The quantizer is live-adjustable:
selector 5 (or HD60_QP at start) sends SET_ENC main with a new quality. Sweep with HD60_SWEEP=1 on moving content:
QP 12 = 14.4 Mbit/s, 18 = 9.0, 24 = 6.3, 32 = 2.7, 44 = 0.87 (lower number = finer; effective immediately, no restart).
At QP 6 the picture is crisp at 7-9 Mbit/s. Default is now 6. Keys: [ finer, ] coarser (steps of 2), Up/Down volume, M mute.
Also fixed on the way: wipe each H.264 slot after reading and require the middle/tail of a frame to be non-wipe pattern before
accepting it (late tails happen ~2 per 2000 frames); no signal-lost event occurs when a MiSTer reboots (HDMI link stays up).

## Step 9: adaptive quantizer (2026-10-16, player only)
After a MiSTer reboot the menu core's animated NOISE background made every frame ~1 MB at QP 6; the player rejected all of them
(limit was the declared slot size 0x97f00) -> black window. The card writes up to ~1 MiB per slot regardless of the declared size.
Player now: target QP = user setting (default 6); any frame > 700 KB -> QP += 6 at once (rate-limited 250 ms); frames within 64 KB of
the 1 MiB slot are dropped and the decoder waits for the next keyframe; when the per-second max frame < 250 KB for 2 s, QP steps
back down by 2 towards the target. Verified: menu noise settles at q24 (~50 fps, encoder-limited), Gradius returns to q6 at 60 fps.
Title bar shows fps and current quantizer.

## Step 10: git, interrupts, modes, EDID (2026-10-17, driver v18/v19)
- Git: local repo. The Elgato installer (*.exe), captures/ and the generated xcodeproj are ignored.
- Interrupts: DriverKit only offers MSI for PCI devices (IOInterruptDispatchSource docs), although Windows and Linux use INTx.
  ConfigureInterrupts(kIOInterruptTypePCIMessaged) -> index 0 type 0x10000. The ISR (driver default queue) reads/acks EVENT,
  hands the encoder slot back (BAR0+0x50 = 0) on video events and pushes each event to the player with AsyncCompletion
  (selector 7 subscribes via IOConnectCallAsyncScalarMethod). A 200 ms IOTimerDispatchSource checks receiver lock when no frame
  has arrived for 150 ms and notifies status 4/5. One IOLock serialises the mailbox between ISR, timer and user-client calls.
  Self-test after start: if GetLastInterrupt shows no MSI in 1.5 s, the driver falls back to polling (selector 3).
  Result: MSI works on this card; driver wakeups 600/s -> ~162/s (about one per event), driver CPU 2.1% -> 0.7%.
  Java (Ghidra) crashes with SIGBUS in CodeHeap::allocate while amfi_get_out_of_my_way=1 is set; use radare2 instead.
- Modes: detectMode accepts any progressive mode whose vtotal matches 1125/750/1066/806/628/625/525 (+-3) at 23-62 Hz; width
  from the receiver's active-pixel counter (BANK2 0x28/0x29). Encoder selector fw = 7 above 30 fps, 6 at/below (Windows rule).
  Only 720p60 and 1080p60 have been tested on hardware.
- EDID: Windows reads/writes EDID through a microcontroller at I2C 0x66 (mailbox op 0x20: word dev|dir<<8|len<<16 + 32 bytes;
  read protocol ab 03 12 34 5c -> 51 10 35, then 55 <off> + 16-byte reads, exit ab 03 cc .. -> 51 10 31, 00 00). But Windows only
  probes for that MCU when subsystem vendor low byte is 0xfa with subsystem ID 7, or the low byte is 57/67/c7/58/68/c8.
  This card is 1cfa:0003: no MCU (our probe got no answer), so its EDID is fixed and not host-programmable. Sources lock without
  any EDID push (consistent with Linux and the Windows traces). hd60view --edid reports this on such boards.
- APPLE_ENTITLEMENT_REQUEST.md: the draft request for running with SIP enabled.

## Step 11: two bugs found by a MiSTer reboot, and window sizing (2026-10-17, driver v20)
- Player: the "no video for 3 s / 8 s -> restart capture" check only ran on event timeouts; after a source reboot the encoder
  stalls but AUDIO events keep arriving (~47/s), so the check never ran. Now checked on every pass.
- Driver deadlock (v18/v19): streamStop held the IOLock while calling irq->SetEnable(false), which waits for in-flight
  interrupt handlers; the handler was blocked on IOLockLock -> both stuck, and the next IOServiceOpen hung (player in state UN).
  v20: the handler uses IOLockTryLock and skips when busy (the lock holder's sendCommand services events, and the 200 ms timer
  services anything left), and sources are disabled only after the lock is released.
- Player View menu: Actual Pixels (1:1 device pixels), 100% (points), 200%, Fit to Screen, Full Screen; remembered in
  UserDefaults ("scaleMode") and applied on every (re)start, so a source resolution change resizes the window.

## Step 12: preparing the public release (2026-11-28, driver v22)
- Bundle IDs moved from a personal prefix to `io.github.mstrtheplague` (driver
  `io.github.mstrtheplague.HD60Probe.Driver`); the team ID is no longer in `project.yml`.
- The dext no longer has `allow-any-userclient-access`: only binaries signed with the userclient-access
  entitlement for the dext may open it (player and hd60view). The first client to subscribe to events or
  start the stream controls the card; start, wait, live quality and subscribe from any other client are refused.
- `HD60ProbePoolMB` is clamped to 97-1024 MB so every registered buffer lies inside the pool; the player
  checks the mapped pool size against the layout the driver reports.
- Licence corrected to GPL-2.0-only (see the Linux repo note above).

## Rough macOS plan
1. PCIDriverKit dext: map BAR0/BAR5, program BAR5 notify pointers, CMD_INIT handshake, ack events.
2. Verify mailbox claims on hardware (GET_BOARD_VERSION, register read via ops 0x1a/0x1b).
3. DMA frame path via IODMACommand/DART; MSI or polling.
4. CoreMediaIO camera extension for video; AudioDriverKit for audio.
