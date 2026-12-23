<img src="assets/icon.svg" width="64" height="64" alt="">

# Proxmox + Aurora Silicon

Proxmox VE 9 with Aurora Silicon's kernel and drivers, as one Mac installer package for the
base M4 Mac mini. Unofficial; not made or supported by Proxmox or Aurora Silicon. Private use:
rename it before giving the package to anyone.

| Folder | Contents |
|---|---|
| [`image`](image/README.md) | Builds the Proxmox VE system image |
| [`installer`](installer/README.md) | Builds the Mac installer package from that image |
| [`vm-gpu`](vm-gpu/README.md) | The Mac's GPU in virtual machines; set up by hand, not in the package |

The built image and package are not in git. Build the image first, then the installer.

Created in [T3 Code](https://t3.codes).
