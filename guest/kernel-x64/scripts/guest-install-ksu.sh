#!/system/bin/sh
# TK-0 guest-side KernelSU userspace install (run as root via AOSP su during bootstrap:
#   su 0 sh /data/local/tmp/guest-install-ksu.sh)
# Prereqs in /data/local/tmp: ksud (x86_64 android binary), .allowlist (gen-allowlist.py output)
set -e
mkdir -p /data/adb/ksu/bin
chmod 755 /data/local/tmp/ksud
/data/local/tmp/ksud install
ln -sf /data/adb/ksud /data/adb/ksu/bin/su
chmod 755 /data/adb/ksu/bin/su /data/adb/ksud 2>/dev/null || true
cp /data/local/tmp/.allowlist /data/adb/ksu/.allowlist
chmod 644 /data/adb/ksu/.allowlist
ls -l /data/adb/ksud /data/adb/ksu/bin/ /data/adb/ksu/.allowlist
# Trigger post-fs-data event so the kernel (re)loads the allowlist now;
# full persistence is proven after a guest reboot (selfcheck does that).
/data/adb/ksud post-fs-data || true
# Mark shell (uid 2000) for syscall tracepoint dispatch: allowlist file load
# does not mark tasks (only SET_APP_PROFILE supercall does); without the mark
# the shell's execve/faccessat hooks never fire and AOSP su keeps serving.
# After a reboot the shell is unmarked again until this refresh runs
# (bootstrap via the still-present AOSP su, before KSU sucompat takes over).
/data/adb/ksud debug mark refresh || true
echo INSTALL-KSU-DONE
