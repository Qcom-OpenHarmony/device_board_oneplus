#!/bin/sh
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
