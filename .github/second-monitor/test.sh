#!/bin/bash
# Plugs a simulated external display to the emulator and checks that X clients get a second monitor.
set -u
APK=$1
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$PWD/out
mkdir -p "$OUT"
R=$OUT/report.txt
: > "$R"
fail=0
say() { echo "$*" | tee -a "$R"; }
check() { if eval "$2"; then say "ok    $1"; else say "FAIL  $1"; fail=$((fail + 1)); fi; }
shot() { adb exec-out screencap -p > "$OUT/$1.png"; }
outputs() { timeout 20 xrandr 2>&1; }
wait_for() { for _ in $(seq 1 "$2"); do if eval "$1"; then return 0; fi; sleep 1; done; return 1; }

adb root; sleep 3; adb wait-for-device
adb shell setenforce 0
say "android $(adb shell getprop ro.build.version.release), $(adb shell getprop ro.build.version.sdk)"
adb install -r "$APK" || exit 1
adb shell pm grant com.termux.x11 android.permission.POST_NOTIFICATIONS
adb shell settings put secure immersive_mode_confirmations confirmed
adb push /usr/share/X11/xkb /data/local/tmp/xkb > /dev/null
adb shell mkdir -p /data/local/tmp/x/.X11-unix
CP=$(adb shell pm path com.termux.x11 | head -1 | tr -d '\r' | cut -d: -f2)
adb logcat -c
(adb shell "cd /data/local/tmp; CLASSPATH=$CP XKB_CONFIG_ROOT=/data/local/tmp/xkb TMPDIR=/data/local/tmp/x app_process / com.termux.x11.CmdEntryPoint :1 -ac -listen tcp" > "$OUT/server.txt" 2>&1 &)
sleep 5
adb forward tcp:6001 tcp:6001
adb shell am start -W -n com.termux.x11/.MainActivity
export DISPLAY=localhost:1
wait_for 'outputs | grep -q "builtin connected"' 40
sleep 4
outputs > "$OUT/xrandr-1-single.txt"
W=$(outputs | sed -n 's/^builtin connected[a-z ]* \([0-9]*\)x.*/\1/p'); H=$(outputs | sed -n 's/^builtin connected[a-z ]* [0-9]*x\([0-9]*\)+.*/\1/p')
say "main monitor ${W}x${H}"
check "main monitor is reported" '[ -n "$W" ]'
check "nothing at the second output" 'outputs | grep -q "external disconnected"'

xsetroot -solid '#205080'
(xfwm4 --compositor=off > "$OUT/xfwm4.txt" 2>&1 &)
(xterm -geometry 60x12+60+60 -e 'echo main monitor; sleep 900' &)
x86_64-w64-mingw32-gcc -O1 -o /tmp/monitors.exe "$HERE/monitors.c" -lgdi32 -luser32
export WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
timeout 240 wine wineboot -i > /dev/null 2>&1
shot 1-single

say "--- plugging 1920x1080"
timeout 200 wine /tmp/monitors.exe > "$OUT/wine.txt" 2>&1 &
wait_for 'grep -q ^start "$OUT/wine.txt"' 60
adb shell settings put global overlay_display_devices 1920x1080/160
wait_for 'outputs | grep -q "external connected"' 20
outputs > "$OUT/xrandr-2-extended.txt"
adb shell dumpsys display | grep -E "mBaseDisplayInfo|DisplayDeviceInfo" | cut -c1-300 > "$OUT/displays.txt"
D=$(adb shell dumpsys display | grep -oE 'mDisplayId=[0-9]+' | cut -d= -f2 | sort -un | grep -v '^0$' | tail -1)
say "external display id $D"
check "second monitor is at the right of the main one" 'outputs | grep -qE "external connected [0-9]+x[0-9]+\+$W\+0"'
check "root window contains both" 'outputs | grep -qE "current $((W + 1920)) x "'
check "it has the size of the display" 'outputs | grep -qE "external connected 1920x1080\+"'
sleep 8
shot 2-extended
adb shell dumpsys activity activities | grep -E "Display #|mResumedActivity|topResumedActivity|ResumedActivity" > "$OUT/activities.txt"

