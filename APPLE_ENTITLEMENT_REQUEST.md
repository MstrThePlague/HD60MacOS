# Requesting Apple's DriverKit entitlements

Today the driver only loads with SIP disabled and `amfi_get_out_of_my_way=1`, because its
entitlements are self-signed. To run with SIP on, Apple has to grant the entitlements to your
developer team. This file is the draft for that request.

## What you need first

- A paid **Apple Developer Program** membership (individual is fine). A free account cannot be
  granted DriverKit entitlements.
- Your team ID (developer.apple.com → Account → Membership details).
- Bundle IDs under your control. The IDs below use this repository's `io.github.mstrtheplague`
  prefix; if you are requesting for your own team, substitute your own prefix everywhere (see
  README.md, Building).

## Where to submit

Sign in at developer.apple.com and use Apple's DriverKit / System Extension entitlement request form
(search the developer site for "request DriverKit entitlement" if its menu location has moved).
Apple reviews each request by hand, and turnaround varies.

## Entitlements to request

| Entitlement | Value | Why |
|---|---|---|
| `com.apple.developer.driverkit` | true | Base DriverKit entitlement for the dext |
| `com.apple.developer.driverkit.transport.pci` | `IOPCIPrimaryMatch` = `0x038012ab` | The driver matches the capture card's PCI function (vendor 0x12ab, device 0x0380) |
| `com.apple.developer.driverkit.userclient-access` | `io.github.mstrtheplague.HD60Probe.Driver` | Lets the player app open the driver's user client |
| `com.apple.developer.system-extension.install` | true | Lets the installer app activate the dext |

Do not ask for `com.apple.developer.driverkit.allow-any-userclient-access`: it would let any
process open the driver, and with the userclient-access entitlement on the player and hd60view it is
unnecessary. `Driver/Driver.entitlements` does not use it.

## Draft text for the request

> **Product:** HD60 Pro driver for macOS (personal, non-commercial project).
>
> **Hardware:** Elgato Game Capture HD60 Pro, a PCIe HDMI capture card (PCI vendor 0x12ab, device
> 0x0380, subsystem 0x1cfa:0003 and siblings). Elgato has never shipped a macOS driver for this card,
> so it is unusable on Apple Silicon Macs without one. I use it in a Thunderbolt 3 PCIe enclosure.
>
> **What the dext does:** a PCIDriverKit driver that maps the card's two BARs, talks to the card's
> on-board processor through its command mailbox, initialises the HDMI receiver, registers DMA
> buffers, and receives H.264 video and PCM audio from the card's hardware encoder via MSI
> interrupts. A companion app (in the same team) opens the dext's user client, maps the shared buffers
> and displays the live video and audio in a window. The dext does not touch any other device and does
> not modify card firmware.
>
> **Why DriverKit:** the card is a PCI device with no class driver on macOS; a kext is not
> appropriate on Apple Silicon. The dext matches only the card's PCI ID.
>
> **Entitlements requested:** com.apple.developer.driverkit; com.apple.developer.driverkit.transport.pci
> with IOPCIPrimaryMatch 0x038012ab; com.apple.developer.driverkit.userclient-access for
> io.github.mstrtheplague.HD60Probe.Driver; com.apple.developer.system-extension.install for the installer app.
>
> **Status:** working today with development-signed builds (SIP disabled); I would like to run it with
> SIP enabled.

## After approval

1. In the developer portal, create explicit App IDs for `io.github.mstrtheplague.HD60Probe`,
   `io.github.mstrtheplague.HD60Probe.Driver` and `io.github.mstrtheplague.HD60Player`, and enable the granted capabilities.
2. Create provisioning profiles for each and let Xcode sign with them (add `DEVELOPMENT_TEAM: <your
   team ID>` to `project.yml` and switch it from manual signing without profiles to automatic or to
   the new profiles).
3. To give the app to anyone else you also need a Developer ID certificate and notarization;
   development profiles only work on registered Macs.
4. Then undo the development setup (see the end of SETUP.md): `systemextensionsctl developer off`,
   remove the boot-arg, and re-enable SIP in Recovery.
