/*
 * Copyright 2026, air/OS. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/* On the fake DRM device (haiku_selftest 2), import a writable clone
 * through the same USERPTR request as libdrm. Check the renderer can
 * still access the object after the display server dies. */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


#define LX_IOC(dir, type, nr, size) \
	(((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ((type) << 8) | (nr))

struct fake_create {
	uint64_t size;
	uint32_t handle;
	uint32_t flags;
	uint64_t offset;
};

struct drm_map {
	uint64_t offset;
	uint64_t size;
	uint32_t flags;
	area_id area;
	uint64_t address;
};

struct userptr {
	uint64_t address;
	uint64_t size;
	uint32_t flags;
	uint32_t handle;
};

#define CREATE	LX_IOC(3, 'd', 0x40, sizeof(struct fake_create))
#define MAP		LX_IOC(3, 'd', 0xf0, sizeof(struct drm_map))
#define USERPTR	LX_IOC(3, 'd', 0x51, sizeof(struct userptr))
#define WRITE	1
#define SHARE	4
#define VALIDATE_REGISTER	12

#define CHECK(expr) do { \
	if (!(expr)) { \
		fprintf(stderr, "line %d failed: %s (%s)\n", __LINE__, #expr, strerror(errno)); \
		return 1; \
	} \
} while (0)


static int
publish(int channel, const char* device, uint32_t flags, size_t size)
{
	int fd = open(device, O_RDWR);
	CHECK(fd >= 0);
	struct fake_create create = { .size = size };
	CHECK(ioctl(fd, CREATE, &create, sizeof(create)) == 0);
	struct drm_map map = { .offset = create.offset, .size = size, .flags = flags };
	CHECK(ioctl(fd, MAP, &map, sizeof(map)) == 0);
	CHECK(set_area_protection(map.area, B_READ_AREA | B_WRITE_AREA
		| B_CLONEABLE_AREA) == B_OK);
	uint8_t* bits = (uint8_t*)map.address;
	memset(bits, 0xab, size);
	CHECK(write(channel, &map, sizeof(map)) == sizeof(map));
	pause();
	return 1;
}


static int
consume(int channel, pid_t publisher, int shared)
{
	struct drm_map map;
	CHECK(read(channel, &map, sizeof(map)) == sizeof(map));
	int fd = open("/dev/dri/renderD128", O_RDWR);
	CHECK(fd >= 0);
	void* bits;
	area_id clone = clone_area("read only", &bits, B_ANY_ADDRESS, B_READ_AREA,
		map.area);
	CHECK(clone >= 0);
	struct userptr request = { (uintptr_t)bits, map.size, VALIDATE_REGISTER, 0 };
	CHECK(ioctl(fd, USERPTR, &request, sizeof(request)) != 0);
	CHECK(delete_area(clone) == B_OK);

	clone = clone_area("back buffer", &bits, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, map.area);
	CHECK(clone >= 0);
	request.address = (uintptr_t)bits;
	request.size -= B_PAGE_SIZE;
	CHECK(ioctl(fd, USERPTR, &request, sizeof(request)) != 0);
	request.size += B_PAGE_SIZE;
	request.flags |= 2;	/* anonymous only */
	CHECK(ioctl(fd, USERPTR, &request, sizeof(request)) != 0);
	request.flags = VALIDATE_REGISTER;
	if (!shared) {
		CHECK(ioctl(fd, USERPTR, &request, sizeof(request)) != 0);
		CHECK(delete_area(clone) == B_OK);
		close(fd);
		return 0;
	}

	CHECK(ioctl(fd, USERPTR, &request, sizeof(request)) == 0);
	CHECK(request.handle != 0);
	/* Verify that writes through a new mapping of the imported handle
	 * reach the still-live clone in both directions. */
	map.address = 0;
	map.flags = WRITE;
	CHECK(ioctl(fd, MAP, &map, sizeof(map)) == 0);
	volatile uint8_t* bytes = (uint8_t*)map.address;
	volatile uint8_t* original = bits;
	CHECK(bytes[0] == 0xab);
	bytes[0] = 0x55;
	CHECK(original[0] == 0x55);
	original[0] = 0xab;
	CHECK(bytes[0] == 0xab);
	CHECK(delete_area(clone) == B_OK);
	CHECK(kill(publisher, SIGKILL) == 0);
	int status;
	CHECK(waitpid(publisher, &status, 0) == publisher && WIFSIGNALED(status));

	/* Fault in the rest of the object after the original team is gone. */
	for (size_t i = 0; i < map.size; i += B_PAGE_SIZE) {
		CHECK(bytes[i] == 0xab);
		bytes[i] = 0xcd;
	}
	CHECK(bytes[map.size - 1] == 0xab);
	close(fd);
	return 0;
}


int
main(int argc, char** argv)
{
	size_t size = argc > 1 ? strtoul(argv[1], NULL, 0) : 48 << 20;
	CHECK(size > B_PAGE_SIZE && size % B_PAGE_SIZE == 0);
	for (int i = 0; i < 14; i++) {
		int channel[2];
		CHECK(pipe(channel) == 0);
		pid_t child = fork();
		CHECK(child >= 0);
		if (child == 0) {
			close(channel[0]);
			_exit(publish(channel[1], i == 1 ? "/dev/dri/renderD128"
				: "/dev/dri/card0", i == 0 ? WRITE : WRITE | SHARE, size));
		}
		close(channel[1]);
		int result = consume(channel[0], child, i >= 2);
		close(channel[0]);
		if (i < 2 || result != 0) {
			if (waitpid(child, NULL, WNOHANG) == 0) {
				kill(child, SIGKILL);
				waitpid(child, NULL, 0);
			}
		}
		if (result != 0) {
			fprintf(stderr, "failed at iteration %d\n", i);
			return 1;
		}
	}
	printf("PASS: 12 shared imports of %zu bytes survived publisher death\n", size);
	return 0;
}
