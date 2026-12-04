#!/bin/bash
# Set up OpenRC for UML in an Alpine image whose /sbin/init is openrc-init
# (apk add openrc openrc-init): openrc-init ignores /etc/inittab, so the
# console shell, hostname and network that mkrootfs.sh's inittab provides
# become OpenRC services:
#   sysinit: devfs sysfs   boot: hostname bootmisc networking
#   default: local (brings up vec0 by DHCP if UML has one), console-shell
#   (getty on tty0, the UML console, logged in as root)
#   shutdown: killprocs mount-ro savecache
# Shut down with "openrc-shutdown -p now" (busybox poweroff talks to busybox
# init only).
#
# Usage: scripts/openrc-setup.sh [IMAGE]   (default alpine.img; UML must not
# be running on it).  Boots UML with init=/bin/sh and types the setup in.
set -e
cd /Users/neil/linux-7.3.7/build-darwin
IMG=${1:-alpine.img}
OUT=$(mktemp)
trap 'rm -f "$OUT"' EXIT

setup() {
cat <<'EOF'
mount -t proc proc /proc; mount -t sysfs sysfs /sys; mount -o remount,rw /
cat > /tmp/openrc-setup.sh <<'XEOF'
set -e
cat > /etc/init.d/console-shell <<'EOS'
#!/sbin/openrc-run
description="root login on the UML console (tty0)"
supervisor=supervise-daemon
command=/sbin/getty
command_args="-n -l /usr/local/sbin/autologin 38400 tty0 linux"
respawn_delay=1
respawn_max=0
EOS
chmod +x /etc/init.d/console-shell
mkdir -p /usr/local/sbin
cat > /usr/local/sbin/autologin <<'EOS'
#!/bin/sh
exec /bin/login -f root
EOS
chmod +x /usr/local/sbin/autologin
cat > /etc/local.d/vec0.start <<'EOS'
#!/bin/sh
[ ! -e /sys/class/net/vec0 ] || ifup vec0
EOS
chmod +x /etc/local.d/vec0.start
for s in devfs sysfs; do rc-update -q add $s sysinit; done
for s in hostname bootmisc networking; do rc-update -q add $s boot; done
for s in local console-shell; do rc-update -q add $s default; done
for s in killprocs mount-ro savecache; do rc-update -q add $s shutdown; done
echo OPENRC-SETUP-DONE
XEOF
sh /tmp/openrc-setup.sh; rm /tmp/openrc-setup.sh; sync; mount -o remount,ro /; sync
EOF
}

{ sleep 6; setup; sleep 8; echo 'poweroff -f'; sleep 3; } |
	./linux mem=128M ubd0="$IMG" root=/dev/ubda init=/bin/sh > "$OUT" 2>&1 || true
if grep -q '^OPENRC-SETUP-DONE' "$OUT"; then
	echo "OpenRC set up in $IMG"
else
	echo "setup failed; UML's output:" >&2
	tail -30 "$OUT" >&2
	exit 1
fi
