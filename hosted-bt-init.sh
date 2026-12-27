#!/bin/sh
# Minimal BlueZ-detaching init for the EROS Q (hosted Rockbox native BT).
#
# Initializes the CSR8811 controller exactly like the stock bt_init
# (rfkill + PSR + hciattach H4 @3MHz), then stops BlueZ userspace and
# detaches hciattach so Rockbox owns /dev/ttyS0 and drives HCI directly
# (firmware/target/hosted/aigo/hci-aigoerosq.c).
#
# Install as /etc/init.d/S40bt_init (replace stock) or run manually before
# starting Rockbox. Reversible: restore the stock S40bt_init and reboot to
# get BlueZ back.
#
# NOTE: This is Phase 1 best-effort. On-device verification is needed to
# confirm the controller retains its 3 MHz state after hciattach is killed.
# If it does not, the alternative is an HCI_CHANNEL_RAW socket driver that
# keeps hciattach running.

case "$1" in
  start)
    echo "Starting bluetooth (Rockbox native mode)..."

    # power on
    echo 1 > /sys/class/rfkill/rfkill0/state 2>/dev/null

    # set the bluetooth address from factory config
    bt_addr_usr=`sa_config bt_addr 2>/dev/null | awk 'BEGIN{}{split ($0, date, ":");print "'00'" date[4], date[5]date[6], "'00'" date[3], date[1]date[2]}END{}'`
    if [ -n "$bt_addr_usr" ]; then
        if ! grep -q "&0001 = $bt_addr_usr" /etc/csr8811.psr 2>/dev/null; then
            cp /etc/csr8811.psr_bak /etc/csr8811.psr 2>/dev/null
            sed -i "s/\(^&0001 = \)\(.*\)/\1$bt_addr_usr/g" /etc/csr8811.psr 2>/dev/null
        fi
    fi

    # load PSR into the controller at 115200 baud (BCSP)
    bccmd -t bcsp -d /dev/ttyS0 -b 115200 psload -r /etc/csr8811.psr
    # attach H4 at 3 MHz; hciattach daemonizes and creates hci0
    hciattach -s 115200 /dev/ttyS0 any 3000000
    # wait for hci0 to appear and bring it up (matches stock ordering)
    sleep 1
    hciconfig hci0 up 2>/dev/null
    sleep 1

    # stop any BlueZ userspace that may have started (we do not start it,
    # but be safe if this script is run after the stock one)
    killall bt-media bt-monitor bt-agent bluetoothd 2>/dev/null
    killall dbus-daemon 2>/dev/null

    # detach hciattach to release /dev/ttyS0 for Rockbox. The controller
    # should retain its 3 MHz H4 state. Rockbox reopens the UART at 3 MHz.
    killall hciattach 2>/dev/null
    sleep 1

    echo "Bluetooth ready for Rockbox (native mode)"
    mkdir -p /tmp
    echo > /tmp/bt_init_ok
    ;;
  stop)
    echo "Stopping bluetooth (Rockbox native mode)..."
    killall hciattach 2>/dev/null
    killall bt-media bt-monitor bt-agent bluetoothd 2>/dev/null
    echo 0 > /sys/class/rfkill/rfkill0/state 2>/dev/null
    sleep 1
    ;;
  *)
    echo "Usage: $0 {start|stop}"
    exit 1
    ;;
esac
exit 0