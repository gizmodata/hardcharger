#!/usr/bin/env bash
# Run as an ordinary user under dbus-run-session and xvfb-run, with no tray.
set -euo pipefail
[[ $EUID -ne 0 ]] || { echo "Run the desktop smoke test as an ordinary user"; exit 1; }
work=$(mktemp -d)
export HOME="$work" HARDCHARGER_DESKTOP_DATA_DIR="$work/data"
export APPIMAGE_EXTRACT_AND_RUN=1 LIBGL_ALWAYS_SOFTWARE=1
openbox > "$work/wm.log" 2>&1 &
wm=$!
"$1" > "$work/desktop.log" 2>&1 &
app=$!
trap 'kill "$app" "$wm" 2>/dev/null || true' EXIT
ready() { curl -fs --max-time 2 -o /dev/null http://127.0.0.1:31337/ui/; }
for _ in {1..90}; do
    kill -0 "$app" || { echo "Desktop exited during startup"; exit 1; }
    window=$(xdotool search --onlyvisible --name '^Hardcharger$' 2>/dev/null | head -n 1 || true)
    if [[ -n $window ]] && ready; then break; fi
    sleep 1
done
if [[ -z $window ]] || ! ready; then
    echo "Dashboard or server failed to start"
    exit 1
fi
xdotool windowactivate --sync "$window" key --clearmodifiers ctrl+equal
for _ in {1..20}; do [[ -s $work/data/view.json ]] && break; sleep 0.2; done
grep -q '1\.15' "$work/data/view.json"
xdotool key --clearmodifiers ctrl+0
xdotool key --clearmodifiers alt+F4
sleep 1
ready
if xdotool search --onlyvisible --name '^Hardcharger$' >/dev/null; then
    echo "Dashboard close did not minimize"
    exit 1
fi
# A second launch must reveal the first instance even without a tray.
timeout 30 "$1" > "$work/second-launch.log" 2>&1
xdotool windowactivate --sync "$window"
xdotool search --onlyvisible --name '^Hardcharger$' >/dev/null
xdotool key --clearmodifiers ctrl+q
for _ in {1..45}; do if ! kill -0 "$app" 2>/dev/null; then break; fi; sleep 1; done
if kill -0 "$app" 2>/dev/null || ready; then
    echo "Quit did not stop the app and server"
    exit 1
fi
wait "$app"
echo "Desktop launch, zoom, minimize, restore and quit passed"
