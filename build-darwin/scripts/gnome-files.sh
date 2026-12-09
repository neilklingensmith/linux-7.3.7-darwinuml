#!/bin/bash
# Configure the tree $ROOT that mkgnome.sh installed GNOME into, for UML:
# busybox init (a login prompt on tty0, the UML console; root's password:
# ROOT_PASS), the mounts and daemons GNOME needs, a user "gnome" in group
# wheel (username and password: RDP_USER, RDP_PASS) and sshd on port 22.  Then, at boot:
#  - if UML has a display (vnc= on its command line: /dev/dri/card0), GDM's
#    login screen on it, with eudev, elogind and polkit as GDM needs;
#  - if not, the user's headless GNOME session, served over RDP on port
#    3389.  (No GDM there: GNOME's remote login needs gnome-remote-desktop's
#    --system and --handover modes, which Alpine builds it without.)
set -e
R=${ROOT:?}
# commands run in the chroot need Alpine's PATH, not the build host's
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
RDP_USER=${RDP_USER:-gnome}
RDP_PASS=${RDP_PASS:-gnome}
ROOT_PASS=${ROOT_PASS:-salvinio}

mv $R/etc/inittab $R/etc/inittab.alpine
cat > $R/etc/inittab <<'EOF'
# UML inittab for the GNOME image (Alpine's original: /etc/inittab.alpine)
::sysinit:/bin/mount -t proc proc /proc
::sysinit:/bin/mount -t sysfs sysfs /sys
::sysinit:/bin/mount -o remount,rw /
::sysinit:/bin/mount -t tmpfs -o nosuid,nodev,mode=0755 tmpfs /run
::sysinit:/bin/mkdir -p /dev/pts /dev/shm
::sysinit:/bin/mount -t devpts -o gid=5,mode=0620 devpts /dev/pts
::sysinit:/bin/mount -t tmpfs -o nosuid,nodev,mode=1777 tmpfs /dev/shm
::sysinit:/bin/mount -t cgroup2 cgroup2 /sys/fs/cgroup
# no udev: open /dev/fuse to users, as udev would (grd's clipboard)
::sysinit:/bin/chmod 666 /dev/fuse
::sysinit:/bin/hostname uml
::sysinit:/sbin/ifup lo
::sysinit:/bin/sh -c '[ ! -e /sys/class/net/vec0 ] || /sbin/ifup vec0'
::sysinit:/bin/sh -c 'mkdir -p /run/dbus && /usr/bin/dbus-daemon --system'
::sysinit:/sbin/syslogd
# a display: GDM on it; none: the headless session over RDP (gnome-rdp)
::sysinit:/usr/local/sbin/display-setup
::once:/usr/local/sbin/gnome-start
# sshd in the foreground, restarted by init.  "::sysinit:/usr/sbin/sshd"
# would hang the boot: sshd started by init with no controlling tty takes
# itself for daemonized already (OpenSSH's daemonized()), doesn't fork, and
# init waits for it for ever.
::respawn:/usr/sbin/sshd -D
tty0::respawn:/sbin/getty 38400 tty0 linux
::shutdown:/bin/umount -a -r
EOF
echo uml > $R/etc/hostname
cat > $R/etc/network/interfaces <<'EOF'
auto lo
iface lo inet loopback

iface vec0 inet dhcp
EOF

# the system user grdctl and gnome-remote-desktop's D-Bus policy expect
# (Alpine's package doesn't create it; grdctl crashes without it)
chroot $R sh -c 'getent passwd gnome-remote-desktop >/dev/null ||
	adduser -S -D -H -h /var/lib/gnome-remote-desktop -s /sbin/nologin \
		-G nogroup gnome-remote-desktop' || true
chroot $R adduser -D -g "GNOME" $RDP_USER
for g in wheel video input audio; do chroot $R addgroup $RDP_USER $g; done
# passwords: the user's (ssh, GDM), root's (the console's login prompt;
# the minirootfs locks root)
echo "$RDP_USER:$RDP_PASS" | chroot $R chpasswd
echo "root:$ROOT_PASS" | chroot $R chpasswd
# Gentoo's prompt (its /etc/bash/bashrc.d/10-gentoo-color.bash): red host
# for root, green user@host for the others, blue directory.  /etc/profile
# sources this after setting Alpine's own PS1.
cat > $R/etc/profile.d/gentoo-prompt.sh <<'EOF'
if [ -n "$BASH_VERSION" -o -n "$BB_ASH_VERSION" ]; then
	if [ "$(id -u)" -eq 0 ]; then
		PS1='\[\e[01;31m\]\h\[\e[01;34m\] \w \$\[\e[00m\] '
	else
		PS1='\[\e[01;32m\]\u@\h\[\e[01;34m\] \w \$\[\e[00m\] '
	fi
