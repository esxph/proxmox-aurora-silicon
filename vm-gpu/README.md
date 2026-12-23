# The Mac's GPU in virtual machines

Vulkan inside a Linux VM on the M4 Mac mini, through virtio-gpu and Venus. These are the
files used on the real mini, set up by hand. They are **not** in the image or the installer.

Tested with Proxmox VE 9.3.1, Aurora kernel 7.3.0-35 and one Debian VM at a time: Geekbench 6's
Vulkan test completes, and simple GPU arithmetic is as fast as outside the VM. The picture in
the web console was not confirmed.

Proxmox's QEMU needs graphics libraries that Debian 13 has only in versions Aurora's kernel
conflicts with. So Aurora's own libraries are kept apart in `/opt/aurora-gpu`, and only VMs
started with `qm-gpu` use them.

| File | Place on the mini | Purpose |
|---|---|---|
| `collect` | inside a container | Copies Aurora's graphics libraries into one folder |
| `kvm`, `render-server` | `/opt/aurora-gpu/bin/` | Start QEMU and the GPU helper with those libraries |
| `qm-gpu` | `/usr/local/sbin/` | Starts a VM this way |

## Set up

1. Make a Debian forky (arm64) container with Aurora's package repository at pin priority 1001,
   a host folder mounted at `/vm`, and these packages:

       mesa-vulkan-drivers libegl-mesa0 libgbm1 libgl1-mesa-dri
       libegl1 libgl1 libopengl0 libgles2 libvirglrenderer1 virgl-server

2. Run `collect` in it. The result is the folder `gpu` in the mounted folder.
3. On the mini, as root, from this folder, with `GPU` set to that result:

       cp -r "$GPU" /opt/aurora-gpu && chown -R root:root /opt/aurora-gpu
       install -m 755 kvm render-server /opt/aurora-gpu/bin/
       install -m 755 qm-gpu /usr/local/sbin/
       mkdir /opt/aurora-gpu/stub
       ln -s /opt/aurora-gpu/lib/libEGL.so.1 /opt/aurora-gpu/lib/libGL.so.1 /opt/aurora-gpu/stub/
       ln -s /usr/share/kvm /opt/aurora-gpu/share/kvm

4. Give the VM a VirGL display and these arguments. `size` must equal the VM's memory:

       qm set VMID --vga virtio-gl --args '-global virtio-gpu-gl-device.venus=on -global virtio-gpu-gl-device.blob=on -global virtio-gpu-gl-pci.hostmem=4G -object memory-backend-memfd,id=gpumem,size=8192M,share=on -machine memory-backend=gpumem'

5. In the VM, install a kernel with 16K pages (`linux-image-arm64-16k` on Debian) and
   `mesa-vulkan-drivers`.
6. Start it with `qm-gpu VMID`. The web page's Start button does not work for this VM.

After an update of Aurora's graphics packages, delete `/opt/aurora-gpu` and repeat steps 1 to 3.
The steps were written down afterwards and have not been repeated from the start.
