#!/bin/sh
set -e
mount -t configfs configfs /sys/kernel/config 2>/dev/null || true
GADGET_DIR="/sys/kernel/config/usb_gadget/g1"
[ -d /sys/kernel/config/usb_gadget ] || exit 0

if [ ! -d "$GADGET_DIR" ]; then
    mkdir -p "$GADGET_DIR"
    cd "$GADGET_DIR"
    echo 0x1d6b > idVendor
    echo 0x0104 > idProduct
    echo 0x0100 > bcdDevice
    echo 0x0200 > bcdUSB
    mkdir -p strings/0x409
    echo "gta9pwifi" > strings/0x409/serialnumber
    echo "Samsung/Debian" > strings/0x409/manufacturer
    echo "Galaxy Tab A9+ Debian" > strings/0x409/product
    mkdir -p configs/c.1/strings/0x409
    echo "NCM+ACM" > configs/c.1/strings/0x409/configuration
    echo 250 > configs/c.1/MaxPower
    for fn in ncm.usb0 ecm.usb0 rndis.usb0; do
        if mkdir -p "functions/$fn" 2>/dev/null; then
            ln -s "functions/$fn" "configs/c.1/$fn" 2>/dev/null && break
        fi
    done
    if mkdir -p "functions/acm.GS0" 2>/dev/null; then
        ln -s "functions/acm.GS0" "configs/c.1/acm.GS0" 2>/dev/null || true
    fi
fi

UDC="$(ls /sys/class/udc 2>/dev/null | head -n 1)"
if [ -n "$UDC" ] && [ -z "$(cat "$GADGET_DIR/UDC" 2>/dev/null)" ]; then
    echo "$UDC" > "$GADGET_DIR/UDC"
fi
exit 0
