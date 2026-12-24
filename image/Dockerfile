# Root filesystem: Debian 13 + Proxmox VE + Aurora's Apple Silicon kernel.
FROM debian:trixie AS shims
RUN apt-get update && apt-get install -y --no-install-recommends equivs curl ca-certificates gpg
COPY keys /keys
COPY shims /shims
RUN mkdir /debs && cd /debs && for s in /shims/*; do equivs-build "$s"; done
# aurora-firstboot asks for cryptsetup 2.8 (disk encryption); Debian 13 has 2.7.
# Relax only that dependency. Disk encryption is unsupported on this image.
RUN gpg --dearmor < /keys/aurora-debian-archive.asc > /usr/share/keyrings/aurora.gpg \
 && echo 'deb [signed-by=/usr/share/keyrings/aurora.gpg] https://aurorasilicon.org/debian-aurora/testing aurora main' > /etc/apt/sources.list.d/aurora.list \
 && apt-get update && cd /tmp && apt-get download aurora-firstboot \
 && dpkg-deb -R aurora-firstboot_*.deb fb \
 && sed -i -E 's/cryptsetup-bin \(>= 2:2\.8\)/cryptsetup-bin/; s/^(Version: .*)$/\1+pve1/' fb/DEBIAN/control \
 && grep -E '^(Version|Depends)' fb/DEBIAN/control \
 && dpkg-deb --root-owner-group -b fb /debs/

FROM debian:trixie
ENV DEBIAN_FRONTEND=noninteractive
COPY keys /tmp/keys
COPY --from=shims /debs /tmp/debs
COPY 00-pve-aurora.pref /etc/apt/preferences.d/
RUN printf '#!/bin/sh\nexit 101\n' > /usr/sbin/policy-rc.d && chmod 755 /usr/sbin/policy-rc.d
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates gpg \
 && gpg --dearmor < /tmp/keys/aurora-debian-archive.asc > /usr/share/keyrings/aurora-build.gpg \
 && cp /tmp/keys/proxmox-archive-keyring.gpg /usr/share/keyrings/proxmox-build.gpg \
 && echo 'deb [signed-by=/usr/share/keyrings/aurora-build.gpg] https://aurorasilicon.org/debian-aurora/testing aurora main' > /etc/apt/sources.list.d/aurora.list \
 && echo 'deb [arch=arm64 signed-by=/usr/share/keyrings/proxmox-build.gpg] http://download.proxmox.com/debian/pve trixie pve-no-subscription' > /etc/apt/sources.list.d/pve.list \
 && apt-get update
RUN apt-get install -y --no-install-recommends systemd-sysv dbus locales sudo btrfs-progs /tmp/debs/*.deb \
      linux-image-aurora aura uboot-aurora update-aura aurora-boot aurora-firmware aurora-userpages aurora-archive-keyring
RUN echo 'postfix postfix/main_mailer_type select Local only' | debconf-set-selections \
 && echo 'postfix postfix/mailname string pve.local' | debconf-set-selections \
 && apt-get install -y --no-install-recommends proxmox-ve postfix open-iscsi chrony systemd-zram-generator
# No package that the kernel conflicts with may push the kernel out
# (see 00-pve-aurora.pref).
RUN for p in $(dpkg-query -W -f '${Breaks}' 'linux-image-*-aurora' | tr , '\n' | awk '{print $1}'); do \
      ! apt-get -s install "$p" 2>/dev/null | grep '^Remv linux-image' || { echo "$p would remove the kernel" >&2; exit 1; }; done
# Unit presets, networking, and permanent package sources.
COPY files/10-pve.preset /usr/lib/systemd/system-preset/10-pve.preset
COPY files/interfaces /etc/network/interfaces
COPY files/pve-aurora-fan files/pve-aurora-net files/pve-aurora-hosts files/pve-aurora-setup files/pve-aurora-storage /usr/libexec/pve-aurora/
COPY files/zram-generator.conf /etc/systemd/
COPY files/90-zram.conf /etc/sysctl.d/
COPY files/dhclient-hosts /etc/dhcp/dhclient-exit-hooks.d/pve-aurora-hosts
COPY files/units/ /usr/lib/systemd/system/
COPY files/dropins/pve-cluster.conf /usr/lib/systemd/system/pve-cluster.service.d/10-pve-aurora.conf
COPY files/dropins/after-setup.conf /usr/lib/systemd/system/pve-sdn-commit.service.d/10-pve-aurora.conf
COPY files/dropins/after-setup.conf /usr/lib/systemd/system/pve-firewall-commit.service.d/10-pve-aurora.conf
RUN systemctl enable $(awk '$1 == "enable" {print $2}' /usr/lib/systemd/system-preset/10-pve.preset) \
 && systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target \
 && rm -f /etc/apt/sources.list.d/pve-enterprise.sources /etc/network/interfaces.new \
      /etc/apt/sources.list.d/aurora.list /etc/apt/sources.list.d/pve.list \
      /usr/share/keyrings/aurora-build.gpg /usr/share/keyrings/proxmox-build.gpg \
 && printf 'Types: deb\nURIs: https://aurorasilicon.org/debian-aurora/testing\nSuites: aurora\nComponents: main\nSigned-By: /usr/share/keyrings/aurora-archive-keyring.gpg\n' > /etc/apt/sources.list.d/aurora.sources \
 && printf 'Types: deb\nURIs: http://download.proxmox.com/debian/pve\nSuites: trixie\nComponents: pve-no-subscription\nArchitectures: arm64\nSigned-By: /usr/share/keyrings/proxmox-archive-keyring.gpg\n' > /etc/apt/sources.list.d/pve.sources \
 && test -s /usr/share/keyrings/proxmox-archive-keyring.gpg \
 && rm -rf /tmp/debs /tmp/keys /usr/sbin/policy-rc.d
# Default locale, console and boot settings, as Aurora's own images set them.
RUN sed -i 's/^# *\(en_US\.UTF-8 UTF-8\)/\1/' /etc/locale.gen && locale-gen \
 && printf 'LANG=en_US.UTF-8\n' > /etc/locale.conf \
 && printf 'KEYMAP=us\n' > /etc/vconsole.conf \
 && cp /usr/share/grub/default/grub /etc/default/grub \
 && printf '\nGRUB_CMDLINE_LINUX_DEFAULT="quiet loglevel=3 rd.udev.log_level=3 systemd.show_status=auto console=tty0"\n' >> /etc/default/grub \
 && groupadd --system wheel && usermod -L root
# The Mac's GPU in virtual machines. Stops the build if QEMU cannot load the libraries.
# Proxmox VE looks for the two linked libraries before it starts such a VM.
COPY files/gpu/kvm files/gpu/render-server /usr/libexec/pve-aurora/gpu/
COPY files/gpu/80pve-aurora-gpu /etc/apt/apt.conf.d/
COPY files/qm-gpu-update /usr/local/sbin/
RUN qm-gpu-update \
 && ln -s /opt/aurora-gpu/lib/libEGL.so.1 /opt/aurora-gpu/lib/libGL.so.1 /usr/lib/aarch64-linux-gnu/ \
 && dpkg-divert --local --rename --divert /usr/bin/kvm.pve --add /usr/bin/kvm \
 && ln -s ../libexec/pve-aurora/gpu/kvm /usr/bin/kvm \
 && apt-get update && apt-get install -y --reinstall pve-qemu-kvm \
 && [ "$(readlink /usr/bin/kvm)" = ../libexec/pve-aurora/gpu/kvm ] \
 && [ "$(stat -Lc %Y /usr/bin/kvm)" = "$(stat -c %Y /usr/bin/qemu-system-aarch64)" ] \
 && kvm --version
# Unit states match their presets. No identity, key or package cache ships:
# every Mac makes its own keys, machine ID and iSCSI name on its first boot.
RUN systemctl preset-all --preset-mode=full && systemctl set-default multi-user.target \
 && systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target \
 && rm -f /etc/ssh/ssh_host_* /var/lib/systemd/random-seed /var/lib/dbus/machine-id /etc/machine-id.lock \
 && ln -s /etc/machine-id /var/lib/dbus/machine-id \
 && printf 'GenerateName=yes\n' > /etc/iscsi/initiatorname.iscsi \
 && printf 'uninitialized\n' > /etc/machine-id \
 && apt-get clean && rm -rf /var/lib/apt/lists/* /var/log/*.log /var/log/apt/*
