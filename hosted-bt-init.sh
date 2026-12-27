#!/bin/sh
# Minimal BlueZ-detaching init for the EROS Q (hosted Rockbox).
# Loads the CSR8811 PSR and attaches H4 at 3 MHz, but does NOT start
# bluetoothd/bt-agent/bt-monitor/bt-media. Rockbox owns the controller
# afterwards (see firmware/target/hosted/aigo/hci-aigoerosq.c).
#
# Install as /etc/init.d/S40bt_init (replacing the stock one) or run
# manually before starting Rockbox. Reversible: restore the stock
# S40bt_init to get BlueZ back.

case "$1" in
  start)
    echo "Starting bluetooth (Rockbox native mode)..."
    mkdir -p /tmp/dbus 2>/dev/null
    mkdir -p /var/lib/dbus 2>/dev/null
    dbus-uuidgen > /var/lib/dbus/machine-id 2>/dev/null
    dbus-daemon --config-file=/etc/dbus-1/system.conf 2>/dev/null

    # power on
    echo 1 > /sys/class/rfkill/rfkill0/state

    # modify the bt address
    bt_addr_usr=`sa_config bt_addr 2>/dev/null | awk 'BEGIN{}{split ($0, date, ":");print "'00'" date[4], date[5]date[6], "'00'" date[3], date[1]date[2]}END{}'`
    if [ -n "$bt_addr_usr" ]; then
        if ! grep -q "&0001 = $bt_addr_usr" /etc/csr8811.psr 2>/dev/null; then
            cp /etc/csr8811.psr_bak /etc/csr8811.psr 2>/dev/null
            sed -i "s/\(^&0001 = \)\(.*\)/\1$bt_addr_usr/g" /etc/csr8811.psr 2>/dev/null
        fi
    fi

    # load PSR into the controller (115200 baud, BCSP)
    bccmd -t bcsp -d /dev/ttyS0 -b 115200 psload -r /etc/csr8811.psr
    # attach H4 at 3 MHz
    hciattach -s 115200 /dev/ttyS0 any 3000000
    # wait for controller to settle
    sleep 1
    # detach: kill hciattach so Rockbox can own /dev/ttyS0
    killall hciattach > /dev/null 2>&1
    sleep 1

    echo "Bluetooth ready for Rockbox (native mode)"
    mkdir -p /tmp
    echo > /tmp/bt_init_ok
    ;;
  stop)
    echo "Stopping bluetooth (Rockbox native mode)..."
    killall hciattach > /dev/null 2>&1
    echo 0 > /sys/class/rfkill/rfkill0/state
    sleep 1
    ;;
  *)
    echo "Usage: $0 {start|stop}"
    exit 1
    ;;
esac
exit 0