#!/usr/bin/env bash
# Downloads pinned copies of libusb and libuvc next to this script (third_party/).
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p third_party
cd third_party

if [ ! -d libusb ]; then
  git clone --depth 1 --branch v1.0.27 https://github.com/libusb/libusb.git libusb
fi

LIBUVC_COMMIT=7955bb1b28c95209d980d481ab02fd66a2234195
if [ ! -d libuvc ]; then
  git init -q libuvc
  git -C libuvc remote add origin https://github.com/libuvc/libuvc.git
  git -C libuvc fetch -q --depth 1 origin "$LIBUVC_COMMIT"
  git -C libuvc checkout -q FETCH_HEAD
fi
echo "third-party sources ready"
