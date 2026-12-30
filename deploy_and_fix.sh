#!/usr/bin/env bash
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SOURCE_BIN="${1:-$SCRIPT_DIR/rb-build/rockbox.erosq}"
MOUNT_DIR="/tmp/erosq_sd"

if [ ! -f "$SOURCE_BIN" ]; then
    echo "Error: source binary $SOURCE_BIN does not exist!"
    exit 1
fi

echo "=== EROS Q Auto-Repair & Deployment Script ==="

# Check if already mounted by desktop (e.g. /run/media/$USER/*)
EXISTING_MOUNT=$(findmnt -n -o TARGET /dev/mmcblk0p1 2>/dev/null || findmnt -n -o TARGET /dev/sdb1 2>/dev/null || true)
if [ -n "$EXISTING_MOUNT" ] && [ -d "$EXISTING_MOUNT/.rockbox" ]; then
    echo "Found existing mount at: $EXISTING_MOUNT"
    TARGET_DIR="$EXISTING_MOUNT"
    NEED_UMOUNT=0
else
    echo "Waiting for player SD card partition to become available (card reader or USB)..."
    DEV=""
    for i in $(seq 1 300); do
        if [ -b "/dev/mmcblk0p1" ]; then
            DEV="/dev/mmcblk0p1"
            break
        fi
        if [ -b "/dev/sdb1" ]; then
            DEV="/dev/sdb1"
            break
        fi
        for cand in /dev/sd[b-z]1; do
            if [ -b "$cand" ]; then
                DEV="$cand"
                break 2
            fi
        done
        sleep 1
    done

    if [ -z "$DEV" ]; then
        echo "Timeout: No SD card partition found."
        exit 1
    fi

    echo "Found partition: $DEV"
    # If mounted automatically by desktop, unmount before fsck
    sudo umount "$DEV" 2>/dev/null || true

    echo "Step 1: Running fsck.vfat to verify and repair filesystem..."
    sudo fsck.vfat -v -a "$DEV" || true

    echo "Step 2: Mounting $DEV to $MOUNT_DIR..."
    sudo mkdir -p "$MOUNT_DIR"
    sudo mount "$DEV" "$MOUNT_DIR"
    TARGET_DIR="$MOUNT_DIR"
    NEED_UMOUNT=1
fi

if [ ! -d "$TARGET_DIR/.rockbox" ]; then
    echo "Error: $TARGET_DIR/.rockbox directory not found!"
    [ "$NEED_UMOUNT" -eq 1 ] && sudo umount "$TARGET_DIR"
    exit 1
fi

if [ -f "$TARGET_DIR/.rockbox/rb_crash.txt" ]; then
    echo "--- Last Crash Dump on Device ---"
    tail -n 25 "$TARGET_DIR/.rockbox/rb_crash.txt"
    echo "---------------------------------"
fi

echo "Step 3: Copying fixed rockbox.erosq..."
sudo cp -v "$SOURCE_BIN" "$TARGET_DIR/.rockbox/rockbox.erosq"

echo "Step 4: Verifying SHA-256..."
SRC_HASH=$(sha256sum "$SOURCE_BIN" | awk '{print $1}')
DST_HASH=$(sha256sum "$TARGET_DIR/.rockbox/rockbox.erosq" | awk '{print $1}')
echo "Source: $SRC_HASH"
echo "Target: $DST_HASH"

if [ "$SRC_HASH" != "$DST_HASH" ]; then
    echo "ERROR: Hash mismatch!"
    [ "$NEED_UMOUNT" -eq 1 ] && sudo umount "$TARGET_DIR"
    exit 1
fi

echo "Step 5: Flushing write buffers to flash (sync)..."
sync

sync
# Always unmount cleanly: a host-mounted vfat sets the FAT dirty bit, and a
# device kernel mounts a dirty volume read-only (breaks .playlist_control etc.).
if [ "$NEED_UMOUNT" -eq 1 ]; then
    sudo umount "$TARGET_DIR"
else
    udisksctl unmount -b "$(findmnt -n -o SOURCE "$TARGET_DIR")" 2>/dev/null || sudo umount "$TARGET_DIR"
fi
sync
echo "=== SUCCESS! Firmware updated and safely unmounted. ==="
