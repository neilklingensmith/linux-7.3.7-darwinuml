#!/bin/sh
# Boot build-darwin/gnome.img (made by mkgnome.sh) with networking, and
# forward the Mac's localhost:3389 to its RDP server and localhost:2222 to
# its sshd.  Connect after about a minute, when the guest's
# /var/log/gnome-rdp.log says "RDP server started":
#   sdl-freerdp /v:localhost /u:gnome /p:gnome /cert:ignore /dynamic-resolution
#   ssh -p 2222 gnome@localhost          (password gnome)
# The UML console stays a root shell; "poweroff" there shuts down.
cd "$(dirname "$0")/.." || exit 1
MEM=${MEM:-4G} FWD=${FWD:-"3389:3389 2222:22"} IMG=${IMG:-gnome.img} \
	exec scripts/run-net.sh "$@"