say "--- input"
adb shell input -d "$D" mouse tap 960 540; sleep 1
P=$(xdotool getmouselocation 2>/dev/null); say "tap at the middle of the second monitor: $P"
check "pointer is at the second monitor" 'X=$(echo "$P" | sed -n "s/x:\([0-9]*\).*/\1/p"); [ -n "$X" ] && [ "$X" -ge $((W + 955)) ] && [ "$X" -le $((W + 965)) ]'
adb shell input -d 0 mouse tap 300 400; sleep 1
P=$(xdotool getmouselocation 2>/dev/null); say "tap at the main one: $P"
check "pointer is back at the main monitor" 'X=$(echo "$P" | sed -n "s/x:\([0-9]*\).*/\1/p"); [ -n "$X" ] && [ "$X" -lt "$W" ]'
sleep 4

say "--- unplugging"
adb shell settings put global overlay_display_devices '""'
adb shell settings delete global overlay_display_devices
wait_for 'outputs | grep -q "external disconnected"' 20
outputs > "$OUT/xrandr-3-unplugged.txt"
check "second monitor is gone" 'outputs | grep -q "external disconnected"'
check "root window has the size of the main monitor" 'outputs | grep -qE "current $W x $H,"'
sleep 8
shot 3-unplugged
cat "$OUT/wine.txt" | tee -a "$R"
check "Wine saw one monitor, then two, then one" '[ "$(grep -o "SM_CMONITORS [0-9]" "$OUT/wine.txt" | cut -d" " -f2 | tr -d "\n")" = 121 ]'
check "full screen window was placed at the second monitor" 'grep -q "slides window $W,0 1920x1080" "$OUT/wine.txt"'

say "--- plugging again, other size, tablet window in background"
adb shell settings put global overlay_display_devices 1280x720/160
wait_for 'outputs | grep -q "external connected 1280x720"' 20
check "plugged again with another size" 'outputs | grep -q "external connected 1280x720+$W+0"'
(xterm -geometry 80x20+$((W + 100))+100 -bg '#803020' -fg white -e 'while :; do date +%N; sleep 0.05; done' &)
sleep 3
adb shell am start -W -a android.settings.SETTINGS > /dev/null; sleep 3
shot 4-background-a; sleep 1; shot 4-background-b
check "second monitor is drawn while the main window is hidden" '! cmp -s "$OUT/4-background-a.png" "$OUT/4-background-b.png"'
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null; sleep 3
shot 5-back

say "--- closing it by the user and bringing it back"
adb shell am broadcast -a com.termux.x11.CHANGE_PREFERENCE -p com.termux.x11 --es secondMonitor false > /dev/null
wait_for 'outputs | grep -q "external disconnected"' 15
check "switched off by the preference" 'outputs | grep -q "external disconnected"'
adb shell am broadcast -a com.termux.x11.CHANGE_PREFERENCE -p com.termux.x11 --es secondMonitor true > /dev/null
wait_for 'outputs | grep -q "external connected"' 15
check "switched on by the preference" 'outputs | grep -q "external connected"'

say "--- application restarted"
adb shell am force-stop com.termux.x11
wait_for 'outputs | grep -q "external disconnected"' 15
check "unplugged when the application is gone" 'outputs | grep -q "external disconnected"'
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null
wait_for 'outputs | grep -q "external connected"' 25
check "plugged after restart" 'outputs | grep -q "external connected"'

say "--- display not accepting activities"
adb shell settings delete global overlay_display_devices; sleep 4
adb shell pm disable 'com.termux.x11/com.termux.x11.SecondMonitor\$MonitorActivity' | tee -a "$R"
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null; sleep 5
adb shell settings put global overlay_display_devices 1920x1080/160
wait_for 'outputs | grep -q "external connected"' 25
sleep 3
shot 6-presentation
check "shown as a presentation" 'outputs | grep -q "external connected 1920x1080+$W+0"'

say "--- cost"
adb shell top -b -n 1 -d 3 2>/dev/null | grep -E "termux|app_process" | head -4 | tee -a "$R"
adb logcat -d > "$OUT/logcat-full.txt"
grep -E "SecondMonitor|LorieNative|gles-renderer|AndroidRuntime|FATAL|DEBUG +:|tx11-request" "$OUT/logcat-full.txt" | tail -600 > "$OUT/logcat.txt"
gzip -f "$OUT/logcat-full.txt"
check "no crashes" '! grep -qE "FATAL EXCEPTION|Fatal signal" "$OUT/logcat.txt"'
for f in "$OUT"/*.png; do convert "$f" -resize 1280x "${f%.png}.jpg" && rm "$f"; done
say "failures=$fail"
exit "$fail"
