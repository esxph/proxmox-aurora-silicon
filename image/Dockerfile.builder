# Tools that turn the root filesystem into a sealed Aurora image.
FROM debian:trixie
RUN apt-get update && apt-get install -y --no-install-recommends btrfs-progs dosfstools e2fsprogs \
  fdisk python3 curl ca-certificates zstd util-linux udev
