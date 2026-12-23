# RTL8111 Driver for OS X

An open source macOS driver for the Realtek RTL8111/8168 family of PCIe Gigabit Ethernet controllers.

This is a fork of [RTL8111_driver_for_OS_X](https://github.com/Mieze/RTL8111_driver_for_OS_X), created and developed by **Laura Müller ([Mieze](https://github.com/Mieze))**. The driver is her work. This fork builds on version 3.0.4 and concentrates on making the driver reliable with AppleVTD (VT-d) enabled.

It is an independent project: it isn't affiliated with or endorsed by the original author or Realtek. Please report problems with this version here and not to her.

## Why this fork exists

With AppleVTD enabled, a RTL8168H lost its connection at random, mostly under load. The link went down for a few seconds and came back after the driver had reset the chip.

The diagnostics added in this fork showed the same pattern in every failure for which the receive ring was recorded:

- The chip reported a *received master abort*, i.e. it had tried to read from an invalid address.
- The receiver had stopped at the very last descriptor of its ring.
- All buffers and descriptors in use were mapped correctly.

The most likely explanation is that the chip fetches several descriptors at once and reads past the end of the ring. Without an IOMMU nobody notices. With VT-d the access is blocked and the chip's DMA engine stalls.

The fix is to keep an additional, zeroed page mapped behind each ring.

## Changes compared to version 3.0.4

- **Guard pages** behind the receive and transmit rings. This is the fix for the connection drops.
- **Transmit path with AppleVTD:** fixed a race between queueing and completing packets, handle a shortage of mapping resources, delay unmapping of completed packets and always use the mapper assigned to the device.
- **TSO size limit** of 64000 bytes (32000 bytes for the oldest chips), the same values as in Realtek's Linux driver. This is a precaution and unrelated to the drops.
- **DMA diagnostics** in the IORegistry, see below.

These changes have been tested with a RTL8168H under macOS 26 only. Feedback about other chips is welcome.

## Features

- Supports the RTL8111/8168 B, C, D, E, F, G and H.
- Scatter-gather transmit and receive without needless copies. Only small received packets are copied.
- Checksum offload for TCP and UDP over IPv4 and IPv6.
- TCP segmentation offload (TSO) over IPv4 and IPv6.
- Jumbo frames on the RTL8111E-VL and newer.
- Energy Efficient Ethernet (EEE).
- Wake on LAN (**untested** in this fork).
- AppleVTD support under macOS 26.

## Installation

1. Keep a bootable backup of your EFI folder, for example on a USB stick.
2. Remove or disable any other kext for the RTL8111/8168.
3. Copy `RealtekRTL8111.kext` to your boot loader's kext folder. With OpenCore this is `EFI/OC/Kexts`, and the kext needs an entry in `config.plist`.
4. Reboot.

To check which version is running:

```sh
ioreg -r -c RTL8111 -d 1 -l -w0 | grep DriverVersion
```

## Configuration

The options are located in the kext's `Info.plist` under `IOKitPersonalities` > `RTL8111 PCIe Adapter` > `Driver Parameters`. Changes take effect after a reboot.

| Option | Default | Description |
|---|---|---|
| `enableEEE` | `true` | Energy Efficient Ethernet |
| `enableTSO4` | `true` | TCP segmentation offload over IPv4 |
| `enableTSO6` | `true` | TCP segmentation offload over IPv6 |
| `enableCSO6` | `true` | Checksum offload over IPv6 |
| `disableASPM` | `true` | Disable PCIe Active State Power Management |
| `fallbackMAC` | empty | MAC address to use when the chip doesn't provide a valid one |

## AppleVTD

AppleVTD needs a board with working VT-d support and a suitable DMAR table. This fork fixes a problem of the driver and can't make up for faulty firmware. If you get kernel panics, sudden reboots or no connection at all, check your DMAR table for reserved memory regions first or turn AppleVTD off.

## Diagnostics

> **Note:** The diagnostics are temporary. Once the driver's stability has been tested more thoroughly, I will remove the added debugging code to improve performance.

The driver checks for invalid DMA accesses once per second and publishes its findings in the IORegistry:

```sh
ioreg -r -c RTL8111 -d 1 -l -w0 | grep -E 'DriverVersion|RingGuard|TsoLimit|DmaCounters|Last|Diag'
```

| Property | Meaning |
|---|---|
| `RingGuard` | Addresses of the rings and of the pages behind them. `/1` means that the page is mapped. |
| `TsoLimit` | The TSO limits accepted by macOS |
| `DmaCounters` | Packet and error counters. `dmaFaults` and `events` should be 0. |
| `LastDmaFault` | State of the transmitter when an invalid access was detected |
| `LastTxStall` | State of the transmitter when it stalled |
| `DiagNN-*` | Rings, registers and recent packets for the first 8 events |

All values are lost on reboot, so collect them before you restart. Please include this output, your chip and your macOS version when you open an issue.

## Troubleshooting

- **No connection:** try another cable or switch port, and select the medium manually in the network settings.
- **Conflicts with the firmware:** disable network boot and the UEFI network stack in your BIOS setup.
- **Boot flags:** avoid `npci=0x2000` and `npci=0x3000`.
- **Kernel panics after a macOS update:** the driver uses Apple's private network driver interface, so an update may break it. Boot from your backup without the kext and check for a new version.
- **Wake on LAN:** untested in this fork. According to the original project it doesn't work on every machine, and macOS doesn't support waking up from S5.

## Building

The project uses [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK), which isn't part of this repository. Clone it into the root folder first:

```sh
git clone https://github.com/acidanthera/MacKernelSDK.git
```

Then open `RealtekRTL8111.xcodeproj` with a recent version of Xcode and build the `RealtekRTL8111` target.

## Changelog

### 3.0.5 (2026-12-23)

- First version of this fork with the changes listed above.

For earlier versions, see the [original project](https://github.com/Mieze/RTL8111_driver_for_OS_X#readme).

## Credits

- **Laura Müller (Mieze)** wrote the original driver and has maintained it since 2013. If it is useful to you, please consider [supporting her](https://buymeacoffee.com/mieze).
- **Realtek** published the Linux driver on which the hardware specific code is based.
- **Acidanthera** maintains MacKernelSDK.

## License

GPLv2, like the original project. See [gpl.txt](RealtekRTL8111/gpl.txt). The repository also includes the [Apple Public Source License](RealtekRTL8111/APPLE_LICENSE) from the original project. All original copyright notices have been retained.
