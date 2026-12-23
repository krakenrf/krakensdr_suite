#!/bin/bash -e
if [ ! -d "${ROOTFS_DIR}" ]; then
	copy_previous
fi
# the earlier stages' copies aren't needed any more (a GitHub runner's disk is small)
rm -rf --one-file-system "${WORK_DIR}"/stage[0-3]/rootfs
