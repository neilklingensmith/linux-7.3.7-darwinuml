#!/bin/bash
# run UML with a hard wall-clock limit (UML's own setitimer would cancel alarm())
cd /Users/neil/linux-7.3.7/build-darwin
T=${T:-15}
# in a process group of its own (with its stubs): the cleanup below kills
# that group only, never another UML instance
perl -e 'setpgrp(0, 0); exec @ARGV' ./linux "$@" <&0 \
	> /Users/neil/linux-7.3.7/build-darwin/run.out 2>&1 &
pid=$!
for i in $(seq $((T*10))); do kill -0 $pid 2>/dev/null || break; sleep 0.1; done
if kill -0 $pid 2>/dev/null; then kill -9 -- -$pid; echo "[killed after ${T}s]" >> /Users/neil/linux-7.3.7/build-darwin/run.out; fi
wait $pid 2>/dev/null; echo "[exit $?]" >> /Users/neil/linux-7.3.7/build-darwin/run.out
kill -9 -- -$pid 2>/dev/null
head -c 20000 /Users/neil/linux-7.3.7/build-darwin/run.out | head -${LINES_OUT:-80}
