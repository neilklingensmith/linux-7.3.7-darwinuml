#!/bin/bash
# Watch a running UML for hangs; scripts/run-gnome.sh starts it with each
# UML it boots (WATCH=1, the default) and stops it when UML exits.
#
# Usage:
#   umlwatch.sh watch DIR PATTERN [SSHPORT]
#       wait for the linux process whose command line contains PATTERN,
#       then watch it, logging to DIR/watch.log.  Every INTERVAL seconds:
#       does the guest's sshd (on the Mac's localhost:SSHPORT, a forwarded
#       port) send its greeting?  That needs the guest's kernel scheduling
#       and its network working, and no password.  The checks count only
#       after the first answer (boot is slow).  After FAILS failures in a
#       row the process is called hung: lldb attaches, records every
#       thread's backtrace and the host's timer/IPI/signal state
#       (DIR/hang-TIME.txt), saves a core of its modified memory
#       (DIR/core-TIME; as large as the guest's touched memory: up to MEM
#       and more), and detaches; the guest goes on.  One dump per hang:
#       another only after sshd has answered again.  Without SSHPORT it
#       only waits for the process to end.
#   umlwatch.sh dump DIR [PID|PATTERN]
#       the same lldb report and core now, e.g. when the display froze but
#       ssh still answers; default: the one running linux.
# Environment: INTERVAL=30 FAILS=5 CORE=1 (CORE=0: report, no core)
#
# A core can be loaded with lldb (lldb -c DIR/core-TIME build-darwin/linux).
# lldb's attach stops the whole process for some seconds and a core takes
# longer; UML's timers then catch up.
set -u
INTERVAL=${INTERVAL:-30}
FAILS=${FAILS:-5}
CORE=${CORE:-1}
cmd=${1:-}; DIR=${2:-}
[ -n "$cmd" ] && [ -n "$DIR" ] || { sed -n '2,/^$/s/^# \{0,1\}//p' "$0" >&2; exit 2; }
mkdir -p "$DIR" || exit 1
L=$DIR/watch.log
log() { echo "$(date '+%F %T') $*" >> "$L"; }

# dump PID: lldb report, core
dump() {
	local p=$1 t out
	# lldb cannot attach to a stopped process (SIGSTOP, Ctrl-Z), and a
	# failed attach kills it (a traced process dies with its tracer)
	case $(ps -o stat= -p "$p") in
	*T*)	log "pid $p is stopped (SIGSTOP/Ctrl-Z): not attaching; send SIGCONT to dump it"
		return 1 ;;
	esac
	t=$(date +%Y%m%d-%H%M%S); out=$DIR/hang-$t.txt
	# (bash 3.2: no empty arrays under set -u; "process status" is a no-op)
	local co="process status" cn=""
	[ "$CORE" = 1 ] && co="process save-core --style modified-memory $DIR/core-$t" cn=$DIR/core-$t
	log "lldb: attaching to $p; report $out${cn:+, core $cn}"
	{
		echo "pid $p at $(date '+%F %T')"
		ps -o pid,etime,%cpu,rss,stat,command -p "$p"
		echo
	} > "$out"
	# CPU threads' signal state: enabled, pending (SIG*_MASK), active;
	# alarm times are os_nsecs()
	lldb -p "$p" --batch \
		-o "thread backtrace all -c 50" \
		-o "target variable um_cpu_signals" \
		-o "target variable timer_armed" \
		-o "target variable alrm_sent_ns" \
		-o "target variable alrm_last_ns" \
		-o "target variable ipi_pending" \
		-o "$co" \
		-o "detach" >> "$out" 2>&1
	local rc=$?
	log "lldb done (exit $rc)${cn:+; core $(ls -lh "$cn" 2>/dev/null | awk '{print $5}')}"
}

# does sshd at localhost:$1 send its greeting within 20 s?
probe() {
	perl -MIO::Socket::INET -e '
		my $s = IO::Socket::INET->new(PeerAddr => "127.0.0.1", PeerPort => $ARGV[0],
			Timeout => 10) or exit 1;
		local $SIG{ALRM} = sub { exit 1 }; alarm 20;
		my $l = <$s>; exit(defined $l && $l =~ /^SSH-/ ? 0 : 1);' "$1"
}

findpid() {
	local m
	m=$(pgrep -f -- "$1" | while read -r p; do
		[ "$(basename "$(ps -o comm= -p "$p")")" = linux ] && echo "$p"; done)
	[ "$(echo "$m" | grep -c .)" = 1 ] && echo "$m"
}

case $cmd in
dump)
	sel=${3:-}
	if [[ $sel =~ ^[0-9]+$ ]]; then P=$sel
	else
		P=$(findpid "${sel:-[.]/linux mem=}") ||
			{ echo "umlwatch: no single linux process${sel:+ matching $sel}" >&2; exit 1; }
	fi
	dump "$P"; tail -2 "$L"
	;;
watch)
	PAT=${3:?pattern}; PORT=${4:-}
	P=
	for i in $(seq 120); do P=$(findpid "$PAT") && break; sleep 0.5; done
	[ -n "$P" ] || { log "no linux process matching $PAT appeared"; exit 1; }
	log "watching pid $P${PORT:+, sshd at localhost:$PORT}: $(ps -o command= -p "$P" | cut -c1-150)"
	up=0; fails=0; dumped=0; n=0
	while kill -0 "$P" 2>/dev/null; do
		if [ -n "$PORT" ]; then
			if probe "$PORT"; then
				[ $up = 0 ] && log "sshd answers: up"
				[ $fails -gt 0 ] && log "sshd answers again after $fails failed checks"
				up=1; fails=0; dumped=0; n=$((n + 1))
				[ $((n % 60)) = 0 ] && log "ok, cpu $(ps -o %cpu= -p "$P" | tr -d ' ')%"
			elif [ $up = 1 ] && kill -0 "$P" 2>/dev/null; then
				fails=$((fails + 1))
				log "sshd check failed ($fails/$FAILS), cpu $(ps -o %cpu= -p "$P" | tr -d ' ')%"
				if [ $fails -ge "$FAILS" ] && [ $dumped = 0 ]; then
					log "HANG"
					dump "$P"; dumped=1
				fi
			fi
		fi
		sleep "$INTERVAL" & wait $!
	done
	log "pid $P is gone"
	;;
*)
	echo "umlwatch: unknown command $cmd" >&2; exit 2 ;;
esac
