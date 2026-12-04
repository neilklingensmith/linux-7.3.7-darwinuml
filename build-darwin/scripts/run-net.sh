#!/bin/bash
# Run UML on alpine.img with a network: start gvproxy (user-mode NAT, DHCP,
# DNS) on a datagram socket, give UML a vec0 on it, stop gvproxy when UML
# exits.  Inside, vec0 gets 192.168.127.2 by DHCP; 192.168.127.1 is the
# gateway and DNS server, 192.168.127.254 is this Mac's localhost.
#
#   FWD="HOSTPORT:UMLPORT ..."  forward 127.0.0.1:HOSTPORT to UML (TCP)
#   MEM=128M                    UML's memory
#   IMG=alpine.img              the root filesystem image
#   extra arguments go to linux
set -e
cd /Users/neil/linux-7.3.7/build-darwin
GV=${GVPROXY:-./gvproxy}
[ -x "$GV" ] || { echo "no $GV: run scripts/build-gvproxy.sh" >&2; exit 1; }
D=$(mktemp -d /tmp/uml-net.XXXXXX)
"$GV" -listen-vfkit "unixgram://$D/net.sock" -listen "unix://$D/api.sock" \
	-ssh-port -1 -log-file "$D/gvproxy.log" &
GVPID=$!
trap 'kill $GVPID 2>/dev/null; wait $GVPID 2>/dev/null; rm -rf "$D"' EXIT
for i in $(seq 50); do [ -S "$D/net.sock" ] && [ -S "$D/api.sock" ] && break; sleep 0.1; done
for f in $FWD; do
	curl -sSf --unix-socket "$D/api.sock" -X POST \
		-d "{\"local\":\"127.0.0.1:${f%%:*}\",\"remote\":\"192.168.127.2:${f##*:}\"}" \
		http://gvproxy/services/forwarder/expose >&2
	echo "forwarding 127.0.0.1:${f%%:*} -> UML port ${f##*:}" >&2
done
# On a terminal, run linux as a job of its own, as an interactive shell
# would: its setsid() then fails and it keeps the terminal (window size
# changes, Ctrl-C on a hung boot).  Otherwise it starts a session of its
# own and the console's resize helper cannot take the terminal.
[ -t 0 ] && set -m
# gvproxy's DHCP gives this MAC address its static lease, 192.168.127.2
./linux mem=${MEM:-128M} ubd0=${IMG:-alpine.img} root=/dev/ubda \
	vec0:transport=unixgram,dst=$D/net.sock,mac=5a:94:ef:e4:0c:ee "$@"
