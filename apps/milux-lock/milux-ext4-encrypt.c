// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-ext4-encrypt: turn on the ext4 'encrypt' feature of a MOUNTED filesystem (needed by fscrypt).
 * tune2fs -O encrypt on a mounted root fs is lost: the kernel rewrites the superblock from its own copy.
 * Linux >= 6.17 can do it itself: EXT4_IOC_SET_TUNE_SB_PARAM with EXT4_TUNE_FL_EDIT_FEATURES.
 * Usage: milux-ext4-encrypt <mountpoint>   (root) */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <errno.h>

struct ext4_tune_sb_params {
	uint32_t set_flags, checkinterval;
	uint16_t errors_behavior, mnt_count, max_mnt_count, raid_stride;
	uint64_t last_check_time, reserved_blocks, blocks_count;
	uint32_t default_mnt_opts, reserved_uid, reserved_gid, raid_stripe_width;
	uint16_t encoding, encoding_flags;
	uint8_t def_hash_alg, pad_1;
	uint16_t pad_2;
	uint32_t feature_compat, feature_incompat, feature_ro_compat;
	uint32_t set_feature_compat_mask, set_feature_incompat_mask, set_feature_ro_compat_mask;
	uint32_t clear_feature_compat_mask, clear_feature_incompat_mask, clear_feature_ro_compat_mask;
	uint8_t mount_opts[64];
	uint8_t pad[68];
};
#define EXT4_IOC_GET_TUNE_SB_PARAM _IOR('f', 45, struct ext4_tune_sb_params)
#define EXT4_IOC_SET_TUNE_SB_PARAM _IOW('f', 46, struct ext4_tune_sb_params)
#define EXT4_TUNE_FL_EDIT_FEATURES 0x00004000
#define EXT4_FEATURE_INCOMPAT_ENCRYPT 0x10000

int main(int argc, char **argv)
{
	if (argc != 2) { fprintf(stderr, "usage: milux-ext4-encrypt <mountpoint>\n"); return 2; }
	int fd = open(argv[1], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) { perror(argv[1]); return 1; }
	struct ext4_tune_sb_params p;
	memset(&p, 0, sizeof p);
	if (ioctl(fd, EXT4_IOC_GET_TUNE_SB_PARAM, &p) < 0) { perror("EXT4_IOC_GET_TUNE_SB_PARAM"); return 1; }
	if (p.feature_incompat & EXT4_FEATURE_INCOMPAT_ENCRYPT) { puts("encrypt: already on"); return 0; }
	memset(&p, 0, sizeof p);
	p.set_flags = EXT4_TUNE_FL_EDIT_FEATURES;
	p.set_feature_incompat_mask = EXT4_FEATURE_INCOMPAT_ENCRYPT;
	if (ioctl(fd, EXT4_IOC_SET_TUNE_SB_PARAM, &p) < 0) { perror("EXT4_IOC_SET_TUNE_SB_PARAM"); return 1; }
	memset(&p, 0, sizeof p);
	if (ioctl(fd, EXT4_IOC_GET_TUNE_SB_PARAM, &p) < 0 || !(p.feature_incompat & EXT4_FEATURE_INCOMPAT_ENCRYPT)) {
		fprintf(stderr, "encrypt: still off\n");
		return 1;
	}
	puts("encrypt: on");
	return 0;
}
