#!/bin/sh
# DraStic (steward-fu NDS layer) for Powkiddy X39 / X39 Pro - framebuffer build
#
# SimplerMenu settings (mapped to the X39_* options below; an X39_* already exported wins):
#   SIMPLERMENU_SCALING=fullscreen|core|integer|fullheight
#       fullscreen -> X39_STRETCH=1, integer -> X39_INTEGER=1, core/fullheight -> 4:3 fit (default)
#   SIMPLERMENU_FILTER=nearest|bilinear|sharp_bilinear|bicubic|catmull|lanczos|software_nearest
#       -> X39_DE_FILTER 0..5; software_nearest -> X39_DE=0 (CPU nearest scaler)
#
# Optional environment overrides (export before calling or edit here):
#   X39_ROTATE=0|90|180|270   force the screen rotation (default: from
#                             SDL_VIDEO_FBCON_ROTATION / panel geometry)
#   X39_STRETCH=1             stretch 640x480 to the whole screen
#   X39_UPSCALE=1             scale up 640x480 to fit (keeps 4:3)
#   X39_VSYNC=1               wait for vsync on each frame
#   X39_DEBUG_KEYS=1          log every input event in debug_drastic.log
#   X39_STICK_DPAD=1          use the analog stick as d-pad
#   X39_DE=0                  do not use the display engine hardware scaler
#                             (default: DE scales the image to the panel)
#   X39_DE_FILTER=0..5        DE filter: 0 nearest, 1 bilinear, 2 sharp bilinear,
#                             3 bicubic, 4 catmull-rom, 5 lanczos
#                             (default: nearest for integer scale, else 2)
#   X39_INTEGER=1             DE: integer scaling only
#   X39_PRESENT=1|2           force present mode: 1 direct to fb, 2 through a buffer (default: auto)
#   X39_PROFILE=1             log display timings every 5 s (X39_PROFILE=10: every 10 s)
#   DSFAST=0                  do not load libdsfast (limiter, thread placement, NEON 3D)
#   DSFAST_AFFINITY=1         libdsfast: pin threads to cores as on the Miyoo (slower on X39)
#   DSFAST_NO_NICE=1          libdsfast: do not change thread priorities
#   DSFAST_SAMPLE=1           libdsfast: CPU profile in samples.bin (see dsfast/samples_report.py)
#   DSFAST_ALSA_PERIOD=768    libdsfast: ALSA period / buffer in frames (default 768 / 7680,
#   DSFAST_ALSA_BUFFER=7680              0 = DraStic's own 2048 / 8192)
# Button codes can be changed in x39_keys.cfg (same folder).

MYDIR=$(cd "$(dirname "$0")" && pwd)

export X39_DEBUG_KEYS=0
export X39_PROFILE=0
export DSFAST=0
export DSFAST_ALSA_PERIOD=0
export DSFAST_ALSA_BUFFER=0
export DSFAST_SAMPLE=0


# --- SimplerMenu scaling / filter ---
case "$SIMPLERMENU_SCALING" in
    fullscreen) : "${X39_STRETCH:=1}" ;;
    integer)    : "${X39_INTEGER:=1}" ;;
    core|fullheight|"") ;;            # 4:3 fit = full height on the panel (default)
esac

case "$SIMPLERMENU_FILTER" in
    software_nearest)
        : "${X39_DE:=0}"
        # software scaler: 1:1 by default, so upscale unless integer was asked
        [ "$SIMPLERMENU_SCALING" != "integer" ] && : "${X39_UPSCALE:=1}"
        ;;
    nearest)        : "${X39_DE_FILTER:=0}" ;;
    bilinear)       : "${X39_DE_FILTER:=1}" ;;
    sharp_bilinear) : "${X39_DE_FILTER:=2}" ;;
    bicubic)        : "${X39_DE_FILTER:=3}" ;;
    catmull)        : "${X39_DE_FILTER:=4}" ;;
    lanczos)        : "${X39_DE_FILTER:=5}" ;;
esac

for v in X39_STRETCH X39_INTEGER X39_UPSCALE X39_DE X39_DE_FILTER; do
    eval "[ -n \"\$$v\" ] && export $v"
done

export HOME="$MYDIR"
export SDL_VIDEODRIVER=NDS
export NDS_DEBUG_LEVEL=ERROR
export LD_LIBRARY_PATH="$MYDIR/lib:$LD_LIBRARY_PATH"

cd "$MYDIR"
DSFAST_LIB="$MYDIR/lib/libdsfast.so"
if [ "$DSFAST" != "0" ] && [ -f "$DSFAST_LIB" ]; then
    # libdsfast places each thread on a core and sets its priority itself
    DSFAST_FAST3D="${DSFAST_FAST3D:-3}" LD_PRELOAD="$DSFAST_LIB${LD_PRELOAD:+:$LD_PRELOAD}" \
        ./drastic "$1" > "$MYDIR/debug_drastic.log" 2>&1
else
    nice -n -20 ./drastic "$1" > "$MYDIR/debug_drastic.log" 2>&1
fi
sync
# reset fb like the other CFW launchers
echo "0,1" > /sys/class/graphics/fb0/pan
echo "0,0" > /sys/class/graphics/fb0/pan
