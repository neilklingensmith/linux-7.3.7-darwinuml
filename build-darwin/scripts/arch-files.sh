#!/bin/bash
# Configure the Arch Linux ARM tree $ROOT that mkarch.sh installed GNOME
# into, for UML (the Arch counterpart of gnome-files.sh):
#   - systemd as init; a login prompt on tty0, the UML console (root's
#     password: ROOT_PASS); no virtual terminals (UML has none);
#   - a user "gnome" in group wheel, with sudo (USER_NAME, USER_PASS);
#   - GDM's login screen on the display (vnc= on UML's command line),
#     without animations;
#   - vec0 configured by DHCP (systemd-networkd), sshd on port 22;
#   - hostname uml, en_US.UTF-8, America/Chicago; Arch's own prompt.
# Run as root in the user namespace mkarch.sh sets up.
set -e
R=${ROOT:?}
USER_NAME=${USER_NAME:-gnome}
USER_PASS=${USER_PASS:-gnome}
ROOT_PASS=${ROOT_PASS:-salvinio}
TZ_NAME=${TZ_NAME:-America/Chicago}
in_root() { chroot $R /usr/bin/env -i PATH=/usr/bin HOME=/root LANG=C "$@"; }

echo uml > $R/etc/hostname
cat > $R/etc/hosts <<'EOF'
127.0.0.1	localhost
::1		localhost
127.0.1.1	uml
EOF
# the root filesystem, remounted read-write by systemd (UML mounts it ro)
cat > $R/etc/fstab <<'EOF'
# <device>	<dir>	<type>	<options>		<dump> <pass>
/dev/ubda	/	ext4	defaults,noatime	0 0
EOF

sed -i 's/^#en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' $R/etc/locale.gen
in_root locale-gen >/dev/null
echo LANG=en_US.UTF-8 > $R/etc/locale.conf
ln -sf /usr/share/zoneinfo/$TZ_NAME $R/etc/localtime

# users: Arch Linux ARM's default "alarm" goes; ours, in wheel, with sudo
in_root userdel -r alarm 2>/dev/null || true
in_root useradd -m -G wheel,video,input,audio -c GNOME $USER_NAME
echo "$USER_NAME:$USER_PASS" | in_root chpasswd
echo "root:$ROOT_PASS" | in_root chpasswd
echo '%wheel ALL=(ALL:ALL) ALL' > $R/etc/sudoers.d/wheel
chmod 440 $R/etc/sudoers.d/wheel

# network: vec0 by DHCP from gvproxy (run-gnome.sh); resolv.conf from
# systemd-resolved
cat > $R/etc/systemd/network/vec0.network <<'EOF'
[Match]
Name=vec*

[Network]
DHCP=yes
DNSSEC=no
EOF
ln -sf /run/systemd/resolve/stub-resolv.conf $R/etc/resolv.conf

# the console: a login prompt on tty0 (UML's console), not on tty1; no
# virtual terminals for logind to manage
W=$R/etc/systemd/system
rm -f $W/getty.target.wants/getty@tty1.service
ln -sf /usr/lib/systemd/system/getty@.service $W/getty.target.wants/getty@tty0.service
mkdir -p $R/etc/systemd/logind.conf.d
cat > $R/etc/systemd/logind.conf.d/uml.conf <<'EOF'
# UML has no virtual terminals
[Login]
NAutoVTs=0
ReserveVT=0
EOF
# no autofs in the UML kernel
ln -sf /dev/null $W/proc-sys-fs-binfmt_misc.automount

# GDM on the display; sshd (host keys made now, not at first boot)
ln -sf /usr/lib/systemd/system/gdm.service $W/display-manager.service
in_root systemctl set-default graphical.target >/dev/null
# GDM's login screen without animations.  With no virtual terminals,
# logind makes the user's session the active one as soon as it opens, which
# takes the display from the login screen while it still fades out; under
# 3D (CONFIG_UML_VIRTIO_GPU_3D) the fade then never ends, and GDM waits on
# it to start the session.  (Software rendering skips the fade anyway.)
mkdir -p $R/etc/dconf/profile $R/etc/dconf/db/gdm.d
cat > $R/etc/dconf/profile/gdm <<'EOF'
user-db:user
system-db:gdm
file-db:/usr/share/gdm/greeter-dconf-defaults
EOF
cat > $R/etc/dconf/db/gdm.d/90-uml-no-animations <<'EOF'
[org/gnome/desktop/interface]
enable-animations=false
EOF
in_root dconf update
in_root ssh-keygen -A >/dev/null
# a fresh machine-id at first boot
: > $R/etc/machine-id
