#!/bin/sh
# Create (up) or remove (down) the configfs USB gadget for uease-gadget:
# a device that looks like a LAPIS uEASE (04B5:800B) with one FunctionFS
# function, mounted at $FFS_DIR. Needs root and dtoverlay=dwc2.
#
#   uease-gadget-setup.sh up && uease-gadget --bind /dev/ffs-uease
#   uease-gadget-setup.sh down
set -eu

GADGET=${GADGET:-/sys/kernel/config/usb_gadget/uease}
FFS_DIR=${FFS_DIR:-/dev/ffs-uease}
FFS_NAME=uease

up() {
	modprobe libcomposite 2>/dev/null || true
	if [ ! -d /sys/kernel/config/usb_gadget ]; then
		mount -t configfs none /sys/kernel/config 2>/dev/null || true
	fi
	[ -d /sys/kernel/config/usb_gadget ] || { echo "configfs gadget support missing" >&2; exit 1; }
	if [ -z "$(ls /sys/class/udc 2>/dev/null)" ]; then
		echo "no USB device controller: add dtoverlay=dwc2,dr_mode=peripheral to config.txt" >&2
		exit 1
	fi
	[ -d "$GADGET" ] && down

	mkdir -p "$GADGET"
	cd "$GADGET"
	echo 0x04b5 > idVendor
	echo 0x800b > idProduct
	echo 0x0100 > bcdDevice
	echo 0x0200 > bcdUSB
	echo 0x00 > bDeviceClass
	echo 0x00 > bDeviceSubClass
	echo 0x00 > bDeviceProtocol
	# the original is a full-speed device with 64-byte bulk endpoints
	[ -f max_speed ] && echo full-speed > max_speed

	mkdir -p strings/0x409
	# The original firmware's manufacturer string, character for character
	# (it packs some letters into U+2053, U+2043, U+204C and U+2E20).
	printf 'LAPIS \342\201\223emiconductor\342\201\203o.,\342\201\214td\342\270\240' > strings/0x409/manufacturer
	echo uEASE > strings/0x409/product

	mkdir -p configs/c.1/strings/0x409
	echo Bulk > configs/c.1/strings/0x409/configuration
	echo 450 > configs/c.1/MaxPower
	echo 0x80 > configs/c.1/bmAttributes

	mkdir -p "functions/ffs.$FFS_NAME"
	ln -s "functions/ffs.$FFS_NAME" configs/c.1/

	mkdir -p "$FFS_DIR"
	mount -t functionfs "$FFS_NAME" "$FFS_DIR"
	echo "gadget ready: start uease-gadget --bind $FFS_DIR"
}

down() {
	[ -d "$GADGET" ] || return 0
	if [ -n "$(cat "$GADGET/UDC" 2>/dev/null)" ]; then
		echo > "$GADGET/UDC" || true
	fi
	if mountpoint -q "$FFS_DIR" 2>/dev/null; then
		umount "$FFS_DIR"
	fi
	rmdir "$FFS_DIR" 2>/dev/null || true
	rm -f "$GADGET/configs/c.1/ffs.$FFS_NAME"
	rmdir "$GADGET/configs/c.1/strings/0x409" 2>/dev/null || true
	rmdir "$GADGET/configs/c.1" 2>/dev/null || true
	rmdir "$GADGET/functions/ffs.$FFS_NAME" 2>/dev/null || true
	rmdir "$GADGET/strings/0x409" 2>/dev/null || true
	rmdir "$GADGET"
}

case "${1:-}" in
up) up ;;
down) down ;;
*) echo "usage: $0 up|down" >&2; exit 2 ;;
esac
