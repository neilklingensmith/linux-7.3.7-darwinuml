#!/bin/bash
# Boot the GNOME image (build-darwin/gnome.img, made by mkgnome.sh) in User
# Mode Linux with networking, all in this one script:
#   - gvproxy (user-mode NAT, DHCP and DNS; scripts/build-gvproxy.sh builds
#     it) on a datagram socket, and UML's vec0 on it.  Inside, vec0 gets
#     192.168.127.2 by DHCP; 192.168.127.1 is the gateway and DNS server,
#     192.168.127.254 is this Mac's localhost.
#   - the Mac's localhost ports forwarded to the guest (FWD), and
#   - with VNC set, a display served to VNC clients; otherwise GNOME runs
#     headless and serves RDP.
# gvproxy is stopped when UML exits.
#
# Usage: run-gnome.sh [-c CONFIG] [-n] [-h] [-- ] [extra linux arguments]
#   -c CONFIG  the configuration file (default: $UML_CONF, or
#              build-darwin/gnome.conf if it exists)
#   -n         print the settings and the linux command line; boot nothing
#
# Settings, each from (highest first) the environment, the configuration
# file, or the default:
#   MEM=8G           UML's memory (K, M or G suffix)
#   NCPUS=4          virtual CPUs (1-8); GNOME's software rendering
#                    (llvmpipe) runs threads on all of them
#   IMG=gnome.img    the root filesystem image (relative to build-darwin)
#   VNC=             a VNC port (e.g. 5901): a display on the Mac's
#                    localhost:VNC, with GDM's login screen; empty: RDP
#   VNCSIZE=1280x800 the display's starting size (GNOME's display settings
#                    change it; clients that can ask for their window's
#                    size get it)
#   VNCPASS=gnome    the VNC password
#   FWD=...          "HOSTPORT:GUESTPORT ..." TCP ports of the Mac's
#                    localhost forwarded to the guest; default "2222:22"
#                    with VNC, "3389:3389 2222:22" without
#   SHARE=           a directory of the Mac shared with the guest (hostfs):
#                    mounted at SHAREMNT when the guest boots (systemd),
#                    live both ways; empty: none
#   SHAREMNT=/mnt/host  where the guest mounts it
#   SHAREUID=1000    the guest user its files show as belonging to (the
#                    group: the same number); empty: the Mac's own owner
#                    numbers.  Either way the Mac decides what may be done,
#                    as the user running UML.
#   CMDLINE=         more kernel arguments
#   LINUX=./linux    the UML program;  GVPROXY=./gvproxy
#   MAC=5a:94:ef:e4:0c:ee  vec0's MAC (gvproxy leases it 192.168.127.2)
#   WATCH=1          watch UML for hangs (scripts/umlwatch.sh): when the
#                    guest's sshd stops answering for some minutes, lldb
#                    records the host threads' stacks and a core into
#                    build-darwin/watch/IMAGE-TIME/, which also logs how
#                    UML ended; WATCH=0: no watcher
# An environment variable set to the empty string overrides too (VNC= gives
# RDP even if the configuration file sets VNC).
#
# The configuration file has lines KEY=VALUE (no spaces around "="; the
# value may be quoted; "#" starts a comment), e.g.
#   MEM=12G
#   NCPUS=4
#   VNC=5901
# It is read, not run as shell code.  See scripts/gnome.conf.example.
#
# With VNC: open vnc://localhost:5901 (the Mac's Screen Sharing).
# Without: after about a minute (the guest's /var/log/gnome-rdp.log says
# "RDP server started"):
#   sdl-freerdp /v:localhost /u:gnome /p:gnome /cert:ignore /dynamic-resolution
# Either way:  ssh -p 2222 gnome@localhost   (password gnome)
# The UML console has a login prompt (root's password: ROOT_PASS in
# gnome-files.sh); "poweroff" there, as root, shuts down.

KEYS="MEM NCPUS IMG VNC VNCSIZE VNCPASS FWD SHARE SHAREMNT SHAREUID CMDLINE LINUX GVPROXY MAC WATCH"
B=$(cd "$(dirname "$0")/.." && pwd) || exit 1
me=$(basename "$0")

die() { echo "$me: $*" >&2; exit 1; }
usage() { sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit "${1:-0}"; }

CONF=${UML_CONF-}
dry=
while getopts c:nh opt; do
	case $opt in
	c) CONF=$OPTARG ;;
	n) dry=1 ;;
	h) usage 0 ;;
	*) usage 2 >&2 ;;
	esac
done
shift $((OPTIND - 1))
if [ -z "$CONF" ] && [ -f "$B/gnome.conf" ]; then
	CONF=$B/gnome.conf
fi

# the settings the environment gives (set, even if empty)
for k in $KEYS; do
	eval "if [ -n \"\${$k+x}\" ]; then from_$k=environment; fi"
