# Setting up the HD60 Pro driver and player

The driver is a DriverKit extension (`io.github.mstrtheplague.HD60Probe.Driver`) inside a small
installer app (`HD60Probe.app`). When the HD60 Pro is attached it maps the card's registers,
handshakes with the card's firmware and brings up the HDMI receiver. When `HD60 Player.app` asks, it
registers DMA buffers, starts the card's H.264 encoder and audio capture, and passes the card's events
to the player. It never uploads or changes the card's firmware.

## Security warning: read this first

The driver needs `com.apple.developer.driverkit.transport.pci`, an entitlement Apple grants only on
request. Without an Apple-issued profile, macOS loads the driver only with **System Integrity
Protection (SIP) disabled** and **AMFI's checks relaxed** (`amfi_get_out_of_my_way=1`). That lowers the
security of the whole Mac, not just this driver:

- With SIP off, processes running as root can modify protected system files and load extensions that
  macOS would normally refuse.
- With `amfi_get_out_of_my_way=1`, macOS stops validating code signatures and entitlements: any
  program can run with a self-made signature and give itself restricted entitlements, including the
  one that opens this driver (and with it, read the captured video and audio).
- Some software refuses to run in this state (for example apps that check system integrity).

Only do this on a Mac where you accept that risk, and undo it when you stop using the card (see
[Undo everything](#undo-everything)). [APPLE_ENTITLEMENT_REQUEST.md](APPLE_ENTITLEMENT_REQUEST.md) describes
the route to running with SIP on.

## One-time setup

1. **Disable SIP** (Recovery):
   - Shut down. Hold the power button until "Loading startup options", choose
     **Options → Continue**, sign in.
   - **Utilities → Terminal**, run `csrutil disable`, confirm, then restart.

2. **Relax AMFI and allow developer extensions** (normal macOS Terminal).
   First check for existing boot-args. If any are printed, note them, keep them, and add the new
   one with a space:

   ```bash
   nvram boot-args
   ```

   ```bash
   sudo nvram boot-args="amfi_get_out_of_my_way=1"
   ```

   ```bash
   systemextensionsctl developer on
   ```

   Restart.

## Build, install, activate

Needs Xcode (with the DriverKit SDK), XcodeGen (`brew install xcodegen`) and an Apple Development
signing identity in your keychain. If you have several, pick one with `IDENTITY="Apple Development: …" ./build.sh`.

```bash
./build.sh
```

The output goes to `~/Library/Developer/HD60Probe` (outside `~/Documents`, because iCloud's file
attributes there make `codesign` fail). Copy both apps to /Applications:

```bash
ditto ~/Library/Developer/HD60Probe/Build/Products/Release/HD60Probe.app /Applications/HD60Probe.app
```

```bash
ditto "$HOME/Library/Developer/HD60Probe/HD60 Player.app" "/Applications/HD60 Player.app"
```

Optionally, in a second Terminal tab, watch the driver's log:

```bash
log stream --info --predicate 'eventMessage CONTAINS "HD60Probe"'
```

Activate the driver:

```bash
/Applications/HD60Probe.app/Contents/MacOS/HD60Probe
```

If it says approval is needed: **System Settings → General → Login Items & Extensions → Driver
Extensions**, enable HD60Probe. The driver starts as soon as it matches the card (enclosure powered
and plugged in). Check that it loaded:

```bash
systemextensionsctl list
```

```bash
ioreg -l -w0 | grep -B2 -A6 '"IOUserClass" = "HD60Probe"'
```

The log shows `RESULT: card is running firmware X.Y` once the handshake succeeds, then the HDMI
receiver bring-up.

## Using the player

1. Plug in the Thunderbolt enclosure (power first, then Thunderbolt). The driver loads by itself and
   brings up the HDMI receiver (about 20 seconds; the card takes ~8 s to answer after power-up).
2. Connect your source to the card's HDMI IN. Progressive modes from 480p to 1080p at 23-62 Hz are
   accepted (720p60 and 1080p60 are the tested ones); interlaced sources are not supported.
3. Open `/Applications/HD60 Player.app`. It takes about 10 seconds to start, then shows the picture and
   plays the audio. Up/Down arrows change the volume (default 1.5x, remembered), M mutes, [ and ] set the picture quality target
   (lower = finer, default 6; the player coarsens it automatically for noisy pictures). Closing the
   window stops the stream. The title bar shows the mode, frame rate and current quality.
   View menu: Actual Pixels 1:1 (Cmd-0), 100% in points (Cmd-1), 200% (Cmd-2), Fit to Screen (Cmd-3),
   Full Screen (Ctrl-Cmd-F). The choice is remembered and the window re-sizes to it whenever the
   source resolution changes.

Only one program controls the card at a time: the player that started the stream. Diagnostics
(`~/Library/Developer/HD60Probe/hd60view`) can run next to it: `--diag` dumps the HDMI receiver
registers, `--edid` reads the EDID on board revisions that have the EDID microcontroller (not the
original 1cfa:0003 HD60 Pro, whose EDID is fixed), and `--raw <offset> <len> <file>` dumps shared memory.

## Updating

Changing only the player needs nothing special: rebuild and copy `HD60 Player.app` again.

After changing the driver, copy `HD60Probe.app` again and run the activation command. Replacing a
running driver can hang ("Failed to terminate dext, it is being replaced"); if it does, find the old
driver's process ID and stop it, then unplug and replug the Thunderbolt cable:

```bash
ps ax | grep -i '[h]d60probe.driver'
```

```bash
sudo kill <pid>
```

## If the card stops answering

Unplug the Thunderbolt cable and the enclosure's power for ~10 seconds. This also clears the card's
audio-capture processes, which every stream starts and none stops. The Linux project reports that
repeated encoder starts can wedge the card until mains power is removed.

## Undo everything

```bash
/Applications/HD60Probe.app/Contents/MacOS/HD60Probe deactivate
```

```bash
systemextensionsctl developer off
```

Then restore the boot-args you noted in step 2. If you had none, delete them:

```bash
sudo nvram -d boot-args
```

Finally, in Recovery Terminal run `csrutil enable` and restart.
