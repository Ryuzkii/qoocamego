#!/bin/sh
# QooCam EGO USB RNDIS Live Debug Daemon (/customer/bin/egomod_usb_debug.sh)
# Automatically brings up USB Ethernet (RNDIS, 192.168.22.10/24), DHCP server (udhcpd),
# and passwordless BusyBox telnetd on port 2323 for instant live debugging from PC.
# To restore stock USB behavior (MSDC/UVC), create an empty file /mnt/mmc/egomod_usb_normal.

# 1. Start passwordless root telnetd on port 2323 immediately (does not touch stock port 23)
telnetd -p 2323 -l /bin/sh 2>/dev/null &

# If user explicitly requested normal stock USB behavior, leave gadget alone
if [ -e /mnt/mmc/egomod_usb_normal ] || [ -e /data/egomod_usb_normal ]; then
    exit 0
fi

# 2. Wait briefly for eagle to finish eagle_usb.sh -init (up to 10s)
GDIR="/sys/kernel/config/usb_gadget/s-star"
i=0
while [ ! -d "$GDIR/functions/rndis.instance0" ] && [ $i -lt 10 ]; do
    sleep 1
    i=$((i + 1))
done

# Ensure RNDIS kernel modules are loaded and gadget is initialized
if ! lsmod 2>/dev/null | grep -q "^u_ether "; then
    insmod /customer/modules/4.9.227/u_ether.ko 2>/dev/null
fi
if ! lsmod 2>/dev/null | grep -q "^usb_f_rndis "; then
    insmod /customer/modules/4.9.227/usb_f_rndis.ko 2>/dev/null
fi
if [ ! -d "$GDIR/functions/rndis.instance0" ]; then
    /customer/bin/eagle_usb.sh -init 2>/dev/null
fi

start_usb_debug_net() {
    # Unbind any non-RNDIS function if active
    if [ -e "$GDIR/configs/default.1/mass_storage.instance0" ] || [ -e "$GDIR/configs/default.1/uvc.instance0" ]; then
        echo "" > "$GDIR/UDC" 2>/dev/null
        rm -f "$GDIR/configs/default.1/mass_storage.instance0" "$GDIR/configs/default.1/uvc.instance0" 2>/dev/null
    fi
    if [ ! -e "$GDIR/configs/default.1/rndis.instance0" ]; then
        /customer/bin/eagle_usb.sh -start_rndis 2>/dev/null
    else
        UDC=$(ls /sys/class/udc/ 2>/dev/null | awk '{print $1}')
        CUR_UDC=$(cat "$GDIR/UDC" 2>/dev/null)
        [ -z "$CUR_UDC" ] && [ -n "$UDC" ] && echo "$UDC" > "$GDIR/UDC" 2>/dev/null
        ifconfig usb0 192.168.22.10 netmask 255.255.255.0 up 2>/dev/null
    fi

    # Start DHCP server on usb0 so host PC auto-configures 192.168.22.20 without sudo!
    # Intentionally omit "option router" so PC internet routing is never affected.
    if ! ps 2>/dev/null | grep -q "[u]dhcpd /tmp/udhcpd_usb0.conf"; then
        cat <<EOF > /tmp/udhcpd_usb0.conf
start 192.168.22.20
end 192.168.22.30
interface usb0
max_leases 8
lease_file /tmp/udhcpd_usb0.leases
option subnet 255.255.255.0
EOF
        touch /tmp/udhcpd_usb0.leases
        udhcpd /tmp/udhcpd_usb0.conf 2>/dev/null &
    fi
}

start_usb_debug_net

# 3. Lightweight watchdog: keep RNDIS + UDC + 192.168.22.10 alive across preview entry & replugs
while true; do
    sleep 3
    if [ -e /mnt/mmc/egomod_usb_normal ] || [ -e /data/egomod_usb_normal ]; then
        exit 0
    fi
    CUR_UDC=$(cat "$GDIR/UDC" 2>/dev/null)
    if [ -z "$CUR_UDC" ] || ! ifconfig usb0 2>/dev/null | grep -q "192.168.22.10"; then
        start_usb_debug_net
    fi
done
