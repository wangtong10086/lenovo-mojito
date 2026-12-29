// SPDX-License-Identifier: Apache-2.0
// PID 1 of the offline virt guest. This initramfs contains no disks.
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void)
{
	int fd = open("/sd-lab.ko", O_RDONLY);

	if (fd >= 0 && !syscall(SYS_finit_module, fd, "", 0))
		puts("SD_LAB_COMPLETE");
	else
		perror("SD_LAB_INIT_ERROR");
	fflush(NULL);
	reboot(RB_POWER_OFF);
	return 1;
}
