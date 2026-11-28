# HD60 Pro for macOS

A DriverKit driver and player that make the **Elgato Game Capture HD60 Pro** (a PCIe HDMI capture
card) work on Apple Silicon Macs, in a Thunderbolt 3 PCIe enclosure. Elgato never released a
macOS driver for this card.

The player shows the card's HDMI input live in a window with sound: low latency, 60 fps, hardware
H.264 decode, and audio in sync.

> **Status:** personal project, working on one setup (MacBook Air, macOS 27, Razer Core X,
> HD60 Pro subsystem `1cfa:0003`, MiSTer FPGA as the source). It runs only with SIP disabled and
> AMFI relaxed, because the DriverKit entitlements are self-signed. **That weakens the security of
> the whole Mac**; read the [security warning in SETUP.md](SETUP.md#security-warning-read-this-first)
> before installing. See [APPLE_ENTITLEMENT_REQUEST.md](APPLE_ENTITLEMENT_REQUEST.md) for the route to
> running with SIP on. No warranty: use at your own risk.

## What's here

| Path | What it is |
|---|---|
| `Driver/` | The PCIDriverKit dext (`io.github.mstrtheplague.HD60Probe.Driver`): firmware handshake, HDMI receiver bring-up, DMA buffers, encoder/audio start, MSI interrupts, user client. |
| `App/` | `HD60Probe.app`, which installs/activates the dext. Keep it in /Applications. |
| `Tool/hd60player.swift` | `HD60 Player.app`, the viewer. |
| `Tool/hd60view.swift` | Diagnostics (`--diag`, `--edid`, `--raw`). |
| `Icons/` | App icons, drawn in code (`make_icons.swift`). |
| `build.sh` | Builds and signs everything into `~/Library/Developer/HD60Probe`. |
| `SETUP.md` | One-time setup (SIP, boot-arg), installing, daily use. |
| `NOTES.md` | Reverse-engineering notes and the full development log. |

## Supported sources

Progressive HDMI from 480p to 1080p at 23-62 Hz (720p60 and 1080p60 tested). Interlaced sources
are not supported. The card presents its own fixed EDID.

## Building

Needs Xcode (DriverKit SDK), XcodeGen (`brew install xcodegen`) and an Apple Development signing
identity. Then `./build.sh`, and follow SETUP.md. If you request Apple's entitlements for your own
team, use your own bundle IDs: change `bundleIdPrefix` and the IDs in `project.yml`, `build.sh`,
`App/main.swift` and `Tool/Tool.entitlements`.

## Credits

- **Wolffyx/hd60pro-linux-driver** (GPL): the reverse-engineered register model, mailbox protocol,
  buffer layout, capture start sequence and MST3367 receiver initialisation that this driver ports.
  The receiver initialisation comes from its `src/mz0380-mst3367.c`, which is GPL-2.0 only.
  https://github.com/Wolffyx/hd60pro-linux-driver
- **hdcapm** by Steven Toth (GPL): the MST3367 init sequence the Linux driver credits.
- Behaviour cross-checked against Elgato's Windows driver `MZ0380.X64.SYS` 1.1.0.177 for
  interoperability. No Elgato code, firmware or EDID data is included; the installer is not part of
  this repository.

Elgato, Game Capture and HD60 are trademarks of their respective owners. This project is not affiliated
with or endorsed by Elgato.

## Licence

GPL-2.0-only (see [LICENSE](LICENSE)). The driver is derived from GPL-2.0 work, so the project as a
whole is distributed under version 2 of the GPL only.
