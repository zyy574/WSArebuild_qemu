#!/system/bin/sh
ZPID=$(pidof zygote64)
BCP=$(tr '\0' '\n' < /proc/$ZPID/environ | grep '^BOOTCLASSPATH=' | cut -d= -f2-)
DCP=$(tr '\0' '\n' < /proc/$ZPID/environ | grep '^DEX2OATBOOTCLASSPATH=' | cut -d= -f2-)
export BOOTCLASSPATH=$BCP
export DEX2OATBOOTCLASSPATH=$DCP
export ANDROID_ROOT=/system
export ANDROID_DATA=/data
exec app_process -Djava.class.path=/data/local/tmp/p0am.dex /system/bin com.p0.hostime.AmHelper
