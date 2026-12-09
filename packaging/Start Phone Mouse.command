#!/bin/bash
# Double-click this file. Terminal opens and Phone Mouse starts.
cd "$(dirname "$0")" || exit 1
xattr -dr com.apple.quarantine "$(pwd)" 2>/dev/null || true
chmod +x ./phone-mouse
if [[ ! -x ./phone-mouse ]]; then
  echo "Could not find phone-mouse next to this file."
  echo "Unzip the download and keep both files in the same folder."
  exit 1
fi
echo "Leave this window open. Scan the QR code with your phone."
echo
exec ./phone-mouse