done

# the configuration file: KEY=VALUE lines, applied where the environment
# gave nothing
if [ -n "$CONF" ]; then
	[ -r "$CONF" ] || die "cannot read the configuration file $CONF"
	n=0
	while IFS= read -r line || [ -n "$line" ]; do
		n=$((n + 1))
		# leading blanks, then blank lines and comments
		line=${line#"${line%%[![:space:]]*}"}
		case $line in ''|'#'*) continue ;; esac
		case $line in
		[A-Z]*=*) ;;
		*) die "$CONF:$n: not KEY=VALUE: $line" ;;
		esac
		k=${line%%=*}
		v=${line#*=}
		case " $KEYS " in
		*" $k "*) ;;
		*) die "$CONF:$n: unknown setting $k (known: $KEYS)" ;;
		esac
		case $v in
		\"*) v=${v#\"}; case $v in *\"*) v=${v%%\"*} ;; *) die "$CONF:$n: no closing \"" ;; esac ;;
		\'*) v=${v#\'}; case $v in *\'*) v=${v%%\'*} ;; *) die "$CONF:$n: no closing '" ;; esac ;;
		*)	# unquoted: up to a comment, without trailing blanks
			v=${v%%[[:space:]]#*}
			v=${v%"${v##*[![:space:]]}"} ;;
		esac
		eval "f=\${from_$k-}"
		if [ "$f" != environment ]; then
			printf -v "$k" '%s' "$v"
			eval "from_$k=\$CONF"
		fi
	done < "$CONF"
fi

# defaults, for what neither gave
def() { eval "if [ -z \"\${from_$1-}\" ]; then $1=\$2; from_$1=default; fi"; }
def MEM 8G
def NCPUS 4
def IMG gnome.img
def VNC ''
def VNCSIZE 1280x800
def VNCPASS gnome
if [ -n "$VNC" ]; then def FWD "2222:22"; else def FWD "3389:3389 2222:22"; fi
def SHARE ''
def SHAREMNT /mnt/host
def SHAREUID 1000
def CMDLINE ''
def LINUX ./linux
def GVPROXY ./gvproxy
def MAC 5a:94:ef:e4:0c:ee
def WATCH 1

# check them
bad() { eval "f=\$from_$1"; die "$1=\"$2\" (from $f): $3"; }
[[ $MEM =~ ^[0-9]+[KMG]?$ ]] || bad MEM "$MEM" "not a size such as 8G or 4096M"
[[ $NCPUS =~ ^[1-8]$ ]] || bad NCPUS "$NCPUS" "not 1 to 8 (CONFIG_NR_CPUS)"
if [ -n "$VNC" ]; then
	[[ $VNC =~ ^[0-9]+$ ]] && [ "$VNC" -ge 1 ] && [ "$VNC" -le 65535 ] ||
		bad VNC "$VNC" "not a port number"
	[[ $VNCSIZE =~ ^[0-9]+x[0-9]+$ ]] || bad VNCSIZE "$VNCSIZE" "not WIDTHxHEIGHT"
	case $VNCPASS in *,*) bad VNCPASS "$VNCPASS" "may not contain a comma" ;; esac
fi
for f in $FWD; do
	[[ $f =~ ^[0-9]+:[0-9]+$ ]] || bad FWD "$FWD" "\"$f\" is not HOSTPORT:GUESTPORT"
