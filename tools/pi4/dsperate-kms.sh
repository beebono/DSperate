#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# DSperate straight to the screen (KMS), no X11 or Wayland: from a console or RetroPie.
#   dsperate-kms.sh GAME [vertical] [dsperate options]
# "vertical" turns the game for a console held sideways and leaves the menu upright.
# If it comes out upside down: DS_ROTATE=90 dsperate-kms.sh GAME vertical
here=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
[ $# -ge 1 ] || { sed -n '3,7s/^# \{0,1\}//p' "$0"; exit 2; }
rom=$1; shift
if [ "${1:-}" = vertical ]; then shift; export DS_ROTATE=${DS_ROTATE:-270} DS_UI_UPRIGHT=${DS_UI_UPRIGHT:-1}; fi
unset DISPLAY WAYLAND_DISPLAY
export SDL_VIDEODRIVER=kmsdrm
log=${DSPERATE_LOG:-/tmp/dsperate-$(id -u).log}
# The menu that started us may still hold the screen: try again for that alone.
for _ in 1 2 3 4 5 6; do
  "$here/dsperate" "$rom" "$@" 2>"$log"; rc=$?
  grep -q "kmsdrm not available" "$log" || break
  sleep 1
done
exit $rc
