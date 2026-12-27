#!/bin/sh
# Un faux bt.sh pour l'émulateur (le vrai : tools/boot/bt.sh de kobo-os, mêmes commandes) : un seul casque.
# Son état : des fichiers vides dans $KOBO_EMU_DIR/bluetooth/ : paired, connected, found (vu par une recherche),
# away (éteint ou trop loin : « headset off » du pilotage).
ADDRESS=00:11:22:33:44:77
state=$KOBO_EMU_DIR/bluetooth
flag=$KOBO_EMU_DIR/tmp/kobo-os-bt-on
has() { [ -e "$state/$1" ]; }

case "$1" in
on)
    sleep 1 # ~8 s sur la liseuse
    [ -e "$flag" ] && has paired && ! has away && : > "$state/connected"
    echo on ;;
off)
    rm -f "$state/connected" "$state/found"
    echo off ;;
state)
    [ -e "$flag" ] && echo on || echo off ;;
scan)
    sleep "${2:-8}"
    has away || : > "$state/found" ;;
list)
    [ -e "$flag" ] || exit 0
    paired=0 connected=0
    has paired && paired=1
    has connected && connected=1
    if has paired || has found; then echo "$ADDRESS|Emulator Headset|$paired|$connected|1"; fi ;;
connect)
    sleep 1
    if [ "$2" != "$ADDRESS" ] || has away; then echo failed; exit 1; fi
    : > "$state/paired"
    : > "$state/connected"
    echo connected ;;
disconnect)
    rm -f "$state/connected" ;;
forget)
    rm -f "$state/connected" "$state/paired" "$state/found" ;;
esac
exit 0
