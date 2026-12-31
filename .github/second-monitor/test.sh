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
# messages like "Pixel Launcher isn't responding" cover the screen and take the touches
adb shell settings put global hide_error_dialogs 1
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

(dbus-launch --exit-with-session xfce4-session > "$OUT/xfce.txt" 2>&1 &)
wait_for 'pgrep xfdesktop > /dev/null && pgrep xfce4-panel > /dev/null' 60
sleep 10
(xterm -geometry 60x12+60+60 -e 'echo main monitor; sleep 900' &)
x86_64-w64-mingw32-gcc -O1 -o /tmp/monitors.exe "$HERE/monitors.c" -lgdi32 -luser32
export PATH=$PWD/wine/bin:$PATH
export WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
timeout 240 wine wineboot -i > /dev/null 2>&1
shot 1-single

# the sizes below are the ones of the displays; the scale has a part of its own
setting() { adb shell am broadcast -a com.termux.x11.CHANGE_PREFERENCE -p com.termux.x11 --es "$1" "$2" > /dev/null; }
setting externalScale 100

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
P=$(adb shell dumpsys window windows | sed -n 's/.*Application Not Responding: \([A-Za-z0-9_.]*\).*/\1/p' | grep -v '^com.termux.x11' | sort -u)
for p in $P; do say "$p of the emulator did not respond and covered the screen: stopped"; adb shell am force-stop "$p"; sleep 2; done
at() { xdotool getmouselocation 2>/dev/null | sed -n 's/x:\([0-9]*\) y:\([0-9]*\).*/\1 \2/p'; }
near() { set -- $1 $2; [ $# = 4 ] && [ $(($1 - $3)) -ge -6 ] && [ $(($1 - $3)) -le 6 ] && [ $(($2 - $4)) -ge -6 ] && [ $(($2 - $4)) -le 6 ]; }
move() { P=$(at); check "$1: pointer is at $P" 'near "$P" "'"$2"'"'; }
adb shell input -d "$D" tap 960 540; sleep 1
move "touch at the middle of the second monitor" "$((W + 960)) 540"
adb shell input tap 1500 1300; sleep 1
move "touch at the main one" "1500 1300"
adb shell input mouse -d "$D" swipe 100 100 1500 900 600; sleep 1
move "mouse at the second monitor" "$((W + 1500)) 900"
shot 2-pointer
adb shell input mouse swipe 1900 1200 2000 1300 600; sleep 1
move "mouse at the main one" "2000 1300"
sleep 2

say "--- slide show and presenter view"
xfwm4 --version 2>/dev/null | head -1 | tee -a "$R"
{ xdpyinfo -ext XINERAMA | sed -n '/XINERAMA/,$p'; xrandr --listmonitors; } > "$OUT/xinerama.txt" 2>&1
x86_64-w64-mingw32-gcc -O1 -o /tmp/slideshow.exe "$HERE/slideshow.c" -lgdi32 -luser32
for s in 1 0; do
  timeout 60 wine /tmp/slideshow.exe $s 12 > "$OUT/slideshow-$s.txt" 2>&1 &
  P=$!
  wait_for 'grep -q "^presenter:" "$OUT/slideshow-$s.txt"' 40; sleep 1
  xwininfo -root -tree > "$OUT/slideshow-$s.tree.txt"
  for w in $(grep -E '"(slide|presenter)"' "$OUT/slideshow-$s.tree.txt" | awk '{print $1}'); do echo "== $w"; xwininfo -id "$w" | grep -E "xwininfo|Absolute|Width|Height"; xprop -id "$w" _NET_WM_STATE _NET_WM_FULLSCREEN_MONITORS WM_NORMAL_HINTS; done > "$OUT/slideshow-$s.windows.txt" 2>&1
  shot "slideshow-$s"
  wait "$P"; sleep 3
done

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

say "--- desktop of the display starts above the window, like Samsung DeX does"
id2() { adb shell dumpsys display | grep -oE 'mDisplayId=[0-9]+' | cut -d= -f2 | sort -un | grep -v '^0$' | tail -1; }
seen2() { adb logcat -d -s SecondMonitor | grep -o "the window is [a-z]*" | tail -1 | grep -q shown; }
adb shell settings delete global overlay_display_devices; wait_for 'outputs | grep -q "external disconnected"' 15; sleep 2
adb shell am force-stop com.android.settings
adb shell settings put global overlay_display_devices 1280x720/160
wait_for 'outputs | grep -q "external connected"' 20; sleep 1
adb shell am start --display "$(id2)" -a android.settings.SETTINGS > /dev/null; sleep 1
check "the display is covered" '! seen2'
check "the window comes back by itself" 'wait_for seen2 20'
sleep 3; check "and stays" 'seen2 && outputs | grep -q "external connected 1280x720+$W+0"'
shot 5-covered
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null
adb shell input -d "$(id2)" tap 640 360; sleep 1
adb shell am start --display "$(id2)" -a android.settings.SETTINGS > /dev/null; sleep 12
check "after it was used, the user can cover it" '! seen2'
adb shell am force-stop com.android.settings
check "it is back when the other window is closed" 'wait_for seen2 10'
adb logcat -d -s SecondMonitor | tail -40 > "$OUT/covered.txt"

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

say "--- external displays drawn smaller"
setting externalScale 150
wait_for 'outputs | grep -q "external connected 1920x1080"' 15
check "at 150% the display of 1280x720 is a monitor of 1920x1080" 'outputs | grep -q "external connected 1920x1080+$W+0"'
check "the main monitor is the same" 'outputs | grep -qE "^builtin connected[a-z ]* ${W}x$H\+0\+0"'
sleep 3; adb shell input -d "$(id2)" tap 640 360; sleep 1
move "touch at the middle of the display is at the middle of the monitor" "$((W + 960)) 540"
adb shell input mouse -d "$(id2)" swipe 100 100 1200 600 600; sleep 1
move "and the mouse is where it points" "$((W + 1800)) 900"
shot 8-smaller
LOGS=$(adb logcat -d | grep -a "the picture is reduced" | tail -3); say "$LOGS"
check "the picture is reduced with the sharp filter" 'echo "$LOGS" | grep -q "reading 6x6 pixels" && ! echo "$LOGS" | grep -q FAILED'
adb shell am force-stop com.termux.x11; sleep 3
adb shell am start -W --display "$(id2)" -n com.termux.x11/.MainActivity > /dev/null
wait_for 'outputs | grep -q "^builtin connected[a-z ]* 1920x"' 25; sleep 5
outputs > "$OUT/xrandr-8-only-external.txt"; shot 8-only-external
E=$(outputs | sed -n 's/^builtin connected[a-z ]* \([0-9]*x[0-9]*\)+0+0.*/\1/p'); say "only at the external display: $E"
check "the whole desktop at the external display is drawn smaller too" '[ "${E%x*}" = 1920 ] && [ "${E#*x}" -gt 900 ] && [ "${E#*x}" -le 1080 ]'
check "with the same name as at the tablet, and there is no other monitor" 'outputs | grep -q "^external disconnected" && [ "$(outputs | grep -c " connected")" = 1 ]'
adb shell input -d "$(id2)" tap 640 300; sleep 1
P=$(at); check "touch there: pointer is at $P" '[ "${P% *}" -ge 950 ] && [ "${P% *}" -le 970 ] && [ "${P#* }" -ge 370 ] && [ "${P#* }" -le 460 ]'
setting externalScale 100; sleep 4
check "at 100% it has the size of the display" 'outputs | grep -qE "^builtin connected[a-z ]* 1280x"'
adb shell am force-stop com.termux.x11; sleep 2
adb shell am start -W --display 0 -n com.termux.x11/.MainActivity > /dev/null
wait_for 'outputs | grep -q "external connected 1280x720+$W+0"' 30
check "back at the built-in display, with the second monitor" 'outputs | grep -qE "^builtin connected[a-z ]* ${W}x$H\+0\+0" && outputs | grep -q "external connected 1280x720+$W+0"'

say "--- a mode that comes and goes, which makes Wine look at the monitors again"
A=$(outputs | grep connected)
xrandr --newmode tab-chroot 1 8 8 8 8 8 8 8 8; xrandr --addmode external tab-chroot; B=$(outputs | grep -c tab-chroot); xrandr --delmode external tab-chroot; xrandr --rmmode tab-chroot; sleep 2
say "$(outputs | grep connected)"
check "the monitors stay as they were" '[ "$B" -ge 1 ] && [ "$A" = "$(outputs | grep connected)" ] && ! outputs | grep -q tab-chroot'

say "--- X server reset"
pkill xterm; pkill xfce4-session; pkill -x xfwm4; pkill xfce4-panel; pkill xfdesktop; pkill xfsettingsd; pkill -f xfce4; sleep 3
outputs > /dev/null; sleep 1; outputs > "$OUT/xrandr-4-reset.txt"
check "both monitors survive reset of the X server" 'grep -q "external connected 1280x720+$W+0" "$OUT/xrandr-4-reset.txt" && grep -q "current $((W + 1280)) x $H," "$OUT/xrandr-4-reset.txt"'

say "--- display not accepting activities"
adb shell settings delete global overlay_display_devices; sleep 4
adb shell pm disable 'com.termux.x11/com.termux.x11.SecondMonitor\$MonitorActivity' | tee -a "$R"
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null; sleep 5
adb shell settings put global overlay_display_devices 1920x1080/160
wait_for 'outputs | grep -q "external connected"' 25
sleep 3
shot 6-presentation
check "shown as a presentation" 'outputs | grep -q "external connected 1920x1080+$W+0"'

say "--- external desktop with windows"
adb shell settings delete global overlay_display_devices; sleep 4
adb shell pm enable 'com.termux.x11/com.termux.x11.SecondMonitor\$MonitorActivity' > /dev/null
adb shell settings put global enable_freeform_support 1
adb shell settings put global force_desktop_mode_on_external_displays 1
adb shell am force-stop com.termux.x11; sleep 2
adb shell am start -W -n com.termux.x11/.MainActivity > /dev/null; sleep 5
adb logcat -c
adb shell settings put global overlay_display_devices 1920x1080/160
wait_for 'outputs | grep -q "external connected"' 25
sleep 6
shot 7-windows
outputs > "$OUT/xrandr-7-windows.txt"
adb shell dumpsys activity activities | grep -E "Display #|mWindowingMode|windowingMode=|MonitorActivity" | cut -c1-260 | head -40 > "$OUT/activities-7.txt"
adb logcat -d -s SecondMonitor | tail -20 | tee -a "$R"
check "it is not behind the desktop of the display" 'wait_for seen2 20'
check "it takes the whole display" 'outputs | grep -q "external connected 1920x1080+$W+0"'

say "--- cost"
adb shell top -b -n 1 -d 3 2>/dev/null | grep -E "termux|app_process" | head -4 | tee -a "$R"
adb logcat -d > "$OUT/logcat-full.txt"
grep -E "SecondMonitor|LorieNative|gles-renderer|AndroidRuntime|FATAL|DEBUG +:|tx11-request" "$OUT/logcat-full.txt" | tail -600 > "$OUT/logcat.txt"
gzip -f "$OUT/logcat-full.txt"
check "no crashes" '! grep -qE "FATAL EXCEPTION|Fatal signal" "$OUT/logcat.txt"'
for f in "$OUT"/*.png; do convert "$f" -resize 1280x "${f%.png}.jpg" && rm "$f"; done
say "failures=$fail"
exit "$fail"
