#!/bin/sh
# Remove the Virgil virtual soundcard. Run with sudo:
#   sudo "/Library/Application Support/Virgil/uninstall.sh"
# Pass --purge to also delete the configuration and logs.
set -e
if [ "$(id -u)" != 0 ]; then
	echo "run with sudo" >&2
	exit 1
fi
launchctl bootout system/org.virgil.virgild 2>/dev/null || \
	launchctl unload /Library/LaunchDaemons/org.virgil.virgild.plist 2>/dev/null || true
rm -f /Library/LaunchDaemons/org.virgil.virgild.plist
# With the daemon stopped, put back what event mode may have changed (routes,
# Wi-Fi) if it did not (a crash): the state file says what.
if [ -x "/Library/Application Support/Virgil/virgild" ]; then
	"/Library/Application Support/Virgil/virgild" --event-restore >/dev/null 2>&1 || true
fi
# Drop the application firewall entry the installer added (if any).
if [ -x /usr/libexec/ApplicationFirewall/socketfilterfw ]; then
	/usr/libexec/ApplicationFirewall/socketfilterfw --remove "/Library/Application Support/Virgil/virgild" >/dev/null 2>&1 || true
	/usr/libexec/ApplicationFirewall/socketfilterfw --remove /usr/local/bin/virgild >/dev/null 2>&1 || true
fi
rm -f "/Library/Application Support/Virgil/virgild" /usr/local/bin/virgild /usr/local/bin/virgil-latency-probe
rm -rf /Library/Audio/Plug-Ins/HAL/VirgilAudio.driver
rm -rf "/Applications/Virgil Control.app"
# Per-user "start at login" entries made by Virgil Control.
for home in /Users/*; do
	rm -f "$home/Library/LaunchAgents/org.virgil.control.plist" 2>/dev/null || true
done
rm -f "/Library/Application Support/Virgil/virgil.conf.default" \
	"/Library/Application Support/Virgil/virgil.conf.example" \
	"/Library/Application Support/Virgil/README.md" \
	"/Library/Application Support/Virgil/LICENSE" \
	"/Library/Application Support/Virgil/NOTICE.md"
if [ "${1:-}" = "--purge" ]; then
	rm -rf "/Library/Application Support/Virgil" /Library/Logs/Virgil
fi
pkgutil --forget org.virgil.soundcard >/dev/null 2>&1 || true
killall coreaudiod 2>/dev/null || true
# macOS can leave AirPlayXPCHelper re-registering its driver with the new
# coreaudiod in a loop (thousands of times a minute), which keeps coreaudiod
# and every audio client busy and makes apps hang when they open audio.
# Restarting it (launchd relaunches it) breaks the loop.
sleep 2
killall AirPlayXPCHelper 2>/dev/null || true
if [ "${1:-}" = "--purge" ]; then
	echo "Virgil removed. Configuration and logs purged."
else
	echo "Virgil removed. The configuration in /Library/Application Support/Virgil was kept."
fi
[ "${1:-}" = "--purge" ] || rm -f "/Library/Application Support/Virgil/uninstall.sh"
