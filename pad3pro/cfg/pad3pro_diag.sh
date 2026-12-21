#!/bin/sh
# Interactive SM8850 WALT CPU + touch input_boost + Adreno 840 KGSL smoothness tuning
# (keeps IFPC=1 active so idle power & thermals stay low while 3392x2400@120Hz stays fluid)
echo walt > /sys/devices/system/cpu/cpufreq/policy0/scaling_governor 2>/dev/null || true
echo walt > /sys/devices/system/cpu/cpufreq/policy6/scaling_governor 2>/dev/null || true
echo 1555200 > /sys/devices/system/cpu/cpufreq/policy0/walt/hispeed_freq 2>/dev/null || true
echo 75 > /sys/devices/system/cpu/cpufreq/policy0/walt/hispeed_load 2>/dev/null || true
echo 1 > /sys/devices/system/cpu/cpufreq/policy0/walt/pl 2>/dev/null || true
echo 1977600 > /sys/devices/system/cpu/cpufreq/policy6/walt/hispeed_freq 2>/dev/null || true
echo 75 > /sys/devices/system/cpu/cpufreq/policy6/walt/hispeed_load 2>/dev/null || true
echo 1 > /sys/devices/system/cpu/cpufreq/policy6/walt/pl 2>/dev/null || true
echo "1555200 1555200 1555200 1555200 1555200 1555200 1977600 1977600" > /proc/sys/walt/input_boost/input_boost_freq 2>/dev/null || true
echo 120 > /proc/sys/walt/input_boost/input_boost_ms 2>/dev/null || true
echo 1 > /proc/sys/walt/input_boost/sched_boost_on_input 2>/dev/null || true
echo 75 > /proc/sys/walt/sched_upmigrate 2>/dev/null || true
echo 65 > /proc/sys/walt/sched_downmigrate 2>/dev/null || true
echo 10 > /sys/class/kgsl/kgsl-3d0/default_pwrlevel 2>/dev/null || true
echo 12 > /sys/class/kgsl/kgsl-3d0/min_pwrlevel 2>/dev/null || true
echo 1 > /sys/class/kgsl/kgsl-3d0/bus_split 2>/dev/null || true
echo 100 > /sys/class/kgsl/kgsl-3d0/idle_timer 2>/dev/null || true

(
  # Ensure USB HDC gadget stays bound to a600000.dwc3 even if usbd/configfs resets UDC
  for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    sleep 2
    if [ -e /dev/usb-ffs/hdc/ep1 ] && [ -e /sys/class/udc/a600000.dwc3 ]; then
      cur=$(cat /config/usb_gadget/g1/UDC 2>/dev/null)
      if [ "$cur" != "a600000.dwc3" ]; then
        echo 0x12d1 > /config/usb_gadget/g1/idVendor 2>/dev/null || true
        echo 0x5000 > /config/usb_gadget/g1/idProduct 2>/dev/null || true
        ln -sf /config/usb_gadget/g1/functions/ffs.hdc /config/usb_gadget/g1/configs/b.1/f1 2>/dev/null || true
        echo a600000.dwc3 > /config/usb_gadget/g1/UDC 2>/dev/null || true
      fi
    fi
  done
) &
