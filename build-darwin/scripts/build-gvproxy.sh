#!/bin/bash
# Build build-darwin/gvproxy, the user-mode network (NAT, DHCP, DNS, port
# forwarding) that scripts/run-net.sh gives UML, from gvisor-tap-vsock's
# source: fetched here, cross-compiled for macOS in the Linux VM.
set -e
VER=${VER:-0.9.1}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
curl -sSfL -o "$T/src.tar.gz" \
  https://github.com/containers/gvisor-tap-vsock/archive/refs/tags/v$VER.tar.gz
ssh gentoovm 'rm -rf /tmp/gvtv-src; mkdir /tmp/gvtv-src'
scp -q "$T/src.tar.gz" gentoovm:/tmp/gvtv-src/
ssh gentoovm "set -e; cd /tmp/gvtv-src; tar xzf src.tar.gz; cd gvisor-tap-vsock-$VER;
  CGO_ENABLED=0 GOOS=darwin GOARCH=arm64 go build -o /tmp/gvtv-src/gvproxy ./cmd/gvproxy"
scp -q gentoovm:/tmp/gvtv-src/gvproxy /Users/neil/linux-7.3.7/build-darwin/gvproxy
ls -l /Users/neil/linux-7.3.7/build-darwin/gvproxy
