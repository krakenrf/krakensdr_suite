#!/bin/bash -e
# SPDX-License-Identifier: MIT
#
# pi-gen runs this after the packages: the suite is cloned into the user's home
# from the bundle build.sh made, built with install.sh as on any Pi, and set to
# start at boot. SUITE_* and FIRST_USER_NAME come from build.sh's config.
F=files
H="/home/${FIRST_USER_NAME}"
R="${ROOTFS_DIR}"

install -v -m 755 -d "$R/usr/local/lib/krakensdr" "$R/etc/systemd/system/krakensdr.service.d"
install -v -m 644 $F/conf.sh "$R/usr/local/lib/krakensdr/"
echo "${FIRST_USER_NAME}" > "$R/usr/local/lib/krakensdr/user"
install -v -m 755 $F/krakensdr-config $F/krakensdr-wifi "$R/usr/local/sbin/"
install -v -m 755 $F/krakensdr-start "$R/usr/local/bin/"
install -v -m 644 $F/krakensdr-config.service $F/krakensdr-wifi.service "$R/etc/systemd/system/"
install -v -m 644 $F/krakensdr.service.conf "$R/etc/systemd/system/krakensdr.service.d/image.conf"
sed -e "s/@WIFI_COUNTRY@/${WPA_COUNTRY}/" -e "s/@USER@/${FIRST_USER_NAME}/" $F/krakensdr.txt \
	> "$R/boot/firmware/krakensdr.txt"

install -m 644 "${SUITE_BUNDLE}" "$R/var/tmp/suite.bundle"
install -m 755 $F/build-suite "$R/var/tmp/build-suite"
# install.sh uses sudo; the rule is gone again below, also when the build fails
echo "${FIRST_USER_NAME} ALL=(ALL) NOPASSWD:ALL" > "$R/etc/sudoers.d/zz-image-build"
trap 'rm -f "$R/etc/sudoers.d/zz-image-build" "$R/var/tmp/suite.bundle" "$R/var/tmp/build-suite"' EXIT

on_chroot << EOF
su - "${FIRST_USER_NAME}" -c "SUITE_COMMIT='${SUITE_COMMIT}' SUITE_URL='${SUITE_URL}' SUITE_CPU='${SUITE_CPU}' JOBS='${SUITE_JOBS}' /var/tmp/build-suite"
systemctl enable krakensdr-config krakensdr-wifi krakensdr
bash "$H/krakensdr_suite/scripts/collect-licenses.sh" /usr/share/doc/krakensdr
apt-get clean
EOF

# What must never be in an image that many people flash: keys and settings made
# during the build. Each receiver makes its own at its first start.
found="$(find "$R$H" \( -name '*.key' -o -name '*.crt' -o -name '*.key.*' -o -name cert_options -o -name '.make-cert.*' \
	-o -name api_token -o -name secrets -o -name doa_settings.json -o -name heimdall_settings.conf \
	-o -name .bash_history \) -not -path '*/.git/*' -print
	find "$R/etc/ssh" -name 'ssh_host_*_key*' -print)"
if [ -n "$found" ]; then
	echo "ERROR: files that belong to one receiver only are in the image:"
	echo "$found"
	exit 1
fi
