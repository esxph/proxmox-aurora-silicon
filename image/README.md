# Proxmox VE image for the M4 Mac mini

Debian 13 + Proxmox VE 9 (arm64) + Aurora Silicon's kernel, boot chain and firmware tools.
Unofficial; not made or supported by Proxmox or Aurora Silicon.

    image/build-image        # needs Docker on arm64; about 1 to 3 minutes

| File in `out/` | Use |
|---|---|
| `filesystems.tar.zst` | EFI files, boot and root filesystems, in the form Aurora's installer takes |
| `aurora.raw` | The same as one whole-disk image (4096-byte sectors) |

**Do not write `aurora.raw` over a Mac's internal disk.** That erases macOS and
Apple's boot partitions, and the Mac then needs a DFU restore.

## First boot
Aurora asks for a user name, computer name and password on the Mac's screen.
`pve-aurora-setup` gives root the same password, then Proxmox VE starts at
`https://ADDRESS:8006` (sign in as `root`, realm PAM). The bridge `vmbr0` uses the
built-in Ethernet and DHCP; `/etc/hosts` follows its address.

## Differences from Aurora's own images
- The disk is not encrypted (`/boot/omarchy/encrypt.state`): a server has to
  restart unattended, and Debian 13's cryptsetup is too old for Aurora's encryption.
- `pve-aurora-fan` sets the fan from the chip's temperature: slowest up to 60 °C, fastest
  from 90 °C. Without it the M4 mini's fan stays at its slowest under Linux. To change the
  limits, `systemctl edit pve-aurora-fan`.
- VMs ask Linux for a fast core at full clock speed whenever they have work (`uclampset` in
  `files/gpu/kvm`). Without it a VM needs about 0.1 s to speed up after every pause.
- Compressed swap in memory (zram, half the RAM) absorbs short memory peaks without writing to
  the SSD. There is no swap on disk. It does not replace RAM: on a 16 GB Mac, keep VMs and
  containers to about 12 GB in total. With swap, Aurora's Vulkan driver lets one program use up
  to about 13 GB instead of 7.6, so give containers that use the GPU a memory limit. Settings:
  `/etc/systemd/zram-generator.conf` and `/etc/sysctl.d/90-zram.conf`.
- Sleep is off. SSH is on; root signs in with a key only.
- Proxmox's kernels are blocked, because they do not support Apple hardware.
- `libgl1-mesa-dri` and `mesa-vulkan-drivers` are blocked: Aurora's kernel cannot be
  installed beside Debian's versions, and apt would remove the kernel for them. So
  `apt install libgl1 libegl1`, which Proxmox VE suggests for a VirGL display, fails.
  The build stops if the kernel conflicts with a package that is not blocked.

## The Mac's GPU in virtual machines
Linux VMs (arm64) can use the GPU for Vulkan, through virtio-gpu and Venus:

1. In the VM, install a kernel with 16K pages and the Vulkan driver. On Debian that is
   `linux-image-arm64-16k` and `mesa-vulkan-drivers`. Add your user to the `render` group.
2. Shut the VM down. On the web page, under Hardware > Display, choose **VirGL GPU**.
3. Start the VM.

Disk snapshots and backups work; a snapshot that includes RAM does not, because QEMU cannot
save the GPU's state.

Proxmox VE's QEMU needs graphics libraries that Debian 13 has only in versions the kernel
conflicts with. So `qm-gpu-update` downloads Aurora's into `/opt/aurora-gpu`, and `/usr/bin/kvm`
is a script (`files/gpu/kvm`) that uses them for VMs with this display. Every other VM
still runs on Proxmox VE's own QEMU. `dpkg-divert` keeps the script in place when QEMU is updated.
The build runs `qm-gpu-update` once and `apt` does not update the libraries: if VMs lose the GPU
after a kernel update, shut those VMs down and run `qm-gpu-update` on the host.

## Tests
    test/boot-qemu                         # EFI, GRUB, kernel, services
    docker run --rm -v "$PWD:/i:ro" pve-aurora-rootfs bash /i/test/fan   # fan control

`test/make-vm-disk`, `vm.swift`, `boot-vm` and `first-boot.py` run the system
with Apple's hypervisor, with KVM. `vm` must be signed with the
`com.apple.security.virtualization` entitlement.