done
[[ $MAC =~ ^([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$ ]] || bad MAC "$MAC" "not a MAC address"
[[ $WATCH =~ ^[01]$ ]] || bad WATCH "$WATCH" "not 0 or 1"
if [ -n "$SHARE" ]; then
	[[ $SHAREMNT =~ ^/[A-Za-z0-9._/-]*$ ]] ||
		bad SHAREMNT "$SHAREMNT" "not a guest path of letters, digits and ._/-"
	[[ $SHAREUID =~ ^[0-9]*$ ]] || bad SHAREUID "$SHAREUID" "not a number"
fi

cd "$B" || exit 1
[ -x "$LINUX" ] || die "no $B/$LINUX: build it (arch/um/os-Darwin/README)"
[ -x "$GVPROXY" ] || die "no $B/$GVPROXY: run scripts/build-gvproxy.sh"
[ -f "$IMG" ] || die "no image $B/$IMG: run scripts/mkgnome.sh"
if [ -n "$SHARE" ]; then
	SHARE=$(cd "$SHARE" 2>/dev/null && pwd -P) || die "SHARE: no directory $SHARE"
fi

# the linux command line; the gvproxy socket is filled in below
set -- mem="$MEM" ncpus="$NCPUS" ubd0="$IMG" root=/dev/ubda \
	${VNC:+"vnc=$VNC,$VNCSIZE,password=$VNCPASS"} $CMDLINE "$@"

echo "$me: settings (${CONF:-no configuration file}):" >&2
for k in $KEYS; do
	eval "v=\$$k; f=\$from_$k"
	[ "$k" = VNCPASS ] && [ -n "$v" ] && v='(set)'
	printf '  %-8s %-24s %s\n' "$k" "$v" "($f)" >&2
done
if [ -n "$dry" ]; then
	echo "$LINUX $* vec0:transport=unixgram,dst=GVPROXY_SOCKET,mac=$MAC"
	exit 0
fi

# another UML on the image would corrupt it (and this one finds it locked
# and cannot mount its root)
pids=$(lsof -t -- "$IMG" 2>/dev/null)
[ -z "$pids" ] || die "$IMG is in use by process $(echo $pids): another UML on it?"
for p in $VNC $(for f in $FWD; do echo "${f%%:*}"; done); do
	if lsof -nP -iTCP:"$p" -sTCP:LISTEN >/dev/null 2>&1; then
		die "port $p of localhost is in use (lsof -iTCP:$p)"
	fi
done

D=$(mktemp -d /tmp/uml-net.XXXXXX) || exit 1
"$GVPROXY" -listen-vfkit "unixgram://$D/net.sock" -listen "unix://$D/api.sock" \
	-ssh-port -1 -log-file "$D/gvproxy.log" &
GVPID=$!
WPID=
trap 'kill $GVPID $WPID 2>/dev/null; wait $GVPID $WPID 2>/dev/null; rm -rf "$D"' EXIT
for i in $(seq 50); do
	[ -S "$D/net.sock" ] && [ -S "$D/api.sock" ] && break
	kill -0 $GVPID 2>/dev/null || die "gvproxy exited: $(tail -3 "$D/gvproxy.log" 2>/dev/null)"
	sleep 0.1
done
[ -S "$D/api.sock" ] || die "gvproxy did not start"
for f in $FWD; do
	curl -sSf --unix-socket "$D/api.sock" -X POST \
		-d "{\"local\":\"127.0.0.1:${f%%:*}\",\"remote\":\"192.168.127.2:${f##*:}\"}" \
		http://gvproxy/services/forwarder/expose >&2 ||
		die "cannot forward port ${f%%:*}"
	echo "$me: forwarding 127.0.0.1:${f%%:*} -> guest port ${f##*:}" >&2
done
[ -n "$VNC" ] && echo "$me: display: open vnc://localhost:$VNC (password $VNCPASS)" >&2

# the shared directory: through a link in $D, so that its name, whatever
# it is (spaces, commas), never reaches the kernel's command line; the
# guest's systemd mounts it (systemd.mount-extra)
share=()
if [ -n "$SHARE" ]; then
	ln -s "$SHARE" "$D/share"
	opts=nofail${SHAREUID:+,uid=$SHAREUID,gid=$SHAREUID}
	share=("hostfs=$D/share" "systemd.mount-extra=none:$SHAREMNT:hostfs:$opts")
	echo "$me: sharing $SHARE at the guest's $SHAREMNT" >&2
fi

# the hang watcher: finds this UML by its gvproxy socket (unique to this
# run), and checks the guest's sshd through the port forwarded to 22
if [ "$WATCH" = 1 ]; then
	W=$B/watch/$(basename "$IMG" .img)-$(date +%Y%m%d-%H%M%S)
	sshport=
	for f in $FWD; do [ "${f##*:}" = 22 ] && { sshport=${f%%:*}; break; }; done
	mkdir -p "$W" && touch "$W/.start"
	"$B/scripts/umlwatch.sh" watch "$W" "dst=$D/net.sock" $sshport </dev/null >/dev/null 2>&1 &
	WPID=$!
	echo "$me: hang watcher: $W/watch.log${sshport:+ (sshd at localhost:$sshport)}" >&2
fi

# On a terminal, run linux as a job of its own, as an interactive shell
# would: its setsid() then fails and it keeps the terminal (window size
# changes, Ctrl-C on a hung boot).  Otherwise it starts a session of its
# own and the console's resize helper cannot take the terminal.
[ -t 0 ] && set -m
"$LINUX" "$@" ${share[@]+"${share[@]}"} vec0:transport=unixgram,dst="$D/net.sock",mac="$MAC"
rc=$?
if [ "$WATCH" = 1 ]; then
	how="exit status $rc"
	[ $rc -gt 128 ] && how="killed by signal $((rc - 128)) (SIG$(kill -l $((rc - 128)) 2>/dev/null))"
	{
		echo "$(date '+%F %T') linux ended: $how"
		find ~/Library/Logs/DiagnosticReports -newer "$W/.start" -type f 2>/dev/null |
			sed 's/^/    crash report: /'
	} >> "$W/watch.log"
	rm -f "$W/.start"
fi
exit $rc
