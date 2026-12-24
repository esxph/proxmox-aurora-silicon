<img src="assets/icon.svg" width="64" height="64" alt="">

# Proxmox + Aurora Silicon

Proxmox VE 9 with Aurora Silicon's kernel and drivers, as one Mac installer package for the
base M4 Mac mini. Unofficial; not made or supported by Proxmox or Aurora Silicon

| Folder | Contents |
|---|---|
| [`image`](image/README.md) | Builds the Proxmox VE system image, with [the GPU in virtual machines](image/README.md#the-macs-gpu-in-virtual-machines) |
| [`installer`](installer/README.md) | Builds the Mac installer package from that image |
| [`opencl-driver`](opencl-driver/README.md) | A patch that makes OpenCL about 30% faster on the M4; not in the installer |

## Build it yourself

You need a Mac with Apple silicon, an internet connection, 20 GB of free disk space and:

- **Xcode** from the App Store, opened once (built with Xcode 27.1 on macOS 27.2);
- **Docker**, running: OrbStack (used here) or Docker Desktop (not tested);
- **Python 3.11 or later**, for example `brew install python3`.

In a copy of this repository, run:

    ./build

It checks these points first, then builds the system image and the package, and checks the
result, in about 10 minutes. It installs nothing on the Mac that builds. The package is
`installer/out/PVE-Aurora-Installer.pkg`; [install it on the Mac mini](installer/README.md#install-on-the-mac-mini).

Before you build again, move or delete `image/out` and `installer/out`. A second build reuses
the packages the first one downloaded. To get the newest ones from Debian, Proxmox and
Aurora, run `./build --no-cache`.

The two steps also run on their own: [`image/build-image`](image/README.md), then
[`installer/build-installer`](installer/README.md). Built files are not in git.