fi
EOF
# sshd: its host keys made now, not at each boot
chroot $R ssh-keygen -A

mkdir -p $R/usr/local/sbin
cat > $R/usr/local/sbin/display-setup <<'EOF'
#!/bin/sh
# Boot-time setup for GNOME.  /tmp's X11 and ICE socket directories must be
# root's, as systemd-tmpfiles would make them: otherwise the first session
# (GDM's greeter) creates them, and Xwayland in the user's session refuses
# them (gnome-shell then aborts: "Failed to start X Wayland").
for d in /tmp/.X11-unix /tmp/.ICE-unix; do
	mkdir -p $d && chown root:root $d && chmod 1777 $d
done
[ -e /dev/dri/card0 ] || exit 0
# a display: what GDM's seat needs.  eudev tags the display and input
# devices for elogind's seat0; elogind gives them to the active session.
/sbin/udevd --daemon
/sbin/udevadm trigger --action=add --type=subsystems
/sbin/udevadm trigger --action=add --type=devices
/sbin/udevadm settle
/usr/libexec/elogind/elogind --daemon
/usr/lib/polkit-1/polkitd --no-debug > /var/log/polkitd.log 2>&1 &
EOF
cat > $R/usr/local/sbin/gnome-start <<'EOF'
#!/bin/sh
# GDM on the display if there is one, else the headless session over RDP
[ -e /dev/dri/card0 ] || exec /usr/local/sbin/gnome-rdp
while :; do
	/usr/sbin/gdm
	sleep 2
done
EOF
chmod 755 $R/usr/local/sbin/display-setup $R/usr/local/sbin/gnome-start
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
chroot $R dconf update
# as root: the user's runtime directory, then the session
cat > $R/usr/local/sbin/gnome-rdp <<EOF
#!/bin/sh
# Start the headless GNOME session of $RDP_USER, served over RDP (3389).
# Its log: /var/log/gnome-rdp.log
U=$RDP_USER
D=/run/user/\$(id -u \$U)
mkdir -p \$D && chown \$U:\$U \$D && chmod 700 \$D
exec su -s /bin/sh \$U -c /usr/local/bin/gnome-rdp-session \\
	> /var/log/gnome-rdp.log 2>&1
EOF
# as the user: a D-Bus session around everything
cat > $R/usr/local/bin/gnome-rdp-session <<'EOF'
#!/bin/sh
export XDG_RUNTIME_DIR=/run/user/$(id -u) XDG_SESSION_TYPE=wayland
export XDG_CURRENT_DESKTOP=GNOME XDG_SESSION_DESKTOP=gnome
cd
exec dbus-run-session -- /usr/local/bin/gnome-rdp-inner
EOF
cat > $R/usr/local/bin/gnome-rdp-inner <<EOF
#!/bin/sh
set -x
pipewire &
wireplumber &
# first start: a TLS certificate and the RDP settings
G=\$HOME/.local/share/gnome-remote-desktop
if [ ! -f \$G/tls.crt ]; then
	mkdir -p \$G
	openssl req -new -newkey rsa:2048 -days 3650 -nodes -x509 \\
		-subj /CN=uml -out \$G/tls.crt -keyout \$G/tls.key
	grdctl --headless rdp set-tls-cert \$G/tls.crt
	grdctl --headless rdp set-tls-key \$G/tls.key
	grdctl --headless rdp set-credentials $RDP_USER $RDP_PASS
	grdctl --headless rdp disable-view-only
fi
# "grdctl --headless rdp enable" also enables a systemd unit, and fails here
gsettings set org.gnome.desktop.remote-desktop.rdp.headless enable true
# no monitor of its own: the RDP client's (a virtual monitor that
# gnome-remote-desktop adds) is then the primary one, with the top bar
gnome-shell --headless --wayland --no-x11 &
sleep 10
exec /usr/libexec/gnome-remote-desktop-daemon --headless
EOF
chmod 755 $R/usr/local/sbin/gnome-rdp $R/usr/local/bin/gnome-rdp-session \
	$R/usr/local/bin/gnome-rdp-inner
