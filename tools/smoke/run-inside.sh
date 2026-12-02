#!/bin/sh
# Smoke test of the x86 test build (cmake -DNFSU_X86_TEST=ON, build-x86/), inside the thug-portmaster-smoke-x86
# image (Debian 12 amd64 with i386 SDL 2 and Mesa). Mounts:
#   /game-ro   the installed game, read-only (a tree of links to it takes the game's new files)
#   /src       the repository (build-x86/nfsu.armhf, the x86 binary despite its name)
#   /out       screenshots, the log and the settings file
# Environment:
#   SCREEN     WxH of the virtual display (default 640x480)
#   SECONDS_   how long the game runs (default 240)
#   EVERY      a screenshot every EVERY images shown (default 60)
#   HIDE       movie names the game must not find (test)
#   KEYS       a key script: lines "<seconds> <xdotool key name> [hold ms]", pressed at that time after start
set -e
SCREEN=${SCREEN:-640x480}
SECONDS_=${SECONDS_:-240}
EVERY=${EVERY:-60}

mkdir -p /game
cp -rs /game-ro/. /game
# HIDE: movie names (without .mad) the game must not find, to test how it copes.
for NAME in $HIDE; do
    find /game -iname "$NAME.mad" -exec rm -f {} +
done

Xvfb :1 -screen 0 "${SCREEN}x24" -nolisten tcp &
sleep 2
export DISPLAY=:1
export SDL_VIDEODRIVER=x11
export SDL_AUDIODRIVER=dummy
export LIBGL_ALWAYS_SOFTWARE=1
export NFSU_DATA=/game
export NFSU_CONFIG=/out/nfsu.cfg
export NFSU_KEYBOARD=1
export NFSU_SHOT_DIR=/out
export NFSU_SHOT_EVERY=$EVERY
[ -f /out/nfsu.cfg ] || printf 'console_log=on\ntiming_log=on\n' > /out/nfsu.cfg

/src/build-x86/nfsu.armhf > /out/stdout.txt 2>&1 &
PID=$!
START=$(date +%s)

if [ -n "$KEYS" ] && [ -f "$KEYS" ]; then
    while read -r AT KEY HOLD; do
        case "$AT" in ''|'#'*) continue ;; esac
        while [ $(( $(date +%s) - START )) -lt "$AT" ]; do
            kill -0 $PID 2>/dev/null || break 2
            sleep 1
        done
        WIN=$(xdotool search --name "Need for Speed" 2>/dev/null | head -1)
        [ -n "$WIN" ] && xdotool windowfocus "$WIN" 2>/dev/null || true
        xdotool keydown "$KEY"
        sleep "$(awk "BEGIN { print ${HOLD:-150} / 1000 }")"
        xdotool keyup "$KEY"
        echo "smoke: t=$(( $(date +%s) - START ))s key $KEY" >> /out/keys.txt
    done < "$KEYS"
fi

while [ $(( $(date +%s) - START )) -lt "$SECONDS_" ] && kill -0 $PID 2>/dev/null; do
    sleep 2
done
if kill -0 $PID 2>/dev/null; then
    kill $PID
    echo "smoke: stopped after ${SECONDS_}s"
else
    wait $PID || echo "smoke: the game exited with $?"
fi
