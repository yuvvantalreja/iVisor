#!/bin/sh
# Gets the alpine "minirootfs" for aarch64 (~4MB: busybox + musl) and unpacks
# it into ./rootfs, so there's something dynamically linked to run:
#
#     ./ivisor -r rootfs /bin/sh
#
# usage: scripts/fetch-rootfs.sh [destdir]
set -eu
cd "$(dirname "$0")/.."

MIRROR=https://dl-cdn.alpinelinux.org/alpine/latest-stable/releases/aarch64
DEST=${1:-rootfs}

if [ -e "$DEST" ]; then
    echo "$DEST already exists, delete it first" >&2
    exit 1
fi

# latest-releases.yaml lists all the files of the current release with their
# sha256. Pick the minirootfs entry out of it (crude, but avoids hardcoding
# a version number that is gone from the mirror a few months later).
index=$(curl -fsSL "$MIRROR/latest-releases.yaml")
file=$(printf '%s\n' "$index" | awk '$1 == "file:" && $2 ~ /minirootfs/ { print $2; exit }')
sum=$(printf '%s\n' "$index" | awk '$1 == "file:" { hit = ($2 ~ /minirootfs/) } hit && $1 == "sha256:" { print $2; exit }')
if [ -z "$file" ] || [ -z "$sum" ]; then
    echo "couldn't find the minirootfs in latest-releases.yaml" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "downloading $file"
curl -fsSL -o "$tmp/rootfs.tar.gz" "$MIRROR/$file"
if ! echo "$sum  $tmp/rootfs.tar.gz" | shasum -a 256 -c - > /dev/null; then
    echo "sha256 mismatch!" >&2
    exit 1
fi

mkdir "$DEST"
tar -xzf "$tmp/rootfs.tar.gz" -C "$DEST"
echo "done. try: ./ivisor -r $DEST /bin/sh"
