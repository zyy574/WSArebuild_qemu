#!/system/bin/sh
# TK-2 first-boot setup (run as root via KSU su after boot_completed;
# shell is auto-marked by vendor rc exec):
#   su 0 sh /data/local/tmp/guest-wifi-enable.sh
# 1) WiFi: GSI user build ships WiFi off; bring up wlan0 (AndroidWifi AP
#    via virtio-wifi/hwsim) so guest_pull (nc to 10.0.2.2) works.
#    Empirically required on GSI (default TK0 image enables WiFi by itself).
# 2) Lock screen: GSI defaults to a swipe keyguard. After the first reboot the
#    keyguard shows at boot and WindowManager marks displays/tasks sleeping, so
#    activities started on external displays (2/3/4) are created but immediately
#    STOPPED/invisible (and display 2/3/4 show mKeyguardDrawComplete=false).
#    This was the real cause of the "external display blank/UNKNOWN" symptom
#    (not DisplayPowerController/HWC: SF powerMode=On, DPC screenState=ON).
#    LockPatternUtils.isLockScreenDisabled() reads LockSettings' own
#    lockscreen.disabled flag - `settings put secure lockscreen.disabled` does
#    NOT work; use the lock_settings command (persists in userdata).
cmd lock_settings set-disabled --user 0 true </dev/null >/dev/null 2>&1
# 3) Display power: stay_on_while_plugged_in=15 (AC) + huge screen_off_timeout
#    so PowerManagerService does not dim/off displays (persists in userdata).
settings put global stay_on_while_plugged_in 15 </dev/null >/dev/null 2>&1
settings put system screen_off_timeout 2147483647 </dev/null >/dev/null 2>&1
settings put global wifi_on 1 </dev/null >/dev/null 2>&1
cmd wifi set-wifi-enabled enabled </dev/null >/dev/null 2>&1
sleep 3
cmd wifi connect-network AndroidWifi open </dev/null >/dev/null 2>&1
sleep 6
ip addr show wlan0 2>/dev/null | grep inet
ip route 2>/dev/null | head -3
