**VVS 0.9.6bio**, a fork of [Audbol's Virgil](https://github.com/Audbol/Virgil-Virtual-Soundcard): a free, open-source virtual soundcard for Dante® networks, on the [Inferno](https://github.com/teodly/inferno) engine. Changes: [CHANGELOG.md](https://github.com/Bio00/Virgil-Virtual-Soundcard/blob/v0.9.6bio/CHANGELOG.md).

## New in this release
- **Windows, Linux and Raspberry Pi builds of this fork**, next to macOS.
- Windows and Linux get *event mode*, no idle sleep, latency presets, packet size and *Check for updates*.
- **macOS, new since 0.9.4bio:** *event mode* (pause AirDrop/AWDL, no internet route out of the Dante network, Wi-Fi off; all off by default) and Dante Controller shows the real link speed.
- macOS: installing over an older version no longer leaves Virgil off until the next restart.
- From upstream Virgil 0.8.6 to 0.9.1: Dante network view, a failed start is tried again, shorter capture hand-over, better latency suggestions.

**Tested** on GitHub's machines: installed with the engine running on Windows, Ubuntu 22.04 and macOS (over 0.9.4bio); on Fedora installed only. **Not tried:** any of these builds, macOS included, on a real Dante network; event mode on real Windows and Linux computers; the Raspberry Pi installer. If 0.9.4bio works for you on a live job, keep it until you have tried this one.

## Downloads

| You have | Download | Then |
|---|---|---|
| **Windows 10/11** | `Virgil-*-win64-setup.exe` | Run it. **Virgil Control** opens and stays in the notification area; pick your network interface in Settings. Choose *Virgil* as the ASIO device in your DAW. |
| Windows, no install | `Virgil-*-windows-x64-portable.zip` | Unzip. Run `register-asio-driver.cmd` as administrator, then double-click `virgil-control.exe`. |
| **macOS 11+** (Apple silicon or Intel) | `Virgil-*-macos.pkg` | Open it and follow the installer. Pick *Virgil Virtual Soundcard* in Audio MIDI Setup or your app. |
| macOS, no install | `Virgil-*-macos-portable.zip` | Unzip, run `install-driver.command`, then open **Virgil Control**. |
| **Debian 12+ / Ubuntu 22.04+** | `virgil_*_amd64.deb` | `sudo apt install ./virgil_*_amd64.deb`, then open **Virgil Control** from the applications menu (it also sits in the tray). Apps use the ALSA device `virgil`. |
| **Fedora / RHEL / openSUSE** | `virgil-*.x86_64.rpm` | `sudo dnf install ./virgil-*.x86_64.rpm` (or `zypper install`). |
| Linux, no install | `Virgil-*-linux-x86_64.tar.gz` | Unpack, run `./setup-alsa.sh`, then `./virgil-control`. See `START-HERE.txt`. |
| **Raspberry Pi** (64-bit Raspberry Pi OS 12+) | `Virgil-*-raspberry-pi-installer.sh` | Download it on the Pi, open **Terminal** (don't double-click the file; that opens it in a text editor) and run `bash ~/Downloads/Virgil-*-raspberry-pi-installer.sh`. It installs Virgil, names the device `Virgil-<hostname>`, picks the wired network port, sets the CPU for low latency and starts the service, then tells you how to open the control panel. Use wired Ethernet. |
| Raspberry Pi, package only | `virgil_*_arm64.deb` | `sudo apt install ./virgil_*_arm64.deb` (no automatic setup). |
| Raspberry Pi / arm64, no install | `Virgil-*-linux-arm64.tar.gz` | As for the Linux tarball. |

**Updating:** install the new version on every computer that runs Virgil; its drivers and service must be the same version.

Then, in your routing software, subscribe Virgil's receive channels to your transmitters (and other devices to Virgil's transmit channels).

**Independent project, no warranty.** Virgil is not affiliated with, authorized, endorsed or certified by Audinate. It contains no Audinate software, firmware or documentation. The installers are unsigned, so Windows SmartScreen and macOS Gatekeeper will ask you to confirm the first time you run them. Licensed under the GPLv3; see `NOTICE.md` for trademarks and third-party licences.

Dante® is a registered trademark of Audinate Pty Ltd. ASIO is a trademark and software of Steinberg Media Technologies GmbH.
