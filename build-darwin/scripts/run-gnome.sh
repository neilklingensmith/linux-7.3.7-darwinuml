#!/bin/sh
# Boot build-darwin/gnome.img (made by mkgnome.sh) with networking, and
# forward the Mac's localhost:3389 to its RDP server and localhost:2222 to
# its sshd.  Connect after about a minute, when the guest's
# /var/log/gnome-rdp.log says "RDP server started":
#   sdl-freerdp /v:localhost /u:gnome /p:gnome /cert:ignore /dynamic-resolution
#   ssh -p 2222 gnome@localhost          (password gnome)
# The UML console has a login prompt (root's password: ROOT_PASS in
# gnome-files.sh); "poweroff" there, as root, shuts down.
#
# VNC=PORT gives UML a display instead (vnc=, see arch/um/drivers/vnc_kern.c)
# starting at VNCSIZE (default 1280x800; GNOME's display settings change
# it, and clients that can ask for their window's size get it), served on
# the Mac's localhost:PORT with
# password VNCPASS (default gnome): the image then shows GDM's login screen
# on it, and there is no RDP.  View it with the Mac's Screen Sharing:
#   VNC=5901 scripts/run-gnome.sh;  open vnc://localhost:5901
#
# NCPUS (default 4) virtual CPUs: GNOME's software rendering (llvmpipe)
# runs threads on all of them.
cd "$(dirname "$0")/.." || exit 1
set -- "ncpus=${NCPUS:-4}" "$@"
if [ -n "$VNC" ]; then
	set -- "vnc=$VNC,${VNCSIZE:-1280x800},password=${VNCPASS:-gnome}" "$@"
	FWD=${FWD:-"2222:22"}
fi
MEM=${MEM:-8G} FWD=${FWD:-"3389:3389 2222:22"} IMG=${IMG:-gnome.img} \
	exec scripts/run-net.sh "$@"
