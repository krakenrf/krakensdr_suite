#!/bin/bash -e
# SPDX-License-Identifier: MIT
install -v -m 644 files/krakensdr.desktop "${ROOTFS_DIR}/usr/share/applications/"
install -v -m 755 -o 1000 -g 1000 -d "${ROOTFS_DIR}/home/${FIRST_USER_NAME}/Desktop"
install -v -m 755 -o 1000 -g 1000 files/krakensdr.desktop "${ROOTFS_DIR}/home/${FIRST_USER_NAME}/Desktop/"
# installing wayvnc enables it; the login is the same on every card, so it
# waits for krakensdr.txt: VNC=on
on_chroot << EOF
systemctl disable wayvnc.service
EOF
