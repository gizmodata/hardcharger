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
wait_zoom() {
    for _ in {1..20}; do
        if grep -Fq "$1" "$work/data/view.json" 2>/dev/null; then return 0; fi
        sleep 0.2
    done
    echo "Text size did not reach $1"
    exit 1
}
xdotool windowactivate --sync "$window" key --clearmodifiers ctrl+equal
wait_zoom 1.15
xdotool key --clearmodifiers ctrl+0
wait_zoom 1.0
# Open the server's web UI through the native app menu. Closing this window
# requires WebKit to run the app's same-origin cleanup navigation.
xdotool key --clearmodifiers ctrl+1
for _ in {1..20}; do
    # X11 title matching can drop the Unicode dash under the C locale.
    workspace=$(xdotool search --onlyvisible --class 'hardcharger' 2>/dev/null | grep -vx "$window" | head -n 1 || true)
    if [[ -n $workspace ]]; then break; fi
    sleep 1
done
[[ -n $workspace ]] || { echo "SQL workspace did not open"; exit 1; }
title=$(xdotool getwindowname "$workspace")
[[ $title == *"SQL Workspace"* ]] || { echo "Unexpected workspace title"; exit 1; }
xdotool windowactivate --sync "$workspace"
sleep 2
xdotool key --clearmodifiers ctrl+minus
wait_zoom 0.85
xdotool key --clearmodifiers ctrl+0
wait_zoom 1.0
xdotool key --clearmodifiers alt+F4
for _ in {1..15}; do
    if ! xdotool getwindowname "$workspace" >/dev/null 2>&1; then break; fi
    sleep 1
done
if xdotool getwindowname "$workspace" >/dev/null 2>&1; then
    echo "SQL workspace did not close"
    exit 1
fi
xdotool windowactivate --sync "$window"
xdotool key --clearmodifiers alt+F4
sleep 1
ready
if xdotool search --onlyvisible --name '^Hardcharger$' >/dev/null; then
    echo "Dashboard close did not minimize"
    exit 1
fi
# A second launch must reveal the first instance even without a tray.
timeout 30 "$1" > "$work/second-launch.log" 2>&1
# Activating a minimized window ourselves would hide a broken second launch.
restored() {
    # Drain the full list so a second match cannot give xdotool SIGPIPE under pipefail.
    xdotool search --onlyvisible --name '^Hardcharger$' 2>/dev/null | grep -Fx "$window" >/dev/null
}
for _ in {1..30}; do
    if restored; then break; fi
    sleep 0.2
done
restored || { echo "Second launch did not restore the original dashboard"; exit 1; }
xdotool key --clearmodifiers ctrl+q
for _ in {1..45}; do if ! kill -0 "$app" 2>/dev/null; then break; fi; sleep 1; done
if kill -0 "$app" 2>/dev/null || ready; then
    echo "Quit did not stop the app and server"
    exit 1
fi
wait "$app"
echo "Desktop launch, zoom, SQL workspace, minimize, restore and quit passed"
